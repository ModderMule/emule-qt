/// @file Ed3kMediaFiles.cpp
/// @brief Large members fetched for the media server onto disk — implementation.

#include "Ed3kMediaFiles.h"

#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"

#include "net/GuardedNetworkAccessManager.h"
#include "utils/HashReads.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QThreadPool>

#include <algorithm>
#include <limits>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

const QString kOwner = QStringLiteral("media-files");
const QString kDir = QStringLiteral("media-files");
const QString kPart = QStringLiteral(".part");
const QString kHashes = QStringLiteral(".hashes");
const QString kGot = QStringLiteral(".got");
/// `.got`: magic, size (8, big endian), then one bit per block (LSB first)
constexpr QByteArrayView kGotMagic = "ed3kgot1";
constexpr qsizetype kGotHead = 16;
/// `.got` of an HTTP read: magic, size (8), bytes on disk (8, big endian), then the URL (UTF-8)
constexpr QByteArrayView kGotHttpMagic = "ed3khttp";
constexpr qsizetype kGotHttpHead = 24;
/// hash blob: magic(4) version(1) size(8, big endian) root(32), then the block values
constexpr qsizetype kBlobHead = 45;
/// an HTTP body held back while this much of it waits for the disk
constexpr std::uint64_t kHttpQueueMax = 32ULL << 20;
constexpr qint64 kHttpBuffer = 4LL << 20;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

/// Size and root a hash blob names; nullopt: too short.
std::optional<std::pair<std::uint64_t, ffi::Root>> blobNames(std::span<const std::byte> blob)
{
    if (qsizetype(blob.size()) < kBlobHead)
        return std::nullopt;
    std::uint64_t size = 0;
    for (int i = 5; i < 13; ++i)
        size = (size << 8) | std::uint64_t(std::to_integer<std::uint8_t>(blob[std::size_t(i)]));
    ffi::Root root;
    for (std::size_t i = 0; i < 32; ++i)
        root.bytes[i] = std::to_integer<std::uint8_t>(blob[13 + i]);
    return std::pair{size, root};
}

bool blobFits(std::span<const std::byte> blob, const ffi::Root& root, std::uint64_t size)
{
    const auto names = blobNames(blob);
    return names && names->first == size && names->second == root;
}

QByteArray gotFile(std::uint64_t size, const std::vector<bool>& done)
{
    QByteArray out(kGotHead + qsizetype((done.size() + 7) / 8), '\0');
    std::copy(kGotMagic.begin(), kGotMagic.end(), out.begin());
    for (int i = 0; i < 8; ++i)
        out[8 + i] = char((size >> (56 - 8 * i)) & 0xFF);
    for (std::size_t i = 0; i < done.size(); ++i)
        if (done[i])
            out[kGotHead + qsizetype(i / 8)] = char(out[kGotHead + qsizetype(i / 8)] | (1 << (i % 8)));
    return out;
}

/// The size and written blocks a `.got` names; nullopt: not one.
std::optional<std::pair<std::uint64_t, std::vector<bool>>> readGot(const QByteArray& file, std::uint64_t block)
{
    if (file.size() < kGotHead || QByteArrayView(file).first(8) != kGotMagic)
        return std::nullopt;
    std::uint64_t size = 0;
    for (int i = 8; i < 16; ++i)
        size = (size << 8) | std::uint8_t(file[i]);
    const std::uint64_t blocks = (size + block - 1) / block;
    if (size == 0 || std::uint64_t(file.size() - kGotHead) != (blocks + 7) / 8)
        return std::nullopt;
    std::vector<bool> done(std::size_t(blocks), false);
    for (std::size_t i = 0; i < done.size(); ++i)
        done[i] = (std::uint8_t(file[kGotHead + qsizetype(i / 8)]) >> (i % 8)) & 1;
    return std::pair{size, std::move(done)};
}

QByteArray gotHttpFile(std::uint64_t size, std::uint64_t at, const QUrl& url)
{
    QByteArray out(kGotHttpHead, '\0');
    std::copy(kGotHttpMagic.begin(), kGotHttpMagic.end(), out.begin());
    for (int i = 0; i < 8; ++i) {
        out[8 + i] = char((size >> (56 - 8 * i)) & 0xFF);
        out[16 + i] = char((at >> (56 - 8 * i)) & 0xFF);
    }
    return out + url.toEncoded();
}

struct GotHttp {
    std::uint64_t size = 0;
    std::uint64_t at = 0;
    QUrl url;
};

/// The size, bytes on disk and URL an HTTP `.got` names; nullopt: not one.
std::optional<GotHttp> readGotHttp(const QByteArray& file)
{
    if (file.size() <= kGotHttpHead || QByteArrayView(file).first(8) != kGotHttpMagic)
        return std::nullopt;
    GotHttp g;
    for (int i = 0; i < 8; ++i) {
        g.size = (g.size << 8) | std::uint8_t(file[8 + i]);
        g.at = (g.at << 8) | std::uint8_t(file[16 + i]);
    }
    g.url = QUrl::fromEncoded(file.mid(kGotHttpHead), QUrl::StrictMode);
    const bool http = g.url.scheme() == QLatin1String("http") || g.url.scheme() == QLatin1String("https");
    if (g.size == 0 || g.at > g.size || !g.url.isValid() || !http)
        return std::nullopt;
    return g;
}

QByteArray rawOf(const ffi::Root& root)
{
    return {reinterpret_cast<const char*>(root.bytes.data()), 32};
}

} // namespace

Ed3kMediaFiles::Ed3kMediaFiles(Ed3kSession& session, const QString& configDir, QObject* parent)
    : Ed3kJoinBase(session, configDir, QStringLiteral("media files"), parent)
    , m_dir(joinDir(kDir))
{
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kMediaFiles::onTick);
    if (m_session.isRunning())
        start();
}

Ed3kMediaFiles::~Ed3kMediaFiles()
{
    m_cancel->store(true);
    if (m_started)
        stop();
}

void Ed3kMediaFiles::start()
{
    if (m_started)
        return;
    beginStart();
    if (!m_loaded) {
        loadFolder();
        m_loaded = true;
    }
    for (const auto& [root, f] : m_files)
        shareFile(root, f);
    // the fetches of the last run go on (part files kept)
    std::vector<ffi::Root> roots;
    for (const auto& [root, f] : m_fetching)
        if (f.gaveUpMs == 0)
            roots.push_back(root);
    for (const ffi::Root& root : roots) {
        Fetching& f = m_fetching[root];
        f.blockMs = nowMs();
        if (f.written == f.got.size() || (!f.http.isEmpty() && f.httpAt == f.size))
            complete(root);
        else if (!f.http.isEmpty())
            startHttp(root, f);
        else
            (void)openFetch(root, f);
    }
    m_tick.start();
}

void Ed3kMediaFiles::stop()
{
    if (!m_started)
        return;
    m_tick.stop();
    // the part files stay: their progress saved, the fetch goes on at the next start
    for (auto& [root, f] : m_fetching) {
        f.open = false;
        if (f.reply) {
            // was: HTTP bytes are checked only whole: read again from 0 (ToDo in the header)
            // now: how far it got is kept, the read goes on there (hashed whole at the end)
            QNetworkReply* r = f.reply;
            f.reply = nullptr;
            r->disconnect(this);
            r->abort();
            r->deleteLater();
        }
        saveProgress(root, f);
    }
    closeAll();
    for (const auto& [root, f] : m_fetching)
        m_writer.flush(pathOf(root, kGot));
}

void Ed3kMediaFiles::setMax(std::uint64_t bytes)
{
    m_max = std::max<std::uint64_t>(bytes, 1);
    evict(0);
}

void Ed3kMediaFiles::setTimes(qint64 stallMs, qint64 restMs)
{
    m_stallMs = std::max<qint64>(stallMs, 1);
    m_restMs = std::max<qint64>(restMs, 0);
    m_tick.setInterval(int(std::clamp<qint64>(m_stallMs / 4, 10, kTickMs)));
}

Ed3kMediaFiles::Fetch Ed3kMediaFiles::fetch(const ffi::Root& root, std::uint64_t size, const QUrl& http, bool seed)
{
    if (const auto f = m_files.find(root); f != m_files.end() && f->second.size == size)
        return Fetch::Held;
    if (const auto it = m_fetching.find(root); it != m_fetching.end()) {
        Fetching& f = it->second;
        if (f.size != size)
            return Fetch::Failed;   // another size of a root: refused while this one runs
        f.seed = f.seed || seed;   // a part file of the last run, asked by its seed again
        if (f.gaveUpMs == 0)
            return Fetch::Fetching;
        if (nowMs() - f.gaveUpMs < m_restMs)
            return Fetch::GaveUp;
        if (!m_started || !m_session.engine())
            return Fetch::Failed;
        if (!seed && !f.seed && activeFetches() >= kMaxFetches)
            return Fetch::Busy;
        // rested: tried again from where it stopped
        f.gaveUpMs = 0;
        f.retries = 0;
        f.blockMs = nowMs();
        f.seed = f.seed || seed;
        if (f.http.isEmpty() && !http.isEmpty()) {
            // a failed HTTP read went over to ed3k (restart() drops the URL): the URL asked now is tried again first
            m_writer.remove(pathOf(root, kPart));
            m_writer.remove(pathOf(root, kGot));
            f.got.assign(f.got.size(), false);
            f.done = f.got;
            f.written = 0;
            f.resumed = false;
            f.http = http;
            f.httpAt = 0;
            f.httpResumed = false;
            startHttp(root, f);
            logDebug([&]() -> QString { return QStringLiteral("fetching %1 to disk again over HTTP after a rest").arg(base32(root.bytes)); });
            return Fetch::Started;
        }
        if (!openFetch(root, f))
            return Fetch::Failed;
        logDebug([&]() -> QString { return QStringLiteral("fetching %1 to disk again after a rest").arg(base32(root.bytes)); });
        return Fetch::Started;
    }
    if (!m_started || !m_session.engine() || size == 0)
        return Fetch::Failed;
    if (!seed && size > m_max)
        return Fetch::TooLarge;   // a seed is pinned: not bound by cacheMB
    if (!seed && activeFetches() >= kMaxFetches)
        return Fetch::Busy;
    if (!seed)
        evict(size);
    Fetching f;
    f.size = size;
    f.member = m_nextMember++;
    f.got.assign(std::size_t((size + kBlock - 1) / kBlock), false);
    f.done = f.got;
    f.seed = seed;
    f.http = http;
    f.blockMs = nowMs();
    auto& placed = m_fetching.emplace(root, std::move(f)).first->second;
    // strays of a run that ended badly
    QFile::remove(pathOf(root, kPart));
    QFile::remove(pathOf(root, kGot));
    if (!placed.http.isEmpty()) {
        startHttp(root, placed);
    } else if (!openFetch(root, placed)) {
        m_fetching.erase(root);
        return Fetch::Failed;
    }
    logDebug([&]() -> QString {
        return QStringLiteral("fetching %1 (%2 B) to disk for the media server%3").arg(base32(root.bytes)).arg(size).arg(http.isEmpty() ? QString() : QStringLiteral(" over HTTP first"));
    });
    pumpSession();
    return Fetch::Started;
}

bool Ed3kMediaFiles::canFetch() const
{
    return m_started && m_session.engine();
}

std::optional<int> Ed3kMediaFiles::progress(const ffi::Root& root) const
{
    const auto it = m_fetching.find(root);
    if (it == m_fetching.end() || it->second.got.empty())
        return std::nullopt;
    const Fetching& f = it->second;
    if (f.reply)
        return int(std::min<std::uint64_t>(f.httpAt * 100 / f.size, 99));
    return int(f.written * 100 / f.got.size());
}

QString Ed3kMediaFiles::held(const ffi::Root& root, std::uint64_t size) const
{
    const auto it = m_files.find(root);
    return it == m_files.end() || it->second.size != size ? QString() : pathOf(root);
}

void Ed3kMediaFiles::touch(const ffi::Root& root)
{
    if (const auto it = m_files.find(root); it != m_files.end())
        it->second.usedMs = nowMs();
}

void Ed3kMediaFiles::setPinned(std::set<ffi::Root> roots)
{
    m_pinned = std::move(roots);
    evict(0);
}

void Ed3kMediaFiles::setOffer(const ffi::Root& root, const QString& url, const QString& hashesUrl)
{
    // the same again (the seeds' tick): told already, shareFile() tells it to a new engine
    if (const auto it = m_offers.find(root); it == m_offers.end() ? url.isEmpty() : it->second.url == url && it->second.hashes == hashesUrl)
        return;
    if (url.isEmpty())
        m_offers.erase(root);
    else
        m_offers[root] = Offer{url, hashesUrl};
    if (isShared(root))
        offer(root);
}

int Ed3kMediaFiles::openFetches() const
{
    return int(std::ranges::count_if(m_fetching, [](const auto& kv) { return kv.second.open; }));
}

// ---------------------------------------------------------------------------
// Protected
// ---------------------------------------------------------------------------

std::vector<std::uint64_t> Ed3kMediaFiles::wantedBlocks(const Download& d) const
{
    const Fetching* f = fetchingOf(d.member);
    if (!f || f->failed || f->reply)
        return {};
    // in file order: a player asks from the start
    std::vector<std::uint64_t> wanted;
    for (std::size_t i = 0; i < f->got.size(); ++i)
        if (!f->got[i])
            wanted.push_back(std::uint64_t(i) * kBlock);
    return wanted;
}

bool Ed3kMediaFiles::writesBehind(const Download& d) const
{
    ffi::Root root;
    return fetchingOf(d.member, &root) && m_writer.queuedBytes(pathOf(root, kPart)) >= kHttpQueueMax;
}

void Ed3kMediaFiles::onFileBlock(const Download& d, const ffi::event::Block& b)
{
    Q_UNUSED(d)
    const auto it = m_fetching.find(b.root);
    if (it == m_fetching.end() || it->second.failed || it->second.reply)
        return;
    Fetching& f = it->second;
    const std::size_t index = std::size_t(b.offset / kBlock);
    if (b.offset % kBlock != 0 || index >= f.got.size() || f.got[index])
        return;
    f.got[index] = true;
    f.blockMs = nowMs();
    f.retries = 0;
    // verified by the core against the root (Block): written as it came
    const ffi::Root root = b.root;
    QByteArray data(reinterpret_cast<const char*>(b.data.data()), qsizetype(b.data.size()));
    m_writer.write(pathOf(root, kPart), b.offset, std::move(data), [this, root, index](const QString& error) {
        const auto again = m_fetching.find(root);
        if (again == m_fetching.end() || again->second.failed)
            return;
        if (!error.isEmpty()) {
            abandon(root, error);
            return;
        }
        Fetching& g = again->second;
        if (index < g.done.size() && !g.done[index]) {
            g.done[index] = true;
            g.dirty = true;
            if (++g.written == g.got.size())
                complete(root);
        }
    });
}

void Ed3kMediaFiles::onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data)
{
    // nothing is fetched into memory here
    Q_UNUSED(owner) Q_UNUSED(member) Q_UNUSED(root) Q_UNUSED(data)
}

void Ed3kMediaFiles::onDownloadHashes(const Download& d, const ffi::Bytes& blob)
{
    ffi::Root root;
    if (!fetchingOf(d.member, &root))
        return;
    Fetching& f = m_fetching[root];
    if (!blobFits(blob, root, f.size) || f.hashes == blob)
        return;
    f.hashes = blob;
    // kept with the part file: a fetch that goes on after a restart has them at once
    m_writer.write(pathOf(root, kHashes), 0, QByteArray(reinterpret_cast<const char*>(blob.data()), qsizetype(blob.size())), [](const QString&) {});
}

std::optional<Ed3kJoinBase::FileRead> Ed3kMediaFiles::sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const
{
    for (const auto& [root, f] : m_files)
        if (f.member == s.member && offset < f.size && len <= f.size - offset)
            return FileRead{pathOf(root), offset, len, qint64(f.size), -1};
    return std::nullopt;
}

bool Ed3kMediaFiles::readHashes(const ffi::Root& root, const HashesDone& done)
{
    const auto it = m_files.find(root);
    if (it == m_files.end() || it->second.hashes.empty())
        return false;
    done(std::span<const std::byte>(it->second.hashes));
    return true;
}

bool Ed3kMediaFiles::hasOwner(const QString& owner) const
{
    Q_UNUSED(owner)
    return false;
}

void Ed3kMediaFiles::saveOwner(const QString& owner)
{
    Q_UNUSED(owner)
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

QString Ed3kMediaFiles::pathOf(const ffi::Root& root, const QString& suffix) const
{
    return QDir(m_dir).filePath(base32(root.bytes) + suffix);
}

const Ed3kMediaFiles::Fetching* Ed3kMediaFiles::fetchingOf(int member, ffi::Root* root) const
{
    for (const auto& [r, f] : m_fetching)
        if (f.member == member) {
            if (root)
                *root = r;
            return &f;
        }
    return nullptr;
}

bool Ed3kMediaFiles::openFetch(const ffi::Root& root, Fetching& f)
{
    if (f.open) {
        stopDownload(root);
        f.open = false;
    }
    // blocks queued but not written when it stopped are asked again
    f.got = f.done;
    if (!openDownload(root, f.size, kOwner, f.member))
        return false;
    f.open = true;
    pumpSession();
    return true;
}

void Ed3kMediaFiles::complete(const ffi::Root& root)
{
    Fetching& f = m_fetching[root];
    if (f.verifying)
        return;
    if (f.open) {
        stopDownload(root);
        f.open = false;
    }
    // blocks of an earlier run (a disk may have lost them), an HTTP body, or no block values
    // (a file of one block): the part file hashed whole before it counts
    if (f.resumed || !f.http.isEmpty() || !blobFits(f.hashes, root, f.size)) {
        f.verifying = true;
        verifyWhole(root, [this, root](std::optional<ffi::Bytes> blob) {
            const auto it = m_fetching.find(root);
            if (it == m_fetching.end())
                return;
            it->second.verifying = false;
            if (!blob && it->second.httpResumed && !it->second.http.isEmpty()) {
                // the bytes of the earlier run, not the source, may be wrong: once more from 0
                Fetching& g = it->second;
                logWarning(QStringLiteral("resumed HTTP read of %1 does not give the root: read again from the start").arg(base32(root.bytes)));
                g.httpResumed = false;
                g.httpAt = 0;
                g.written = 0;
                g.dirty = true;
                if (m_started)
                    startHttp(root, g);
                return;
            }
            if (!blob) {
                if (!it->second.http.isEmpty() && it->second.written == 0)
                    httpFailed(root, QStringLiteral("not the file of this root"));
                else
                    restart(root, QStringLiteral("the bytes kept are not the file"));
                return;
            }
            land(root, std::move(*blob));
        });
        return;
    }
    land(root, f.hashes);
}

void Ed3kMediaFiles::land(const ffi::Root& root, ffi::Bytes hashes)
{
    const QString part = pathOf(root, kPart);
    m_writer.write(pathOf(root, kHashes), 0, QByteArray(reinterpret_cast<const char*>(hashes.data()), qsizetype(hashes.size())),
                   [](const QString&) {});
    m_writer.remove(pathOf(root, kGot));
    auto then = [this, root, part, hashes = std::move(hashes)](const QString& error) mutable {
        const auto it = m_fetching.find(root);
        if (it == m_fetching.end())
            return;
        if (!error.isEmpty()) {
            abandon(root, error);
            return;
        }
        const QString path = pathOf(root);
        QFile::remove(path);
        if (!QFile::rename(part, path)) {
            abandon(root, QStringLiteral("cannot rename the part file"));
            return;
        }
        File file{it->second.size, nowMs(), it->second.member, std::move(hashes)};
        m_fetching.erase(it);
        logDebug([&]() -> QString { return QStringLiteral("%1 is on disk for the media server").arg(base32(root.bytes)); });
        shareFile(root, file);
        m_files.emplace(root, std::move(file));
        evict(0);
        emit fileReady(rawOf(root));
    };
    // the part file closed and the hash blob written (one writer: in order)
    if (!m_writer.whenWritten(pathOf(root, kHashes), then))
        then({});
}

void Ed3kMediaFiles::abandon(const ffi::Root& root, const QString& why)
{
    const auto it = m_fetching.find(root);
    if (it == m_fetching.end())
        return;
    it->second.failed = true;
    logWarning(QStringLiteral("media server fetch of %1 to disk ended: %2").arg(base32(root.bytes), why));
    if (QNetworkReply* r = it->second.reply) {
        r->disconnect(this);
        r->abort();
        r->deleteLater();
    }
    if (it->second.open)
        stopDownload(root);
    m_writer.remove(pathOf(root, kPart));
    m_writer.remove(pathOf(root, kHashes));
    m_writer.remove(pathOf(root, kGot));
    m_fetching.erase(root);
    emit fileFailed(rawOf(root));
}

void Ed3kMediaFiles::restart(const ffi::Root& root, const QString& why)
{
    const auto it = m_fetching.find(root);
    if (it == m_fetching.end())
        return;
    Fetching& f = it->second;
    logWarning(QStringLiteral("media server fetch of %1 to disk starts again: %2").arg(base32(root.bytes), why));
    if (f.open) {
        stopDownload(root);
        f.open = false;
    }
    m_writer.remove(pathOf(root, kPart));
    m_writer.remove(pathOf(root, kGot));
    f.got.assign(f.got.size(), false);
    f.done = f.got;
    f.written = 0;
    f.resumed = false;
    f.dirty = false;
    f.http = QUrl();   // over ed3k now
    f.httpAt = 0;
    f.httpRange = false;
    f.httpResumed = false;
    f.blockMs = nowMs();
    if (m_started && !openFetch(root, f))
        abandon(root, QStringLiteral("the download was refused"));
}

void Ed3kMediaFiles::giveUp(const ffi::Root& root)
{
    Fetching& f = m_fetching[root];
    logWarning(QStringLiteral("media server fetch of %1 to disk given up: no block in %2 min after %3 retries")
                   .arg(base32(root.bytes))
                   .arg(double(m_stallMs) / 60000.0, 0, 'g', 3)
                   .arg(f.retries));
    if (f.open) {
        stopDownload(root);
        f.open = false;
    }
    f.got = f.done;
    f.gaveUpMs = nowMs();
    saveProgress(root, f);
    emit fileFailed(rawOf(root));
}

void Ed3kMediaFiles::shareFile(const ffi::Root& root, const File& f)
{
    if (!m_started)
        return;
    // served to peers like a site member kept (name.md §6.4): no records published
    (void)shareMember(ffi::SharedFile{root, f.size, std::string(), std::nullopt, std::nullopt, ffi::Have::complete(), f.hashes},
                      kOwner, f.member);
    offer(root);
}

void Ed3kMediaFiles::offer(const ffi::Root& root)
{
    auto* e = m_session.engine();
    if (!e || !isShared(root))
        return;
    const auto it = m_offers.find(root);
    if (it == m_offers.end()) {
        (void)ed3k_http_offer(e->raw(), root.bytes.data(), nullptr, 0);
        return;
    }
    // a site daemon's URL is never published in Kad (no Store.http, no SOURCE record naming it):
    // handed out in FileStatus to peers fetching from this node only (http-source.md §2.1)
    const QByteArray url = it->second.url.toUtf8();
    const QByteArray hashes = it->second.hashes.toUtf8();
    const ed3k_http_source src{ffi::detail::bytes(std::string_view(url.constData(), std::size_t(url.size()))), 0, 0, 0,
                               ffi::detail::bytes(std::string_view(hashes.constData(), std::size_t(hashes.size()))), ed3k_bytes{nullptr, 0}};
    if (const int code = ed3k_http_offer(e->raw(), root.bytes.data(), &src, 1); code != 0)
        logDebug([&]() -> QString { return QStringLiteral("HTTP source of %1 not handed out (%2)").arg(base32(root.bytes)).arg(code); });
}

void Ed3kMediaFiles::loadFolder()
{
    QDir dir(m_dir);
    if (!dir.exists())
        return;
    const auto infos = dir.entryInfoList(QDir::Files);
    const auto rootOfName = [](const QString& name) -> std::optional<ffi::Root> {
        const auto raw = fromBase32(name);
        if (!raw || raw->size() != 32)
            return std::nullopt;
        ffi::Root root;
        std::copy_n(reinterpret_cast<const std::uint8_t*>(raw->constData()), 32, root.bytes.begin());
        return root;
    };
    const auto readAll = [](const QString& path) {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    };
    for (const QFileInfo& info : infos) {
        const QString name = info.fileName();
        if (name.endsWith(kHashes) || name.endsWith(kGot))
            continue;
        if (name.endsWith(kPart)) {
            // a fetch of the last run: goes on with the blocks its `.got` names
            const auto root = rootOfName(name.chopped(kPart.size()));
            const QByteArray gotRaw = root ? readAll(pathOf(*root, kGot)) : QByteArray();
            if (const auto g = readGotHttp(gotRaw); g && std::uint64_t(info.size()) <= g->size) {
                // an HTTP read of the last run: goes on at the bytes on disk
                Fetching f;
                f.size = g->size;
                f.member = m_nextMember++;
                f.got.assign(std::size_t((g->size + kBlock - 1) / kBlock), false);
                f.done = f.got;
                f.http = g->url;
                f.httpAt = std::min(g->at, std::uint64_t(info.size()));
                f.httpResumed = f.httpAt > 0;
                logDebug([&]() -> QString { return QStringLiteral("%1: HTTP read goes on at %2 of %3 B").arg(base32(root->bytes)).arg(f.httpAt).arg(f.size); });
                m_fetching.emplace(*root, std::move(f));
                continue;
            }
            const auto got = root ? readGot(gotRaw, kBlock) : std::nullopt;
            if (!root || !got || std::uint64_t(info.size()) > got->first) {
                QFile::remove(info.filePath());
                if (root)
                    QFile::remove(pathOf(*root, kGot));
                continue;
            }
            Fetching f;
            f.size = got->first;
            f.member = m_nextMember++;
            f.done = got->second;
            f.got = f.done;
            f.written = std::uint64_t(std::ranges::count(f.done, true));
            f.resumed = f.written > 0;
            const QByteArray blob = readAll(pathOf(*root, kHashes));
            const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(blob.constData()), std::size_t(blob.size()));
            if (blobFits(bytes, *root, f.size) && ffi::hashBody(bytes))
                f.hashes.assign(bytes.begin(), bytes.end());
            logDebug([&]() -> QString { return QStringLiteral("%1: %2 of %3 blocks kept from the last run").arg(base32(root->bytes)).arg(f.written).arg(f.got.size()); });
            m_fetching.emplace(*root, std::move(f));
            continue;
        }
        const auto root = rootOfName(name);
        const QString blobPath = dir.filePath(name + kHashes);
        if (!root || !QFileInfo::exists(blobPath)) {
            QFile::remove(info.filePath());
            QFile::remove(blobPath);
            continue;
        }
        const QByteArray blob = readAll(blobPath);
        const std::span<const std::byte> bytes(reinterpret_cast<const std::byte*>(blob.constData()), std::size_t(blob.size()));
        // the blob must name this file and lead to its root (the bytes were checked when written)
        if (!blobFits(bytes, *root, std::uint64_t(info.size())) || !ffi::hashBody(bytes)) {
            QFile::remove(info.filePath());
            QFile::remove(blobPath);
            continue;
        }
        m_files.emplace(*root, File{std::uint64_t(info.size()), info.lastModified().toMSecsSinceEpoch(), m_nextMember++, ffi::Bytes(bytes.begin(), bytes.end())});
    }
    // sidecars of neither a file nor a part file
    for (const QFileInfo& info : infos) {
        const QString name = info.fileName();
        for (const QString& suffix : {kHashes, kGot}) {
            if (!name.endsWith(suffix))
                continue;
            const QString base = info.filePath().chopped(suffix.size());
            const bool keep = suffix == kHashes ? (QFileInfo::exists(base) || QFileInfo::exists(base + kPart)) : QFileInfo::exists(base + kPart);
            if (!keep)
                QFile::remove(info.filePath());
        }
    }
    evict(0);
}

void Ed3kMediaFiles::saveProgress(const ffi::Root& root, Fetching& f)
{
    f.dirty = false;
    // after the block writes it lists (one writer, in order): never names a block not on disk
    const QByteArray got = f.http.isEmpty() ? gotFile(f.size, f.done) : gotHttpFile(f.size, f.httpAt, f.http);
    m_writer.write(pathOf(root, kGot), 0, got, [](const QString&) {});
}

void Ed3kMediaFiles::onTick()
{
    const qint64 now = nowMs();
    std::vector<ffi::Root> stalled;
    for (auto& [root, f] : m_fetching) {
        if (f.dirty)
            saveProgress(root, f);
        if (f.gaveUpMs == 0 && !f.verifying && now - f.blockMs >= m_stallMs)
            stalled.push_back(root);
    }
    for (const ffi::Root& root : stalled) {
        Fetching& f = m_fetching[root];
        if (f.reply) {
            httpFailed(root, QStringLiteral("no data"));
            continue;
        }
        if (f.retries >= m_retries) {
            giveUp(root);
            continue;
        }
        ++f.retries;
        f.blockMs = now;
        logDebug([&]() -> QString { return QStringLiteral("%1: no block for a while, retry %2 of %3").arg(base32(root.bytes)).arg(f.retries).arg(m_retries); });
        // opened anew: sources searched again
        if (!openFetch(root, f))
            giveUp(root);
    }
}

void Ed3kMediaFiles::startHttp(const ffi::Root& root, Fetching& f)
{
    if (!m_nam)
        m_nam = new GuardedNetworkAccessManager(this);
    QNetworkRequest req(f.http);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setRawHeader("Accept-Encoding", "identity");
    // bytes of an earlier run: the rest only (hashed whole at the end all the same)
    f.httpRange = f.httpAt > 0 && f.httpAt < f.size;
    if (f.httpRange)
        req.setRawHeader("Range", QByteArrayLiteral("bytes=") + QByteArray::number(qulonglong(f.httpAt)) + '-');
    else
        f.httpAt = 0;
    f.blockMs = nowMs();
    QNetworkReply* reply = m_nam->get(req);
    reply->setReadBufferSize(kHttpBuffer);
    f.reply = reply;
    connect(reply, &QNetworkReply::readyRead, this, [this, root] { onHttpData(root); });
    connect(reply, &QNetworkReply::finished, this, [this, root] { onHttpDone(root); });
}

void Ed3kMediaFiles::onHttpData(const ffi::Root& root)
{
    const auto it = m_fetching.find(root);
    if (it == m_fetching.end() || !it->second.reply)
        return;
    Fetching& f = it->second;
    QNetworkReply* reply = f.reply;
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (f.httpRange && status != 0) {
        f.httpRange = false;
        if (status == 200) {
            f.httpAt = 0;   // no ranges there: the whole body, over the bytes kept
        } else if (status == 206) {
            // "bytes <first>-<last>/<size>": must start where it was asked
            const QByteArray range = reply->rawHeader("Content-Range").trimmed();
            const QByteArray want = QByteArrayLiteral("bytes ") + QByteArray::number(qulonglong(f.httpAt)) + '-';
            if (!range.startsWith(want)) {
                httpFailed(root, QStringLiteral("range %1 not asked for").arg(QString::fromLatin1(range)));
                return;
            }
        }
    }
    if (status != 0 && status != 200 && status != 206) {
        httpFailed(root, QStringLiteral("HTTP %1").arg(status));
        return;
    }
    const QString part = pathOf(root, kPart);
    // the disk keeps up or the body waits in the socket (read buffer)
    while (reply->bytesAvailable() > 0 && m_writer.queuedBytes(part) < kHttpQueueMax) {
        QByteArray data = reply->read(1 << 20);
        if (data.isEmpty())
            break;
        if (f.httpAt + std::uint64_t(data.size()) > f.size) {
            httpFailed(root, QStringLiteral("longer than the file"));
            return;
        }
        const std::uint64_t at = f.httpAt;
        f.httpAt += std::uint64_t(data.size());
        f.blockMs = nowMs();
        f.dirty = true;   // how far it got: saved at the tick, after these bytes
        m_writer.write(part, at, std::move(data), [this, root](const QString& error) {
            const auto again = m_fetching.find(root);
            if (again == m_fetching.end() || !again->second.reply)
                return;
            if (!error.isEmpty())
                abandon(root, error);
            else if (again->second.reply->isFinished())
                onHttpDone(root);   // the rest, which waited for the disk
            else
                onHttpData(root);   // room again
        });
    }
}

void Ed3kMediaFiles::onHttpDone(const ffi::Root& root)
{
    const auto it = m_fetching.find(root);
    if (it == m_fetching.end() || !it->second.reply)
        return;
    QNetworkReply* reply = it->second.reply;
    if (reply->error() != QNetworkReply::NoError) {
        httpFailed(root, QStringLiteral("HTTP %1").arg(reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()));
        return;
    }
    onHttpData(root);
    // onHttpData may have failed it: restarted over ed3k or erased
    const auto again = m_fetching.find(root);
    if (again == m_fetching.end() || again->second.reply != reply)
        return;
    if (reply->bytesAvailable() > 0) {
        // the rest waits for the disk: a write queued calls here again
        // was: asked every 50 ms
        return;
    }
    Fetching& f = again->second;
    f.reply = nullptr;
    reply->deleteLater();
    if (f.httpAt != f.size) {
        httpFailed(root, QStringLiteral("%1 of %2 B").arg(f.httpAt).arg(f.size));
        return;
    }
    // hashed whole (complete() sees the URL): its root decides
    f.written = f.got.size();
    complete(root);
}

void Ed3kMediaFiles::httpFailed(const ffi::Root& root, const QString& why)
{
    const auto it = m_fetching.find(root);
    if (it == m_fetching.end())
        return;
    Fetching& f = it->second;
    logInfo(QStringLiteral("%1 not read over HTTP (%2): fetched over ed3k").arg(base32(root.bytes), why));
    if (QNetworkReply* r = f.reply) {
        f.reply = nullptr;
        r->disconnect(this);
        r->abort();
        r->deleteLater();
    }
    restart(root, QStringLiteral("HTTP failed"));
}

void Ed3kMediaFiles::verifyWhole(const ffi::Root& root, std::function<void(std::optional<ffi::Bytes>)> then)
{
    const QString part = pathOf(root, kPart);
    const std::uint64_t size = m_fetching[root].size;
    auto run = [this, root, part, size, then = std::move(then)](const QString& error) mutable {
        if (!error.isEmpty()) {
            then(std::nullopt);
            return;
        }
        QPointer<Ed3kMediaFiles> self(this);
        // a big file takes a while: never on the main thread
        HashReads::drivePool(part, HashReads::Use::Check)->start([self, cancel = m_cancel, root, part, size, then = std::move(then)]() mutable {
            std::optional<ffi::Bytes> blob;
            if (auto h = Ed3kJoinBase::hashFileBlob(part, *cancel); h && std::get<0>(*h) == root && std::get<1>(*h) == size)
                blob = std::move(std::get<2>(*h));
            if (cancel->load() || !self)
                return;
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, then = std::move(then), blob = std::move(blob)]() mutable {
                    if (self)
                        then(std::move(blob));
                },
                Qt::QueuedConnection);
        });
    };
    if (!m_writer.whenWritten(part, run))
        run({});
}

void Ed3kMediaFiles::evict(std::uint64_t room)
{
    while (bytesHeld() + room > m_max) {
        // the oldest used complete file not pinned, or a part file given up longer ago
        std::optional<ffi::Root> victim;
        qint64 oldest = std::numeric_limits<qint64>::max();
        for (const auto& [root, f] : m_files)
            if (!m_pinned.contains(root) && f.usedMs < oldest) {
                oldest = f.usedMs;
                victim = root;
            }
        bool part = false;
        for (const auto& [root, f] : m_fetching)
            if (f.gaveUpMs != 0 && !m_pinned.contains(root) && f.gaveUpMs < oldest) {
                oldest = f.gaveUpMs;
                victim = root;
                part = true;
            }
        if (!victim)
            return;
        const ffi::Root root = *victim;
        if (part) {
            m_writer.remove(pathOf(root, kPart));
            m_writer.remove(pathOf(root, kGot));
            m_writer.remove(pathOf(root, kHashes));
            m_fetching.erase(root);
            continue;
        }
        if (isShared(root))
            unshare(root);
        m_writer.remove(pathOf(root));
        m_writer.remove(pathOf(root, kHashes));
        m_files.erase(root);
    }
}

std::uint64_t Ed3kMediaFiles::bytesHeld() const
{
    // seeds (pinned, or fetched for one) are not counted: cacheMB bounds the cache alone
    std::uint64_t n = 0;
    for (const auto& [root, f] : m_files)
        if (!m_pinned.contains(root))
            n += f.size;
    for (const auto& [root, f] : m_fetching)
        if (!f.seed && !m_pinned.contains(root))
            n += f.size;
    return n;
}

int Ed3kMediaFiles::activeFetches() const
{
    return int(std::ranges::count_if(m_fetching, [](const auto& kv) { return kv.second.gaveUpMs == 0 && !kv.second.seed; }));
}

} // namespace eMule::ed3k
