/// @file Ed3kDownloads.cpp
/// @brief Plain ed3k file downloads — implementation.

#include "Ed3kDownloads.h"

#include "Ed3kSession.h"
#include "Ed3kStore.h"

#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "media/MediaInfo.h"
#include "prefs/Preferences.h"
#include "utils/FileRelocate.h"
#include "utils/OtherFunctions.h"
#include "utils/ShutdownFlag.h"
#include "utils/PathUtils.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUrl>
#include <QIODevice>
#include <QPointer>
#include <QSet>
#include <QThreadPool>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace eMule::ed3k {

namespace {

constexpr quint32 kStateMagic = 0x4533444c;   // "E3DL"
/// 1: every row; 2: the complete rows (the others are in the .met files)
constexpr quint32 kStateVersion = 3;   // 3: transferred
constexpr quint32 kMetMagic = 0x4533504d;     // "E3PM"
constexpr quint32 kMetVersion = 1;
const QString kMetSuffix = QStringLiteral(".ed3k.part.met");
/// .met target: none (incoming + name), relative to the incoming dir, absolute
enum class TargetKind : quint8 { None = 0, Incoming = 1, Absolute = 2 };
/// a piece of the Have bitmap (Protocol.md §12.5): 4 MiB = 16 blocks
constexpr std::size_t kPieceBlocks = 16;
constexpr int kTickMs = 1000;
constexpr std::size_t kRateSamples = 10;      // rate history: 10 ticks
constexpr std::size_t kRateFastSamples = 4;   // newest 4 ticks once they hold kRateFastBytes: new peer shows in 5 s
constexpr std::uint64_t kRateFastBytes = 4 * 256 * 1024;   // 4 blocks: fewer jump by a block per tick
const QString kStateFile = QStringLiteral("downloads.dat");

QByteArray rootBytes(const ffi::Root& r)
{
    return QByteArray(reinterpret_cast<const char*>(r.bytes.data()), qsizetype(r.bytes.size()));
}

std::optional<ffi::Root> rootFrom(const QByteArray& b)
{
    ffi::Root r;
    if (b.size() != qsizetype(r.bytes.size()))
        return std::nullopt;
    std::memcpy(r.bytes.data(), b.constData(), r.bytes.size());
    return r;
}

QByteArray packBits(const std::vector<bool>& bits)
{
    QByteArray out(qsizetype((bits.size() + 7) / 8), '\0');
    for (std::size_t i = 0; i < bits.size(); ++i)
        if (bits[i])
            out[qsizetype(i / 8)] = char(std::uint8_t(out[qsizetype(i / 8)]) | (1u << (i % 8)));
    return out;
}

std::vector<bool> unpackBits(const QByteArray& packed, std::size_t count)
{
    std::vector<bool> bits(count, false);
    for (std::size_t i = 0; i < count && qsizetype(i / 8) < packed.size(); ++i)
        bits[i] = (std::uint8_t(packed[qsizetype(i / 8)]) >> (i % 8)) & 1u;
    return bits;
}

} // namespace

Ed3kDownloads::Ed3kDownloads(Ed3kSession& session, const QString& configDir, QObject* parent)
    : Ed3kJoinBase(session, configDir, QStringLiteral("dl"), parent)
{
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kDownloads::onTick);
    m_tick.start();
    connect(&m_session, &Ed3kSession::httpSourceBytes, this, &Ed3kDownloads::onHttpSourceBytes);
    load();
}

Ed3kDownloads::~Ed3kDownloads()
{
    if (m_started)
        stop();
}

void Ed3kDownloads::start()
{
    if (m_started || m_startState != StartState::None || !m_session.isRunning())
        return;
    if (m_bgScans) {
        // the temp dirs may be on a disk that sleeps: finishStart() with the scan's next batch.
        // setDirs()'s scan still running is this one (was: waited for all of it, then for a 2nd scan)
        m_startState = StartState::Scanning;
        if (!m_scanRunning)
            launchScan();
        return;
    }
    beginStart();
    scanTempDirs();   // .met files copied in meanwhile
    finishStart();
}

void Ed3kDownloads::stop()
{
    // a scan in flight is dropped; start() scans again
    dropMetScan();
    m_scanRunning = false;
    m_scanAgain = false;
    m_startState = StartState::None;
    if (!m_started)
        return;
    saveNow();
    for (auto& [root, e] : m_entries)
        webDetach(e);
    closeAll();
    for (auto& [root, e] : m_entries) {
        e.info.rate = 0;
        e.row.touch();
        // closeAll() dropped the answer: checked again at the next start
        e.prefixChecking = false;
        e.prefixWaiting = false;
        if (e.info.state == Ed3kDownloadInfo::State::Verifying) {
            endCompletion(e);
            e.info.state = Ed3kDownloadInfo::State::Downloading;   // hashed again at the next start
        }
    }
    markChanged();
}

void Ed3kDownloads::setDirs(const QStringList& tempDirs, const QString& incomingDir)
{
    m_tempDirs.clear();
    for (const QString& d : tempDirs)
        if (!d.isEmpty() && !m_tempDirs.contains(d))
            m_tempDirs.append(d);
    m_incomingDir = incomingDir;
    scanTempDirs();
    // rows of a version 1 downloads.dat: their .met files now
    if (std::ranges::any_of(m_entries, [](const auto& kv) { return kv.second.metDirty; }))
        saveNow();
}

void Ed3kDownloads::updateDirs(const QStringList& tempDirs, const QString& incomingDir)
{
    if (incomingDir != m_incomingDir) {
        m_incomingDir = incomingDir;
        // targets under the old dir are relative in their .met: written again, else they move at the next start
        bool dirty = false;
        for (auto& [root, e] : m_entries)
            if (e.info.state != Ed3kDownloadInfo::State::Complete && !e.info.targetPath.isEmpty())
                e.metDirty = dirty = true;
        if (dirty)
            saveNow();
    }
    QStringList temps;
    for (const QString& d : tempDirs)
        if (!d.isEmpty() && !temps.contains(d))
            temps.append(d);
    if (temps == m_tempDirs)
        return;
    m_tempDirs = temps;
    scanTempDirs();
}

std::expected<void, QString> Ed3kDownloads::add(const Ed3kDownloadSpec& spec)
{
    if (spec.size == 0)
        return std::unexpected(tr("The ed3k file has no size."));
    // the scan has not come to it yet: taken up now, else its part file is removed below
    if (m_scanRunning && !entryOf(spec.root)) {
        for (const QString& dir : std::as_const(m_tempDirs)) {
            const QString metPath = QDir(dir).filePath(hexOf(spec.root.bytes) + QStringLiteral(".ed3k.part.met"));
            if (!QFile::exists(metPath))
                continue;
            if (auto e = readMet(metPath, m_incomingDir); e && e->info.root == spec.root) {
                takeUp(metPath, std::move(e));
                break;
            }
        }
    }
    if (Entry* known = entryOf(spec.root)) {
        // the link again, now with ws=: its HTTP sources join the running download
        const bool hashUrls = mergeWebUrls(known->webHashUrls, spec.webHashUrls);
        if (known->info.state != Ed3kDownloadInfo::State::Complete && (mergeWebUrls(known->webUrls, spec.webUrls) || hashUrls)) {
            touch(*known);
            webAttach(*known);
        }
        return std::unexpected(tr("This ed3k file is in the download list already."));
    }
    // a file of the share list: nothing to download (its engine record would be downgraded)
    if ((spec.owner.isEmpty() || spec.owner == kOwner) && sharedElsewhere(spec.root)) {
        logInfo(QStringLiteral("download of %1 refused: shared already").arg(hexOf(spec.root.bytes)));
        return std::unexpected(tr("You share this ed3k file already."));
    }
    QString name = safeName(spec.name);
    if (name.isEmpty())
        name = hexOf(spec.root.bytes);
    if (spec.targetPath.isEmpty() && m_incomingDir.isEmpty())
        return std::unexpected(tr("No incoming directory for ed3k downloads."));
    if (m_tempDirs.isEmpty())
        return std::unexpected(tr("No temporary directory for ed3k downloads."));
    // hops.md §1: a set's member goes under the set's key; never under both keys
    if (spec.key) {
        const auto& hide = m_session.hide();
        // the anonymous node may not run yet (no connect): the download waits for it
        if (*spec.key == ffi::KeyKind::Anon && !hide.hidingWanted()) {
            logWarning(QStringLiteral("download of %1 refused: hiding is off (anonymous key)").arg(hexOf(spec.root.bytes)));
            return std::unexpected(tr("Hiding is off: nothing is downloaded under the anonymous key."));
        }
        if (const auto held = hide.keyOf(spec.root); held && *held != *spec.key) {
            logWarning(QStringLiteral("download of %1 refused: held under the %2 key").arg(hexOf(spec.root.bytes), Ed3kHide::keyName(*held)));
            return std::unexpected(tr("This file is held under the other key already."));
        }
        m_session.hide().record(spec.root, *spec.key);
    }

    // declined-records.md §2: a root (or eD2K hash) of decline.txt is added paused, the user told
    const bool declined = m_session.declined().listsFile(spec.root, spec.md4);

    Entry e;
    e.id = m_nextId++;
    e.info.root = spec.root;
    e.info.size = spec.size;
    e.info.name = name;
    e.info.owner = spec.owner.isEmpty() ? kOwner : spec.owner;
    e.info.category = spec.category;
    e.info.priority = std::clamp(spec.priority, 0, 4);
    // was: e.info.state = spec.paused ? Ed3kDownloadInfo::State::Paused : Ed3kDownloadInfo::State::Downloading;
    e.info.state = spec.paused || declined ? Ed3kDownloadInfo::State::Paused : Ed3kDownloadInfo::State::Downloading;
    e.info.targetPath = spec.targetPath;
    e.info.partPath = partPathOf(spec.root, destDirOf(e.info));
    e.info.path = e.info.partPath;
    e.info.addedOn = QDateTime::currentSecsSinceEpoch();
    e.have.assign(std::size_t(blockCount(spec.size)), false);
    (void)mergeWebUrls(e.webUrls, spec.webUrls);
    (void)mergeWebUrls(e.webHashUrls, spec.webHashUrls);
    e.metDirty = true;
    // an earlier part file of this root (cancelled, list lost) is not trusted
    QFile::remove(e.info.partPath);
    removeState(e);
    auto [it, inserted] = addEntry(spec.root, std::move(e));
    logInfo(QStringLiteral("download of \"%1\" (%2 B) added as %3").arg(argStr(name), argStr(spec.size), argStr(hexOf(spec.root.bytes))));
    if (it->second.info.state == Ed3kDownloadInfo::State::Downloading)
        openEntry(it->second);
    saveNow();
    // hops.md §1 SHOULD: the same file on eD2K/hoster ties the anonymous key to this address
    if (m_anonAdded && keyFor(spec.root) == ffi::KeyKind::Anon)
        m_anonAdded(spec.root, spec.md4, name);
    if (declined && !spec.paused) {
        logWarning(QStringLiteral("download of \"%1\" added paused: declined (%2)").arg(name, QString::fromLatin1(kDeclineFile)));
        emit declinedAdded(spec.root, name);
    }
    emit added(spec.root);
    markChanged();
    pumpSession();
    return {};
}

std::expected<ffi::Root, QString> Ed3kDownloads::addLink(const QString& link, int category, bool paused)
{
    const QByteArray utf8 = link.trimmed().toUtf8();
    auto parsed = ffi::parseFileLink(std::string_view(utf8.constData(), std::size_t(utf8.size())));
    if (!parsed)
        return std::unexpected(tr("This is not a valid ed3k file link."));
    // torrent.md §4.1: a torrent set goes to the torrent join (the Torrents tab)
    if (std::ranges::any_of(parsed->other, [](const auto& kv) { return kv.first == "bt"; }))
        return std::unexpected(tr("This ed3k link names a torrent; open it in the Torrents tab."));
    Ed3kDownloadSpec spec;
    spec.root = parsed->root;
    spec.size = parsed->size;
    if (parsed->name)
        spec.name = QString::fromUtf8(parsed->name->data(), qsizetype(parsed->name->size()));
    if (parsed->ed2k)
        spec.md4 = QByteArray(reinterpret_cast<const char*>(parsed->ed2k->data()), qsizetype(parsed->ed2k->size()));
    for (const auto& ws : parsed->ws)
        spec.webUrls << QString::fromUtf8(ws.data(), qsizetype(ws.size()));
    for (const auto& wh : parsed->wh)
        spec.webHashUrls << QString::fromUtf8(wh.data(), qsizetype(wh.size()));
    spec.category = category;
    spec.paused = paused;
    if (auto ok = add(spec); !ok)
        return std::unexpected(ok.error());
    return parsed->root;
}

bool Ed3kDownloads::pause(const ffi::Root& root)
{
    Entry* e = entryOf(root);
    // was: if (!e || e->info.state != Ed3kDownloadInfo::State::Downloading)
    // held (disk unplugged): paused too, stays so once it is back
    if (!e || (e->info.state != Ed3kDownloadInfo::State::Downloading && !e->held))
        return false;
    e->held = false;
    e->info.error.clear();
    webDetach(*e);
    stopDownload(root);
    e->info.state = Ed3kDownloadInfo::State::Paused;
    e->info.rate = 0;
    touch(*e);
    markChanged(e);
    return true;
}

bool Ed3kDownloads::resume(const ffi::Root& root)
{
    Entry* e = entryOf(root);
    if (e && e->moving) {   // on again once moved
        e->resumeAfterMove = true;
        return true;
    }
    if (!e || (e->info.state != Ed3kDownloadInfo::State::Paused && e->info.state != Ed3kDownloadInfo::State::Failed))
        return false;
    e->info.state = Ed3kDownloadInfo::State::Downloading;
    e->info.error.clear();
    e->held = false;
    e->info.missing.clear();   // openEntry() looks
    openEntry(*e);
    touch(*e);
    markChanged(e);
    pumpSession();
    return true;
}

QString Ed3kDownloads::moveTo(const ffi::Root& root, const QString& dir, const QString& partDir)
{
    Entry* e = entryOf(root);
    if (!e)
        return QStringLiteral("unknown download");
    QString target = QDir::cleanPath(QDir::fromNativeSeparators(dir));
    using S = Ed3kDownloadInfo::State;
    if (e->moving)
        return QStringLiteral("already moving");
    if (e->info.state == S::Complete || e->info.state == S::Verifying)
        return QStringLiteral("busy or complete");
    if (!e->info.missing.isEmpty())
        return QStringLiteral("folder not available: %1").arg(e->info.missing);
    if (target.isEmpty() || QDir::isRelativePath(target) || !QDir().mkpath(target))
        return QStringLiteral("cannot use %1").arg(dir);

    // all data in (the move to incoming failed): it completes into the folder instead
    if (!e->have.empty() && std::ranges::all_of(e->have, [](bool h) { return h; })) {
        e->info.targetPath = QDir(target).filePath(e->info.name);
        touch(*e);
        if (e->info.state == S::Failed)
            resume(root);
        return {};
    }
    if (!partDir.isEmpty()) {
        target = QDir::cleanPath(QDir::fromNativeSeparators(partDir));
        if (QDir::isRelativePath(target) || !QDir().mkpath(target))
            return QStringLiteral("cannot use %1").arg(partDir);
    }
    const QString from = e->info.partPath;
    const QString to = QDir(target).filePath(QFileInfo(from).fileName());
    if (QDir::cleanPath(QFileInfo(from).absolutePath()) == target)
        return {};
    if (QFile::exists(to))
        return QStringLiteral("%1 already exists").arg(to);

    e->resumeAfterMove = e->info.state == S::Downloading || e->info.state == S::Failed;
    if (e->info.state == S::Downloading)
        pause(root);
    e->moving = true;
    e->info.movePermille = 0;
    markChanged(e);
    logInfo(QStringLiteral("moving \"%1\" to %2").arg(e->info.name, target));
    // blocks still queued for the part file: moved once they landed
    const std::weak_ptr<const bool> token = e->alive;
    if (!whenBlocksWritten(from, [this, root, token, from, to, target] {
            if (Entry* e = entryOf(root); e && e->alive == token.lock() && e->moving)
                relocatePartFile(*e, from, to, target);
        }))
        relocatePartFile(*e, from, to, target);
    return {};
}

bool Ed3kDownloads::cancel(const ffi::Root& root)
{
    const auto it = m_entries.find(root);
    if (it == m_entries.end())
        return false;
    Entry& e = it->second;
    if (e.info.state != Ed3kDownloadInfo::State::Complete) {
        webDetach(e);
        stopDownload(root);
        if (isShared(root))
            unshare(root);
        const bool copying = e.info.copying;
        endCompletion(e);
        if (copying) {
            (void)removeWhenFree(e.info.partPath);   // the worker still reads it (Windows)
        } else {
            // was: discardBlockWrites + QFile::remove, both waited for a stalled disk
            removeBlockFile(e.info.partPath);
        }
        removeState(e);
        m_cancelled.add(root);   // rememberCancelledFiles gated there
        m_cancelled.save();
        logInfo(QStringLiteral("download of \"%1\" cancelled").arg(e.info.name));
    } else if (isShared(root)) {
        // a complete file leaves the own share (its reads name the row); the share list
        // (Ed3kShared) keeps serving it when it took it
        unshare(root);
    }
    m_byId.erase(it->second.id);
    m_webSources.erase(it->second.web.source);
    m_entries.erase(it);
    saveNow();
    emit removed(root);
    markChanged();
    pumpSession();
    return true;
}

bool Ed3kDownloads::setPriority(const ffi::Root& root, int priority)
{
    Entry* e = entryOf(root);
    if (!e)
        return false;
    e->info.priority = std::clamp(priority, 0, 4);
    // the turns at shared sources, the depth and the stream cap follow it
    priorityChanged(root);
    touch(*e);
    markChanged(e);
    return true;
}

bool Ed3kDownloads::setSourceLimit(const ffi::Root& root, int limit)
{
    Entry* e = entryOf(root);
    if (!e || e->info.state == Ed3kDownloadInfo::State::Complete)
        return false;
    e->info.maxSources = std::clamp(limit, 0, 65535);
    sourceLimitChanged(root);
    touch(*e);
    markChanged(e);
    return true;
}

std::optional<int> Ed3kDownloads::swapA4af(const ffi::Root& root)
{
    const Entry* e = entryOf(root);
    if (!e || e->info.state == Ed3kDownloadInfo::State::Complete)
        return std::nullopt;
    return downloading(root) ? swapTurnsTo(root) : 0;   // not open (paused, node off): waits nowhere
}

bool Ed3kDownloads::setPreviewPrio(const ffi::Root& root, bool on)
{
    Entry* e = entryOf(root);
    if (!e)
        return false;
    e->info.previewPrio = on;
    touch(*e);
    markChanged(e);
    return true;
}

std::optional<std::uint64_t> Ed3kDownloads::playFrom(const ffi::Root& root, std::uint64_t offset, bool steer)
{
    Entry* e = entryOf(root);
    if (!e)
        return std::nullopt;
    const std::uint64_t size = e->info.size;
    if (offset >= size)
        return offset;
    if (e->info.state == Ed3kDownloadInfo::State::Complete)
        return size;
    std::uint64_t held = offset;
    for (auto b = offset / kBlock; b < e->have.size() && e->have[std::size_t(b)]; ++b)
        held = std::min(size, (b + 1) * kBlock);
    if (!steer || held >= size || held - offset >= PartFile::kStreamLead)
        return held;
    // the first missing block: there on, in file order
    const std::uint64_t at = held / kBlock * kBlock;
    setFocus(*e, at, PartFile::kStreamLead, true);
    return held;
}

bool Ed3kDownloads::fetchFirst(const ffi::Root& root,
                               const std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges)
{
    Entry* e = entryOf(root);
    if (!e || e->info.state == Ed3kDownloadInfo::State::Complete || e->info.state == Ed3kDownloadInfo::State::Failed)
        return false;
    for (const auto& [from, to] : ranges) {
        if (from > to || from >= e->info.size)
            continue;
        const std::uint64_t last = std::min(to, e->info.size - 1) / kBlock;
        std::uint64_t b = from / kBlock;
        while (b <= last && b < e->have.size() && e->have[std::size_t(b)])
            ++b;
        if (b > last || b >= e->have.size())
            continue;
        if (!e->focus || !e->focusPlayer || e->focusUntil.hasExpired())   // else: the player's bytes first
            setFocus(*e, b * kBlock, (last - b + 1) * kBlock, false);
        return true;
    }
    return false;
}

bool Ed3kDownloads::setCategory(const ffi::Root& root, int category)
{
    Entry* e = entryOf(root);
    if (!e)
        return false;
    e->info.category = std::max(0, category);
    touch(*e);
    markChanged(e);
    return true;
}

void Ed3kDownloads::remapCategories(const QHash<uint32, uint32>& oldToNew)
{
    if (m_scanRunning || !m_scannedOnce)
        m_categoryRemaps.steps << oldToNew;
    std::vector<std::pair<ffi::Root, int>> moved;
    for (const auto& [root, e] : m_entries)
        if (const int to = remapCategoryIndex(e.info.category, oldToNew); to != e.info.category)
            moved.emplace_back(root, to);
    for (const auto& [root, to] : moved)
        (void)setCategory(root, to);
}

std::expected<void, QString> Ed3kDownloads::rename(const ffi::Root& root, const QString& name)
{
    Entry* e = entryOf(root);
    if (!e)
        return std::unexpected(tr("No such ed3k download."));
    const QString clean = safeName(name);
    if (clean.isEmpty())
        return std::unexpected(tr("Invalid file name."));
    if (clean == e->info.name)
        return {};
    if (e->info.copying)
        return std::unexpected(tr("The file is being moved."));
    if (e->info.state == Ed3kDownloadInfo::State::Complete) {
        // on disk: the share list or its own sharing follows the file
        if (e->moving)
            return std::unexpected(tr("The file is being moved."));
        const QFileInfo fi(e->info.path);
        const QString to = fi.absoluteDir().filePath(clean);
        if (QFileInfo::exists(to))
            return std::unexpected(tr("A file of that name exists already."));
        if (!QFile::rename(e->info.path, to))
            return std::unexpected(tr("The file could not be renamed."));
        e->info.path = to;
        e->info.targetPath = to;
    } else if (!e->info.targetPath.isEmpty()) {
        e->info.targetPath = QFileInfo(e->info.targetPath).absoluteDir().filePath(clean);
    }
    e->info.name = clean;
    touch(*e);
    markChanged(e);
    return {};
}

bool Ed3kDownloads::addWebSource(const ffi::Root& root, const QString& url)
{
    Entry* e = entryOf(root);
    const QUrl u(url.trimmed());
    if (!e || e->info.state == Ed3kDownloadInfo::State::Complete
        || (u.scheme() != QLatin1String("http") && u.scheme() != QLatin1String("https")) || u.host().isEmpty())
        return false;
    if (mergeWebUrls(e->webUrls, {u.toString()})) {
        touch(*e);
        webAttach(*e);
    }
    return true;
}

bool Ed3kDownloads::setOwner(const ffi::Root& root, const QString& owner)
{
    Entry* e = entryOf(root);
    if (!e || owner.isEmpty() || e->info.state == Ed3kDownloadInfo::State::Complete)
        return false;
    if (e->info.owner == owner)
        return true;
    // the base keys streams and shares by owner: closed, opened again under the new one
    const bool running = downloading(root);
    if (running)
        stopDownload(root);
    if (isShared(root))
        unshare(root);
    e->info.owner = owner;
    if (running)
        openEntry(*e);
    else
        sharePieces(*e);
    touch(*e);
    markChanged(e);
    pumpSession();
    return true;
}

void Ed3kDownloads::clearCompleted()
{
    std::vector<ffi::Root> done;
    for (const auto& [root, e] : m_entries)
        if (e.info.state == Ed3kDownloadInfo::State::Complete)
            done.push_back(root);
    for (const auto& root : done)
        (void)cancel(root);
}

std::vector<Ed3kDownloadInfo> Ed3kDownloads::list() const
{
    std::vector<Ed3kDownloadInfo> out;
    out.reserve(m_entries.size());
    for (const auto& [root, e] : m_entries)
        if (auto i = info(root))
            out.push_back(std::move(*i));
    return out;
}

void Ed3kDownloads::forEachRow(const std::function<void(const RowRef&)>& visit) const
{
    const std::set<ffi::Root> waiting = waitingRoots();   // once: waitingFor() walks all nodes
    for (const auto& [root, e] : m_entries) {
        const Download* d = downloadOf(root);
        const bool busy = (d && (!d->streams.empty() || !d->outstanding.empty() || d->copying)) || waiting.contains(root)
            || e.web.source != 0 || e.moving || e.completion || !e.writing.empty()
            || e.info.state == Ed3kDownloadInfo::State::Verifying;
        visit({e.info, e.row.value(), busy});
    }
}

bool Ed3kDownloads::moveKey(const ffi::Root& root, ffi::KeyKind key)
{
    const bool moved = moveDownloadKey(root, key);
    if (const Entry* e = entryOf(root))
        markChanged(e);
    return moved;
}

void Ed3kDownloads::forEachDownloading(const std::function<void(const ffi::Root&, const QString&, std::uint64_t)>& visit) const
{
    for (const auto& [root, e] : m_entries)
        if (e.info.state == Ed3kDownloadInfo::State::Downloading)
            visit(root, e.info.name, e.info.size);
}

std::optional<int> Ed3kDownloads::sourceCountOf(const ffi::Root& root) const
{
    if (!m_entries.contains(root))
        return std::nullopt;
    const Download* d = downloadOf(root);
    return d ? int(d->streams.size()) : 0;
}

std::optional<Ed3kDownloadInfo> Ed3kDownloads::info(const ffi::Root& root) const
{
    const auto it = m_entries.find(root);
    if (it == m_entries.end())
        return std::nullopt;
    Ed3kDownloadInfo i = it->second.info;
    i.blocks = it->second.have;
    // as eD2K: a video or audio file with its first 9.28 MB part held
    if (i.state == Ed3kDownloadInfo::State::Downloading || i.state == Ed3kDownloadInfo::State::Paused) {
        const auto ft = getED2KFileTypeID(i.name);
        const auto head = std::size_t(blockCount(std::min<std::uint64_t>(i.size, PARTSIZE)));
        i.previewPossible = (ft == ED2KFileType::Video || ft == ED2KFileType::Audio) && head <= i.blocks.size()
            && std::all_of(i.blocks.begin(), i.blocks.begin() + qsizetype(head), [](bool h) { return h; });
    }
    if (const Download* d = downloadOf(root)) {
        i.sources = int(d->streams.size());
        i.transferring = int(std::ranges::count_if(d->streams, [](const auto& s) { return s.second; }));
        i.a4af = waitingFor(root);
        i.pending.assign(i.blocks.size(), false);
        for (const auto& [offset, stream] : d->outstanding)
            if (const auto b = std::size_t(offset / kBlock); b < i.pending.size())
                i.pending[b] = true;
        i.availability = pieceAvailability(*d);
    }
    // the HTTP source: one more source, holding every piece
    if (const Web& web = it->second.web; web.source != 0 && i.state == Ed3kDownloadInfo::State::Downloading) {
        ++i.sources;
        // was: any fetch out, also one idle (waiting for values, a slow answer): bold at 0 B/s
        // if (web.fetch)
        if (web.fetch && !web.active.hasExpired())
            ++i.transferring;
        constexpr std::uint64_t kPiece = 16 * kBlock;
        if (i.availability.empty())
            i.availability.assign(std::size_t((i.size + kPiece - 1) / kPiece), 0);
        for (auto& a : i.availability)
            a = std::uint8_t(std::min(255, a + 1));
    }
    // whole read from an HTTP source, also while paused or before it goes on
    if (i.state != Ed3kDownloadInfo::State::Complete)
        i.unchecked = std::min(i.size, it->second.wholeAt);
    // hops.md §1: no HTTP source under the anonymous key (webAttach), the user is told
    if (i.state != Ed3kDownloadInfo::State::Complete && !it->second.webUrls.isEmpty() && keyOf(root) == ffi::KeyKind::Anon
        && !anonWebAllowed())
        i.webDropped = int(it->second.webUrls.size());
    return i;
}

bool Ed3kDownloads::releaseShare(const ffi::Root& root)
{
    Entry* e = entryOf(root);
    if (e && isSharedDuplicate(*e)) {
        dropSharedDuplicate(root);
        return true;
    }
    if (!e || e->info.state != Ed3kDownloadInfo::State::Complete)
        return false;
    if (isShared(root))
        forgetShare(root);
    if (!e->sharedByList) {
        e->sharedByList = true;
        logDebug([&]() -> QString { return QStringLiteral("\"%1\" is served by the share list now").arg(e->info.name); });
        touch(*e);
    }
    return false;
}

Ed3kDownloads::Outside Ed3kDownloads::offerBlock(const ffi::Root& root, std::uint64_t offset, std::span<const std::byte> data,
                                                 bool proven)
{
    Entry* e = entryOf(root);
    if (!e || e->info.state != Ed3kDownloadInfo::State::Downloading || offset % kBlock != 0 || offset >= e->info.size
        || data.size() != std::min(kBlock, e->info.size - offset))
        return Outside::NotWanted;
    const auto index = std::size_t(offset / kBlock);
    if (index >= e->have.size() || e->have[index])
        return Outside::NotWanted;
    if (!proven) {
        // hash blob: 45 B head, then 32 B per block (webPrefixChecked); one block: no values
        constexpr std::size_t kHashHead = 45;
        const std::size_t at = kHashHead + index * 32;
        if (e->have.size() < 2 || e->hashes.size() < at + 32)
            return Outside::NoValues;
        const auto cv = ffi::blockValue(offset, data);
        if (!cv || std::memcmp(cv->data(), e->hashes.data() + at, 32) != 0)
            return Outside::Wrong;
    }
    return storeBlock(*e, offset, data) ? Outside::Taken : Outside::NotWanted;
}

std::vector<std::uint64_t> Ed3kDownloads::missingBlocks(const ffi::Root& root) const
{
    std::vector<std::uint64_t> out;
    const auto it = m_entries.find(root);
    if (it == m_entries.end() || it->second.info.state != Ed3kDownloadInfo::State::Downloading)
        return out;
    for (std::size_t i = 0; i < it->second.have.size(); ++i)
        if (!it->second.have[i] && !it->second.writing.contains(i))   // queued for the disk: here already
            out.push_back(std::uint64_t(i) * kBlock);
    return out;
}

bool Ed3kDownloads::hasBlockValues(const ffi::Root& root) const
{
    const auto it = m_entries.find(root);
    return it != m_entries.end() && it->second.have.size() > 1 && !it->second.hashes.empty();
}

void Ed3kDownloads::setFetchedElsewhere(const ffi::Root& root, std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges)
{
    if (Entry* e = entryOf(root))
        e->elsewhere = std::move(ranges);
}

bool Ed3kDownloads::publishEd2kAlias(const ffi::Root& root, const QByteArray& md4)
{
    const Entry* e = entryOf(root);
    return e && e->info.state == Ed3kDownloadInfo::State::Downloading && publishEarlyAlias(root, e->info.size, e->info.name, md4);
}

QString Ed3kDownloads::statePath() const
{
    return QDir(stateDir(m_configDir)).filePath(kStateFile);
}

void Ed3kDownloads::saveNow()
{
    QByteArray raw;
    {
        QDataStream out(&raw, QIODevice::WriteOnly);
        out.setVersion(QDataStream::Qt_6_0);
        const auto complete = std::ranges::count_if(
            m_entries, [](const auto& kv) { return kv.second.info.state == Ed3kDownloadInfo::State::Complete; });
        out << kStateMagic << kStateVersion << qint32(m_nextId) << quint32(complete);
        for (const auto& [root, e] : m_entries) {
            if (e.info.state != Ed3kDownloadInfo::State::Complete)
                continue;
            const auto& i = e.info;
            out << rootBytes(root) << quint64(i.size) << i.name << i.owner << qint32(i.category) << qint32(i.priority)
                << qint32(int(i.state)) << i.partPath << i.targetPath << i.path << packBits(e.have) << qint64(i.addedOn)
                << qint64(i.completedOn) << e.sharedByList << i.error << qint32(e.id) << quint64(i.transferred);
        }
    }
    QDir().mkpath(stateDir(m_configDir));
    writeBlobLater(statePath(), spanOf(raw));
    for (auto& [root, e] : m_entries)
        if ((e.metDirty || blobWriteFailed(metPathOf(e))) && e.info.state != Ed3kDownloadInfo::State::Complete)
            writeMet(e);   // a failed background write: again
    for (const auto& [root, e] : m_entries)
        if (!e.hashes.empty() && e.info.state != Ed3kDownloadInfo::State::Complete && blobWriteFailed(hashesPathOf(e)))
            writeHashes(e);
}

// ---------------------------------------------------------------------------
// protected
// ---------------------------------------------------------------------------

QString Ed3kDownloads::downloadName(const ffi::Root& root, const Download& d) const
{
    Q_UNUSED(d)
    const auto it = m_entries.find(root);
    return it == m_entries.end() ? QString() : it->second.info.name;
}

std::vector<std::uint64_t> Ed3kDownloads::wantedBlocks(const Download& d) const
{
    const Entry* e = entryOfId(d.member);
    if (!e || e->info.state != Ed3kDownloadInfo::State::Downloading)
        return {};
    std::vector<std::uint64_t> wanted;
    for (std::size_t i = 0; i < e->have.size(); ++i)
        if (!e->have[i] && !e->writing.contains(i))   // queued for the disk: not asked for again
            wanted.push_back(std::uint64_t(i) * kBlock);
    // unchecked bytes of a whole HTTP read last: the block values check them (webCheckPrefix)
    if (e->wholeAt >= kBlock)
        std::ranges::stable_partition(wanted, [&](std::uint64_t off) { return off + kBlock > e->wholeAt; });
    // the range the HTTP source reads now after the rest: both from the first missing block
    // fetched the same bytes twice
    if (e->web.fetch && e->web.fetchLen > 0)
        std::ranges::stable_partition(wanted, [&](std::uint64_t off) {
            return off + kBlock <= e->web.fetchAt || off >= e->web.fetchAt + e->web.fetchLen;
        });
    // what another network fetches now (setFetchedElsewhere) after the rest
    if (!e->elsewhere.empty())
        std::ranges::stable_partition(wanted, [&](std::uint64_t off) {
            return std::ranges::none_of(e->elsewhere, [off](const auto& r) { return off < r.second && off + kBlock > r.first; });
        });
    // preview parts first: eD2K's first + last part (PartFile::getNextRequestedBlock)
    const std::uint64_t size = e->info.size;
    const bool preview = (thePrefs.previewPrio() || (e->info.previewPrio && thePrefs.showExtControls()))
        && size > 2 * PARTSIZE && PartFile::previewNeedsLastPart(e->info.name);
    if (preview) {
        const std::uint64_t parts = (size + PARTSIZE - 1) / PARTSIZE;
        std::uint64_t tail = (parts - 1) * PARTSIZE;
        if (size - tail < PARTSIZE / 3)   // a tiny last part pulls in the one before
            tail -= PARTSIZE;
        std::ranges::stable_partition(wanted, [&](std::uint64_t off) { return off < PARTSIZE || off >= tail; });
    }
    // a player streams: the blocks from its first missing one before all else (playFrom)
    if (e->focus && !e->focusUntil.hasExpired()) {
        const std::uint64_t from = *e->focus;
        std::ranges::stable_partition(wanted, [&](std::uint64_t off) {
            return off >= from && off < from + e->focusLength;
        });
    }
    return wanted;
}

bool Ed3kDownloads::heldBack(const Download& d, std::uint64_t offset) const
{
    // webCheckPrefix() runs: peers would send bytes again that are right here; not for a player
    const Entry* e = entryOfId(d.member);
    if (!e || (!e->prefixChecking && !e->prefixWaiting) || offset + kBlock > e->wholeAt)
        return false;
    return !e->focus || e->focusUntil.hasExpired() || offset < *e->focus || offset >= *e->focus + e->focusLength;
}

void Ed3kDownloads::onFileBlock(const Download& d, const ffi::event::Block& b)
{
    if (Entry* e = entryOfId(d.member))
        (void)storeBlock(*e, b.offset, b.data);
}

bool Ed3kDownloads::takeLocalBlock(const Download& d, std::uint64_t offset, std::span<const std::byte> data)
{
    // #224: written like a peer's block; the whole file is hashed at the end (verify)
    Entry* e = entryOfId(d.member);
    return e && storeBlock(*e, offset, data);
}

bool Ed3kDownloads::writesBehind(const Download& d) const
{
    const Entry* e = entryOfId(d.member);
    return blockWritesBehind(e ? e->info.partPath : QString());
}

void Ed3kDownloads::onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data)
{
    // no blobs are fetched here
    Q_UNUSED(owner) Q_UNUSED(member) Q_UNUSED(root) Q_UNUSED(data)
}

void Ed3kDownloads::onDownloadOpen(const Download& d, const ffi::Root& root)
{
    Entry* e = entryOfId(d.member);
    if (!e || !m_session.engine())
        return;
    loadHashes(*e);
    if (e->hashes.empty())
        return;
    const auto ok = m_session.engine()->downloadHashes(m_session.now(), root, std::span{e->hashes});
    if (!ok && ok.error() != ffi::Error::NotFound) {
        logWarning(QStringLiteral("kept block values of \"%1\" are damaged: asked of sources again").arg(e->info.name));
        e->hashes.clear();
        forgetBlobWrites(hashesPathOf(*e));
        QFile::remove(hashesPathOf(*e));
    }
}

void Ed3kDownloads::onDownloadHashes(const Download& d, const ffi::Bytes& blob)
{
    Entry* e = entryOfId(d.member);
    if (!e)
        return;
    if (e->hashes.empty()) {
        e->hashes = blob;
        writeHashes(*e);
    }
    sharePieces(*e);
    webCheckPrefix(*e);   // bytes of a whole read: checked now, not at its end
}

std::optional<Ed3kJoinBase::FileRead> Ed3kDownloads::sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const
{
    const Entry* e = entryOfId(s.member);
    if (!e || len == 0 || !e->info.missing.isEmpty())
        return std::nullopt;
    if (e->info.state == Ed3kDownloadInfo::State::Complete)
        return FileRead{e->info.path, offset, len, qint64(e->info.size), -1};
    // only verified blocks of the part file
    const std::uint64_t first = offset / kBlock;
    const std::uint64_t last = (offset + len - 1) / kBlock;
    for (std::uint64_t i = first; i <= last; ++i)
        if (i >= e->have.size() || !e->have[std::size_t(i)])
            return std::nullopt;
    return FileRead{e->info.partPath, offset, len};
}

bool Ed3kDownloads::keepsOwner(const QString& owner) const
{
    return std::ranges::any_of(m_entries, [&](const auto& kv) {
        return kv.second.info.owner == owner && kv.second.info.state == Ed3kDownloadInfo::State::Complete;
    });
}

QString Ed3kDownloads::keptMemberPath(const QString& owner, int member) const
{
    const Entry* e = entryOfId(member);
    if (!e || e->info.owner != owner || e->info.state != Ed3kDownloadInfo::State::Complete || e->sharedByList
        || sharedElsewhere(e->info.root))
        return {};
    return e->info.path;
}

bool Ed3kDownloads::hasOwner(const QString& owner) const
{
    return std::ranges::any_of(m_entries, [&](const auto& kv) { return kv.second.info.owner == owner; });
}

void Ed3kDownloads::saveOwner(const QString& owner)
{
    // one file for every owner
    Q_UNUSED(owner)
    saveNow();
}

int Ed3kDownloads::downloadPriority(const Download& d) const
{
    // kPr* to an order: very low, low, normal, high, very high (eD2K's realPriority - 2)
    const Entry* e = entryOfId(d.member);
    // was: switch (priority) { case 4: return -2; case 0: return -1; case 2: return 1; case 3: return 2; default: return 0; }
    return realPriority(std::uint8_t(e ? e->info.priority : kPrNormal)) - 2;
}

std::optional<std::uint64_t> Ed3kDownloads::playingMediaRate(const Download& d) const
{
    const Entry* e = entryOfId(d.member);
    if (!e || !thePrefs.ed3kPlayFewRanges() || !e->focus || !e->focusPlayer || e->focusUntil.hasExpired())
        return std::nullopt;
    return e->mediaRate;
}

int Ed3kDownloads::downloadSourceLimit(const Download& d) const
{
    const Entry* e = entryOfId(d.member);
    return e ? e->info.maxSources : 0;
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

Ed3kDownloads::Entry* Ed3kDownloads::entryOf(const ffi::Root& root)
{
    const auto it = m_entries.find(root);
    return it == m_entries.end() ? nullptr : &it->second;
}

const Ed3kDownloads::Entry* Ed3kDownloads::entryOfId(int id) const
{
    // was: a walk over all, per block
    const auto it = m_byId.find(id);
    return it == m_byId.end() ? nullptr : it->second;
}

Ed3kDownloads::Entry* Ed3kDownloads::entryOfId(int id)
{
    return const_cast<Entry*>(std::as_const(*this).entryOfId(id));
}

std::pair<std::map<ffi::Root, Ed3kDownloads::Entry>::iterator, bool> Ed3kDownloads::addEntry(const ffi::Root& root, Entry e)
{
    const auto out = m_entries.emplace(root, std::move(e));
    if (out.second)
        m_byId[out.first->second.id] = &out.first->second;   // a map's nodes stay where they are
    return out;
}

std::uint64_t Ed3kDownloads::blockCount(std::uint64_t size)
{
    return size / kBlock + (size % kBlock != 0 ? 1 : 0);
}

void Ed3kDownloads::openEntry(Entry& e)
{
    if (!m_started || !m_session.engine() || downloading(e.info.root))
        return;
    if (std::ranges::all_of(e.have, [](bool h) { return h; })) {
        verify(e);   // every block came before the last stop
        return;
    }
    // disk unplugged: failed, the bitmap kept for when it is back (a new download makes it)
    if (holdIfStorageGone(e))
        return;
    // a part file gone since: what the bitmap says is not there any more
    if ((e.info.done > 0 || e.wholeAt > 0) && !QFile::exists(e.info.partPath)) {
        logWarning(QStringLiteral("part file of \"%1\" is gone: downloaded again").arg(e.info.name));
        std::fill(e.have.begin(), e.have.end(), false);  // not ranges: GCC 12 rejects vector<bool>
        e.info.done = 0;
        e.wholeAt = 0;
        // writes still out may have landed in the file that is gone: fetched again too
        e.writing.clear();
        e.alive = std::make_shared<const bool>(true);
    }
    QDir().mkpath(QFileInfo(e.info.partPath).absolutePath());
    if (!openDownload(e.info.root, e.info.size, e.info.owner, e.id))
        logDebug([&]() -> QString { return QStringLiteral("download of \"%1\" not opened").arg(e.info.name); });
    else
        webAttach(e);
    sharePieces(e);
    // #224: the same root on disk here (Shared Files, another network's file, a found copy)
    (void)copyLocal(e.info.root);
}

void Ed3kDownloads::verify(Entry& e)
{
    if (e.info.size > 0 && holdIfStorageGone(e))
        return;
    e.info.state = Ed3kDownloadInfo::State::Verifying;
    e.info.rate = 0;
    webDetach(e);
    stopDownload(e.info.root);
    markChanged(&e);
    const ffi::Root root = e.info.root;
    e.completion = std::make_shared<FileStep>();
    e.info.completionPermille = 0;
    // blocks still queued for the part file (a whole HTTP read): hashed once they landed
    if (whenBlocksWritten(e.info.partPath, [this, root, step = e.completion] {
            if (Entry* e = entryOf(root); e && e->info.state == Ed3kDownloadInfo::State::Verifying && e->completion == step)
                hashPartFile(*e);
        }))
        return;
    hashPartFile(e);
}

void Ed3kDownloads::hashPartFile(Entry& e)
{
    // stale bytes past the end (an older part file) would change the hash
    if (QFile f(e.info.partPath); f.exists() && f.size() != qint64(e.info.size))
        (void)f.resize(qint64(e.info.size));
    const ffi::Root root = e.info.root;
    hashInBackground(e.info.partPath, [this, root, step = e.completion](std::optional<FileHash> hashed) { verified(root, hashed, step); },
                     /*withEd2k*/ false, e.completion, HashReads::Use::Check);
}

void Ed3kDownloads::verified(const ffi::Root& root, const std::optional<FileHash>& hashed, const std::shared_ptr<FileStep>& step)
{
    // cancel / stop never get here with nullopt (the cancel flag drops the result); a
    // stale result of an earlier verify (cancelled, the root added again) is not this one's
    Entry* e = entryOf(root);
    if (!e || e->info.state != Ed3kDownloadInfo::State::Verifying || e->completion != step)
        return;   // cancelled meanwhile
    // a read failed (disk unplugged): no verdict, the blocks stay
    if (!hashed) {
        endCompletion(*e);
        if (!holdIfStorageGone(*e))
            fail(*e, QStringLiteral("cannot read %1").arg(e->info.partPath));
        return;
    }
    if (hashed->root != root || hashed->size != e->info.size) {
        // every block was verified on arrival: the part file changed on disk since
        logWarning(QStringLiteral("\"%1\" does not hash to its root: downloaded again").arg(e->info.name));
        endCompletion(*e);
        if (isShared(root))
            unshare(root);
        std::fill(e->have.begin(), e->have.end(), false);
        e->info.done = 0;
        e->wholeAt = 0;
        QFile::remove(e->info.partPath);
        e->info.state = Ed3kDownloadInfo::State::Downloading;
        openEntry(*e);
        touch(*e);
        markChanged(e);
        pumpSession();
        return;
    }
    // its folder on an unplugged disk: waits, never made anew below the mount point
    if (e->info.targetPath.isEmpty() && holdIfStorageGone(*e, destDirOf(e->info)))
        return;
    const QString target = targetOf(*e);
    if (renameOnVolume(e->info.partPath, target)) {
        delivered(*e, target, std::span{hashed->hashes});
        return;
    }
    // another volume: on a worker, was a QFile::copy that held up the core
    e->info.copying = true;
    e->info.completionPermille = 0;
    e->completion->permille.store(0, std::memory_order_relaxed);
    markChanged(e);
    auto hashes = std::make_shared<ffi::Bytes>(hashed->hashes);
    copyInBackground(e->info.partPath, target, e->completion,
                     [this, root, target, hashes, step = e->completion](bool ok) {
        Entry* e = entryOf(root);
        if (!e || e->completion != step) {   // cancelled while the last bytes went out
            if (ok)
                QFile::remove(target);
            return;
        }
        if (!ok) {
            const QString from = e->info.partPath;
            endCompletion(*e);
            if (!holdIfStorageGone(*e, QFileInfo(target).absolutePath()))
                fail(*e, QStringLiteral("cannot move %1 to %2").arg(from, target));
            return;
        }
        delivered(*e, target, std::span{*hashes});
    });
}

void Ed3kDownloads::delivered(Entry& e, const QString& path, std::span<const std::byte> hashes)
{
    const ffi::Root root = e.info.root;
    endCompletion(e);
    e.info.path = path;
    e.info.state = Ed3kDownloadInfo::State::Complete;
    e.info.completedOn = QDateTime::currentSecsSinceEpoch();
    removeState(e);
    shareComplete(e, hashes);
    saveNow();
    logInfo(QStringLiteral("\"%1\" complete: %2").arg(e.info.name, path));
    markChanged(&e);
    const Ed3kDownloadInfo done = e.info;
    emit completed(root, path);
    if (m_completedHook)
        m_completedHook(done);
    pumpSession();
    // "Auto clear completed downloads", as eD2K (DownloadQueue::completeFile): the row
    // leaves the list, the file stays on disk and shared. Deferred: listeners see it first.
    // Plain ed3k rows only: torrent (seeding) and hoster jobs keep their rows in their tabs
    if (thePrefs.autoRemoveFinishedDownloads()) {
        QTimer::singleShot(0, this, [this, root] {
            if (const Entry* e = entryOf(root); e && e->info.state == Ed3kDownloadInfo::State::Complete)
                (void)cancel(root);
        });
    }
}

void Ed3kDownloads::endCompletion(Entry& e)
{
    if (e.completion)
        e.completion->stop.store(true);
    e.completion.reset();
    e.info.completionPermille = -1;
    e.info.copying = false;
}

QString Ed3kDownloads::targetOf(const Entry& e)
{
    QString target = e.info.targetPath;
    if (target.isEmpty()) {
        const QString dir = destDirOf(e.info);
        thePrefs.logCategoryFallback(e.info.category, dir, e.info.name);
        target = QDir(dir).filePath(e.info.name);
    }
    // a target of another machine (an imported .met) that cannot be made here: the incoming dir
    if (!QDir().mkpath(QFileInfo(target).absolutePath()) && !m_incomingDir.isEmpty()) {
        logWarning(QStringLiteral("cannot create the folder of %1: \"%2\" goes to the incoming dir").arg(target, e.info.name));
        target = QDir(m_incomingDir).filePath(e.info.name);
        QDir().mkpath(m_incomingDir);
    }
    return freePath(target);
}

void Ed3kDownloads::shareComplete(Entry& e, std::span<const std::byte> hashes)
{
    auto* eng = m_session.engine();
    if (isShared(e.info.root))
        unshare(e.info.root);   // the part file's pieces; shared again whole below
    if (!eng || sharedElsewhere(e.info.root)) {
        e.sharedByList = sharedElsewhere(e.info.root);
        return;
    }
    const QByteArray n = e.info.name.toUtf8();
    const std::string name(n.constData(), std::size_t(n.size()));
    if (!shareMember(ffi::SharedFile{e.info.root, e.info.size, name, std::nullopt, std::nullopt, ffi::Have::complete(), hashes},
                     e.info.owner, e.id))
        return;
    // sources 1: this node, the file held complete (Protocol.md §10.7)
    const ffi::FileInfo fi{e.info.root, e.info.size, name, std::nullopt, 1, 0, 0, 0, 0, 0};
    // was: eng->publish(m_session.now(), fi, m_holdBack ? ffi::Publish::Source : ffi::Publish::Both)
    if (auto ok = publishShared(fi); !ok)
        logDebug([&]() -> QString { return QStringLiteral("publish of \"%1\" failed (error %2)").arg(e.info.name, errorName(ok.error())); });
    keepMember(e.info.owner, e.id, e.info.root, e.info.size, e.info.name);
}

void Ed3kDownloads::sharePieces(Entry& e)
{
    // values needed to serve more than one block (§7.2)
    loadHashes(e);
    if (!m_started || (e.hashes.empty() && e.have.size() > 1))
        return;
    const std::size_t pieces = (e.have.size() + kPieceBlocks - 1) / kPieceBlocks;
    std::vector<std::uint8_t> bits((pieces + 7) / 8, 0);
    bool any = false;
    for (std::size_t p = 0; p < pieces; ++p) {
        const auto from = e.have.begin() + std::ptrdiff_t(p * kPieceBlocks);
        const auto to = e.have.begin() + std::ptrdiff_t(std::min(e.have.size(), (p + 1) * kPieceBlocks));
        if (std::all_of(from, to, [](bool h) { return h; })) {
            bits[p / 8] = std::uint8_t(bits[p / 8] | (1u << (p % 8)));
            any = true;
        }
    }
    if (!any)
        return;
    const QByteArray n = e.info.name.toUtf8();
    (void)shareMember(ffi::SharedFile{e.info.root, e.info.size, std::string(n.constData(), std::size_t(n.size())), std::nullopt,
                                      std::nullopt, ffi::Have::pieces(std::move(bits)), std::span{e.hashes}},
                      e.info.owner, e.id);
}

bool Ed3kDownloads::storeBlock(Entry& e, std::uint64_t offset, std::span<const std::byte> data, bool counted)
{
    if (e.info.state != Ed3kDownloadInfo::State::Downloading || offset % kBlock != 0)
        return false;
    const std::uint64_t index = offset / kBlock;
    if (index >= e.have.size() || e.have[std::size_t(index)] || e.writing.contains(index))
        return false;
    const QString path = e.info.partPath;
    // blocks already written: a gone folder is an unplugged disk, never made anew
    // was: a stat of the folder + mkpath per block here, on the main thread
    const bool started = e.info.done > 0 || e.wholeAt > 0 || !e.writing.empty();
    if (!counted) {
        e.received += std::uint64_t(data.size());
        e.info.transferred += std::uint64_t(data.size());
    }
    // was: QFile open/seek/write/close here; a busy disk held up the core (report: NAS stalls)
    e.writing.insert(index);
    const ffi::Root root = e.info.root;
    const std::weak_ptr<const bool> token = e.alive;
    const auto size = std::uint64_t(data.size());
    writeBlockData(path, offset, data, !started, [this, root, token, index, size, path](const QString& error) {
        Entry* e = entryOf(root);
        if (!e || e->alive != token.lock())
            return;   // cancelled meanwhile
        e->writing.erase(index);
        if (e->info.partPath != path)
            return;   // moved: fetched again
        blockWritten(*e, index, size, error);
    });
    return true;
}

void Ed3kDownloads::blockWritten(Entry& e, std::uint64_t index, std::uint64_t size, const QString& error)
{
    if (!error.isEmpty()) {
        if (e.info.state == Ed3kDownloadInfo::State::Downloading)
            failWrite(e, error);
        return;
    }
    if (index >= e.have.size() || e.have[std::size_t(index)])
        return;
    e.have[std::size_t(index)] = true;
    e.info.done = std::min(e.info.size, e.info.done + size);
    emit progress(e.info.root, e.info.done);
    markChanged(&e);
    touch(e);
    if (std::ranges::all_of(e.have, [](bool h) { return h; })) {
        if (e.info.state == Ed3kDownloadInfo::State::Downloading && m_started)
            verify(e);   // paused, stopped: openEntry() verifies
        return;
    }
    // a piece just completed: tell the engine (served from the part file)
    if (index / kPieceBlocks != (index + 1) / kPieceBlocks || index + 1 == e.have.size())
        sharePieces(e);
}

void Ed3kDownloads::failWrite(Entry& e, const QString& error)
{
    if (!holdIfStorageGone(e))
        fail(e, QStringLiteral("cannot write %1: %2").arg(e.info.partPath, error));
}

void Ed3kDownloads::fail(Entry& e, const QString& error)
{
    logWarning(QStringLiteral("download of \"%1\" failed: %2").arg(e.info.name, error));
    webDetach(e);
    stopDownload(e.info.root);
    e.info.state = Ed3kDownloadInfo::State::Failed;
    e.info.error = error;
    e.info.rate = 0;
    touch(e);
    markChanged(&e);
    emit failed(e.info.root, error);
}

bool Ed3kDownloads::holdIfStorageGone(Entry& e, const QString& dest)
{
    const QString part = QFileInfo(e.info.partPath).absolutePath();
    // nothing written yet: its folder is made on use
    const bool started = e.info.done > 0 || e.wholeAt > 0;
    if (started ? !QFileInfo(part).isDir() : volumeMissing(part)) {
        hold(e, part);
        return true;
    }
    if (dest.isEmpty() || !volumeMissing(dest))
        return false;
    e.heldDest = dest;
    hold(e, dest);
    return true;
}

void Ed3kDownloads::hold(Entry& e, const QString& dir)
{
    // no failed(): a set would start its next files instead
    if (e.info.missing != dir)
        logWarning(QStringLiteral("\"%1\": files missing, folder not available: %2").arg(e.info.name, dir));
    endCompletion(e);
    webDetach(e);
    stopDownload(e.info.root);
    e.info.state = Ed3kDownloadInfo::State::Failed;
    e.info.error = QStringLiteral("folder not available: %1").arg(dir);
    e.info.missing = dir;
    e.info.rate = 0;
    e.held = true;
    touch(e);
    markChanged(&e);
}

QStringList Ed3kDownloads::storageOf(const Entry& e) const
{
    using S = Ed3kDownloadInfo::State;
    if (e.moving || e.info.state == S::Verifying)
        return {};
    if (e.info.state == S::Complete) {
        QStringList dirs{m_incomingDir};
        if (e.info.category > 0 && m_categoryDir)
            dirs << m_categoryDir(e.info.category);
        return {storageOfFile(e.info.path, dirs)};
    }
    const QString part = QFileInfo(e.info.partPath).absolutePath();
    QStringList needs{e.info.done > 0 || e.wholeAt > 0 ? part : storageVolume(part)};
    if (e.held && !e.heldDest.isEmpty())
        needs << storageVolume(e.heldDest);
    return needs;
}

void Ed3kDownloads::checkStorage()
{
    if (m_storage.isLooking())
        return;
    QSet<QString> entries;
    for (const auto& [root, e] : m_entries)
        for (const QString& s : storageOf(e))
            entries.insert(s);
    m_storage.look(entries);
}

void Ed3kDownloads::storageChecked(const StorageAnswer& answer)
{
    using S = Ed3kDownloadInfo::State;
    QStringList back;
    std::vector<ffi::Root> goOn;
    QSet<QString> shareAgain;
    for (auto& [root, e] : m_entries) {
        const QStringList needs = storageOf(e);
        const auto missing = needs.isEmpty() ? std::nullopt : answer.missingOf(needs);
        if (!missing || *missing == e.info.missing)
            continue;
        if (!missing->isEmpty()) {
            if (e.info.state == S::Downloading) {
                hold(e, *missing);
                continue;
            }
            logWarning(QStringLiteral("\"%1\": files missing, folder not available: %2").arg(e.info.name, *missing));
        } else {
            if (!back.contains(e.info.missing))
                back << e.info.missing;
            if (e.held)
                goOn.push_back(root);
            else if (e.info.state == S::Complete && m_started && !e.sharedByList && !isShared(root))
                shareAgain.insert(e.info.owner);   // not found at start, or dropped as gone
        }
        e.info.missing = *missing;
        markChanged(&e);
    }
    if (back.isEmpty())
        return;
    logInfo(QStringLiteral("folder available again: %1").arg(back.join(QStringLiteral(", "))));
    for (const auto& root : goOn)
        (void)resume(root);
    for (const QString& owner : std::as_const(shareAgain))
        shareKeptOwner(owner);
}

void Ed3kDownloads::markChanged(const Entry* e)
{
    m_changed = true;
    if (e)
        e->row.touch();
}

void Ed3kDownloads::touch(Entry& e)
{
    e.metDirty = true;
    e.row.touch();
    scheduleSave(e.info.owner);
}

void Ed3kDownloads::onTick()
{
    for (auto& [root, e] : m_entries) {
        // a player waits: its media rate once the header is held (setFocus tried too early)
        if (e.focus && e.focusPlayer && !e.focusUntil.hasExpired())
            probeMediaRate(e);
        // the player went away: back to file order
        if (e.focus && e.focusUntil.hasExpired()) {
            e.focus.reset();
            if (auto* engine = m_session.engine())
                (void)engine->downloadFocus(m_session.now(), root, std::nullopt);
        }
        const std::uint64_t got = e.received - e.lastReceived;
        e.lastReceived = e.received;
        // blocks are 256 KiB: one tick reads 0 or a whole block, so average the last ticks
        std::uint64_t rate = 0;
        if (e.info.state == Ed3kDownloadInfo::State::Downloading) {
            e.rateSamples.push_back(got);
            if (e.rateSamples.size() > kRateSamples)
                e.rateSamples.pop_front();
            // newest ticks first; stop at 4 when they hold enough blocks to be steady
            std::uint64_t sum = 0;
            std::size_t ticks = 0;
            for (auto it = e.rateSamples.crbegin(); it != e.rateSamples.crend(); ++it) {
                if (ticks >= kRateFastSamples && sum >= kRateFastBytes)
                    break;
                sum += *it;
                ++ticks;
            }
            rate = sum * 1000 / (std::uint64_t(ticks) * kTickMs);
        } else {
            e.rateSamples.clear();
        }
        // a moment without them is normal (HashRequest under way)
        e.hashWaitTicks = lacksHashes(e) ? std::min(e.hashWaitTicks + 1, m_hashWaitTicks) : 0;
        if (const bool waiting = e.hashWaitTicks >= m_hashWaitTicks; waiting != e.info.waitingHashes) {
            e.info.waitingHashes = waiting;
            markChanged(&e);
        }
        if (rate != e.info.rate) {
            e.info.rate = rate;
            markChanged(&e);
        }
        if (e.moveProgress) {
            const int permille = e.moveProgress->load(std::memory_order_relaxed);
            if (permille != e.info.movePermille) {
                e.info.movePermille = permille;
                markChanged(&e);
            }
        }
        if (e.completion) {
            const int permille = e.completion->permille.load(std::memory_order_relaxed);
            if (permille != e.info.completionPermille) {
                e.info.completionPermille = permille;
                markChanged(&e);
            }
        }
    }
    webDrive();
    if (m_storage.due())
        checkStorage();
    if (!m_changed)
        return;
    m_changed = false;
    emit changed();
}

void Ed3kDownloads::load()
{
    m_cancelled.load(joinDir(QStringLiteral("cancelled.met")));
    const QByteArray raw = readBlob(statePath());
    if (raw.isEmpty())
        return;
    QDataStream in(raw);
    in.setVersion(QDataStream::Qt_6_0);
    quint32 magic = 0, version = 0, count = 0;
    qint32 nextId = 0;
    in >> magic >> version >> nextId >> count;
    if (in.status() != QDataStream::Ok || magic != kStateMagic || version < 1 || version > kStateVersion) {
        logWarning(QStringLiteral("%1 does not parse: dropped").arg(statePath()));
        return;
    }
    m_nextId = std::max(0, int(nextId));
    bool migrated = false;
    for (quint32 n = 0; n < count && in.status() == QDataStream::Ok; ++n) {
        QByteArray root, have;
        quint64 size = 0;
        qint32 category = 0, priority = 1, state = 0, id = -1;
        qint64 addedOn = 0, completedOn = 0;
        bool sharedByList = false;
        Entry e;
        in >> root >> size >> e.info.name >> e.info.owner >> category >> priority >> state >> e.info.partPath >> e.info.targetPath
            >> e.info.path >> have >> addedOn >> completedOn >> sharedByList >> e.info.error >> id;
        quint64 transferred = 0;
        if (version >= 3)
            in >> transferred;
        const auto r = rootFrom(root);
        if (in.status() != QDataStream::Ok || !r || size == 0 || state < 0 || state > int(Ed3kDownloadInfo::State::Failed))
            break;
        e.id = id >= 0 ? int(id) : m_nextId++;
        m_nextId = std::max(m_nextId, e.id + 1);
        e.info.root = *r;
        e.info.size = size;
        e.info.category = int(category);
        e.info.priority = std::clamp(int(priority), 0, 4);
        e.info.state = Ed3kDownloadInfo::State(state);
        if (e.info.state == Ed3kDownloadInfo::State::Verifying)
            e.info.state = Ed3kDownloadInfo::State::Downloading;
        e.info.addedOn = addedOn;
        e.info.completedOn = completedOn;
        e.info.transferred = transferred;
        e.sharedByList = sharedByList;
        e.have = unpackBits(have, std::size_t(blockCount(size)));
        if (e.info.state == Ed3kDownloadInfo::State::Complete) {
            std::fill(e.have.begin(), e.have.end(), true);
            e.info.done = size;
            if (version < 3)
                e.info.transferred = size;   // older file: not counted, the size is the closest guess
        } else {
            for (std::size_t i = 0; i < e.have.size(); ++i)
                if (e.have[i])
                    e.info.done += std::min<std::uint64_t>(kBlock, size - std::uint64_t(i) * kBlock);
        }
        // version 1 kept every row here: an unfinished one gets its .met beside the part file
        if (e.info.state != Ed3kDownloadInfo::State::Complete) {
            e.metDirty = true;
            migrated = true;
        }
        (void)addEntry(*r, std::move(e));
    }
    // written by setDirs (targets relative to the incoming dir)
    if (migrated)
        logInfo(QStringLiteral("%1: unfinished downloads move to .ed3k.part.met files").arg(statePath()));
}

void Ed3kDownloads::scanTempDirs()
{
    if (m_bgScans) {
        if (m_scanRunning)
            m_scanAgain = true;
        else
            launchScan();
        return;
    }
    flushBlobWrites();   // a .met still queued is listed too
    for (const QString& metPath : metFilesIn(m_tempDirs, kMetSuffix))
        takeUp(metPath, readMet(metPath, m_incomingDir));
    m_scannedOnce = true;
    m_categoryRemaps.steps.clear();
}

void Ed3kDownloads::launchScan()
{
    m_scanRunning = true;
    // the .met files of the list are not read again
    QSet<QString> known;
    for (const auto& [root, e] : m_entries)
        known.insert(QFileInfo(metPathOf(e)).absoluteFilePath());
    scanMets(
        m_tempDirs, kMetSuffix, /*subfolders*/ false, {},   // was: flushBlobWrites() first, never empty on a slow mount
        [this, incoming = m_incomingDir, known = std::move(known)](const QString& metPath) -> std::function<void()> {
            if (known.contains(QFileInfo(metPath).absoluteFilePath()))
                return {};
            auto e = std::make_shared<std::optional<Entry>>(readMet(metPath, incoming));
            // opened at once: its .hashes too, not on the main thread
            if (*e && (*e)->info.state == Ed3kDownloadInfo::State::Downloading)
                loadHashes(**e);
            return [this, metPath, incoming, e] {
                // updateDirs() meanwhile: the relative target is written again
                if (*e && incoming != m_incomingDir && !(*e)->info.targetPath.isEmpty())
                    (*e)->metDirty = true;
                takeUp(metPath, std::move(*e));
            };
        },
        [this](bool last) {
            if (last)
                m_scanRunning = false;
            // a batch is in: the list goes on, later batches start as taken up (takeUp)
            if (m_startState == StartState::Scanning) {
                m_startState = StartState::None;
                if (m_session.isRunning())
                    finishStart();
            } else if (last && m_started) {
                logInfo(QStringLiteral("%1 download(s)").arg(m_entries.size()));
            }
            if (last) {
                m_scannedOnce = true;
                m_categoryRemaps.steps.clear();   // a scan again skips what this one read
                if (std::exchange(m_scanAgain, false))
                    launchScan();
            }
        });
}

void Ed3kDownloads::takeUp(const QString& metPath, std::optional<Entry> e)
{
    if (!e) {
        logWarning(QStringLiteral("%1 does not parse: left alone").arg(metPath));
        return;
    }
    if (const Entry* known = entryOf(e->info.root)) {
        if (QFileInfo(metPathOf(*known)) != QFileInfo(metPath))
            logWarning(QStringLiteral("%1: \"%2\" is in the list already (%3)").arg(metPath, known->info.name, known->info.partPath));
        return;
    }
    e->id = m_nextId++;
    if (const int to = m_categoryRemaps.apply(e->info.category); to != e->info.category) {
        e->info.category = to;
        e->metDirty = true;
    }
    const ffi::Root root = e->info.root;
    logInfo(QStringLiteral("download of \"%1\" taken up from %2 (%3 of %4 B)")
                .arg(argStr(e->info.name), argStr(metPath), argStr(e->info.done), argStr(e->info.size)));
    auto [it, inserted] = addEntry(root, std::move(*e));
    emit added(root);
    markChanged();
    if (m_started) {
        // as in finishStart(): a duplicate of a shared file never touches the engine
        if (isSharedDuplicate(it->second)) {
            dropSharedDuplicate(root);
            return;
        }
        if (it->second.info.state == Ed3kDownloadInfo::State::Downloading)
            openEntry(it->second);
        else if (it->second.info.state == Ed3kDownloadInfo::State::Paused)
            sharePieces(it->second);
        pumpSession();
    }
}

void Ed3kDownloads::finishStart()
{
    if (!m_started)
        beginStart();
    // before anything is opened: a duplicate of a shared file never touches the engine
    std::vector<ffi::Root> duplicates;
    for (const auto& [root, e] : m_entries)
        if (isSharedDuplicate(e))
            duplicates.push_back(root);
    for (const auto& root : duplicates)
        dropSharedDuplicate(root);
    for (auto& [root, e] : m_entries) {
        if (e.info.state == Ed3kDownloadInfo::State::Downloading)
            openEntry(e);
        else if (e.info.state == Ed3kDownloadInfo::State::Paused)
            sharePieces(e);
    }
    // the complete ones: hashed again, then shared (keptMemberPath)
    shareKept();
    if (!metsLoading())   // was: "0 download(s)" before the scan's first file
        logInfo(QStringLiteral("%1 download(s)").arg(m_entries.size()));
    markChanged();
    pumpSession();
}

std::optional<Ed3kDownloads::Entry> Ed3kDownloads::readMet(const QString& metPath, const QString& incomingDir)
{
    const QByteArray raw = readBlob(metPath);
    if (raw.isEmpty())
        return std::nullopt;
    QDataStream in(raw);
    in.setVersion(QDataStream::Qt_6_0);
    quint32 magic = 0, version = 0;
    in >> magic >> version;
    if (in.status() != QDataStream::Ok || magic != kMetMagic || version != kMetVersion)
        return std::nullopt;
    QByteArray root, have;
    quint64 size = 0;
    qint32 category = 0, priority = 1, state = 0;
    quint8 targetKind = 0;
    QString target;
    qint64 addedOn = 0;
    Entry e;
    in >> root >> size >> e.info.name >> e.info.owner >> category >> priority >> state >> targetKind >> target >> have
        >> addedOn >> e.info.error;
    if (in.status() == QDataStream::Ok && !in.atEnd()) {
        quint8 flags = 0;
        in >> flags;
        e.info.previewPrio = (flags & 1) != 0;
    }
    if (in.status() == QDataStream::Ok && !in.atEnd()) {
        QStringList urls;
        in >> urls;
        if (in.status() == QDataStream::Ok)
            (void)mergeWebUrls(e.webUrls, urls);
        else
            in.resetStatus();   // a bad list costs the sources, not the download
    }
    if (in.status() == QDataStream::Ok && !in.atEnd()) {
        QStringList hashUrls;
        quint64 wholeAt = 0;
        in >> hashUrls >> wholeAt;
        if (in.status() == QDataStream::Ok) {
            (void)mergeWebUrls(e.webHashUrls, hashUrls);
            e.wholeAt = wholeAt;
        } else {
            in.resetStatus();
        }
    }
    if (in.status() == QDataStream::Ok && !in.atEnd()) {
        quint32 maxSources = 0;
        in >> maxSources;
        if (in.status() == QDataStream::Ok)
            e.info.maxSources = int(std::min<quint32>(maxSources, 65535));
        else
            in.resetStatus();
    }
    bool hasTransferred = false;
    if (in.status() == QDataStream::Ok && !in.atEnd()) {
        quint64 transferred = 0;
        in >> transferred;
        if (in.status() == QDataStream::Ok) {
            e.info.transferred = transferred;
            hasTransferred = true;
        } else {
            in.resetStatus();
        }
    }
    const auto r = rootFrom(root);
    if (in.status() != QDataStream::Ok || !r || size == 0 || state < 0 || state > int(Ed3kDownloadInfo::State::Failed)
        || Ed3kDownloadInfo::State(state) == Ed3kDownloadInfo::State::Complete)
        return std::nullopt;
    e.info.root = *r;
    e.info.size = size;
    e.info.name = safeName(e.info.name);
    if (e.info.name.isEmpty())
        e.info.name = hexOf(r->bytes);
    if (e.info.owner.isEmpty())
        e.info.owner = kOwner;
    e.info.category = std::max(0, int(category));
    e.info.priority = std::clamp(int(priority), 0, 4);
    e.info.state = Ed3kDownloadInfo::State(state);
    if (e.info.state == Ed3kDownloadInfo::State::Verifying)
        e.info.state = Ed3kDownloadInfo::State::Downloading;
    if (TargetKind(targetKind) == TargetKind::Incoming && !target.isEmpty() && !incomingDir.isEmpty())
        e.info.targetPath = QDir::cleanPath(QDir(incomingDir).filePath(target));
    else if (TargetKind(targetKind) == TargetKind::Absolute)
        e.info.targetPath = target;
    // the part file is beside the .met, wherever it was copied to
    e.info.partPath = metPath.chopped(4);
    e.info.path = e.info.partPath;
    e.info.addedOn = addedOn;
    e.have = unpackBits(have, std::size_t(blockCount(size)));
    for (std::size_t i = 0; i < e.have.size(); ++i)
        if (e.have[i])
            e.info.done += std::min<std::uint64_t>(kBlock, size - std::uint64_t(i) * kBlock);
    if (!hasTransferred)
        e.info.transferred = e.info.done;   // older .met: not counted, what is held is the closest guess
    return e;
}

void Ed3kDownloads::relocated(Entry& e, const QString& from, const QString& to, const QString& dir)
{
    e.moving = false;
    e.moveProgress.reset();
    e.info.movePermille = -1;
    const QString oldHashes = hashesPathOf(e);
    loadHashes(e);
    e.info.partPath = to;
    if (!e.hashes.empty())
        writeHashes(e);
    forgetBlobWrites(oldHashes);
    QFile::remove(oldHashes);
    writeMet(e);   // now, before the old one goes: never a part file without its .met
    const QString oldMet = from + QStringLiteral(".met");
    forgetBlobWrites(oldMet);   // a queued save lands after the remove otherwise
    QFile::remove(oldMet);
    if (!m_tempDirs.contains(dir))
        m_tempDirs.append(dir);
    logInfo(QStringLiteral("moved \"%1\" to %2").arg(e.info.name, dir));
    markChanged(&e);
    if (std::exchange(e.resumeAfterMove, false))
        resume(e.info.root);
}

void Ed3kDownloads::writeMet(Entry& e)
{
    // unplugged: the writer would make the folder anew; written once it is back (metDirty)
    if (!e.info.missing.isEmpty() && e.info.missing == QFileInfo(e.info.partPath).absolutePath())
        return;
    // a target under the incoming dir stays relative (another machine has another one)
    TargetKind kind = TargetKind::None;
    QString target;
    if (!e.info.targetPath.isEmpty()) {
        const QString rel = m_incomingDir.isEmpty() ? QString() : QDir(m_incomingDir).relativeFilePath(e.info.targetPath);
        if (!rel.isEmpty() && !QDir::isAbsolutePath(rel) && !rel.startsWith(QLatin1String(".."))) {
            kind = TargetKind::Incoming;
            target = rel;
        } else {
            kind = TargetKind::Absolute;
            target = e.info.targetPath;
        }
    }
    const auto state = e.info.state == Ed3kDownloadInfo::State::Verifying ? Ed3kDownloadInfo::State::Downloading : e.info.state;
    QByteArray raw;
    {
        QDataStream out(&raw, QIODevice::WriteOnly);
        out.setVersion(QDataStream::Qt_6_0);
        out << kMetMagic << kMetVersion << rootBytes(e.info.root) << quint64(e.info.size) << e.info.name << e.info.owner
            << qint32(e.info.category) << qint32(e.info.priority) << qint32(int(state)) << quint8(kind) << target
            << packBits(e.have) << qint64(e.info.addedOn) << e.info.error
            << quint8(e.info.previewPrio ? 1 : 0)    // flags (bit 0 preview); older .met: none
            << e.webUrls                             // ws= sources; older .met: none
            << e.webHashUrls << quint64(e.wholeAt)   // wh= URLs, whole read so far; older .met: none
            << quint32(e.info.maxSources)            // source limit; older .met: none
            << quint64(e.info.transferred);          // bytes received; older .met: none
    }
    // was: mkpath here (the writer makes the folder)
    writeBlobLater(metPathOf(e), spanOf(raw));   // the writer logs a failed write
    e.metDirty = false;
}

void Ed3kDownloads::loadHashes(Entry& e)
{
    if (e.hashesRead || !e.hashes.empty() || e.have.size() < 2 || e.info.state == Ed3kDownloadInfo::State::Complete)
        return;
    e.hashesRead = true;
    const QByteArray raw = readBlob(hashesPathOf(e));   // checked by the engine (onDownloadOpen)
    const auto bytes = spanOf(raw);
    e.hashes.assign(bytes.begin(), bytes.end());
}

void Ed3kDownloads::writeHashes(const Entry& e)
{
    if (e.have.size() < 2)
        return;
    writeBlobLater(hashesPathOf(e), std::span{e.hashes});
}

void Ed3kDownloads::removeState(const Entry& e)
{
    for (const QString& path : {metPathOf(e), hashesPathOf(e)}) {
        forgetBlobWrites(path);   // a queued save lands after the remove otherwise
        QFile::remove(path);
    }
}

bool Ed3kDownloads::lacksHashes(const Entry& e) const
{
    if (e.info.state != Ed3kDownloadInfo::State::Downloading || e.have.size() < 2 || e.web.fetch)
        return false;
    const Download* d = downloadOf(e.info.root);
    return d && !d->hashes && d->outstanding.empty() && !d->copying && !d->sourceHave.empty();
}

QString Ed3kDownloads::partPathOf(const ffi::Root& root, const QString& destDir) const
{
    return QDir(tempDirForDest(m_tempDirs, destDir)).filePath(hexOf(root.bytes) + QStringLiteral(".ed3k.part"));
}

QString Ed3kDownloads::destDirOf(const Ed3kDownloadInfo& info) const
{
    if (!info.targetPath.isEmpty())
        return QFileInfo(info.targetPath).absolutePath();
    const QString dir = info.category > 0 && m_categoryDir ? m_categoryDir(info.category) : QString();
    return dir.isEmpty() ? m_incomingDir : dir;
}

QString Ed3kDownloads::freePath(const QString& path)
{
    if (!QFileInfo::exists(path))
        return path;
    const QFileInfo fi(path);
    const QString base = fi.completeBaseName();
    const QString suffix = fi.suffix().isEmpty() ? QString() : QStringLiteral(".") + fi.suffix();
    for (int i = 1; i < 10000; ++i) {
        const QString candidate = fi.dir().filePath(QStringLiteral("%1 (%2)%3").arg(base).arg(i).arg(suffix));
        if (!QFileInfo::exists(candidate))
            return candidate;
    }
    return path;
}

bool Ed3kDownloads::isSharedDuplicate(const Entry& e) const
{
    return e.info.owner == kOwner && e.info.state != Ed3kDownloadInfo::State::Complete
        && sharedElsewhere(e.info.root);
}

void Ed3kDownloads::dropSharedDuplicate(const ffi::Root& root)
{
    if (const Entry* e = entryOf(root))
        logInfo(QStringLiteral("download of \"%1\" dropped: the file is shared already").arg(e->info.name));
    (void)cancel(root);
    if (m_cancelled.remove(root))   // not the user's cancel
        m_cancelled.save();
}

void Ed3kDownloads::setFocus(Entry& e, std::uint64_t at, std::uint64_t length, bool player)
{
    const bool moved = e.focus != at || e.focusUntil.hasExpired();
    // a seek, not the player reading on
    const bool jump = player && (!e.focus || at < *e.focus || at > *e.focus + 4 * kBlock);
    e.focus = at;
    e.focusLength = length;
    e.focusPlayer = player;
    e.focusUntil.setRemainingTime(PartFile::kStreamFocusMs);
    if (player)
        probeMediaRate(e);
    if (!moved)
        return;
    if (jump)
        logDebug([&]() -> QString { return QStringLiteral("play: \"%1\" jumps to %2").arg(e.info.name, QString::number(at)); });
    const ffi::Root root = e.info.root;
    if (auto* engine = m_session.engine())
        (void)engine->downloadFocus(m_session.now(), root, at);
    requestBlocks(root);
}

void Ed3kDownloads::probeMediaRate(Entry& e)
{
    constexpr int kTries = 5;
    if (e.mediaRate != 0 || e.mediaReading || e.mediaTries >= kTries || !e.mediaRetry.hasExpired()
        || !thePrefs.ed3kPlayFewRanges() || e.info.partPath.isEmpty() || e.have.empty() || !e.have.front())
        return;
    ++e.mediaTries;
    e.mediaReading = true;
    e.mediaRetry.setRemainingTime(5000);
    const ffi::Root root = e.info.root;
    const QString path = e.info.partPath;
    const std::uint64_t size = e.info.size;
    QPointer<Ed3kDownloads> self(this);
    // a header read (kMediaReadBudget at most), off the main thread: the temp dir may be a NAS
    QThreadPool::globalInstance()->start([self, root, path, size] {
        MediaInfo mi;
        std::uint64_t rate = 0;
        if (extractSharedMediaInfo(path, mi) && std::isfinite(mi.lengthSec) && mi.lengthSec >= 1.0)
            rate = std::uint64_t(double(size) / mi.lengthSec);
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, root, rate] {
                if (!self)
                    return;
                Entry* e = self->entryOf(root);
                if (!e)
                    return;
                e->mediaReading = false;
                e->mediaRate = rate;
                if (rate != 0)
                    self->logDebug(QStringLiteral("play: \"%1\" media rate %2 KiB/s").arg(e->info.name, QString::number(rate / 1024)));
            },
            Qt::QueuedConnection);
    });
}

void Ed3kDownloads::relocatePartFile(Entry& entry, const QString& from, const QString& to, const QString& target)
{
    const ffi::Root root = entry.info.root;
    Entry* e = &entry;
    if (!QFile::exists(from)) {   // nothing written yet
        relocated(*e, from, to, target);
        return;
    }
    e->moveProgress = std::make_shared<std::atomic<int>>(0);
    relocateInBackground(from, to, e->info.done, [this, root, from, to, target](const QString& error) {
        Entry* e = entryOf(root);
        if (!e)
            return;
        e->moving = false;
        e->moveProgress.reset();
        e->info.movePermille = -1;
        if (!error.isEmpty()) {
            logWarning(QStringLiteral("cannot move \"%1\": %2").arg(e->info.name, error));
            markChanged(e);
            if (std::exchange(e->resumeAfterMove, false))
                resume(root);   // on where it was
            return;
        }
        relocated(*e, from, to, target);
    }, e->moveProgress);
}

} // namespace eMule::ed3k
