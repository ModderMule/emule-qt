#include "Ed3kProxyStore.h"

#include "utils/ArgStr.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/FileRelocate.h"
#include "utils/Log.h"
#include "utils/OwnerOnly.h"
#include "utils/PathUtils.h"
#include "utils/SafeFile.h"
#include "utils/StringUtils.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRandomGenerator>
#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace eMule::ed3k {

namespace {

constexpr qint64 kExportChunk = 4LL << 20;
constexpr int kReadTries = 5;
constexpr int kMoveStopMs = 5000;

QByteArray bytesOf(const Ed3kProxyStore::Key& k)
{
    return QByteArray(reinterpret_cast<const char*>(k.data()), qsizetype(k.size()));
}

std::optional<Ed3kProxyStore::Key> keyOfBytes(const QByteArray& b)
{
    if (b.size() != 32)
        return std::nullopt;
    Ed3kProxyStore::Key k{};
    std::copy_n(reinterpret_cast<const std::uint8_t*>(b.constData()), 32, k.begin());
    return k;
}

std::span<std::byte> spanOf(QByteArray& b)
{
    return {reinterpret_cast<std::byte*>(b.data()), std::size_t(b.size())};
}

/// Never copies. std::filesystem::rename does on Windows (MOVEFILE_COPY_ALLOWED): a crash
/// mid-copy would leave a half file under the final name.
bool replaceOnVolume(const QString& from, const QString& to)
{
#ifdef Q_OS_WIN
    return MoveFileExW(QFileInfo(from).filesystemFilePath().c_str(), QFileInfo(to).filesystemFilePath().c_str(),
                       MOVEFILE_REPLACE_EXISTING);
#else
    std::error_code ec;
    std::filesystem::rename(QFileInfo(from).filesystemFilePath(), QFileInfo(to).filesystemFilePath(), ec);
    return !ec;
#endif
}

constexpr qsizetype kUserHash = 8;   ///< Blob::users

QByteArray metaJson(const QString& dir, const std::map<QString, Ed3kProxyStore::Blob>& blobs)
{
    QJsonArray rows;
    for (const auto& [id, b] : blobs) {
        QJsonArray pieces;
        for (const auto& [i, p] : b.pieces)
            pieces.append(QJsonObject{{QStringLiteral("i"), qint64(i)},
                                      {QStringLiteral("day"), qint64(p.day)},
                                      {QStringLiteral("cv"), QString::fromLatin1(p.cv.toHex())},
                                      {QStringLiteral("blocks"), QString::fromLatin1(p.blocks.toHex())}});
        QJsonObject o{{QStringLiteral("link"), Ed3kProxyStore::hex(b.linkId)},
                      {QStringLiteral("size"), qint64(b.size)},
                      {QStringLiteral("key"), Ed3kProxyStore::hex(b.key)},
                      {QStringLiteral("name"), b.name},
                      {QStringLiteral("host"), b.host},
                      {QStringLiteral("url"), b.link},
                      {QStringLiteral("lastUse"), b.lastUse},
                      {QStringLiteral("pinnedUntil"), b.pinnedUntil},
                      {QStringLiteral("seed"), b.seed},
                      {QStringLiteral("sold"), qint64(b.sold)},
                      {QStringLiteral("uploaded"), qint64(b.uploaded)},
                      {QStringLiteral("pieces"), pieces}};
        QJsonArray tails;
        for (const auto& [i, len] : b.tails)
            tails.append(QJsonObject{{QStringLiteral("i"), qint64(i)}, {QStringLiteral("len"), qint64(len)}});
        if (!tails.isEmpty())
            o.insert(QStringLiteral("tails"), tails);
        QJsonArray users;
        for (const auto& u : b.users)
            users.append(QString::fromLatin1(u.toHex()));
        if (!users.isEmpty())
            o.insert(QStringLiteral("users"), users);
        if (b.root)
            o.insert(QStringLiteral("root"), Ed3kProxyStore::hex(*b.root));
        if (!b.checksum.isEmpty())
            o.insert(QStringLiteral("checksum"), b.checksum);
        if (!b.dir.isEmpty())
            o.insert(QStringLiteral("dir"), b.dir);
        rows.append(o);
    }
    return QJsonDocument(QJsonObject{{QStringLiteral("dir"), dir}, {QStringLiteral("blobs"), rows}}).toJson(QJsonDocument::Compact);
}

bool writeMeta(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QString error;
    if (writeOwnerOnly(path, data, &error))
        return true;
    logHosterWarning(QStringLiteral("proxy: cannot save %1: %2").arg(path, error));
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// Blob
// ---------------------------------------------------------------------------

std::uint64_t Ed3kProxyStore::Blob::pieceLen(std::uint32_t index) const
{
    const std::uint64_t from = std::uint64_t(index) * kPiece;
    return from >= size ? 0 : std::min(kPiece, size - from);
}

std::uint64_t Ed3kProxyStore::Blob::held() const
{
    std::uint64_t n = 0;
    for (const auto& [i, p] : pieces)
        n += pieceLen(i);
    return n;
}

std::uint64_t Ed3kProxyStore::Blob::onDisk() const
{
    std::uint64_t n = held();
    for (const auto& [i, len] : tails)
        n += len;
    return n;
}

bool Ed3kProxyStore::Blob::holds(std::uint64_t offset, std::uint64_t len) const
{
    if (len == 0 || len > size || offset > size - len)   // no wrap near 2^64
        return false;
    for (std::uint64_t i = offset / kPiece; i <= (offset + len - 1) / kPiece; ++i)
        if (!pieces.contains(std::uint32_t(i)))
            return false;
    return true;
}

// ---------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------

Ed3kProxyStore::Ed3kProxyStore(QString dir, QString metaFile, Cipher cipher, QObject* parent)
    : QObject(parent), m_dir(std::move(dir)), m_metaFile(std::move(metaFile)), m_cipher(std::move(cipher)),
      m_freeSpace(&tryFreeDiskSpace)
{
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(kSaveMs);
    connect(&m_saveTimer, &QTimer::timeout, this, &Ed3kProxyStore::saveLater);
}

Ed3kProxyStore::~Ed3kProxyStore()
{
    stopMove();
    if (m_unsaved)
        (void)save();
}

void Ed3kProxyStore::load()
{
    m_blobs.clear();
    if (!readMeta(kReadTries)) {
        logHosterWarning(QStringLiteral("proxy: %1 is in use, its blobs are read later").arg(m_metaFile));
        m_saveTimer.start();
    }
}

bool Ed3kProxyStore::save()
{
    m_saveTimer.stop();
    if (m_metaLocked) {
        if (!readMeta(1)) {
            logHosterWarning(QStringLiteral("proxy: %1 is in use, not saved over").arg(m_metaFile));
            m_unsaved = true;
            m_saveTimer.start();
            return false;
        }
        emit loaded();
    }
    BackgroundFileWriter::instance().discard(m_metaFile);   // older, must not land after this
    m_unsaved = false;
    // no blob ever: no file (nothing made for a feature not in use)
    if (m_blobs.empty() && !QFile::exists(m_metaFile))
        return true;
    m_unsaved = !writeMeta(m_metaFile, metaJson(m_dir, m_blobs));
    return !m_unsaved;
}

std::uint64_t Ed3kProxyStore::used() const
{
    std::uint64_t n = 0;
    for (const auto& [id, b] : m_blobs)
        n += b.onDisk();
    return n;
}

QList<const Ed3kProxyStore::Blob*> Ed3kProxyStore::blobs() const
{
    QList<const Blob*> out;
    for (const auto& [id, b] : m_blobs)
        out.append(&b);
    return out;
}

const Ed3kProxyStore::Blob* Ed3kProxyStore::find(const Key& linkId, std::uint64_t size) const
{
    const auto it = m_blobs.find(idOf(linkId, size));
    return it == m_blobs.end() ? nullptr : &it->second;
}

const Ed3kProxyStore::Blob* Ed3kProxyStore::findHolding(const Key& linkId, std::uint64_t offset, std::uint64_t len) const
{
    for (const auto& [id, b] : m_blobs)
        if (b.linkId == linkId && b.holds(offset, len))
            return &b;
    return nullptr;
}

const Ed3kProxyStore::Blob* Ed3kProxyStore::findByRoot(const Key& root) const
{
    for (const auto& [id, b] : m_blobs)
        if (b.root && *b.root == root)
            return &b;
    return nullptr;
}

QList<const Ed3kProxyStore::Blob*> Ed3kProxyStore::otherSizes(const Key& linkId, std::uint64_t size) const
{
    QList<const Blob*> out;
    for (const auto& [id, b] : m_blobs)
        if (b.linkId == linkId && b.size != size)
            out.append(&b);
    return out;
}

QString Ed3kProxyStore::pathOf(const Key& linkId, std::uint64_t size) const
{
    const Blob* b = find(linkId, size);
    const QString name = fileName(linkId, size);
    const QString here = QDir(m_dir).filePath(name);
    if (!b || b->dir.isEmpty())
        return here;
    const QString there = QDir(b->dir).filePath(name);
    // renamed already, moveDone() is on the way
    return moving(linkId, size) && !QFileInfo::exists(there) && QFileInfo::exists(here) ? here : there;
}

QString Ed3kProxyStore::fileName(const Key& linkId, std::uint64_t size)
{
    // proxy.md §10.1: link id and size in hex, no extension
    return hex(linkId) + QLatin1Char('-') + QString::number(size, 16);
}

const Ed3kProxyStore::Blob& Ed3kProxyStore::ensure(const Key& linkId, std::uint64_t size, const QString& name,
                                                    const QString& host, qint64 now, const QString& link)
{
    const QString id = idOf(linkId, size);
    auto it = m_blobs.find(id);
    if (it == m_blobs.end()) {
        Blob b;
        b.linkId = linkId;
        b.size = size;
        QRandomGenerator::system()->generate(b.key.begin(), b.key.end());
        b.lastUse = now;
        it = m_blobs.emplace(id, std::move(b)).first;
    }
    Blob& b = it->second;
    if (!name.isEmpty())
        b.name = name;
    if (!host.isEmpty())
        b.host = host;
    if (!link.isEmpty())
        b.link = link;
    dirty();
    return b;
}

bool Ed3kProxyStore::commit(const Key& linkId, std::uint64_t size, const Piece& piece)
{
    Blob* b = findMut(linkId, size);
    if (!b || piece.index >= b->pieceCount())
        return false;
    b->pieces[piece.index] = piece;
    b->tails.erase(piece.index);
    dirty();
    return true;
}

bool Ed3kProxyStore::setTail(const Key& linkId, std::uint64_t size, const Key& key, std::uint32_t index, std::uint32_t len)
{
    Blob* b = findMut(linkId, size);
    if (!b || b->key != key || b->pieces.contains(index) || len > b->pieceLen(index))
        return false;
    if (len > 0)
        b->tails[index] = len;
    else
        b->tails.erase(index);
    dirty();
    return true;
}

void Ed3kProxyStore::removeStray(const QString& path)
{
    removeFile(path);
}

void Ed3kProxyStore::pin(const Key& linkId, std::uint64_t size, qint64 now, int days)
{
    if (Blob* b = findMut(linkId, size)) {
        b->pinnedUntil = std::max(b->pinnedUntil, now + qint64(days) * 86400);
        b->lastUse = now;
        dirty();
    }
}

void Ed3kProxyStore::touch(const Key& linkId, std::uint64_t size, qint64 now)
{
    if (Blob* b = findMut(linkId, size); b && b->lastUse != now) {
        b->lastUse = now;
        dirty();
    }
}

void Ed3kProxyStore::setRoot(const Key& linkId, std::uint64_t size, const Key& root)
{
    if (Blob* b = findMut(linkId, size)) {
        b->root = root;
        dirty();
    }
}

void Ed3kProxyStore::setChecksum(const Key& linkId, std::uint64_t size, const QString& checksum)
{
    Blob* b = findMut(linkId, size);
    if (!b || checksum.isEmpty() || b->checksum == checksum)
        return;
    b->checksum = checksum;
    dirty();
}

bool Ed3kProxyStore::setSeed(const Key& linkId, std::uint64_t size, bool on)
{
    Blob* b = findMut(linkId, size);
    if (!b)
        return false;
    if (b->seed != on) {
        b->seed = on;
        dirty();
    }
    return true;
}

void Ed3kProxyStore::addSold(const Key& linkId, std::uint64_t size, std::uint64_t bytes)
{
    if (Blob* b = findMut(linkId, size)) {
        b->sold += bytes;
        // no save per progress: the next change or stop saves it
    }
}

void Ed3kProxyStore::addUploaded(const Key& linkId, std::uint64_t size, const QByteArray& node, std::uint64_t bytes)
{
    Blob* b = findMut(linkId, size);
    if (!b || bytes == 0)
        return;
    b->uploaded += bytes;
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(QByteArrayView(reinterpret_cast<const char*>(b->key.data()), qsizetype(b->key.size())));
    h.addData(node);
    b->users.insert(h.result().left(kUserHash));
    dirty();
}

bool Ed3kProxyStore::remove(const Key& linkId, std::uint64_t size)
{
    const auto it = m_blobs.find(idOf(linkId, size));
    if (it == m_blobs.end())
        return false;
    drop(it);
    dirty();
    return true;
}

bool Ed3kProxyStore::makeRoom(std::uint64_t incoming, qint64 now, const std::function<bool(const Blob&)>& inUse,
                              bool dropPinned)
{
    if (m_cap == 0)
        return true;
    std::uint64_t total = used();
    if (total + incoming <= m_cap)
        return true;
    // least recently used first, whole blobs, unpinned before pinned; never in use
    std::vector<std::map<QString, Blob>::iterator> order;
    for (auto it = m_blobs.begin(); it != m_blobs.end(); ++it)
        if (!stays(it->second, now, inUse, dropPinned))
            order.push_back(it);
    std::ranges::sort(order, [now](const auto& a, const auto& b) {
        const bool pa = a->second.pinned(now);
        const bool pb = b->second.pinned(now);
        return pa != pb ? pb : a->second.lastUse < b->second.lastUse;
    });
    bool dropped = false;
    for (auto it : order) {
        if (total + incoming <= m_cap)
            break;
        total -= std::min(total, it->second.onDisk());
        drop(it);
        dropped = true;
    }
    if (dropped)
        dirty();
    return total + incoming <= m_cap;
}

bool Ed3kProxyStore::hasRoom(std::uint64_t incoming, qint64 now, const std::function<bool(const Blob&)>& inUse,
                             bool dropPinned) const
{
    if (m_cap == 0)
        return true;
    std::uint64_t stay = 0;
    for (const auto& [id, b] : m_blobs)
        if (stays(b, now, inUse, dropPinned))
            stay += b.onDisk();
    return incoming <= m_cap && stay <= m_cap - incoming;
}

void Ed3kProxyStore::sweep(qint64 now, const std::function<bool(const Blob&)>& inUse)
{
    removeLeftovers();
    if (!m_unsaved && BackgroundFileWriter::instance().failed(m_metaFile)) {
        m_unsaved = true;
        m_saveTimer.start();
    }
    const qint64 idleS = qint64(m_partialDays) * 86400;
    bool dropped = false;
    for (auto it = m_blobs.begin(); it != m_blobs.end();) {
        const auto next = std::next(it);
        const Blob& b = it->second;
        // cap 0: any unpinned blob; else partial ones nobody asked for in m_partialDays
        const bool idle = m_cap == 0 || (m_partialDays > 0 && !b.whole() && now - b.lastUse >= idleS);
        if (idle && !b.pinned(now) && !(inUse && inUse(b))) {
            drop(it);
            dropped = true;
        }
        it = next;
    }
    if (dropped)
        dirty();
    if (m_cap > 0)
        (void)makeRoom(0, now, inUse);
}

void Ed3kProxyStore::moveBlobs(const std::function<bool(const Blob&)>& inUse)
{
    m_moveInUse = inUse;
    if (!m_moving.isEmpty())
        return;
    for (auto& [id, b] : m_blobs) {
        if (b.dir.isEmpty() || m_moveFailed.contains(id) || (inUse && inUse(b)))
            continue;
        m_moving = id;
        m_move = std::make_shared<Move>(Move{.id = id, .from = QDir(b.dir).filePath(id), .to = QDir(m_dir).filePath(id)});
        // whole sizes: not every file system has holes (HFS+, exFAT)
        for (const auto& [other, o] : m_blobs)
            if (o.dir == b.dir && !m_moveFailed.contains(other))
                m_move->need += o.size;
        // a thread of its own: a copy can be interrupted
        m_moveThread = QThread::create([move = m_move, freeSpace = m_freeSpace, rename = m_renameMoves] {
            runMove(*move, freeSpace, rename);
        });
        connect(m_moveThread, &QThread::finished, this, &Ed3kProxyStore::moveDone);
        connect(m_moveThread, &QThread::finished, m_moveThread, &QObject::deleteLater);
        m_moveThread->start();
        return;
    }
}

bool Ed3kProxyStore::exportCopy(const Key& linkId, std::uint64_t size, const QString& folder)
{
    const Blob* b = find(linkId, size);
    if (!b || !b->whole() || folder.isEmpty() || !QFileInfo(folder).isDir())
        return false;
    const QString name = b->name.isEmpty() ? fileName(linkId, size) : b->name;
    const QString dst = uniqueTarget(folder, name);
    QPointer<Ed3kProxyStore> self(this);
    QThreadPool::globalInstance()->start(
        [self, src = pathOf(linkId, size), key = b->key, size, dst, name, cipher = m_cipher] {
            const bool ok = exportFile(src, key, size, dst, cipher);
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, name, dst, ok] {
                    if (self)
                        emit self->exported(name, ok ? dst : QString(), ok);
                },
                Qt::QueuedConnection);
        });
    return true;
}

bool Ed3kProxyStore::writePiece(const QString& path, const Key& key, std::uint64_t offset, QByteArray plain, const Cipher& cipher)
{
    if (!cipher)
        return false;
    cipher(key, offset, spanOf(plain));
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    const bool fresh = !f.exists();
    if (!f.open(QIODevice::ReadWrite))
        return false;
    if (fresh)
        (void)markFileSparse(f);
    if (!f.seek(qint64(offset)))
        return false;
    return f.write(plain) == plain.size();
}

std::optional<QByteArray> Ed3kProxyStore::readPlain(const QString& path, const Key& key, std::uint64_t offset, std::uint32_t len,
                                                    const Cipher& cipher)
{
    if (!cipher)
        return std::nullopt;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly) || !f.seek(qint64(offset)))
        return std::nullopt;
    QByteArray data = f.read(qint64(len));
    if (data.size() != qsizetype(len))
        return std::nullopt;
    cipher(key, offset, spanOf(data));
    return data;
}

bool Ed3kProxyStore::exportFile(const QString& src, const Key& key, std::uint64_t size, const QString& dst, const Cipher& cipher)
{
    if (!cipher)
        return false;
    QFile in(src);
    const QString tmp = dst + QStringLiteral(".part");
    QFile out(tmp);
    if (!in.open(QIODevice::ReadOnly) || !out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    std::uint64_t at = 0;
    while (at < size) {
        QByteArray chunk = in.read(std::min<qint64>(kExportChunk, qint64(size - at)));
        if (chunk.isEmpty()) {
            out.remove();
            return false;
        }
        cipher(key, at, spanOf(chunk));
        if (out.write(chunk) != chunk.size()) {
            out.remove();
            return false;
        }
        at += std::uint64_t(chunk.size());
    }
    out.close();
    return QFile::rename(tmp, dst) || (QFile::remove(tmp), false);
}

QString Ed3kProxyStore::uniqueTarget(const QString& folder, const QString& name)
{
    // the hoster's claim: no path parts, nothing Windows rejects (':' would open a stream)
    QString clean = sanitizeFilename(QFileInfo(name).fileName().trimmed());
    if (clean.isEmpty())
        clean = QStringLiteral("file");
    const QDir d(folder);
    QString path = d.filePath(clean);
    const QFileInfo fi(clean);
    const QString base = fi.completeBaseName();
    const QString ext = fi.suffix().isEmpty() ? QString() : QLatin1Char('.') + fi.suffix();
    for (int n = 2; QFileInfo::exists(path) || QFileInfo::exists(path + QStringLiteral(".part")); ++n)
        path = d.filePath(QStringLiteral("%1 (%2)%3").arg(argStr(base), argStr(n), argStr(ext)));
    return path;
}

QString Ed3kProxyStore::hex(const Key& k)
{
    return QString::fromLatin1(bytesOf(k).toHex());
}

std::optional<Ed3kProxyStore::Key> Ed3kProxyStore::keyFromHex(QStringView hex)
{
    if (hex.size() != 64)
        return std::nullopt;
    return keyOfBytes(QByteArray::fromHex(hex.toLatin1()));
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kProxyStore::runMove(Move& m, const FreeSpace& freeSpace, bool rename)
{
    const QString dir = QFileInfo(m.to).absolutePath();
    QDir().mkpath(dir);
    if (rename && replaceOnVolume(m.from, m.to)) {
        m.result = Move::Result::Renamed;
        return;
    }
    // another volume: all of them or none; unknown free space: try
    if (const auto free = freeSpace(dir); free && (*free < kDiskFloor || *free - kDiskFloor < m.need)) {
        m.free = *free;
        m.result = Move::Result::NoRoom;
        return;
    }
    // staged, keeps holes
    m.error = relocateFile(m.from, m.to, kDiskFloor, /*removeSource*/ false);
    if (!m.error.isEmpty())
        return;
    // on the disk before the source goes
    if (QFile f(m.to); f.open(QIODevice::ReadWrite))
        (void)flushToDisk(f);
    m.result = Move::Result::Copied;
}

void Ed3kProxyStore::moveDone()
{
    if (!m_move)
        return;
    m_moveThread = nullptr;
    const bool more = settleMove();
    emit moved();
    if (more)
        moveBlobs(m_moveInUse);
}

bool Ed3kProxyStore::settleMove()
{
    const auto move = std::exchange(m_move, nullptr);
    m_moving.clear();
    const bool ok = move->result == Move::Result::Renamed || move->result == Move::Result::Copied;
    const QString dir = QFileInfo(move->to).absolutePath();
    const auto it = m_blobs.find(move->id);
    if (it == m_blobs.end()) {
        // removed meanwhile
        removeFile(move->to);
        removeFile(move->from);
        return true;
    }
    if (move->result == Move::Result::NoRoom) {
        if (!std::exchange(m_noRoomLogged, true))
            logHosterWarning(QStringLiteral("proxy: the cache stays in %1 for now, %2 has not enough space: %3 to move, %4 free, "
                                            "%5 of it are kept free. It moves once there is room")
                                 .arg(QFileInfo(move->from).absolutePath(), dir, formatByteSize(qint64(move->need)),
                                      formatByteSize(qint64(move->free)), formatByteSize(qint64(kDiskFloor))));
        return false;
    }
    if (!ok) {
        m_moveFailed.insert(move->id);
        logHosterWarning(QStringLiteral("proxy: cannot move %1 to %2, it stays: %3").arg(move->from, dir, move->error));
        return true;
    }
    m_noRoomLogged = false;
    it->second.dir.clear();
    if (move->result == Move::Result::Copied)
        removeFile(move->from);
    dirty();
    if (std::ranges::all_of(m_blobs, [](const auto& b) { return b.second.dir.isEmpty(); }))
        logHoster(QStringLiteral("proxy: the cache moved to %1").arg(dir));
    return true;
}

void Ed3kProxyStore::stopMove()
{
    if (!m_move)
        return;
    disconnect(m_moveThread, &QThread::finished, this, nullptr);
    m_moveThread->requestInterruption();
    // a hung mount: not waited for, load() sorts out what it left
    if (!m_moveThread->wait(kMoveStopMs))
        return;
    m_moveThread = nullptr;
    if (m_move->result == Move::Result::Renamed || m_move->result == Move::Result::Copied)
        (void)settleMove();
}

Ed3kProxyStore::Blob* Ed3kProxyStore::findMut(const Key& linkId, std::uint64_t size)
{
    const auto it = m_blobs.find(idOf(linkId, size));
    return it == m_blobs.end() ? nullptr : &it->second;
}

void Ed3kProxyStore::dirty()
{
    m_unsaved = true;
    if (!m_saveTimer.isActive())
        m_saveTimer.start();
    emit changed();
}

void Ed3kProxyStore::saveLater()
{
    if (m_metaLocked) {
        if (!readMeta(1)) {
            m_saveTimer.start();
            return;
        }
        emit loaded();
        emit changed();
    }
    if (!std::exchange(m_unsaved, false) || (m_blobs.empty() && !QFile::exists(m_metaFile)))
        return;
    // a copy (its arrays are shared): the JSON is made on the worker too
    BackgroundFileWriter::instance().writeProduced(
        m_metaFile, [dir = m_dir, blobs = m_blobs] { return metaJson(dir, blobs); }, &writeMeta);
}

bool Ed3kProxyStore::readMeta(int tries)
{
    QByteArray data;
    auto found = StateFile::Read;
    if (auto queued = BackgroundFileWriter::instance().pending(m_metaFile))
        data = *std::move(queued);   // of the store before this one
    else
        found = readStateFile(m_metaFile, data, tries);
    m_metaLocked = found == StateFile::Locked;
    if (m_metaLocked)
        return false;
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (found == StateFile::Read && !doc.isObject()) {
        // the blobs' keys are in it: kept for a rescue, the blobs too in this run
        const QString bad = m_metaFile + QStringLiteral(".bad");
        QFile::remove(bad);
        m_metaLocked = !QFile::rename(m_metaFile, bad);
        logHosterWarning(QStringLiteral("proxy: %1 is damaged, kept as %2").arg(m_metaFile, bad));
        return !m_metaLocked;
    }
    const QJsonObject meta = doc.object();
    const QString metaDir = meta.value(QStringLiteral("dir")).toString();
    const QJsonArray rows = meta.value(QStringLiteral("blobs")).toArray();
    for (const auto& v : rows) {
        const QJsonObject o = v.toObject();
        const auto link = keyOfBytes(QByteArray::fromHex(o.value(QStringLiteral("link")).toString().toLatin1()));
        const auto key = keyOfBytes(QByteArray::fromHex(o.value(QStringLiteral("key")).toString().toLatin1()));
        const auto size = std::uint64_t(o.value(QStringLiteral("size")).toInteger());
        if (!link || !key || size == 0)
            continue;
        Blob b;
        b.linkId = *link;
        b.size = size;
        b.key = *key;
        b.name = o.value(QStringLiteral("name")).toString();
        b.host = o.value(QStringLiteral("host")).toString();
        b.link = o.value(QStringLiteral("url")).toString();
        b.checksum = o.value(QStringLiteral("checksum")).toString();
        b.lastUse = o.value(QStringLiteral("lastUse")).toInteger();
        b.pinnedUntil = o.value(QStringLiteral("pinnedUntil")).toInteger();
        b.seed = o.value(QStringLiteral("seed")).toBool(true);
        b.sold = std::uint64_t(o.value(QStringLiteral("sold")).toInteger());
        b.uploaded = std::uint64_t(std::max<qint64>(0, o.value(QStringLiteral("uploaded")).toInteger()));
        for (const auto& uv : o.value(QStringLiteral("users")).toArray())
            if (const auto u = QByteArray::fromHex(uv.toString().toLatin1()); u.size() == kUserHash)
                b.users.insert(u);
        if (const auto r = keyOfBytes(QByteArray::fromHex(o.value(QStringLiteral("root")).toString().toLatin1())))
            b.root = r;
        for (const auto& pv : o.value(QStringLiteral("pieces")).toArray()) {
            const QJsonObject po = pv.toObject();
            Piece p;
            p.index = std::uint32_t(po.value(QStringLiteral("i")).toInteger());
            p.day = std::uint32_t(po.value(QStringLiteral("day")).toInteger());
            p.cv = QByteArray::fromHex(po.value(QStringLiteral("cv")).toString().toLatin1());
            p.blocks = QByteArray::fromHex(po.value(QStringLiteral("blocks")).toString().toLatin1());
            if (p.index < b.pieceCount() && p.cv.size() == 32)
                b.pieces[p.index] = p;
        }
        for (const auto& tv : o.value(QStringLiteral("tails")).toArray()) {
            const QJsonObject to = tv.toObject();
            const auto i = std::uint32_t(to.value(QStringLiteral("i")).toInteger());
            const qint64 len = to.value(QStringLiteral("len")).toInteger();
            if (len > 0 && std::uint64_t(len) <= b.pieceLen(i) && !b.pieces.contains(i))
                b.tails[i] = std::uint32_t(len);
        }
        const bool empty = b.pieces.empty() && b.tails.empty();
        // a blob whose file went is gone
        const QString id = idOf(b.linkId, b.size);
        // the folder it was saved in; moved here just before a crash (or nothing written yet): this
        // one. In both: a copy cut short before it was saved, moved again
        b.dir = o.value(QStringLiteral("dir")).toString(metaDir);
        if (b.dir == m_dir || empty
            || (!QFileInfo::exists(QDir(b.dir).filePath(id)) && QFileInfo::exists(QDir(m_dir).filePath(id))))
            b.dir.clear();
        if (!empty && !QFileInfo::exists(QDir(b.dir.isEmpty() ? m_dir : b.dir).filePath(id)))
            continue;
        m_blobs.try_emplace(id, std::move(b));
    }
    removeStrays();
    return true;
}

void Ed3kProxyStore::removeStrays()
{
    // files nobody knows the key of are noise: deleted
    const QDir d(m_dir);
    for (const QString& name : d.entryList(QDir::Files))
        if (!m_blobs.contains(name) && name.size() > 65 && name.at(64) == QLatin1Char('-'))
            removeFile(d.filePath(name));
}

void Ed3kProxyStore::removeFile(const QString& path)
{
    if (!QFile::remove(path) && QFile::exists(path) && !m_leftovers.contains(path))
        m_leftovers.append(path);
}

void Ed3kProxyStore::removeLeftovers()
{
    for (const QString& path : std::exchange(m_leftovers, {})) {
        const QString id = QFileInfo(path).fileName();
        const auto it = m_blobs.find(id);
        // made anew meanwhile: its file now (what is left in it is never read)
        if (it != m_blobs.end() && QFileInfo(pathOf(it->second.linkId, it->second.size)) == QFileInfo(path))
            continue;
        if (m_moving == id)
            m_leftovers.append(path);
        else
            removeFile(path);
    }
}

void Ed3kProxyStore::drop(std::map<QString, Blob>::iterator it)
{
    const Key link = it->second.linkId;
    const std::uint64_t size = it->second.size;
    removeFile(pathOf(link, size));
    m_blobs.erase(it);
    if (m_onDropped)
        m_onDropped(link, size);
}

bool Ed3kProxyStore::stays(const Blob& b, qint64 now, const std::function<bool(const Blob&)>& inUse, bool dropPinned)
{
    if (inUse && inUse(b))
        return true;
    // §10.1: pinned may go early for a new request, unless still served
    return b.pinned(now) && (!dropPinned || now - b.lastUse < kServingS);
}

} // namespace eMule::ed3k
