#include "BtSession.h"

#include "add/BtAddSource.h"
#include "session/BtJoinDiskIo.h"
#include "session/BtListenSockets.h"
#include "session/BtLocateFiles.h"
#include "session/BtRoots.h"
#include "session/BtPeerGate.h"
#include "session/BtSettingsMap.h"
#include "session/BtUploadGuard.h"
#include "session/BtStorageCheck.h"
#include "torrent/BtTorrentView.h"
#include "app/AppContext.h"
#include "files/PartFile.h"
#include "stats/NetworkCounters.h"
#include "stats/Statistics.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/CounterRate.h"
#include "utils/FileRelocate.h"
#include "utils/HashReads.h"
#include "utils/MassRename.h"
#include "utils/OtherFunctions.h"
#include "utils/Log.h"
#include "utils/ShareRatio.h"
#include "utils/ArgStr.h"

#include <libtorrent/alert_types.hpp>
#include <libtorrent/announce_entry.hpp>
#include <libtorrent/bdecode.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/extensions.hpp>
#include <libtorrent/extensions/i2p_pex.hpp>
#include <libtorrent/extensions/smart_ban.hpp>
#include <libtorrent/extensions/ut_metadata.hpp>
#include <libtorrent/extensions/ut_pex.hpp>
#include <libtorrent/i2p_stream.hpp>
#include <libtorrent/ip_filter.hpp>
#include <libtorrent/kademlia/dht_state.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/session_stats.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/write_resume_data.hpp>

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QNetworkInterface>
#include <QPointer>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QSet>
#include <QTcpServer>
#include <QThreadPool>
#include <QUdpSocket>

#include <algorithm>
#include <QTimer>

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <thread>

namespace lt = libtorrent;

namespace eMule::bt {

namespace {

/// A port free for TCP and UDP alike; 0: none found. libtorrent's port 0 takes an
/// ephemeral TCP port and binds uTP to the same number, which fails inside a UDP-only
/// excluded range (Windows Hyper-V/WinNAT reserve those): no listen socket at all.
/// Random, not the OS's next port: it counts up, and a reserved stretch is 1000+ ports long.
/// IPv4 only: a dual-stack bind passes on Windows with the IPv4 port taken.
quint16 freeTcpUdpPort()
{
    for (int tries = 0; tries < 64; ++tries) {
        const auto port = static_cast<quint16>(QRandomGenerator::global()->bounded(49152, 65536));
        QUdpSocket udp;
        QTcpServer tcp;
        if (udp.bind(QHostAddress::AnyIPv4, port, QAbstractSocket::DontShareAddress) && tcp.listen(QHostAddress::AnyIPv4, port))
            return port;
    }
    return 0;
}

constexpr int kTickMs = 1000;
/// a torrent that only moved data: its totals every 30 min (and at stop). libtorrent
/// marks the totals changed each second a torrent is active, so every seed counted as
/// modified and re-saved with its info dict every 5 min (report 28)
constexpr int kCountersEveryTicks = 1800;
/// .i2p trackers SAM could not resolve yet: asked again every 2 min, for 1 h (#168)
constexpr int kI2pNameRetryTicks = 120;
constexpr int kHeldProbeTicks = 30;   // save folder back? looked for this often
constexpr int kI2pNameRetries = 30;
/// .i2p trackers announced before libtorrent's SAM session had its tunnels: asked again
/// this often, past libtorrent's backoff (7, 15, 27, 45, 95 s...)
constexpr int kI2pEndpointRetryTicks = 10;
/// stop() waits this long for resume data
constexpr qint64 kStopWaitMs = 5000;
/// waitForWrites(): reads may end on their own this long
constexpr qint64 kReadGraceMs = 2000;
/// and a line in the log this often
constexpr qint64 kWaitLogMs = 10'000;
/// Counter samples kept for demand(): the longest rate window plus a sample
constexpr qint64 kRateHistoryMs = 3000;
constexpr qint64 kRateWindowMs = 2000;
constexpr qint64 kRecentWindowMs = 500;
/// a detail query asks libtorrent again at most this often (the GUI polls each second)
constexpr qint64 kDetailAskMs = 500;
/// peers per piece of a download no swarm copy of which is complete (red parts of its bar)
constexpr qint64 kLackAskMs = 5000;
/// libtorrent reports "no limit" on max_connections as (1 << 24) - 1
constexpr int kLtNoLimit = (1 << 24) - 1;

const QString kSessionFile = QStringLiteral("session.dat");
/// in session.dat, ours: when (unix secs) the session that wrote it last had DHT nodes
constexpr const char* kDhtSeenKey = "eMuleQt-dht-seen";
/// SOCKS5 without a lookup and no DHT node yet: the saved ones are tried again this often
constexpr int kDhtRetryTicks = 60;
constexpr std::size_t kDhtRetryNodes = 100;
const QString kResumeDir = QStringLiteral("resume");
const QString kResumeSuffix = QStringLiteral(".fastresume");
/// per-torrent seed limits; speeds and peers are in the resume data
const QString kOptionsFile = QStringLiteral("torrent-options.json");
/// torrents the user resumed at their seed limit, with the global limits of that time
const QString kLimitOverrideFile = QStringLiteral("seed-limit-override.json");
/// download category per torrent: {id: index}, index 0 not stored
const QString kCategoriesFile = QStringLiteral("categories.json");
/// the ed3k:file links torrents were added with (torrent.md §4.1)
const QString kLinksFile = QStringLiteral("ed3k-links.json");
/// #224: torrent files used where they were found
const QString kLocatedFile = QStringLiteral("located-files.json");
/// a partial moved off the torrent's path while its file is linked
const QString kLocatedAside = QStringLiteral(".located-old");
/// magnets to stop once their metadata is in (BtAddSource::applyStopAfterMetadata)
const QString kStopsFile = QStringLiteral("stop-after-metadata.json");
const QString kRootWaitFile = QStringLiteral("own-folder-wait.json");
/// strict I2P only torrents: the clearnet trackers and web seeds set aside (BtSession::Impl::I2pOnly)
const QString kI2pOnlyFile = QStringLiteral("i2p-only.json");
const QString kI2pListWaitFile = QStringLiteral("i2p-list-wait.json");
/// magnets waiting for metadata before they get the default trackers (#302)
const QString kDefaultListWaitFile = QStringLiteral("default-trackers-wait.json");
/// what a strict I2P only torrent switches off: peers it would find in the clear. Not PEX:
/// i2p_pex is its way to more I2P peers; BtPeerGate holds ut_pex off instead
constexpr lt::torrent_flags_t kI2pOnlyOff = lt::torrent_flags::disable_dht | lt::torrent_flags::disable_lsd;
/// strict torrents of older runs had PEX off too: back on at resume
constexpr lt::torrent_flags_t kI2pOnlyOffOld = kI2pOnlyOff | lt::torrent_flags::disable_pex;

/// A torrent plugin of libtorrent as a session plugin: the explicit list of extensions.
struct TorrentPlugin final : lt::plugin {
    using Make = std::shared_ptr<lt::torrent_plugin> (*)(lt::torrent_handle const&, lt::client_data_t);
    explicit TorrentPlugin(Make m) : make(m) {}
    std::shared_ptr<lt::torrent_plugin> new_torrent(lt::torrent_handle const& h, lt::client_data_t data) override { return make(h, data); }
    Make make;
};

std::vector<std::shared_ptr<lt::plugin>> extensions(const BtSettings& s, const BtPeerGate& gate)
{
    std::vector<std::shared_ptr<lt::plugin>> out;
    if (s.pex) {
        out.push_back(gate.pexPlugin(&lt::create_ut_pex_plugin));
#if TORRENT_USE_I2P
        // I2P peers of I2P torrents only; the one peer source of i2pd and I2PSnark besides trackers
        out.push_back(std::make_shared<TorrentPlugin>(&lt::create_i2p_pex_plugin));
#endif
    }
    out.push_back(std::make_shared<TorrentPlugin>(&lt::create_ut_metadata_plugin));
    out.push_back(std::make_shared<TorrentPlugin>(&lt::create_smart_ban_plugin));
    return out;
}

/// A write still queued (writeLater, writeQueued) is read back.
QByteArray readAll(const QString& path)
{
    return BackgroundFileWriter::readFile(path).value_or(QByteArray());
}

/// A state file there but damaged: its .bak (a missing one was deleted on purpose)
QJsonDocument readJson(const QString& path)
{
    QJsonParseError err{};
    const QByteArray data = readAll(path);
    QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    if (err.error == QJsonParseError::NoError || !QFileInfo::exists(path))
        return doc;
    const QString bak = path + QStringLiteral(".bak");
    QJsonDocument old = QJsonDocument::fromJson(readAll(bak), &err);
    if (err.error != QJsonParseError::NoError)
        return doc;
    logWarning(QStringLiteral("BitTorrent: %1 damaged, read %2").arg(QFileInfo(path).fileName(), QFileInfo(bak).fileName()));
    return old;
}

/// lt::read_resume_data, but the saved "i2p" key wins: libtorrent sets the flag again for
/// any .i2p tracker, which turned "I2P and direct" into "I2P only" on every restart (#241)
lt::add_torrent_params readResume(const QByteArray& data, lt::error_code& ec)
{
    const lt::span<char const> buf(data.constData(), static_cast<std::ptrdiff_t>(data.size()));
    lt::add_torrent_params atp = lt::read_resume_data(buf, ec);
    if (ec)
        return atp;
    lt::error_code dec;
    const lt::bdecode_node rd = lt::bdecode(buf, dec);
    if (!dec && rd.type() == lt::bdecode_node::dict_t && rd.dict_find_int(lt::string_view("i2p"))) {
        if (rd.dict_find_int_value(lt::string_view("i2p"), 0) != 0)
            atp.flags |= lt::torrent_flags::i2p_torrent;
        else
            atp.flags &= ~lt::torrent_flags::i2p_torrent;
    }
    return atp;
}

/// readResume of a resume file, its .bak when the file is damaged (#264)
lt::add_torrent_params readResumeOrBak(const QString& path, lt::error_code& ec)
{
    lt::add_torrent_params atp = readResume(readAll(path), ec);
    if (!ec)
        return atp;
    const QString bak = path + QStringLiteral(".bak");
    if (!QFileInfo::exists(bak))
        return atp;
    lt::error_code bakEc;
    lt::add_torrent_params old = readResume(readAll(bak), bakEc);
    if (bakEc)
        return atp;
    logWarning(QStringLiteral("BitTorrent: resume data %1 damaged (%2), read its .bak")
                   .arg(QFileInfo(path).fileName(), QString::fromStdString(ec.message())));
    ec.clear();
    return old;
}

/// Synced, now: for the stop only, every other save is writeQueued.
bool writeAtomic(const QString& path, const std::vector<char>& data)
{
    BackgroundFileWriter::instance().discard(path);   // an older queued copy must not land after this
    BackgroundFileWriter::keepBak(path);   // #264: the torrent list had no second copy
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    if (f.write(data.data(), static_cast<qint64>(data.size())) != static_cast<qint64>(data.size())) {
        f.cancelWriting();
        return false;
    }
    return f.commit();
}

/// A small state file on the background writer: a commit on the main thread waits for the
/// disk (report 43). The writer logs a failed write.
void writeQueued(const QString& path, const QByteArray& json)
{
    BackgroundFileWriter::instance().write(path, json, &BackgroundFileWriter::saveFileKeepBak);
}

/// A set of torrent ids saved as a JSON array
QSet<QString> idSetOf(const QJsonDocument& doc)
{
    QSet<QString> out;
    for (const QJsonValue& v : doc.array())
        out.insert(v.toString());
    return out;
}

/// writeQueued as a JSON array; empty = the file (and its .bak) removed
void writeIdSet(const QString& path, const QSet<QString>& ids)
{
    if (ids.isEmpty()) {
        BackgroundFileWriter::instance().removeWithBak(path);
        return;
    }
    QJsonArray arr;
    for (const QString& id : ids)
        arr.append(id);
    writeQueued(path, QJsonDocument(arr).toJson(QJsonDocument::Compact));
}

/// Off the main thread: a commit syncs, seconds on a busy disk (report 23); the encode
/// too, seconds of CPU for big seeds with many peers (report 28)
void writeLater(const QString& path, lt::add_torrent_params params)
{
    bt::trimUnfinishedCheck(params);
    auto p = std::make_shared<const lt::add_torrent_params>(std::move(params));
    BackgroundFileWriter::instance().writeProduced(
        path,
        [p] {
            const std::vector<char> buf = lt::write_resume_data_buf(*p);
            return QByteArray(buf.data(), qsizetype(buf.size()));
        },
        &BackgroundFileWriter::saveFileKeepBak);
}

/// The file name of a torrent's resume data: its hash, no ':'.
QString resumeName(const QString& id)
{
    QString name = id;
    name.replace(QLatin1Char(':'), QLatin1Char('_'));
    return name + kResumeSuffix;
}

/// The resume files of a state dir, one per torrent; any thread
struct ResumeRead {
    struct Loaded {
        QString filePath;
        bool canonical = false;
        QDateTime modified;
        lt::add_torrent_params atp;
    };
    std::map<QString, Loaded> loaded;
    QStringList redundantFiles;   ///< second copies of a hybrid's data, to remove
};

ResumeRead readResumes(const QString& resumeDirPath)
{
    ResumeRead out;
    const QDir resumeDir(resumeDirPath);
    for (const QString& file : resumeDir.entryList({QStringLiteral("*") + kResumeSuffix}, QDir::Files)) {
        const QString path = resumeDir.filePath(file);
        lt::error_code ec;
        lt::add_torrent_params read = readResumeOrBak(path, ec);
        if (ec) {
            logWarning(QStringLiteral("BitTorrent: resume data %1 unreadable: %2").arg(file, QString::fromStdString(ec.message())));
            continue;
        }
        const lt::info_hash_t hashes = read.ti ? read.ti->info_hashes() : read.info_hashes;
        const QString id = BtTorrentView::idOf(hashes);
        if (id.isEmpty()) {
            logWarning(QStringLiteral("BitTorrent: resume data %1 has no info hash, skipped").arg(file));
            continue;
        }
        const QString v1Path = resumeDir.filePath(resumeName(id));
        const bool canonical = (file == resumeName(id))
                               || (QFileInfo::exists(v1Path) && QFileInfo(path) == QFileInfo(v1Path));
        const QDateTime modified = QFileInfo(path).lastModified();
        if (const auto existing = out.loaded.find(id); existing != out.loaded.end()) {
            // Both a v1 and a v2 resume file exist for the same hybrid torrent:
            // keep the newer one, breaking ties in favor of the canonical v1 filename.
            const bool preferNew = (modified > existing->second.modified)
                                   || (modified == existing->second.modified && canonical && !existing->second.canonical);
            if (preferNew) {
                if (!existing->second.canonical)
                    out.redundantFiles << existing->second.filePath;
                existing->second = ResumeRead::Loaded{path, canonical, modified, std::move(read)};
            } else if (!canonical) {
                out.redundantFiles << path;
            }
        } else {
            out.loaded.emplace(id, ResumeRead::Loaded{path, canonical, modified, std::move(read)});
        }
    }
    return out;
}

/// start()'s files: session.dat, the sidecars, the resume files. Any thread
struct StateRead {
    std::optional<lt::dht::dht_state> dht;   ///< none: no or unreadable session.dat
    qint64 dhtSeen = 0;                      ///< kDhtSeenKey; 0 = no saved nodes
    QJsonDocument options, i2pOnly, i2pListWait, links, located, stops, rootWait, defaultListWait, categories, limitOverride;
    ResumeRead resumes;
};

StateRead readState(const QString& stateDir, bool withResumes)
{
    const QDir dir(stateDir);
    StateRead out;
    if (const QByteArray state = readAll(dir.filePath(kSessionFile)); !state.isEmpty()) {
        try {
            const lt::bdecode_node e = lt::bdecode(lt::span<char const>(state.constData(), static_cast<std::ptrdiff_t>(state.size())));
            out.dht = lt::read_session_params(e, lt::session_handle::save_dht_state).dht_state;
            // older files have no stamp; nodes in one are those of the session that wrote it
            if (!out.dht->nodes.empty() || !out.dht->nodes6.empty())
                out.dhtSeen = e.dict_find_int_value(
                    kDhtSeenKey, QFileInfo(dir.filePath(kSessionFile)).lastModified().toSecsSinceEpoch());
        } catch (const std::exception& e) {
            logWarning(QStringLiteral("BitTorrent: session state unreadable, starting fresh: %1").arg(QString::fromUtf8(e.what())));
        }
    }
    out.options = readJson(dir.filePath(kOptionsFile));
    out.limitOverride = readJson(dir.filePath(kLimitOverrideFile));
    out.categories = readJson(dir.filePath(kCategoriesFile));
    out.i2pOnly = readJson(dir.filePath(kI2pOnlyFile));
    out.i2pListWait = readJson(dir.filePath(kI2pListWaitFile));
    out.links = readJson(dir.filePath(kLinksFile));
    out.located = readJson(dir.filePath(kLocatedFile));
    out.stops = readJson(dir.filePath(kStopsFile));
    out.rootWait = readJson(dir.filePath(kRootWaitFile));
    out.defaultListWait = readJson(dir.filePath(kDefaultListWaitFile));
    QDir().mkpath(dir.filePath(kResumeDir));
    if (withResumes)
        out.resumes = readResumes(dir.filePath(kResumeDir));
    return out;
}

BtLimitMode limitMode(int v)
{
    return v == 1 ? BtLimitMode::Unlimited : v == 2 ? BtLimitMode::Custom : BtLimitMode::Global;
}

QString message(const lt::alert* a)
{
    return QString::fromStdString(a->message());
}

/// A torrent removed with its files: what must be gone once libtorrent has answered.
struct DeleteAfter {
    QString name;
    QString savePath;
    QStringList paths;     ///< the torrent's own, never a found original
    bool linked = false;   ///< libtorrent deleted only the part file, @p paths go here
};

/// Removes the empty ones of @p dirs (deepest first). On SMB a file a reader still has open
/// goes, and frees its folder, only when that closes: tried again. Never a file: the torrent
/// may be back by then.
void removeEmptyDirs(QStringList dirs, int left)
{
    dirs.removeIf([](const QString& dir) { return QDir().rmdir(dir) || !QFileInfo::exists(dir); });
    if (dirs.isEmpty() || left <= 0 || !QCoreApplication::instance())
        return;
    QTimer::singleShot(kRemoveRetryMs, QCoreApplication::instance(), [dirs = std::move(dirs), left] {
        QThreadPool::globalInstance()->start([dirs, left] { removeEmptyDirs(dirs, left - 1); });
    });
}

/// Worker: deletes what is ours to delete, names what stayed, then the folders left empty.
void finishDelete(const DeleteAfter& job)
{
    const QString base = QDir::cleanPath(job.savePath);
    QStringList stayed;
    QSet<QString> dirs;
    for (const QString& path : job.paths) {
        if (!(job.linked && QFile::remove(path)) && QFileInfo::exists(path))
            stayed << path;
        for (QString dir = QFileInfo(path).absolutePath(); dir.startsWith(base + u'/') && !dirs.contains(dir);
             dir = QFileInfo(dir).absolutePath())
            dirs.insert(dir);
    }
    if (!stayed.isEmpty())
        logError(QStringLiteral("BitTorrent: %1 of %2 files of \"%3\" are still on disk (in use or no permission), first: %4")
                     .arg(QString::number(stayed.size()), QString::number(job.paths.size()), job.name,
                          QDir::toNativeSeparators(stayed.first())));
    QStringList deepestFirst(dirs.cbegin(), dirs.cend());
    std::ranges::sort(deepestFirst, std::ranges::greater{}, &QString::size);
    removeEmptyDirs(std::move(deepestFirst), kRemoveRetries);
}

/// A performance warning repeats each second while it holds: once a minute per torrent and kind.
bool performanceDue(const lt::performance_alert* pa)
{
    using Clock = std::chrono::steady_clock;
    constexpr auto kEvery = std::chrono::minutes(1);
    static std::map<std::pair<QString, int>, Clock::time_point> last;   // alert loop: one thread
    const auto now = Clock::now();
    auto [it, fresh] = last.try_emplace({BtTorrentView::idOf(pa->handle.info_hashes()), int(pa->warning_code)}, now);
    if (!fresh && now - it->second < kEvery)
        return false;
    it->second = now;
    return true;
}

/// A connect/peer alert to the Torrent Verbose log. Connect attempts and
/// snub/request chatter are skipped: failures and disconnects only.
void logPeerAlert(const lt::alert* a)
{
    if (!lcEmuleTorrent().isDebugEnabled())
        return;
    if (const auto* d = lt::alert_cast<lt::peer_disconnected_alert>(a)) {
        // op connect = the dial failed (timeout, refused, no route); else a dropped session
        const bool dial = d->op == lt::operation_t::connect || d->op == lt::operation_t::sock_open
                          || d->op == lt::operation_t::sock_bind;
        logTorrentDebug((dial ? QStringLiteral("peer connect failed: ") : QStringLiteral("peer disconnected: "))
                        + message(a));
        return;
    }
    if (lt::alert_cast<lt::peer_error_alert>(a) || lt::alert_cast<lt::incoming_connection_alert>(a))
        logTorrentDebug(QString::fromLatin1(a->what()) + QStringLiteral(": ") + message(a));
}

/// libtorrent's own line of @p a to the Torrent tab. Skips the per-piece/block,
/// stats and incoming-DHT alerts: a firehose, and polled anyway.
void forwardAlert(const lt::alert* a)
{
    if (lt::alert_cast<lt::session_stats_alert>(a) || lt::alert_cast<lt::state_update_alert>(a)
        || lt::alert_cast<lt::dht_stats_alert>(a) || lt::alert_cast<lt::dht_get_peers_alert>(a)
        || lt::alert_cast<lt::dht_announce_alert>(a))
        return;
    // answers to our own polls (Files, Peers, Trackers lists): no news in them
    if (lt::alert_cast<lt::peer_info_alert>(a) || lt::alert_cast<lt::file_progress_alert>(a)
        || lt::alert_cast<lt::piece_availability_alert>(a) || lt::alert_cast<lt::tracker_list_alert>(a)
        || lt::alert_cast<lt::file_priorities_alert>(a) || lt::alert_cast<lt::file_status_alert>(a))
        return;
    // the answer of only_if_modified when nothing changed: every few minutes per torrent
    if (const auto* sf = lt::alert_cast<lt::save_resume_data_failed_alert>(a); sf && sf->error == lt::errors::resume_data_not_modified)
        return;
    const lt::alert_category_t cat = a->category();
    if (cat & lt::alert_category::piece_progress)
        return;
    // peer connect log only (alert mask): connect failures, disconnects, peer errors
    if (cat & (lt::alert_category::connect | lt::alert_category::peer)) {
        logPeerAlert(a);
        return;
    }
    QString line = QString::fromLatin1(a->what()) + QStringLiteral(": ") + message(a);
    // The same line again within a minute is dropped: a failing i2p or listen
    // socket repeats each second (#139). Performance alerts have their own gate.
    static LogRepeatGate repeats;
    if (!lt::alert_cast<lt::performance_alert>(a)) {
        line = repeats.filter(line, line);
        if (line.isEmpty())
            return;
    }
    // ICMP "port unreachable" for a packet we sent to a dead peer (Windows 10054); reading
    // goes on (#340)
    const auto* ue = lt::alert_cast<lt::udp_error_alert>(a);
    if (ue && (ue->error == boost::asio::error::connection_reset || ue->error == boost::asio::error::connection_refused)) {
        logTorrentDebug(line);
        return;
    }
    if (const auto* pa = lt::alert_cast<lt::performance_alert>(a)) {
        if (!performanceDue(pa))
            return;
        // limits too low: a setting to fix (#87); the rest only say a peer is fast
        using W = lt::performance_alert::performance_warning_t;
        if (pa->warning_code == W::upload_limit_too_low || pa->warning_code == W::download_limit_too_low)
            logTorrentWarning(line);
        else
            logTorrentDebug(line);
    } else if (cat & (lt::alert_category::error | lt::alert_category::performance_warning))
        logTorrentWarning(line);
    // file_progress: one line per completed file
    else if (cat & (lt::alert_category::dht | lt::alert_category::ip_block | lt::alert_category::file_progress))
        logTorrentDebug(line);
    else
        logTorrent(line);
}

/// A join's sink as the disk I/O's hook of one torrent.
class SinkHook final : public BtJoinHook {
public:
    SinkHook(QString id, std::weak_ptr<BtJoinSink> sink) : m_id(std::move(id)), m_sink(std::move(sink)) {}

    void pieceHashed(lt::piece_index_t piece, std::vector<char> data, std::function<void(bool)> done) override
    {
        const auto sink = m_sink.lock();
        if (!sink) {
            done(false);
            return;
        }
        sink->pieceHashed(m_id, static_cast<int>(piece), QByteArray(data.data(), qsizetype(data.size())), std::move(done));
    }

    bool judges() const override
    {
        const auto sink = m_sink.lock();
        return sink && sink->judges(m_id);
    }

private:
    QString m_id;
    std::weak_ptr<BtJoinSink> m_sink;
};

/// A first status of a torrent just added, from its add parameters: no wait for
/// libtorrent's thread. The post_status() answer replaces it.
lt::torrent_status addedStatus(const lt::add_torrent_params& p, const lt::torrent_handle& h, const lt::info_hash_t& hashes)
{
    lt::torrent_status st;
    st.handle = h;
    st.info_hashes = hashes;
    st.flags = p.flags;
    st.state = lt::torrent_status::checking_resume_data;
    st.name = p.name;
    st.save_path = p.save_path;
    st.added_time = p.added_time;
    st.completed_time = p.completed_time;
    st.all_time_download = p.total_downloaded;
    st.all_time_upload = p.total_uploaded;
    if (p.ti && p.ti->is_valid()) {
        st.has_metadata = true;
        st.torrent_file = p.ti;
        st.name = p.ti->name();
        st.total = p.ti->total_size();
        st.total_wanted = st.total;
    }
    return st;
}

/// seeds besides us: the scrape counts us once we announced as seed, a seed has no
/// seed peers (libtorrent drops seed-to-seed links), so the scrape is the main source
int otherSeeds(const BtTorrentRow& row)
{
    return std::max(row.seeds, row.seedsTotal - 1);
}

} // namespace

struct BtSession::Impl {
    struct AliveGuard {
        QMutex mutex;
        bool alive = true;
    };
    std::shared_ptr<AliveGuard> alive = std::make_shared<AliveGuard>();

    template <typename Fn>
    static void postToSession(const std::shared_ptr<AliveGuard>& guard, BtSession* self, Fn&& fn)
    {
        QMutexLocker lock(&guard->mutex);
        if (!guard->alive)
            return;
        QMetaObject::invokeMethod(self, [guard, self, f = std::forward<Fn>(fn)]() mutable {
            {
                QMutexLocker inner(&guard->mutex);
                if (!guard->alive)
                    return;
            }
            f(self);
        }, Qt::QueuedConnection);
    }

    BtSettings settings;
    std::unique_ptr<lt::session> ses;
    /// waits for libtorrent's threads of the last session (stopInBackground())
    std::thread closer;
    /// shared: the closer may outlive this (waitForWrites())
    std::shared_ptr<std::atomic<bool>> closing = std::make_shared<std::atomic<bool>>(false);
    QElapsedTimer closingSince;
    /// open disk jobs of the running or last session; never null
    std::shared_ptr<BtDiskJobs> diskJobs = std::make_shared<BtDiskJobs>();
    /// waitForWrites() gave up on the reads: the destructor does not wait either
    bool leaveThreads = false;
    /// written on this thread at start/stop, read by the pump on libtorrent's thread
    std::atomic<BtJoinDiskIo*> io{nullptr};
    /// drops I2P / direct peers after a torrent's I2P mode changed
    BtPeerGate peerGate;
    /// no upload to leechers; set up in the constructor
    std::unique_ptr<BtUploadGuard> uploadGuard;
    QTimer* timer = nullptr;
    std::map<QString, lt::torrent_handle> handles;
    std::map<QString, BtTorrentRow> rows;
    /// all_time_upload when first seen this core run: session upload = now - base.
    /// Kept over a BT stop/start, dropped on remove.
    std::map<QString, qint64> sessionUpBase;
    /// stopped by a seed limit, and resumed by the user since: the limit stays off,
    /// over a restart too (kLimitOverrideFile)
    QSet<QString> limitOverride;
    /// seed limits that differ from the global ones
    std::map<QString, BtTorrentOptions> seedLimits;
    /// download category of a torrent; 0 = none, not stored (kCategoriesFile)
    std::map<QString, int> categories;
    /// remapCategories() while the read is out: for the entries still on disk
    std::vector<std::function<int(int)>> categoryRemaps;
    /// I2P only, also while the session mixes: no clearnet tracker, web seed, DHT, ut_pex or
    /// LSD; the peer gate refuses direct peers. Back as they were when it leaves (kI2pOnlyFile)
    struct I2pOnly {
        std::vector<std::pair<std::string, int>> trackers;   ///< url, tier
        std::vector<std::string> webSeeds;
        lt::torrent_flags_t flagsSet;   ///< of kI2pOnlyOff, the ones it switched on
    };
    std::map<QString, I2pOnly> i2pOnly;
    /// added I2P only: web seeds of the metadata swept out when libtorrent has it
    QSet<QString> i2pOnlySweep;
    int ticks = 0;
    int outstandingResume = 0;
    /// setRateLimits() caps in bytes/s; nullopt = the ones in settings
    std::optional<std::pair<int, int>> rateLimits;
    /// session counters for demand() and the statistics, oldest first
    struct RateSample {
        qint64 ms = 0;
        qint64 recv = 0;
        qint64 sent = 0;
        qint64 recvPayload = 0;
        qint64 sentPayload = 0;
        qint64 failed = 0;
        qint64 redundant = 0;
    };
    std::deque<RateSample> rateSamples;
    QElapsedTimer rateClock;
    [[nodiscard]] qint64 rateNow()
    {
        if (!rateClock.isValid())
            rateClock.start();
        return rateClock.elapsed();
    }
    /// Torrent and peer rates from their byte counters: libtorrent's own
    /// (5 s moving average) shows ~67 % of a new peer's speed after 5 s
    std::map<QString, CounterRate> torrentDown;
    std::map<QString, CounterRate> torrentUp;
    /// @p measured over the last seconds; libtorrent's @p ltRate until it has two samples.
    /// libtorrent at 0: stopped, 0 (no stale figure from an old window)
    [[nodiscard]] static qint64 fastRate(const CounterRate& measured, qint64 ltRate)
    {
        return ltRate > 0 ? std::max<qint64>(0, measured.rate().value_or(ltRate)) : 0;
    }
    int recvIdx = lt::find_metric_idx("net.recv_bytes");
    int sentIdx = lt::find_metric_idx("net.sent_bytes");
    int recvPayloadIdx = lt::find_metric_idx("net.recv_payload_bytes");
    int sentPayloadIdx = lt::find_metric_idx("net.sent_payload_bytes");
    int failedIdx = lt::find_metric_idx("net.recv_failed_bytes");
    int redundantIdx = lt::find_metric_idx("net.recv_redundant_bytes");
    int peersIdx = lt::find_metric_idx("peer.num_peers_connected");
    /// From the listen alerts; session::listen_port() is a blocking call into the network
    /// thread, which stalled the core's 1 s stats tick
    BtListenSockets listenSockets;
    /// The port asked of libtorrent; 0 = it picks
    [[nodiscard]] quint16 wantedPort() const { return settings.listenPort != 0 ? settings.listenPort : randomPort; }
    /// Forgets sockets of addresses this computer (or the bound interface) no longer has
    void pruneListenSockets();
    void noteListening(const QString& address, quint16 port, bool tcp);
    /// listenPort 0 (random): the port picked at start, kept until stop
    mutable quint16 randomPort = 0;
    int dhtNodes = 0;
    qint64 dhtSeen = 0;        ///< this session last had DHT nodes then (unix secs); 0 = never
    bool dhtLookup = true;     ///< decided once, from the saved nodes: SOCKS5 may look up the start servers
    std::vector<lt::udp::endpoint> dhtKnown;   ///< nodes to try again without a lookup
    qint64 dhtKnownSeen = 0;   ///< when dhtKnown was alive (unix secs); 0 = not told
    void noteSavedDht(const StateRead& st);
    /// Behind a proxy: a torrent's own DHT nodes given by name go, addresses stay (no DNS leak)
    void dropDhtNames(lt::add_torrent_params& atp) const;
    /// dhtLookup as of now: nodes found meanwhile end it
    [[nodiscard]] bool dhtLookupDue() const { return dhtLookup && dhtSeen == 0; }
    void keepDhtNodes(const lt::dht::dht_state& state, qint64 seen);
    void retryDhtNodes();
    void saveDhtState();
    /// one DHT node per listen socket (v4 + v6): routing table size per local endpoint
    std::map<lt::udp::endpoint, int> dhtNodesBySocket;
    /// last SAM error; cleared when the SAM bridge changes
    QString i2pError;
    /// .i2p tracker urls by torrent SAM could not resolve (INVALID_KEY: unknown name or no
    /// lease set yet) → re-asks so far. libtorrent's backoff grows towards an hour
    std::map<QString, std::map<std::string, int>> i2pNameMisses;
    /// .i2p tracker urls by torrent that failed with "waiting for i2p acceptor": the SAM
    /// session was still building tunnels. Asked again until any other answer
    std::map<QString, std::set<std::string>> i2pEndpointWaits;
    /// external_ip_alert: our address as peers, trackers and DHT see it
    QString externalIPv4;
    QString externalIPv6;
    /// ed3k joins by id; attached to each disk I/O the session makes
    std::map<QString, std::shared_ptr<BtJoinSink>> joins;
    /// ed3k:file links by id (kLinksFile)
    std::map<QString, QString> links;
    /// strict = I2P only; flag on = I2P only, unless the session mixes; else any .i2p tracker = mixed
    BtI2pMode i2pModeOf(const QString& id)
    {
        if (const auto mode = i2pModeByFlags(id))
            return *mode;
        return i2pModeByTrackers(ask(id, Ask::Trackers).trackers);
    }
    /// i2pModeOf from the cached tracker list, never an ask: every row, every poll
    [[nodiscard]] BtI2pMode cachedI2pModeOf(const QString& id) const
    {
        if (const auto mode = i2pModeByFlags(id))
            return *mode;
        const auto dt = details.find(id);
        return dt != details.end() ? i2pModeByTrackers(dt->second.trackers) : BtI2pMode::Direct;
    }
    /// the first tracker by tier, while none has answered; the last known list, no ask
    [[nodiscard]] QString firstTrackerOf(const QString& id) const
    {
        const auto dt = details.find(id);
        if (dt == details.end() || dt->second.trackers.empty())
            return {};
        return QString::fromStdString(std::ranges::min_element(dt->second.trackers, {}, &lt::announce_entry::tier)->url);
    }
    /// what flags and lists decide; nullopt: the trackers do
    [[nodiscard]] std::optional<BtI2pMode> i2pModeByFlags(const QString& id) const
    {
        if (i2pOnly.contains(id))
            return BtI2pMode::I2pOnly;
        const auto r = rows.find(id);
        if (r != rows.end() && r->second.i2p)
            return settings.i2pMixed ? BtI2pMode::Mixed : BtI2pMode::I2pOnly;
        // list held until metadata: still mixed
        if (settings.i2pEnabled && settings.i2pMixed && i2pListWait.contains(id))
            return BtI2pMode::Mixed;
        return std::nullopt;
    }
    /// any .i2p tracker on a normal torrent: mixed
    [[nodiscard]] static BtI2pMode i2pModeByTrackers(const std::vector<lt::announce_entry>& trackers)
    {
        const bool any = std::ranges::any_of(trackers, [](const lt::announce_entry& a) { return BtAddSource::isI2pTracker(a.url); });
        return any ? BtI2pMode::Mixed : BtI2pMode::Direct;
    }
    void attachSink(const QString& id) const
    {
        BtJoinDiskIo* disk = io.load();
        const auto j = joins.find(id);
        const lt::info_hash_t hashes = hashesOf(id);   // by hash: also before libtorrent has the torrent
        if (disk && j != joins.end() && (hashes.has_v1() || hashes.has_v2()))
            disk->attach(hashes, std::make_shared<SinkHook>(id, j->second));
    }
    [[nodiscard]] QString linksPath() const { return QDir(settings.stateDir).filePath(kLinksFile); }
    void loadLinks(const QJsonDocument& doc)
    {
        const QJsonObject root = doc.object();
        for (auto it = root.begin(); it != root.end(); ++it)
            links.try_emplace(it.key(), it.value().toString());
    }
    void saveLinks() const
    {
        if (holdSave())
            return;
        QJsonObject root;
        for (const auto& [id, link] : links)
            root.insert(id, link);
        const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Compact);
        writeQueued(linksPath(), json);
    }
    /// #224: file index → path used in place (kLocatedFile)
    std::map<QString, std::map<int, QString>> located;
    /// a Locate Files run: scan on a worker, then pause, link, recheck
    struct Locating {
        quint64 run = 0;
        std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
        std::function<void(std::optional<BtLocateReport>)> done;
        BtLocateReport report;
        std::map<int, QString> links;   ///< renames asked, or still to ask
        std::map<int, QString> aside;   ///< file → its partial, moved off the path
        std::map<int, BtLocateCopy> copies;   ///< not proved whole: pieces still to copy
        std::map<int, int> copyWait;          ///< piece given to add_piece → its file
        std::set<int> copiedFiles;
        quint64 copyBatch = 0;
        bool waitingPause = false;
        bool renaming = false;    ///< links asked of libtorrent, an answer comes for each
        bool stopped = false;     ///< by locateLink(): the two below are to be restored
        bool wasPaused = false;
        bool wasAuto = false;
    };
    std::map<QString, Locating> locating;
    std::function<void()> linksAskedHook;   ///< tests
    quint64 locateRuns = 0;
    std::map<QString, DeleteAfter> deleteAfter;   ///< removed with files, not answered yet
    [[nodiscard]] QString locatedPath() const { return QDir(settings.stateDir).filePath(kLocatedFile); }
    void loadLocated(const QJsonDocument& doc)
    {
        const QJsonObject root = doc.object();
        for (auto it = root.begin(); it != root.end(); ++it) {
            if (located.contains(it.key()))
                continue;   // set while the read was out
            const QJsonObject files = it.value().toObject();
            for (auto f = files.begin(); f != files.end(); ++f)
                located[it.key()][f.key().toInt()] = f.value().toString();
        }
    }
    void saveLocated() const
    {
        if (holdSave())
            return;
        QJsonObject root;
        for (const auto& [id, files] : located) {
            QJsonObject o;
            for (const auto& [f, path] : files)
                o.insert(QString::number(f), path);
            root.insert(id, o);
        }
        writeQueued(locatedPath(), QJsonDocument(root).toJson(QJsonDocument::Compact));
    }
    /// Where file @p f is: its found place, else under the save path.
    [[nodiscard]] QString filePath(const QString& id, const lt::file_storage& fs, lt::file_index_t f, const QString& save) const
    {
        if (const auto it = located.find(id); it != located.end())
            if (const auto l = it->second.find(int(f)); l != it->second.end())
                return l->second;
        const QString root = rootOf(id);
        // lt joins with the platform's separator
        return root.isEmpty() ? QString::fromStdString(fs.file_path(f, save.toStdString()))
                              : QDir(save).filePath(rootedPath(fs, f, root));
    }
    /// folder (single file: file) of each torrent under its save folder, no two the same
    BtRoots roots;
    /// the root of @p id when it is not its name ("Movies (2)"), else empty
    [[nodiscard]] QString rootOf(const QString& id) const { return roots.rootOf(hashesOf(id)); }
    /// magnets that get a root of their own once their metadata is there
    QSet<QString> rootWait;
    [[nodiscard]] QString rootWaitPath() const { return QDir(settings.stateDir).filePath(kRootWaitFile); }
    void loadRootWait(const QJsonDocument& doc) { rootWait.unite(idSetOf(doc)); }
    void saveRootWait() const
    {
        if (!holdSave())
            writeIdSet(rootWaitPath(), rootWait);
    }
    void forgetRoot(const QString& id, const lt::info_hash_t& hashes)
    {
        roots.release(hashes);
        if (rootWait.remove(id))
            saveRootWait();
    }
    /// Torrent stopped: partials off the path, libtorrent pointed at the found files.
    void linkLocated(const QString& id)
    {
        const auto it = locating.find(id);
        const auto h = handle(id);
        const auto ti = torrentFile(id);
        const auto row = rows.find(id);
        if (it == locating.end())
            return;
        Locating& l = it->second;
        l.waitingPause = false;
        if (!h.is_valid() || !ti || row == rows.end()) {
            l.report.failed += int(l.links.size());
            l.links.clear();
            finishLocate(id);
            return;
        }
        const lt::file_storage& fs = ti->layout();
        // was: rename_file straight on: refused (file_exists) while a partial is at the old path
        for (auto link = l.links.begin(); link != l.links.end();) {
            const QString old = filePath(id, fs, lt::file_index_t(link->first), row->second.savePath);
            if (QFileInfo::exists(old)) {
                const QString aside = old + kLocatedAside;
                QFile::remove(aside);
                if (!QFile::rename(old, aside)) {
                    logWarning(QStringLiteral("BitTorrent: could not move \"%1\" aside").arg(old));
                    ++l.report.failed;
                    link = l.links.erase(link);
                    continue;
                }
                l.aside[link->first] = aside;
            }
            ++link;
        }
        if (l.links.empty()) {
            finishLocate(id);
            return;
        }
        l.renaming = true;
        for (const auto& [f, path] : l.links)
            h.rename_file(lt::file_index_t(f), path.toStdString());
        if (linksAskedHook)
            linksAskedHook();   // last: it may remove the torrent
    }
    void fileLinked(const QString& id, int file, bool ok)
    {
        const auto it = locating.find(id);
        if (it == locating.end())
            return;
        Locating& l = it->second;
        const auto link = l.links.find(file);
        if (link == l.links.end())
            return;
        const auto aside = l.aside.find(file);
        if (ok) {
            located[id][file] = link->second;
            ++l.report.linked;
            if (aside != l.aside.end())
                QFile::remove(aside->second);
        } else {
            ++l.report.failed;
            if (aside != l.aside.end())
                putBack(aside->second);
        }
        if (aside != l.aside.end())
            l.aside.erase(aside);
        l.links.erase(link);
        if (l.links.empty())
            finishLocate(id);
    }
    void finishLocate(const QString& id)
    {
        auto node = locating.extract(id);
        if (node.empty())
            return;
        Locating& l = node.mapped();
        if (const auto h = handle(id); h.is_valid()) {
            if (l.report.linked > 0) {
                storageHeld.remove(id);   // found elsewhere: checked there
                saveLocated();
                h.clear_error();
                h.force_recheck();
                saveResume(h);
            } else if (l.report.copied > 0) {
                saveResume(h);
            }
            if (l.wasAuto)
                h.set_flags(lt::torrent_flags::auto_managed);
            if (!l.wasPaused)
                h.resume();
        }
        if (l.done)
            l.done(l.report);
    }
    /// A piece given to add_piece came back: the batch done, the next one.
    void pieceCopied(BtSession* q, const QString& id, int piece, bool ok)
    {
        const auto it = locating.find(id);
        if (it == locating.end())
            return;
        Locating& l = it->second;
        const auto w = l.copyWait.find(piece);
        if (w == l.copyWait.end())
            return;
        if (ok)
            l.copiedFiles.insert(w->second);
        l.copyWait.erase(w);
        if (l.copyWait.empty())
            QMetaObject::invokeMethod(q, [q, id] { q->locateCopyNext(id); }, Qt::QueuedConnection);
    }
    /// a partial moved off its path returns there, unless something took the place
    static void putBack(const QString& aside)
    {
        QString back = aside;
        back.chop(kLocatedAside.size());
        if (!QFile::rename(aside, back))
            logWarning(QStringLiteral("BitTorrent: could not move \"%1\" back").arg(aside));
    }
    enum class LocateEnd { Restore, Removed, RemovedWithFiles };
    void cancelLocate(const QString& id, LocateEnd end = LocateEnd::Restore)
    {
        auto node = locating.extract(id);
        if (node.empty())
            return;
        Locating& l = node.mapped();
        l.cancel->store(true);
        for (const auto& [f, aside] : l.aside) {
            if (end == LocateEnd::RemovedWithFiles)
                QFile::remove(aside);
            else
                putBack(aside);
        }
        // as finishLocate()
        if (const auto h = handle(id); end == LocateEnd::Restore && l.stopped && h.is_valid()) {
            if (l.wasAuto)
                h.set_flags(lt::torrent_flags::auto_managed);
            if (!l.wasPaused)
                h.resume();
        }
        if (l.done)
            l.done(std::nullopt);
    }
    /// The session stops: links libtorrent still works on are taken in first, else the file
    /// is linked with nobody knowing (a remove with files would take the user's original)
    void endLocates(BtSession& q)
    {
        QStringList drop;
        for (const auto& [id, l] : locating)
            if (!l.renaming)
                drop << id;
        for (const QString& id : drop)
            cancelLocate(id);
        QElapsedTimer waited;
        waited.start();
        while (!locating.empty() && waited.elapsed() < kStopWaitMs) {
            if (ses->wait_for_alert(lt::milliseconds(200)))
                q.drainAlerts();
        }
        while (!locating.empty())
            cancelLocate(locating.begin()->first);
    }
    /// ids stopped at metadata (kStopsFile); default_dont_download is not in the resume data
    QSet<QString> stopAtMeta;
    /// stopped at metadata, not resumed since: nothing wanted, so a finish is not a download
    QSet<QString> metaStopped;
    /// moveStorage() runs (#187): an error left at the old place is cleared once moved
    QSet<QString> moving;
    /// a move's progress: libtorrent reports none, the target is measured on a worker
    struct MoveWatch {
        QString from;
        QString to;
        std::vector<BtMoveFile> files;
        std::vector<bool> present;   ///< at the target before the move; empty = not probed yet
        double progress = -1;        ///< -1 = not measured yet
        bool probing = false;
        QElapsedTimer probed;
    };
    std::map<QString, MoveWatch> moveWatch;
    static constexpr int kMoveProbeMs = 2000;
    void moveEnded(const QString& id, const lt::info_hash_t& hashes, bool moved)
    {
        roots.endMove(hashes, moved);
        moveWatch.erase(id);
    }
    /// The torrent's files on their way to another root: libtorrent answers per file.
    struct RootRename {
        QString from;               ///< as rootOf(): empty = the torrent's own name
        QString to;
        QString savePath;
        std::set<int> waiting;      ///< asked, no answer yet
        std::vector<int> renamed;
        int check = 0;              ///< not 0: the disk is looked at first, libtorrent not asked yet
        bool undo = false;          ///< one failed: the renamed ones go back
        QString error;
        std::function<void(const QString& error)> done;
    };
    std::map<QString, RootRename> renaming;
    int renameChecks = 0;
    bool stopping = false;          ///< endRenames(): no move after a rename
    /// roots.startRename() or startMove() holds @p to. @p done: once, maybe at once
    void startRootRename(BtSession* q, const QString& id, const QString& to, std::function<void(const QString& error)> done)
    {
        const auto h = handle(id);
        const auto ti = torrentFile(id);
        const auto row = rows.find(id);
        if (!h.is_valid() || !ti || !ti->is_valid() || row == rows.end()) {
            roots.endRename(hashesOf(id), false);
            done(QStringLiteral("No such torrent"));
            return;
        }
        const lt::file_storage& fs = ti->layout();
        const auto linked = located.find(id);
        RootRename& r = renaming[id];
        r.from = rootOf(id);
        r.to = to;
        r.savePath = row->second.savePath;
        r.done = std::move(done);
        for (const lt::file_index_t f : fs.file_range())
            if (linked == located.end() || !linked->second.contains(int(f)))
                r.waiting.insert(int(f));
        if (r.waiting.empty()) {
            endRootRename(q, id);
            return;
        }
        for (const int f : r.waiting)
            h.rename_file(lt::file_index_t(f), rootedPath(fs, lt::file_index_t(f), to).toStdString());
    }
    /// libtorrent's answer for one file; @p error empty: renamed
    void rootFileRenamed(BtSession* q, const QString& id, int file, const QString& error)
    {
        const auto it = renaming.find(id);
        if (it == renaming.end() || it->second.waiting.erase(file) == 0)
            return;
        RootRename& r = it->second;
        if (r.undo && !error.isEmpty())
            logError(QStringLiteral("BitTorrent: file %1 of %2 stays at \"%3\": %4").arg(QString::number(file), id, r.to, error));
        else if (!r.undo && error.isEmpty())
            r.renamed.push_back(file);
        else if (!r.undo && r.error.isEmpty())
            r.error = error;
        if (!r.waiting.empty())
            return;
        const auto h = handle(id);
        const auto ti = torrentFile(id);
        if (!r.error.isEmpty() && !r.undo && !r.renamed.empty() && h.is_valid() && ti) {
            r.undo = true;
            r.waiting.insert(r.renamed.begin(), r.renamed.end());
            for (const int f : r.waiting)
                h.rename_file(lt::file_index_t(f), rootedPath(ti->layout(), lt::file_index_t(f), r.from).toStdString());
            return;
        }
        endRootRename(q, id);
    }
    void endRootRename(BtSession* q, const QString& id)
    {
        const auto node = renaming.extract(id);
        if (node.empty())
            return;
        const RootRename& r = node.mapped();
        const bool ok = r.error.isEmpty();
        roots.endRename(hashesOf(id), ok);
        if (const auto ti = torrentFile(id))
            QThreadPool::globalInstance()->start([dirs = rootDirs(ti->layout(), r.savePath, ok ? r.from : r.to)] {
                removeEmptyDirs(dirs, 0);
            });
        if (const auto row = rows.find(id); ok && row != rows.end())
            row->second.name = r.to;
        if (const auto h = handle(id); h.is_valid())
            saveResume(h);   // the new paths survive a restart
        if (ok)
            emit q->torrentChanged(id);
        r.done(r.error);   // last: it may start a move or remove the torrent
    }
    /// folders of the files at @p root under @p savePath, deepest first
    static QStringList rootDirs(const lt::file_storage& fs, const QString& savePath, const QString& root)
    {
        QStringList out;
        const QString base = QDir::cleanPath(savePath);
        for (const lt::file_index_t f : fs.file_range())
            for (QString dir = QFileInfo(QDir(base).filePath(QDir::fromNativeSeparators(rootedPath(fs, f, root)))).path();
                 dir.startsWith(base + u'/') && !out.contains(dir); dir = QFileInfo(dir).path())
                out << dir;
        std::ranges::sort(out, std::ranges::greater{}, &QString::size);
        return out;
    }
    /// The session stops: libtorrent's answers are taken in first, else the resume data names
    /// files that have moved
    void endRenames(BtSession& q)
    {
        stopping = true;
        // not asked of libtorrent yet: no answer comes
        std::vector<QString> checks;
        for (const auto& [id, r] : renaming)
            if (r.check != 0)
                checks.push_back(id);
        for (const QString& id : checks)
            endRenameCheck(id, QStringLiteral("BitTorrent was stopped"));
        QElapsedTimer waited;
        waited.start();
        while (!renaming.empty() && waited.elapsed() < kStopWaitMs) {
            if (ses->wait_for_alert(lt::milliseconds(200)))
                q.drainAlerts();
        }
        while (!renaming.empty()) {
            const auto node = renaming.extract(renaming.begin());
            logWarning(QStringLiteral("BitTorrent: stopped while %1 was being renamed").arg(node.key()));
            node.mapped().done(QStringLiteral("BitTorrent was stopped"));
        }
        stopping = false;
    }
    /// The rename ends before libtorrent was asked
    void endRenameCheck(const QString& id, const QString& error)
    {
        const auto node = renaming.extract(id);
        roots.endRename(hashesOf(id), false);
        node.mapped().done(error);
    }
    /// what a rename of @p id to @p root moves, relative to the save folder
    [[nodiscard]] QStringList rootedPaths(const QString& id, const lt::file_storage& fs, const QString& root) const
    {
        QStringList out;
        const auto linked = located.find(id);
        for (const lt::file_index_t f : fs.file_range())
            if (!fs.pad_file_at(f) && (linked == located.end() || !linked->second.contains(int(f))))
                out << QDir::fromNativeSeparators(rootedPath(fs, f, root));
        return out;
    }
    /// Why @p mine cannot go into folder @p root of the torrents @p others; empty: it can
    [[nodiscard]] QString sharingClash(const QStringList& mine, const std::vector<lt::info_hash_t>& others, const QString& root) const
    {
        for (const lt::info_hash_t& other : others) {
            const auto ti = torrentFile(resolveId(other));
            if (!ti || !ti->is_valid())
                return QStringLiteral("Another torrent uses this name");
            QStringList theirs;   // its files used elsewhere too: they may come back
            for (const lt::file_index_t f : ti->layout().file_range())
                if (!ti->layout().pad_file_at(f))
                    theirs << rootedPath(ti->layout(), f, root);
            if (const QString clash = clashingPath(mine, theirs); !clash.isEmpty())
                return QStringLiteral("Another torrent in this folder has the same file: %1").arg(clash);
        }
        return {};
    }
    /// Worker: the first of @p paths something on disk is in the way of. libtorrent would take
    /// that file for its own when the torrent has none yet.
    static QString inTheWay(const QString& savePath, const QStringList& paths)
    {
        const QDir base(savePath);
        QSet<QString> folders;
        for (const QString& path : paths) {
            const QFileInfo target(base.filePath(path));
            if (target.exists() || target.isSymLink())
                return path;
            for (QString dir = QFileInfo(path).path(); dir != u"." && !folders.contains(dir); dir = QFileInfo(dir).path()) {
                const QFileInfo folder(base.filePath(dir));
                if (folder.exists() && !folder.isDir())
                    return dir;
                folders.insert(dir);
            }
        }
        return {};
    }
    /// asks libtorrent for the move; its root is free at @p target
    void startMove(BtSession* q, const QString& id, const QString& target)
    {
        const auto h = handle(id);
        if (!h.is_valid())
            return;
        moving.insert(id);
        // first probe: which targets are there before the move
        const auto r = rows.find(id);
        MoveWatch& w = moveWatch[id];
        w = {};
        w.from = r != rows.end() ? r->second.savePath : QString();
        w.to = target;
        w.files = bt::moveFiles(torrentFile(id).get(), rootOf(id));
        probeMove(q, id);
        // files already at the target are taken as they are, never overwritten
        h.move_storage(toLtPath(target), lt::move_flags_t::dont_replace);
        h.post_status();
    }
    /// measures the move of @p id on a worker, every few seconds at most
    void probeMove(BtSession* q, const QString& id)
    {
        const auto w = moveWatch.find(id);
        if (w == moveWatch.end() || w->second.probing
            || (w->second.probed.isValid() && w->second.probed.elapsed() < kMoveProbeMs))
            return;
        MoveWatch& m = w->second;
        m.probing = true;
        m.probed.start();
        auto guard = alive;
        QThreadPool::globalInstance()->start([guard, q, id, from = m.from, to = m.to, files = m.files,
                                              present = m.present] {
            const std::vector<bool> kept = present.empty() ? bt::moveTargetsPresent(to, files) : present;
            const double share = present.empty() ? 0.0 : bt::moveProgress(from, to, files, kept);
            postToSession(guard, q, [id, to, kept, share](BtSession* self) {
                self->d->moveProbed(self, id, to, kept, share);
            });
        });
    }
    void moveProbed(BtSession* q, const QString& id, const QString& to, const std::vector<bool>& present,
                    double share)
    {
        const auto w = moveWatch.find(id);
        if (w == moveWatch.end() || w->second.to != to)
            return;   // done, or moved elsewhere since
        MoveWatch& m = w->second;
        m.probing = false;
        if (m.present.empty()) {
            m.present = present;
            m.probed.invalidate();
        } else {
            m.progress = share;
            if (const auto r = rows.find(id); r != rows.end() && r->second.state == BtState::Moving) {
                r->second.moveProgress = share;
                emit q->torrentChanged(id);
            }
        }
        // a paused torrent gets no status update while it moves: the next probe on a timer
        QPointer<BtSession> self(q);
        QTimer::singleShot(m.probed.isValid() ? kMoveProbeMs : 0, q, [self, id] {
            if (self)
                self->d->probeMove(self.data(), id);
        });
    }
    /// save folder gone (disk unplugged): paused, resume data never rewritten (a check of the
    /// missing files would save no piece), continues once it is back
    struct Held {
        bool resume = true;    ///< ran before the hold, or resumed by the user since
        bool recheck = true;   ///< held at load: libtorrent rejected the resume data, no piece known
    };
    QHash<QString, Held> storageHeld;
    /// storageGone() runs on a worker for these (a stat of an offline share blocks)
    QSet<QString> heldProbing;
    QSet<QString> errorProbing;
    /// a gone file fails each block of each piece: one line per message a minute
    QString lastFileError;
    QElapsedTimer lastFileErrorAt;
    /// a file error while running: held when its save folder is gone (pieces still known)
    void probeFileError(BtSession* q, const QString& id)
    {
        const auto r = rows.find(id);
        if (r == rows.end() || storageHeld.contains(id) || errorProbing.contains(id))
            return;
        errorProbing.insert(id);
        const auto dt = details.find(id);
        const auto bits = have.find(id);
        auto guard = alive;
        QThreadPool::globalInstance()->start(
            [guard, q, id, path = r->second.savePath, ti = torrentFile(id),
             pieces = bits != have.end() ? bits->second : QBitArray(),
             prio = dt != details.end() ? dt->second.priorities : std::vector<lt::download_priority_t>(),
             found = located.contains(id) ? located.at(id) : std::map<int, QString>(), root = rootOf(id)] {
                const bool gone = bt::storageGone(path, ti.get(), pieces.count(true) > 0 ? pieces : QBitArray(), prio, found, root);
                postToSession(guard, q, [id, gone](BtSession* self) {
                    Impl& d = *self->d;
                    d.errorProbing.remove(id);
                    const auto row = d.rows.find(id);
                    if (!gone || row == d.rows.end() || d.storageHeld.contains(id) || !d.handle(id).is_valid())
                        return;
                    d.storageHeld.insert(id, Held{!row->second.paused, false});
                    logWarning(QStringLiteral("BitTorrent: %1 held, save folder not available: %2")
                                   .arg(row->second.name, row->second.savePath));
                    emit self->torrentChanged(id);
                });
            });
    }
    /// finished, cache flush asked: pread_disk_io holds written blocks in memory, so
    /// torrentFinished waits for cache_flushed_alert (files complete on disk)
    QSet<QString> finishFlush;
    /// of these, the ones that were downloading: downloadFinished follows
    QSet<QString> finishDownload;
    /// flush_cache asks without their alert yet: "on disk" waits for the last one
    std::map<QString, int> flushing;
    void flush(const lt::torrent_handle& h, const QString& id)
    {
        ++flushing[id];
        if (auto un = unflushed.find(id); un != unflushed.end()) {
            flushingPieces[id].unite(un->second);
            unflushed.erase(un);
        }
        h.flush_cache();
    }
    /// files completed, their flush asked: fileCompleted once on disk (the share hashes them)
    std::map<QString, QStringList> fileFlush;
    /// pieces passed since the last flush ask: pread_disk_io may hold them in memory
    std::map<QString, QSet<int>> unflushed;
    /// pieces of the flush asks not answered yet
    std::map<QString, QSet<int>> flushingPieces;
    /// Previews: pieces given deadlines, when last asked for. Per piece, not one window: a
    /// player reads head and tail over two connections at once
    std::map<QString, std::map<int, std::chrono::steady_clock::time_point>> streamFocus;
    /// A file a preview reads.
    struct PreviewFile {
        int index = -1;
        QString path;
        QString name;
        qint64 size = 0;
        qint64 base = 0;   ///< in the torrent
        qint64 pieceLength = 0;
        int firstPiece = 0;
        int lastPiece = 0;
        bool skipped = false;   ///< priority 0
    };
    /// @p fileIndex -1: the largest playable file, without one the largest.
    [[nodiscard]] std::optional<PreviewFile> previewFile(const QString& id, int fileIndex);
    /// Piece passed; may still be in the write cache.
    [[nodiscard]] bool hasPiece(const QString& id, int piece) const;
    /// A passed piece is on disk once a flush asked after it has come back.
    [[nodiscard]] bool onDisk(const QString& id, int piece) const;
    /// The missing pieces of @p first..@p last before all others; pieces no preview asks for
    /// any more go back to their file's priority.
    void fetchForPreview(const QString& id, int first, int last);
    /// Applied file priorities reset the piece priorities: the previews' pieces first again
    void refocusPreviews(const lt::torrent_handle& h, const QString& id);
    /// A piece's own priority: the highest of its files
    [[nodiscard]] lt::download_priority_t piecePriority(const QString& id, int piece) const;
    /// No preview asks for @p piece any more: back to its own priority
    void releasePreviewPiece(const lt::torrent_handle& h, const QString& id, int piece);
    static constexpr int kPreviewDeadlineStepMs = 250;
    static constexpr std::chrono::seconds kPreviewForget{15};
    /// "Download preview parts first": first + last pieces of each wanted previewable
    /// file at top priority. Again after each file priority change (it resets them)
    void applyPreviewPieces(const lt::torrent_handle& h, const QString& id);
    /// pieces libtorrent has, from its status updates: havePieces() never waits
    std::map<QString, QBitArray> have;
    /// pieces with peer blocks, from piece_info_alert (requestPartialPieces)
    std::map<QString, QBitArray> partial;
    /// checked, a join attached: torrentChecked waits for the status with the new pieces
    QSet<QString> checkWaited;
    /// files checked since the last (re)check began: before that, nobody else writes (#264)
    QSet<QString> checked;
    /// running file checks: their progress at the last timed save
    std::map<QString, double> checkSaved;
    [[nodiscard]] bool checkingFiles(const QString& id) const
    {
        const auto r = rows.find(id);
        return r != rows.end() && r->second.state == BtState::CheckingFiles;
    }
    /// File priorities sent, not yet applied: libtorrent 2.x updates them only when the
    /// disk job returns (file_prio_alert), a poll in between read the old ones (report 21)
    struct PendingPriorities {
        std::vector<lt::download_priority_t> priorities;
        int outstanding = 0;
        QElapsedTimer since;
    };
    std::map<QString, PendingPriorities> pendingPriorities;
    /// torrents a file was deleted from (skipDeletedFile): rechecked together after a pause
    QSet<QString> recheckDue;
    void prioritizeFiles(const lt::torrent_handle& h, const QString& id, std::vector<lt::download_priority_t> prio)
    {
        h.prioritize_files(prio);
        details[id].priorities = prio;
        PendingPriorities& p = pendingPriorities[id];
        p.priorities = std::move(prio);
        ++p.outstanding;
        p.since.start();
    }
    void filePrioritiesApplied(const QString& id)
    {
        auto it = pendingPriorities.find(id);
        if (it != pendingPriorities.end() && --it->second.outstanding <= 0) {
            // an answer asked before the change may have put the old ones in
            details[id].priorities = std::move(it->second.priorities);
            pendingPriorities.erase(it);
        }
    }
    [[nodiscard]] QString stopsPath() const { return QDir(settings.stateDir).filePath(kStopsFile); }
    void loadStops(const QJsonDocument& doc) { stopAtMeta.unite(idSetOf(doc)); }
    void saveStops() const
    {
        if (!holdSave())
            writeIdSet(stopsPath(), stopAtMeta);
    }
    /// magnets added while default trackers were set: private unknown until metadata (#302)
    QSet<QString> defaultListWait;
    [[nodiscard]] QString defaultListWaitPath() const { return QDir(settings.stateDir).filePath(kDefaultListWaitFile); }
    void loadDefaultListWait(const QJsonDocument& doc) { defaultListWait.unite(idSetOf(doc)); }
    void saveDefaultListWait() const
    {
        if (!holdSave())
            writeIdSet(defaultListWaitPath(), QSet<QString>(defaultListWait).subtract(candidates));   // those are not kept
    }
    void forgetDefaultListWait(const QString& id)
    {
        if (defaultListWait.remove(id))
            saveDefaultListWait();
    }
    /// resume data with metadata, the wait not settled before the core stopped
    void settleDefaultList(lt::add_torrent_params& atp, const QString& id)
    {
        if (!atp.ti || !defaultListWait.remove(id))
            return;
        (void)BtAddSource::applyDefaultTrackers(atp, settings);
        saveDefaultListWait();
    }
    /// at metadata: paused, every file back to normal so the user unticks what to skip
    void stopAtMetadata(const lt::torrent_handle& h, const QString& id);
    /// GUI detail data by id: libtorrent's answers to post_*(), never waited for (report 27)
    struct Detail {
        std::vector<std::int64_t> progress;
        bool progressCurrent = false;   ///< answered after the last change of done or state
        bool filesWaited = false;       ///< currentFiles() said nullopt: torrentChanged on the answer
        std::vector<lt::download_priority_t> priorities;
        std::vector<lt::peer_info> peers;
        qint64 peersAt = 0;                             ///< rateNow() of the peers' answer
        std::map<QString, CounterRate> peerDown;        ///< by address (fastRate)
        std::vector<lt::announce_entry> trackers;
        int trackerAsks = 0;            ///< post_trackers without their alert yet
        int staleTrackerAsks = 0;       ///< of those, asked before our last edit: ignored
        std::vector<int> availability;
        bool lackWanted = false;        ///< the row shows its lackMap (noteLacking)
        lt::typed_bitfield<lt::piece_index_t> pieces;   ///< here at the last status, for that map
        std::array<QElapsedTimer, 4> asked;
    };
    enum class Ask { Files, Peers, Trackers, Availability };
    std::map<QString, Detail> details;
    /// added by add(), its add_torrent_alert not in yet: a row, no handle
    struct Adding {
        lt::info_hash_t hashes;
        std::shared_ptr<const lt::torrent_info> ti;
        bool prioritiesChanged = false;   ///< details' priorities go to libtorrent when it comes
        std::optional<lt::remove_flags_t> removed;   ///< removed meanwhile: removed when it comes
    };
    std::map<QString, Adding> adding;
    /// the torrents of the last run added at start, their add_torrent_alert not in yet
    QSet<QString> resuming;
    /// the metadata of @p id, also while it is being added; null: none yet. Never waits
    [[nodiscard]] std::shared_ptr<const lt::torrent_info> torrentFile(const QString& id) const
    {
        if (const lt::torrent_handle h = handle(id); h.is_valid())
            return h.torrent_file();   // a shared_ptr copy
        const auto a = adding.find(id);
        return a == adding.end() ? nullptr : a->second.ti;
    }
    /// info hashes of @p id, also while it is being added; empty: unknown
    [[nodiscard]] lt::info_hash_t hashesOf(const QString& id) const
    {
        if (const lt::torrent_handle h = handle(id); h.is_valid())
            return h.info_hashes();
        const auto a = adding.find(id);
        return a == adding.end() ? lt::info_hash_t{} : a->second.hashes;
    }
    /// the tracked id for @p hashes: prefers idOf(hashes), falling back to the v2 id
    /// when a hybrid torrent was initially added via a v2-only magnet
    [[nodiscard]] QString resolveId(const lt::info_hash_t& hashes) const
    {
        const QString id = BtTorrentView::idOf(hashes);
        if (handles.contains(id) || adding.contains(id) || resuming.contains(id))
            return id;
        if (hashes.has_v1() && hashes.has_v2()) {
            const QString v2Id = BtTorrentView::idOf(lt::info_hash_t(hashes.v2));
            if (handles.contains(v2Id) || adding.contains(v2Id) || resuming.contains(v2Id))
                return v2Id;
        }
        return id;
    }
    /// the id @p hashes are listed under (added or adding); empty: not listed
    [[nodiscard]] QString listedId(const lt::info_hash_t& hashes) const
    {
        const QString id = resolveId(hashes);
        // resuming: its save folder still probed, libtorrent gets it after
        if (handles.contains(id) || (adding.contains(id) && !adding.at(id).removed) || resuming.contains(id))
            return id;
        // a v2 hash of a hybrid listed under its v1 id; info_hashes() does not wait
        if (hashes.has_v2()) {
            for (const auto& [other, h] : handles)
                if (h.is_valid() && h.info_hashes().has_v2() && h.info_hashes().v2 == hashes.v2)
                    return other;
            for (const auto& [other, a] : adding)
                if (!a.removed && a.hashes.has_v2() && a.hashes.v2 == hashes.v2)
                    return other;
        }
        // a v1 hash of a hybrid listed under its v2 id (added via a v2-only magnet)
        if (hashes.has_v1()) {
            for (const auto& [other, h] : handles)
                if (h.is_valid() && h.info_hashes().has_v1() && h.info_hashes().v1 == hashes.v1)
                    return other;
            for (const auto& [other, a] : adding)
                if (!a.removed && a.hashes.has_v1() && a.hashes.v1 == hashes.v1)
                    return other;
        }
        return {};
    }
    /// posts the query for @p what unless asked within kDetailAskMs (or @p force)
    Detail& ask(const QString& id, Ask what, bool force = false)
    {
        Detail& dt = details[id];
        const lt::torrent_handle h = handle(id);
        QElapsedTimer& t = dt.asked[static_cast<std::size_t>(what)];
        if (!h.is_valid() || (!force && t.isValid() && t.elapsed() < kDetailAskMs))
            return dt;
        t.start();
        switch (what) {
        case Ask::Files:
            h.post_file_progress({});
            h.post_file_priorities();
            break;
        case Ask::Peers: h.post_peer_info(); break;
        case Ask::Trackers:
            ++dt.trackerAsks;
            h.post_trackers();
            break;
        case Ask::Availability:
            // piece_availability asserts without metadata
            if (const auto ti = h.torrent_file(); ti && ti->is_valid())
                h.post_piece_availability();
            break;
        }
        return dt;
    }
    /// our list after replace_trackers: answers still on their way show the old one
    void setCachedTrackers(const QString& id, std::vector<lt::announce_entry> trackers)
    {
        Detail& dt = details[id];
        dt.trackers = std::move(trackers);
        dt.staleTrackerAsks = dt.trackerAsks;
    }
    /// what an add knows already: trackers and priorities before libtorrent's first answer
    void seedDetail(const QString& id, const lt::add_torrent_params& p)
    {
        Detail& dt = details[id];
        if (dt.trackers.empty())
            for (std::size_t i = 0; i < p.trackers.size(); ++i) {
                lt::announce_entry a(p.trackers[i]);
                a.tier = static_cast<std::uint8_t>(i < p.tracker_tiers.size() ? p.tracker_tiers[i] : 0);
                dt.trackers.push_back(std::move(a));
            }
        if (dt.priorities.empty())
            dt.priorities = p.file_priorities;
    }
    /// BtTorrentView::files() of the cache, with priorities still on their way
    [[nodiscard]] QList<BtFileRow> fileRows(const QString& id, const Detail& dt)
    {
        const auto ti = torrentFile(id);
        if (!ti)
            return {};
        QList<BtFileRow> out = BtTorrentView::files(*ti, dt.progress, dt.priorities, dt.availability);
        if (const QString root = rootOf(id); !root.isEmpty())
            for (BtFileRow& f : out)
                f.path = withRoot(f.path, root);
        if (const auto hv = have.find(id); hv != have.end() && dt.lackWanted)
            for (BtFileRow& f : out)
                f.lacking = f.done < f.size
                    && BtTorrentView::fileLacks(ti->layout(), lt::file_index_t{f.index}, hv->second, dt.availability);
        // report what was asked for until libtorrent has applied it
        if (auto it = pendingPriorities.find(id); it != pendingPriorities.end()) {
            constexpr qint64 kPendingCapMs = 10'000;   // no alert (unchanged / failed): trust libtorrent again
            if (it->second.since.elapsed() > kPendingCapMs) {
                pendingPriorities.erase(it);
            } else {
                const auto& prio = it->second.priorities;
                for (BtFileRow& f : out)
                    if (f.index >= 0 && f.index < static_cast<int>(prio.size()))
                        f.priority = static_cast<int>(static_cast<std::uint8_t>(prio[static_cast<std::size_t>(f.index)]));
            }
        }
        return out;
    }
    /// the app's filter, set again at each start (session state does not keep it). Not as a
    /// lt::ip_filter: that is two set nodes a range, a second time beside the session's own
    std::vector<BtIpRange4> ipFilter4;
    std::vector<BtIpRange6> ipFilter6;
    [[nodiscard]] static lt::ip_filter ltFilter(const std::vector<BtIpRange4>& v4, const std::vector<BtIpRange6>& v6)
    {
        lt::ip_filter f;
        for (const BtIpRange4& r : v4)
            f.add_rule(lt::address_v4(r.first), lt::address_v4(r.last), lt::ip_filter::blocked);
        for (const BtIpRange6& r : v6)
            f.add_rule(lt::address_v6(r.first), lt::address_v6(r.last), lt::ip_filter::blocked);
        return f;
    }
    quint64 ipFilterGen = 0;   ///< the newest setIpFilter()
    quint64 uploadListGen = 0;   ///< the newest setUploadBlockList()
    quint64 blockedPeers = 0;

    [[nodiscard]] QString resumePath(const QString& id) const { return QDir(settings.stateDir).filePath(kResumeDir + QLatin1Char('/') + resumeName(id)); }
    [[nodiscard]] lt::torrent_handle handle(const QString& id) const
    {
        auto it = handles.find(id);
        return it == handles.end() || !it->second.is_valid() ? lt::torrent_handle{} : it->second;
    }
    /// addCandidate(): hidden, not kept across a restart
    QSet<QString> candidates;
    QHash<QString, QList<int>> candidateWanted;   ///< setCandidatePieces()
    /// magnet candidates: files at 0 (default_dont_download) until the first setCandidatePieces()
    QSet<QString> candidateMagnet;
    /// pieces held back while the files go back to the default (file_prio_alert), upload mode meanwhile
    QHash<QString, std::vector<lt::download_priority_t>> candidateHeld;
    QSet<QString> candidateFinished;   ///< all of them here: libtorrent left the seeds
    QSet<QString> candidateI2p;        ///< has or had I2P peers: no endpoint to dial them by
    QSet<QString> candidateRevive;     ///< asked for its resume data, to get its peers
    /// seen connected, dialled by us; the resume data leaves a dropped one out
    std::map<QString, std::set<lt::tcp::endpoint>> candidatePeers;
    static constexpr std::size_t kMaxCandidatePeers = 200;
    [[nodiscard]] bool candidateMisses(const QString& id) const
    {
        const auto hv = have.find(id);
        return std::ranges::any_of(candidateWanted.value(id), [&](int p) { return hv == have.end() || p >= hv->second.size() || !hv->second.testBit(p); });
    }
    /// More is wanted of a finished candidate: libtorrent does not dial the seeds it left again
    /// (its count of peers to dial is of when it was finished), so its peers go and come back.
    void reviveCandidate(const lt::torrent_handle& h, const QString& id)
    {
        if (!h.is_valid() || candidateRevive.contains(id))
            return;
        candidateRevive.insert(id);
        h.save_resume_data();
        ++outstandingResume;
    }
    void forgetCandidate(const QString& id)
    {
        candidateWanted.remove(id);
        candidateMagnet.remove(id);
        candidateHeld.remove(id);
        candidateFinished.remove(id);
        candidateI2p.remove(id);
        candidateRevive.remove(id);
        candidatePeers.erase(id);
    }
    void saveResume(const lt::torrent_handle& h, lt::resume_data_flags_t flags = lt::torrent_handle::save_info_dict)
    {
        if (!h.is_valid())
            return;
        const QString id = resolveId(h.info_hashes());
        if (candidates.contains(id) || storageHeld.contains(id))
            return;
        h.save_resume_data(flags);
        ++outstandingResume;
    }
    /// a torrent of the last run, its save folder probed on a worker before libtorrent gets it
    /// (a sleeping USB disk or offline share blocks a stat for seconds)
    struct Resume {
        lt::add_torrent_params atp;
        bool probe = false;        ///< had pieces: storageGone() decides
        bool lost = false;         ///< resumeLostPieces()
        bool userPaused = false;   ///< before start() touched the flags
        QString path;
        QBitArray pieces;
        std::map<int, QString> found;
        QString root;              ///< renamed root (BtRoots), else empty
    };
    /// bumped by start()/stop(): a probe answer of an older session is dropped
    quint64 resumeGen = 0;
    bool backgroundResumeReads = false;   ///< start() reads the resume files on a worker
    bool resumeReadPending = false;       ///< that read not back: every id counts as resuming
    bool dhtHeld = false;                 ///< DHT off until session.dat is back (pack())
    mutable bool savesHeld = false;       ///< a sidecar changed while the read was out
    /// sidecar saves wait for the read: a save now would drop the entries still on disk
    bool holdSave() const
    {
        if (!resumeReadPending)
            return false;
        savesHeld = true;
        return true;
    }
    /// the sidecars read, merged into what changed meanwhile; the DHT state handed over
    void adoptState(StateRead& st)
    {
        loadSeedLimits(st.options);
        loadLimitOverride(st.limitOverride);
        loadCategories(st.categories);
        loadI2pOnly(st.i2pOnly);
        loadI2pListWait(st.i2pListWait);
        loadLinks(st.links);
        loadLocated(st.located);
        loadStops(st.stops);
        loadRootWait(st.rootWait);
        loadDefaultListWait(st.defaultListWait);
        if (dhtHeld && ses) {
            dhtHeld = false;
            noteSavedDht(st);
            if (st.dht)
                ses->set_dht_state(std::move(*st.dht));
            if (settings.dht) {
                ses->apply_settings(pack(settings));   // the DHT on, its start servers as decided
            }
        }
        if (std::exchange(savesHeld, false)) {
            saveSeedLimits();
            saveLimitOverride();
            saveCategories();
            saveI2pOnly();
            saveI2pListWait();
            saveLinks();
            saveLocated();
            saveRootWait();
            saveStops();
            saveDefaultListWait();
        }
    }
    /// main thread, no disk: what the probe needs
    [[nodiscard]] Resume prepareResume(lt::add_torrent_params atp) const
    {
        // disk full or gone at the last run: writes are tried again
        atp.flags &= ~lt::torrent_flags::upload_mode;
        Resume r;
        if (resumeHadData(atp)) {
            const QString id = BtTorrentView::idOf(atp.ti ? atp.ti->info_hashes() : atp.info_hashes);
            r.probe = true;
            r.lost = resumeLostPieces(atp);
            r.userPaused = (atp.flags & lt::torrent_flags::paused) && !(atp.flags & lt::torrent_flags::auto_managed);
            r.path = QString::fromStdString(atp.save_path);
            r.root = atp.ti && atp.ti->is_valid() ? renamedRoot(atp.ti->layout(), atp.renamed_files) : QString();
            if (!r.lost)
                r.pieces = resumePieces(atp);
            if (const auto found = located.find(id); found != located.end())
                r.found = found->second;
        }
        r.atp = std::move(atp);
        return r;
    }
    /// readResumes()' torrents listed and handed to probeResumes(); @p late: read on a worker
    void resumesRead(BtSession* q, ResumeRead read, bool late)
    {
        for (const QString& redundant : read.redundantFiles)
            BackgroundFileWriter::instance().removeWithBak(redundant);

        // Hybrid torrents added via a v2-only magnet in the previous run were stored under
        // their v2 id; migrate their sidecars and resume file to the canonical v1 id.
        bool seedLimitsDirty = false;
        bool limitOverrideDirty = false;
        bool categoriesDirty = false;
        bool i2pOnlyDirty = false;
        bool i2pListWaitDirty = false;
        bool linksDirty = false;
        bool locatedDirty = false;
        bool stopsDirty = false;
        bool rootWaitDirty = false;
        bool defaultListWaitDirty = false;
        for (auto& [id, entry] : read.loaded) {
            const QString& v1Id = id;
            const lt::info_hash_t hashes = entry.atp.ti ? entry.atp.ti->info_hashes() : entry.atp.info_hashes;
            if (hashes.has_v1() && hashes.has_v2()) {
                const QString v2Id = BtTorrentView::idOf(lt::info_hash_t(hashes.v2));
                if (!v2Id.isEmpty() && v2Id != v1Id) {
                    auto migrateMap = [&v1Id, &v2Id](auto& map, bool& dirty) {
                        if (auto node = map.extract(v2Id); !node.empty()) {
                            if (!map.contains(v1Id)) {
                                node.key() = v1Id;
                                map.insert(std::move(node));
                            }
                            dirty = true;
                        }
                    };
                    auto migrateSet = [&v1Id, &v2Id](QSet<QString>& set, bool& dirty) {
                        if (set.remove(v2Id)) {
                            set.insert(v1Id);
                            dirty = true;
                        }
                    };
                    migrateMap(i2pOnly, i2pOnlyDirty);
                    migrateMap(located, locatedDirty);
                    migrateMap(links, linksDirty);
                    migrateMap(seedLimits, seedLimitsDirty);
                    migrateMap(categories, categoriesDirty);
                    migrateMap(i2pListWait, i2pListWaitDirty);
                    migrateSet(limitOverride, limitOverrideDirty);
                    migrateSet(stopAtMeta, stopsDirty);
                    migrateSet(rootWait, rootWaitDirty);
                    migrateSet(defaultListWait, defaultListWaitDirty);
                }
            }
            // added meanwhile (late read): that one's file stays
            if (late && !listedId(hashes).isEmpty())
                continue;
            const QString v1Path = resumePath(id);
            if (!entry.canonical && QFileInfo(entry.filePath) != QFileInfo(v1Path)) {
                BackgroundFileWriter::instance().flush();
                if (!QFileInfo::exists(v1Path) && QFile::rename(entry.filePath, v1Path)) {
                    const QString oldBak = entry.filePath + QStringLiteral(".bak");
                    const QString newBak = v1Path + QStringLiteral(".bak");
                    if (QFileInfo::exists(oldBak)) {
                        QFile::remove(newBak);
                        (void)QFile::rename(oldBak, newBak);
                    }
                } else {
                    lt::error_code rawEc;
                    QByteArray raw = readAll(entry.filePath);
                    (void)readResume(raw, rawEc);
                    if (rawEc)
                        raw = readAll(entry.filePath + QStringLiteral(".bak"));
                    if (!raw.isEmpty()) {
                        BackgroundFileWriter::instance().discard(v1Path);
                        if (BackgroundFileWriter::saveFileKeepBak(v1Path, raw))
                            BackgroundFileWriter::instance().removeWithBak(entry.filePath);
                    }
                }
            }
        }

        std::vector<Impl::Resume> resumes;
        resumes.reserve(read.loaded.size());
        for (auto& [id, entry] : read.loaded) {
            // added meanwhile (late read): that one stays
            if (late && !listedId(entry.atp.ti ? entry.atp.ti->info_hashes() : entry.atp.info_hashes).isEmpty())
                continue;
            // stored "//nas/share" from older builds gets native separators too
            entry.atp.save_path = toLtPath(entry.atp.save_path.empty() ? settings.downloadDir : QString::fromStdString(entry.atp.save_path));
            lt::add_torrent_params& atp = resumes.emplace_back(prepareResume(std::move(entry.atp))).atp;
            if (atp.ti) {
                (void)roots.claim(atp);   // before a new torrent can take it
                rootWaitDirty |= rootWait.remove(id);
            } else if (rootWait.contains(id)) {
                roots.allow(atp.info_hashes);
            }
            if (stopAtMeta.contains(id)) {
                if (!atp.ti) {
                    atp.flags |= lt::torrent_flags::default_dont_download;
                } else {
                    // metadata came in, the stop did not make it to disk
                    atp.flags |= lt::torrent_flags::paused;
                    atp.flags &= ~lt::torrent_flags::auto_managed;
                    atp.file_priorities.assign(static_cast<std::size_t>(atp.ti->num_files()), lt::default_priority);
                    stopAtMeta.remove(id);
                    stopsDirty = true;
                }
            }
            settleI2pList(atp, id);
            settleDefaultList(atp, id);
            // older runs put all I2P trackers in one tier: only the first one was asked
            BtAddSource::spreadI2pTiers(atp.trackers, atp.tracker_tiers);
            defaultConnections(atp);
            const lt::info_hash_t resumed = atp.ti ? atp.ti->info_hashes() : atp.info_hashes;
            if (const auto strict = i2pOnly.find(id); strict != i2pOnly.end()) {
                peerGate.setStrict(resumed, true);
                if (strict->second.flagsSet & lt::torrent_flags::disable_pex) {
                    atp.flags &= ~lt::torrent_flags::disable_pex;
                    strict->second.flagsSet &= ~lt::torrent_flags::disable_pex;
                    i2pOnlyDirty = true;
                }
            }
            // listed (isResuming, listedId) while the probe runs
            resuming.insert(id);
        }
        if (seedLimitsDirty)
            saveSeedLimits();
        if (limitOverrideDirty)
            saveLimitOverride();
        if (categoriesDirty)
            saveCategories();
        if (i2pOnlyDirty)
            saveI2pOnly();
        if (i2pListWaitDirty)
            saveI2pListWait();
        if (linksDirty)
            saveLinks();
        if (locatedDirty)
            saveLocated();
        if (stopsDirty)
            saveStops();
        if (rootWaitDirty)
            saveRootWait();
        if (defaultListWaitDirty)
            saveDefaultListWait();
        logInfo(QStringLiteral("BitTorrent: libtorrent %1 started, port %2, %3 torrent(s) resumed")
                    .arg(QLatin1StringView(LIBTORRENT_VERSION))
                    .arg(settings.listenPort)
                    .arg(resumes.size()));
        emit q->statusChanged();
        probeResumes(q, std::move(resumes));
    }
    /// save folders of @p resumes probed on a worker, then handed to libtorrent. None with
    /// pieces: at once
    void probeResumes(BtSession* q, std::vector<Resume> resumes)
    {
        const quint64 gen = ++resumeGen;
        if (std::ranges::none_of(resumes, &Resume::probe)) {
            addResumed(gen, std::move(resumes), {});
            return;
        }
        // shared: QRunnable wants a copyable lambda
        auto shared = std::make_shared<std::vector<Resume>>(std::move(resumes));
        auto guard = alive;
        QThreadPool::globalInstance()->start([guard, q, gen, shared] {
            QElapsedTimer took;
            took.start();
            std::vector<bool> gone;
            gone.reserve(shared->size());
            for (const Resume& r : *shared)
                gone.push_back(r.probe && bt::storageGone(r.path, r.atp.ti.get(), r.pieces, r.atp.file_priorities, r.found, r.root));
            const qint64 ms = took.elapsed();
            postToSession(guard, q, [gen, shared, gone = std::move(gone), ms](BtSession* self) {
                if (ms >= 2000)
                    logInfo(QStringLiteral("BitTorrent: save folders answered after %1 s (disk asleep?)").arg(ms / 1000));
                self->d->addResumed(gen, std::move(*shared), gone);
            });
        });
    }
    void addResumed(quint64 gen, std::vector<Resume> resumes, const std::vector<bool>& gone)
    {
        // stopped or started again meanwhile
        if (gen != resumeGen || !ses)
            return;
        for (std::size_t i = 0; i < resumes.size(); ++i) {
            Resume& r = resumes[i];
            holdIfStorageGone(r, i < gone.size() && gone[i]);
            const QString id = resolveId(r.atp.ti ? r.atp.ti->info_hashes() : r.atp.info_hashes);
            seedDetail(id, r.atp);
            noteLimits(id, r.atp);
            dropDhtNames(r.atp);
            ses->async_add_torrent(std::move(r.atp));
        }
    }
    /// a resumed torrent whose disk is gone: held paused, its resume data kept as is. Pieces
    /// wiped by a check of the missing files (older builds): libtorrent checks the files again
    void holdIfStorageGone(Resume& r, bool gone)
    {
        if (!r.probe)
            return;
        lt::add_torrent_params& atp = r.atp;
        const QString id = BtTorrentView::idOf(atp.ti ? atp.ti->info_hashes() : atp.info_hashes);
        const QString name = QString::fromStdString(atp.ti ? atp.ti->name() : atp.name);
        if (gone) {
            atp.flags |= lt::torrent_flags::paused;
            atp.flags &= ~lt::torrent_flags::auto_managed;
            storageHeld.insert(id, Held{!r.userPaused, true});
            logWarning(QStringLiteral("BitTorrent: %1 held, save folder not available: %2").arg(name, r.path));
            return;
        }
        if (r.lost) {
            atp.have_pieces.clear();
            atp.verified_pieces.clear();
            atp.unfinished_pieces.clear();
            logWarning(QStringLiteral("BitTorrent: %1 resume data lost its pieces, checking the files").arg(name));
        }
    }
    /// held @p id: is its storage back? On a worker; back → released (and resumed when
    /// @p resume, or when it ran before the hold)
    void probeHeld(BtSession* q, const QString& id, bool byUser)
    {
        const auto r = rows.find(id);
        if (!storageHeld.contains(id) || r == rows.end())
            return;
        if (byUser)
            storageHeld[id].resume = true;
        if (heldProbing.contains(id))
            return;
        heldProbing.insert(id);
        const auto dt = details.find(id);
        const auto bits = have.find(id);
        auto guard = alive;
        QThreadPool::globalInstance()->start(
            [guard, q, id, byUser, path = r->second.savePath, ti = torrentFile(id),
             pieces = bits != have.end() ? bits->second : QBitArray(),
             prio = dt != details.end() ? dt->second.priorities : std::vector<lt::download_priority_t>(),
             found = located.contains(id) ? located.at(id) : std::map<int, QString>(), root = rootOf(id)] {
                // what libtorrent holds may be no piece (rejected resume data): any file counts then
                const bool gone = bt::storageGone(path, ti.get(), pieces.count(true) > 0 ? pieces : QBitArray(), prio, found, root);
                postToSession(guard, q, [id, gone, byUser](BtSession* self) {
                    self->d->heldProbed(id, gone, byUser);
                });
            });
    }
    void heldProbed(const QString& id, bool gone, bool byUser)
    {
        heldProbing.remove(id);
        const auto held = storageHeld.constFind(id);
        const auto h = handle(id);
        if (held == storageHeld.cend() || !h.is_valid())
            return;
        const QString name = rows.contains(id) ? rows[id].name : id;
        if (gone) {
            if (byUser)
                logWarning(QStringLiteral("BitTorrent: %1 not resumed, save folder still not available").arg(name));
            return;
        }
        const Held was = held.value();
        storageHeld.erase(held);
        logInfo(QStringLiteral("BitTorrent: %1 save folder available again%2")
                    .arg(name, was.recheck ? QStringLiteral(", checking the files") : QString()));
        h.clear_error();
        h.unset_flags(lt::torrent_flags::upload_mode);
        // held at load, libtorrent rejected the resume data of the missing files: pieces from a check
        if (was.recheck)
            h.force_recheck();
        if (was.resume) {
            h.set_flags(lt::torrent_flags::auto_managed);
            h.resume();
        }
        h.post_status();
    }
    [[nodiscard]] QString optionsPath() const { return QDir(settings.stateDir).filePath(kOptionsFile); }
    void loadSeedLimits(const QJsonDocument& doc);
    void saveSeedLimits() const;
    [[nodiscard]] QString limitOverridePath() const { return QDir(settings.stateDir).filePath(kLimitOverrideFile); }
    void loadLimitOverride(const QJsonDocument& doc);
    void saveLimitOverride() const;
    [[nodiscard]] QString categoriesPath() const { return QDir(settings.stateDir).filePath(kCategoriesFile); }
    void loadCategories(const QJsonDocument& doc);
    void saveCategories() const;
    [[nodiscard]] int categoryOf(const QString& id) const
    {
        const auto it = categories.find(id);
        return it != categories.end() ? it->second : 0;
    }
    [[nodiscard]] QString i2pOnlyPath() const { return QDir(settings.stateDir).filePath(kI2pOnlyFile); }
    void loadI2pOnly(const QJsonDocument& doc);
    void saveI2pOnly() const;
    /// magnets without metadata: URLs of the I2P list added so far; empty = list held back
    std::map<QString, QStringList> i2pListWait;
    [[nodiscard]] QString i2pListWaitPath() const { return QDir(settings.stateDir).filePath(kI2pListWaitFile); }
    void loadI2pListWait(const QJsonDocument& doc)
    {
        const QJsonObject root = doc.object();
        for (auto it = root.begin(); it != root.end(); ++it) {
            QStringList urls;
            for (const QJsonValue& v : it.value().toArray())
                urls << v.toString();
            i2pListWait.try_emplace(it.key(), urls);
        }
    }
    void saveI2pListWait() const
    {
        if (holdSave())
            return;
        QJsonObject root;
        for (const auto& [id, urls] : i2pListWait)
            if (!candidates.contains(id))   // not kept
                root.insert(id, QJsonArray::fromStringList(urls));
        if (root.isEmpty()) {
            BackgroundFileWriter::instance().removeWithBak(i2pListWaitPath());
            return;
        }
        writeQueued(i2pListWaitPath(), QJsonDocument(root).toJson(QJsonDocument::Compact));
    }
    void forgetI2pListWait(const QString& id)
    {
        if (i2pListWait.erase(id) > 0)
            saveI2pListWait();
    }
    /// resume data with metadata, the wait not settled before the core stopped
    void settleI2pList(lt::add_torrent_params& atp, const QString& id)
    {
        const auto it = i2pListWait.find(id);
        if (!atp.ti || it == i2pListWait.end())
            return;
        atp.tracker_tiers.resize(atp.trackers.size(), 0);
        if (atp.ti->priv()) {
            for (std::size_t i = atp.trackers.size(); i-- > 0;) {
                if (!it->second.contains(QString::fromStdString(atp.trackers[i])))
                    continue;
                atp.trackers.erase(atp.trackers.begin() + static_cast<std::ptrdiff_t>(i));
                atp.tracker_tiers.erase(atp.tracker_tiers.begin() + static_cast<std::ptrdiff_t>(i));
            }
        } else if (it->second.isEmpty() && settings.i2pEnabled
                   && (settings.i2pMixed || (atp.flags & lt::torrent_flags::i2p_torrent))) {
            for (const QString& url : settings.i2pTrackers) {
                const std::string u = url.trimmed().toStdString();
                if (u.empty() || std::ranges::find(atp.trackers, u) != atp.trackers.end())
                    continue;
                atp.trackers.push_back(u);
                atp.tracker_tiers.push_back(0);
            }
        }
        i2pListWait.erase(it);
        saveI2pListWait();
    }
    /// a new torrent I2P only: clearnet trackers and web seeds out of @p atp into @p s
    static void stripForI2pOnly(lt::add_torrent_params& atp, I2pOnly& s);
    /// @p id (listed) becomes strict I2P only, or sets aside what came since. Sync calls
    void enterI2pOnly(const QString& id, const lt::torrent_handle& h);
    /// @p id back to what it had before it was strict; no-op when it is not
    void leaveI2pOnly(const QString& id, const lt::torrent_handle& h);
    BtAddResult add(BtSession& q, lt::add_torrent_params atp, const QString& savePath, bool paused,
                    std::optional<bool> i2pOnlyArg, std::optional<bool> stopAfterMetadata,
                    const QString& link = {}, const QList<int>& wanted = {}, bool ownRoot = false);
    /// switch @p wanted files of a listed torrent on, the others as they are
    void wantFiles(const lt::torrent_handle& h, const QString& id, const QList<int>& wanted);
    void enforceSeedLimits(const lt::torrent_status& st, const BtTorrentRow& row);
    struct SeedLimitHit {
        bool ratio = false;
        bool time = false;
        bool seeds = false;
        [[nodiscard]] bool any() const { return ratio || time || seeds; }
    };
    [[nodiscard]] SeedLimitHit seedLimitHit(const BtTorrentRow& row) const;
    /// tracker alerts of .i2p trackers: remember an INVALID_KEY, forget it on a reply
    void noteI2pName(const lt::alert* a);
    /// announce the remembered misses again, past libtorrent's backoff
    void retryI2pNames();
    /// announce the trackers that waited for the SAM session again
    void retryI2pEndpointWaits();
    /// settings as a pack, with the setRateLimits() caps over the configured ones
    [[nodiscard]] lt::settings_pack pack(const BtSettings& s) const;
    /// bytes/s of one counter over at least @p windowMs, from rateSamples
    [[nodiscard]] qint64 rate(qint64 RateSample::*field, qint64 windowMs) const;
    /// Statistics' session BtCounters; null without a core (tests)
    [[nodiscard]] static BtCounters* counters();
    /// fold @p now, already in rateSamples, into the statistics; @p prev null = first since start
    void countSample(const RateSample* prev, const RateSample& now, qint64 peers) const;
    /// comment, creator and creation date by id: in add_torrent_params since 2.1
    struct Meta {
        QString comment;
        QString creator;
        qint64 createdAt = 0;
    };
    std::map<QString, Meta> meta;
    void noteMeta(const QString& id, const lt::add_torrent_params& p)
    {
        if (!p.comment.empty() || !p.created_by.empty() || p.creation_date != 0)
            meta[id] = {QString::fromStdString(p.comment), QString::fromStdString(p.created_by),
                        static_cast<qint64>(p.creation_date)};
    }
    /// Parts no connected peer has: red in the bar. Counts are asked only while the swarm holds
    /// less than one copy; the answer redraws the row (piece_availability_alert).
    void noteLacking(BtTorrentRow& r, const lt::torrent_status& st)
    {
        const bool partial = st.has_metadata && !r.paused && st.num_peers > 0
            && st.state == lt::torrent_status::downloading && st.distributed_copies >= 0.f && st.distributed_copies < 1.f;
        const auto dt = details.find(r.id);
        if (!partial) {
            if (dt != details.end())
                dt->second.lackWanted = false;
            return;
        }
        Detail& detail = dt != details.end() ? dt->second : details[r.id];
        detail.lackWanted = true;
        detail.pieces = st.pieces;
        r.lackMap = BtTorrentView::lackMap(st.pieces, detail.availability);
        if (const QElapsedTimer& t = detail.asked[static_cast<std::size_t>(Ask::Availability)]; !t.isValid() || t.elapsed() >= kLackAskMs)
            ask(r.id, Ask::Availability, true);
    }
    /// BtTorrentView::row() plus what torrent_info no longer has, and the session upload
    [[nodiscard]] BtTorrentRow row(const lt::torrent_status& st)
    {
        BtTorrentRow r = BtTorrentView::row(st);
        r.id = resolveId(st.info_hashes);
        // savePath/name is where it is, for everyone who asks
        if (const QString root = roots.rootOf(st.info_hashes); !root.isEmpty())
            r.name = root;
        CounterRate& down = torrentDown[r.id];
        down.add(rateNow(), st.total_payload_download);
        r.rateDown = fastRate(down, r.rateDown);
        CounterRate& up = torrentUp[r.id];
        up.add(rateNow(), st.total_payload_upload);
        r.rateUp = fastRate(up, r.rateUp);
        noteLacking(r, st);
        if (storageHeld.contains(r.id)) {
            r.state = BtState::Error;
            r.error = QStringLiteral("Save folder not available: %1").arg(r.savePath);
        }
        if (auto it = meta.find(r.id); it != meta.end()) {
            r.comment = it->second.comment;
            r.creator = it->second.creator;
            r.createdAt = it->second.createdAt;
        }
        static const std::vector<lt::download_priority_t> kAllWanted;
        const auto pending = pendingPriorities.find(r.id);
        const auto dt = details.find(r.id);
        BtTorrentView::exactBytes(r, st, pending != pendingPriorities.end() ? pending->second.priorities
                                         : dt != details.end()            ? dt->second.priorities
                                                                          : kAllWanted);
        const qint64 base = sessionUpBase.try_emplace(r.id, r.uploaded).first->second;
        r.sessionUploaded = std::max<qint64>(0, r.uploaded - base);
        if (const auto w = moveWatch.find(r.id); w != moveWatch.end() && r.state == BtState::Moving)
            r.moveProgress = w->second.progress;
        r.tracker = QString::fromStdString(st.current_tracker);
        return r;
    }
    /// Per-torrent limits as given to libtorrent: its getters wait for its thread
    struct Limits {
        int down = 0;   ///< bytes/s, <= 0 none
        int up = 0;
        int peers = 0;
        int uploads = 0;
    };
    std::map<QString, Limits> limits;
    /// before the add: add_torrent_alert's params come without the limits
    void noteLimits(const QString& id, const lt::add_torrent_params& p)
    {
        limits[id] = {p.download_limit, p.upload_limit, p.max_connections, p.max_uploads};
    }
    /// upload slots per torrent for libtorrent; -1 = no limit
    static int uploadSlots(const BtSettings& s) { return s.maxUploadsPerTorrent > 0 ? s.maxUploadsPerTorrent : -1; }
    /// libtorrent reports -1 (no limit) back as kLtNoLimit
    static bool sameSlots(int a, int b) { return (a <= 0 || a >= kLtNoLimit) ? (b <= 0 || b >= kLtNoLimit) : a == b; }
    /// unset or unlimited per-torrent connections → the configured default; IP filter on
    void defaultConnections(lt::add_torrent_params& atp) const
    {
        if (atp.max_connections <= 0 || atp.max_connections >= kLtNoLimit)
            atp.max_connections = settings.maxConnectionsPerTorrent;
        // no per-torrent override: always the configured slots, also over resume data
        // resume data keeps a torrent's own slots; else the default
        if (atp.max_uploads <= 0 || atp.max_uploads >= kLtNoLimit)
            atp.max_uploads = uploadSlots(settings);
        // the app's IP filter for every torrent, also one whose resume data had it off (#177)
        atp.flags |= lt::torrent_flags::apply_ip_filter;
    }
};

BtSession::BtSession(QObject* parent)
    : QObject(parent)
    , d(std::make_unique<Impl>())
{
    d->timer = new QTimer(this);
    d->timer->setInterval(kTickMs);
    connect(d->timer, &QTimer::timeout, this, &BtSession::tick);
    d->uploadGuard = std::make_unique<BtUploadGuard>([guard = d->alive, this](const BtUploadBan& ban) {
        Impl::postToSession(guard, this, [ban](BtSession* self) { self->noteUploadBan(ban); });
    });
}

BtSession::~BtSession()
{
    {
        QMutexLocker lock(&d->alive->mutex);
        d->alive->alive = false;
    }
    stopInBackground();
    if (d->leaveThreads && *d->closing) {
        // they still use our plugins: kept until the process ends
        d->closer.detach();
        static_cast<void>(d.release());
        return;
    }
    waitStopped();
}

void BtSession::start(const BtSettings& settings)
{
    if (d->ses)
        return;
    waitStopped();   // the last session's threads still use our plugins
    d->settings = settings;
    // the sidecars of the last run fill these: what a stop left is not merged in again
    d->seedLimits.clear();
    d->limitOverride.clear();
    d->categories.clear();
    d->i2pOnly.clear();
    d->i2pListWait.clear();
    d->links.clear();
    d->located.clear();
    d->stopAtMeta.clear();
    d->rootWait.clear();
    d->roots.clear();
    d->defaultListWait.clear();
    d->savesHeld = false;

    // the daemon: session.dat, sidecars and resume files read on a worker (a sleeping
    // disk held the core's IPC port ~20 s); the DHT starts once its state is back
    d->dhtSeen = 0;
    d->dhtLookup = true;
    d->dhtKnown.clear();
    d->dhtKnownSeen = 0;
    std::optional<StateRead> state;
    lt::session_params params;
    if (!d->backgroundResumeReads) {
        state = readState(settings.stateDir, true);
        d->noteSavedDht(*state);
        if (state->dht)
            params.dht_state = std::move(*state->dht);
    }
    d->dhtHeld = d->backgroundResumeReads;
    params.settings = d->pack(settings);
    params.ip_filter = Impl::ltFilter(d->ipFilter4, d->ipFilter6);
    // bound interface gone: start paused, applySettings() resumes
    if (settings.networkBlocked)
        params.flags |= lt::session::paused;
    d->blockedPeers = 0;
    params.extensions = extensions(settings, d->peerGate);
    params.extensions.push_back(BtJoinDiskIo::pumpPlugin([impl = d.get()] { return impl->io.load(); },
                                                          [impl = d.get()] { impl->diskJobs->setEnding(); }));
    params.extensions.push_back(d->peerGate.plugin());
    d->uploadGuard->configure({settings.antiLeech, settings.banLeecherClients, settings.antiLeechSkipPrivate,
                               settings.leechLimits});
    params.extensions.push_back(d->uploadGuard->plugin());
    params.disk_io_constructor = BtJoinDiskIo::constructor([this](BtJoinDiskIo* io) {
        d->io = io;
        d->diskJobs = io->jobs();
        io->setPlacer([roots = &d->roots](const lt::torrent_info& ti, std::string_view savePath, lt::renamed_files& renames) {
            roots->place(ti, QString::fromUtf8(savePath.data(), qsizetype(savePath.size())), renames);
        });
    });
    try {
        d->ses = std::make_unique<lt::session>(std::move(params));
    } catch (const std::exception& e) {
        logError(QStringLiteral("BitTorrent: libtorrent did not start: %1").arg(QString::fromUtf8(e.what())));
        d->ses.reset();
        d->io = nullptr;
        return;
    }
    // late join verdicts back at once, not at the next tick (#152). A weak handle: no-op
    // (throws) once the session is gone
    if (BtJoinDiskIo* io = d->io.load())
        io->setWake([h = lt::session_handle(*d->ses)]() mutable {
            try {
                h.post_dht_stats();
            } catch (const std::exception&) {
            }
        });
    // libtorrent's thread: only wake ours (research doc §5.2)
    d->ses->set_alert_notify([this] { QMetaObject::invokeMethod(this, &BtSession::drainAlerts, Qt::QueuedConnection); });

    // the torrents of the last run: their save folders probed after the read
    d->ticks = 0;
    d->timer->start();
    if (state) {
        d->adoptState(*state);
        d->resumesRead(this, std::move(state->resumes), false);
        return;
    }
    d->resumeReadPending = true;
    emit statusChanged();
    QThreadPool::globalInstance()->start([guard = d->alive, this, gen = d->resumeGen, dir = settings.stateDir] {
        auto read = std::make_shared<StateRead>(readState(dir, true));
        Impl::postToSession(guard, this, [gen, read](BtSession* self) {
            if (gen != self->d->resumeGen || !self->d->ses)
                return;   // stopped meanwhile: the files stay for the next start
            self->d->resumeReadPending = false;
            self->d->adoptState(*read);
            self->d->resumesRead(self, std::move(read->resumes), true);
        });
    });
}

void BtSession::stop()
{
    stopInBackground();
    waitStopped();
}

bool BtSession::isClosing() const
{
    return *d->closing;
}

void BtSession::waitStopped()
{
    if (d->closer.joinable())
        d->closer.join();
    d->leaveThreads = false;
}

bool BtSession::waitForWrites()
{
    // trackers and peers get their time too
    const qint64 graceMs = std::max<qint64>(kReadGraceMs, d->settings.stopTrackerTimeoutSecs * 1000LL + 500);
    qint64 nextLogMs = graceMs;
    // Idea, discarded: give up once the write count has not moved for ~30 s (seen: 702 writes
    // stuck 80 s on an rclone mount). Would drop writes of a mount that recovers before the
    // quit deadline
    while (*d->closing) {
        const qint64 ms = d->closingSince.elapsed();
        // allStopped() first: no write comes after it (a pause alone does not count)
        if (ms >= graceMs && d->diskJobs->allStopped() && d->diskJobs->mustFinish() == 0) {
            const QString open = openDiskJobs();
            logInfo(QStringLiteral("BitTorrent: all data written, not waiting for %1")
                        .arg(open.isEmpty() ? QStringLiteral("open connections") : open));
            d->leaveThreads = true;
            return false;
        }
        if (ms >= nextLogMs) {
            nextLogMs = ms + kWaitLogMs;
            logInfo(QStringLiteral("BitTorrent: still waiting after %1 s: %2").arg(argStr(ms / 1000), openDiskJobs()));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    waitStopped();
    return true;
}

QString BtSession::openDiskJobs() const
{
    return d->diskJobs->summary();
}

void BtSession::stopInBackground()
{
    if (!d->ses)
        return;
    d->endLocates(*this);
    d->endRenames(*this);
    d->timer->stop();
    d->ses->pause();
    // read still out: the sidecars changed meanwhile merged now (resume folder made)
    const bool readOut = std::exchange(d->resumeReadPending, false);
    if (readOut) {
        d->dhtHeld = false;
        StateRead st = readState(d->settings.stateDir, false);
        d->adoptState(st);
    }
    // what alerts queued lands first: the writes below must not be overtaken. Its own files:
    // was all, 67 s behind a hoster file on a cloud mount
    BackgroundFileWriter::instance().flushUnder(d->settings.stateDir);
    for (const auto& [id, h] : d->handles) {
        // a check that found no good piece is no change to libtorrent: saved anyway
        auto flags = lt::resume_data_flags_t(lt::torrent_handle::save_info_dict);
        if (!d->checkingFiles(id))
            flags |= lt::torrent_handle::only_if_modified;
        d->saveResume(h, flags);
    }

    // drain until every resume data came, or the time is up
    QElapsedTimer waited;
    waited.start();
    while ((d->outstandingResume > 0 || !d->adding.empty()) && waited.elapsed() < kStopWaitMs) {
        if (!d->ses->wait_for_alert(lt::milliseconds(200)))
            continue;
        std::vector<lt::alert*> alerts;
        d->ses->pop_alerts(&alerts);
        for (lt::alert* a : alerts) {
            if (auto* at = lt::alert_cast<lt::add_torrent_alert>(a)) {
                // added just before the stop: its resume data, or it is gone at the next start
                const auto& p = at->params;
                const QString id = at->handle.is_valid() ? d->resolveId(at->handle.info_hashes())
                                                         : d->resolveId(p.ti ? p.ti->info_hashes() : p.info_hashes);
                const auto pending = d->adding.extract(id);
                if (at->error || pending.empty())
                    continue;
                if (pending.mapped().removed) {
                    d->ses->remove_torrent(at->handle, *pending.mapped().removed);
                    continue;
                }
                if (pending.mapped().prioritiesChanged)
                    at->handle.prioritize_files(d->details[id].priorities);
                d->handles[id] = at->handle;   // its resume data is kept
                d->saveResume(at->handle);
            } else if (auto* rd = lt::alert_cast<lt::save_resume_data_alert>(a)) {
                --d->outstandingResume;
                // a candidate's is for its peers only, also of one removed meanwhile
                if (const QString id = d->resolveId(rd->params.info_hashes);
                    d->handles.contains(id) && !d->candidates.contains(id) && !d->storageHeld.contains(id)) {
                    trimUnfinishedCheck(rd->params);
                    writeAtomic(d->resumePath(id), lt::write_resume_data_buf(rd->params));
                }
            } else if (lt::alert_cast<lt::save_resume_data_failed_alert>(a)) {
                --d->outstandingResume;
            }
        }
    }
    if (d->outstandingResume > 0)
        logWarning(QStringLiteral("BitTorrent: %1 torrent(s) without fresh resume data at stop").arg(d->outstandingResume));

    // DHT never had its state: session.dat stays as it is
    if (!readOut)
        d->saveDhtState();

    d->ses->set_alert_notify([] {});
    // the pump stops before the disk I/O goes
    d->io = nullptr;
    // the proxy's destructor waits for libtorrent's threads, the last disk job included:
    // a read on a slow mount takes half a minute. On a thread of its own
    lt::session_proxy proxy = d->ses->abort();
    d->ses.reset();
    *d->closing = true;
    d->closingSince.start();
    d->closer = std::thread([proxy = std::move(proxy), closing = d->closing]() mutable {
        {
            const lt::session_proxy last = std::move(proxy);
        }
        *closing = false;
    });
    d->handles.clear();
    d->adding.clear();
    d->resuming.clear();
    d->resumeReadPending = false;
    ++d->resumeGen;   // a probe still out: its torrents stay in their resume files
    d->rows.clear();
    d->details.clear();
    d->pendingPriorities.clear();
    d->storageHeld.clear();
    d->heldProbing.clear();
    d->errorProbing.clear();
    d->moving.clear();
    d->moveWatch.clear();
    d->candidates.clear();
    d->candidateWanted.clear();
    d->candidateMagnet.clear();
    d->candidateHeld.clear();
    d->candidateFinished.clear();
    d->candidateI2p.clear();
    d->candidateRevive.clear();
    d->candidatePeers.clear();
    d->finishFlush.clear();
    d->finishDownload.clear();
    d->fileFlush.clear();
    d->flushing.clear();
    d->unflushed.clear();
    d->limits.clear();
    d->flushingPieces.clear();
    d->streamFocus.clear();
    d->have.clear();
    d->partial.clear();
    d->checkWaited.clear();
    d->checked.clear();
    d->checkSaved.clear();
    d->recheckDue.clear();
    d->torrentDown.clear();
    d->torrentUp.clear();
    d->i2pOnlySweep.clear();
    d->metaStopped.clear();
    // cancelled at the top already; a run started since still answers its caller
    while (!d->locating.empty())
        d->cancelLocate(d->locating.begin()->first);
    d->deleteAfter.clear();
    d->lastFileError.clear();
    d->lastFileErrorAt.invalidate();
    d->i2pNameMisses.clear();
    d->i2pEndpointWaits.clear();
    d->outstandingResume = 0;
    d->listenSockets.clear();
    d->randomPort = 0;
    d->dhtNodes = 0;
    d->dhtNodesBySocket.clear();
    d->externalIPv4.clear();
    d->externalIPv6.clear();
    d->rateSamples.clear();
    d->meta.clear();
    logInfo(QStringLiteral("BitTorrent: stopped"));
    emit statusChanged();
}

bool BtSession::isRunning() const
{
    return d->ses != nullptr;
}

bool BtSession::isResuming(const QString& id) const
{
    return d->resumeReadPending || d->resuming.contains(id);
}

void BtSession::setBackgroundResumeReads(bool on)
{
    d->backgroundResumeReads = on;
}

void BtSession::applySettings(const BtSettings& settings)
{
    const int oldPerTorrent = d->settings.maxConnectionsPerTorrent;
    const int oldUploadsPerTorrent = d->settings.maxUploadsPerTorrent;
    const bool wasBlocked = d->settings.networkBlocked;
    const bool wasPreviewFirst = d->settings.previewPiecesFirst;
    const bool hadDht = d->settings.dht && !d->dhtHeld;
    if (d->settings.i2pSamHost != settings.i2pSamHost || d->settings.i2pSamPort != settings.i2pSamPort
        || d->settings.i2pEnabled != settings.i2pEnabled)
        d->i2pError.clear();
    // a new global limit is the user's word: it applies again
    if (d->settings.seedRatioPercent != settings.seedRatioPercent
        || d->settings.seedTimeLimitMinutes != settings.seedTimeLimitMinutes
        || d->settings.seedMinSeeds != settings.seedMinSeeds) {
        // state read still out: loadLimitOverride() sees the other limits
        if (!d->limitOverride.isEmpty()) {
            d->limitOverride.clear();
            d->saveLimitOverride();
        }
    }
    // libtorrent reopens every socket then; a bound address alone reopens only its own
    const auto proxied = [](const BtSettings& s) {
        return s.proxyKind != BtSettings::ProxyKind::None && !s.proxyHost.isEmpty() && s.proxyPort != 0;
    };
    if (d->settings.listenPort != settings.listenPort || d->settings.networkBlocked != settings.networkBlocked
        || proxied(d->settings) != proxied(settings))
        d->listenSockets.clear();
    d->settings = settings;
    d->pruneListenSockets();
    d->uploadGuard->configure({settings.antiLeech, settings.banLeecherClients, settings.antiLeechSkipPrivate,
                               settings.leechLimits});
    if (!d->ses)
        return;
    if (settings.networkBlocked && !wasBlocked) {
        d->ses->pause();
    }
    if (hadDht && !settings.dht)
        d->keepDhtNodes(d->ses->session_state(lt::session_handle::save_dht_state).dht_state, d->dhtSeen);
    d->ses->apply_settings(d->pack(settings));
    // preview pieces off: the file priorities set the pieces anew
    if (wasPreviewFirst != settings.previewPiecesFirst)
        for (const auto& [id, h] : d->handles) {
            if (!h.is_valid() || d->candidates.contains(id))
                continue;
            if (settings.previewPiecesFirst)
                d->applyPreviewPieces(h, id);
            else if (const auto dt = d->details.find(id); dt != d->details.end() && !dt->second.priorities.empty())
                d->prioritizeFiles(h, id, dt->second.priorities);
        }
    d->dhtNodesBySocket.clear();   // listen sockets may have changed; next dht_stats refills
    if (!settings.networkBlocked && wasBlocked)
        d->ses->resume();
    // torrents on the old default follow the new one; a custom limit stays
    if (oldPerTorrent != settings.maxConnectionsPerTorrent)
        for (const auto& [id, h] : d->handles)
            if (const auto l = d->limits.find(id); h.is_valid() && l != d->limits.end() && l->second.peers == oldPerTorrent) {
                h.set_max_connections(settings.maxConnectionsPerTorrent);
                l->second.peers = settings.maxConnectionsPerTorrent;
            }
    if (oldUploadsPerTorrent != settings.maxUploadsPerTorrent) {
        const int oldSlots = oldUploadsPerTorrent > 0 ? oldUploadsPerTorrent : -1;
        for (const auto& [id, h] : d->handles)
            if (const auto l = d->limits.find(id);
                h.is_valid() && l != d->limits.end() && Impl::sameSlots(l->second.uploads, oldSlots)) {
                h.set_max_uploads(Impl::uploadSlots(settings));
                l->second.uploads = Impl::uploadSlots(settings);
            }
    }
}

void BtSession::setRateLimits(quint32 downKb, quint32 upKb)
{
    const std::pair limits{BtSettingsMap::rateBytes(downKb), BtSettingsMap::rateBytes(upKb)};
    if (d->rateLimits == limits)
        return;
    d->rateLimits = limits;
    if (!d->ses)
        return;
    lt::settings_pack p;
    p.set_int(lt::settings_pack::download_rate_limit, limits.first);
    p.set_int(lt::settings_pack::upload_rate_limit, limits.second);
    d->ses->apply_settings(std::move(p));
}

void BtSession::setIpFilter(const std::vector<BtIpRange4>& v4, const std::vector<BtIpRange6>& v6)
{
    const quint64 gen = ++d->ipFilterGen;
    d->ipFilter4 = v4;
    d->ipFilter6 = v6;
    constexpr std::size_t kInlineRanges = 1000;
    if (d->ses && v4.size() + v6.size() > kInlineRanges) {
        // a big list takes a while to build: on a worker, the old filter holds until then
        QThreadPool::globalInstance()->start([guard = d->alive, this, gen, v4, v6] {
            Impl::postToSession(guard, this, [gen, f = Impl::ltFilter(v4, v6)](BtSession* self) mutable {
                // a newer list came, or none runs: start() builds it from the ranges
                if (gen == self->d->ipFilterGen && self->d->ses)
                    self->d->ses->set_ip_filter(std::move(f));
            });
        });
    } else if (d->ses) {
        d->ses->set_ip_filter(Impl::ltFilter(v4, v6));
    }
    logTorrentDebug([&]() -> QString { return QStringLiteral("BitTorrent: IP filter of %1 range(s)").arg(v4.size() + v6.size()); });
}

void BtSession::setUploadBlockList(const std::vector<BtIpRange4>& v4, const std::vector<BtIpRange6>& v6)
{
    const quint64 gen = ++d->uploadListGen;
    constexpr std::size_t kInlineRanges = 10'000;
    if (v4.size() + v6.size() > kInlineRanges) {
        // joined and sorted on a worker, the old list holds until then
        QThreadPool::globalInstance()->start([guard = d->alive, this, gen, v4, v6] {
            Impl::postToSession(guard, this, [gen, set = BtAddressSet(v4, v6)](BtSession* self) mutable {
                if (gen == self->d->uploadListGen)
                    self->d->uploadGuard->setList(std::move(set));
            });
        });
    } else {
        d->uploadGuard->setList(BtAddressSet(v4, v6));
    }
    logTorrentDebug([&]() -> QString { return QStringLiteral("BitTorrent: upload IP filter of %1 range(s)").arg(v4.size() + v6.size()); });
}

std::size_t BtSession::ipFilterBytes() const
{
    constexpr std::size_t kSetNode = 4 * sizeof(void*);
    const std::size_t v4 = d->ipFilter4.size();
    const std::size_t v6 = d->ipFilter6.size();
    std::size_t n = v4 * sizeof(BtIpRange4) + v6 * sizeof(BtIpRange6);
    if (d->ses)
        n += v4 * 2 * (kSetNode + 16) + v6 * 2 * (kSetNode + 32);
    return n;
}

quint64 BtSession::blockedPeers() const
{
    return d->blockedPeers;
}

BtDemand BtSession::demand()
{
    BtDemand out;
    if (!d->ses)
        return out;
    for (const auto& [id, row] : d->rows) {
        if (row.paused)
            continue;
        if (row.state == BtState::Downloading || row.state == BtState::DownloadingMetadata)
            out.downActive = true;
        if ((row.state == BtState::Downloading || row.state == BtState::Seeding
             || row.state == BtState::Finished)
            && row.peers > 0)
            out.upActive = true;
    }
    out.downRate = d->rate(&Impl::RateSample::recv, kRateWindowMs);
    out.downRecent = d->rate(&Impl::RateSample::recv, kRecentWindowMs);
    out.upRate = d->rate(&Impl::RateSample::sent, kRateWindowMs);
    out.upRecent = d->rate(&Impl::RateSample::sent, kRecentWindowMs);
    // answered by a session_stats_alert, sampled in drainAlerts()
    d->ses->post_session_stats();
    return out;
}

BtAddResult BtSession::addTorrentFile(const QByteArray& data, const QString& savePath, bool paused, std::optional<bool> i2pOnly,
                                      std::optional<bool> stopAfterMetadata, const QList<int>& wantedFiles,
                                      std::optional<bool> ownRoot)
{
    if (!d->ses)
        return {BtAddOutcome::NotRunning, {}, QStringLiteral("BitTorrent is off")};
    auto atp = BtAddSource::fromTorrentFile(data);
    if (!atp)
        return {BtAddOutcome::Invalid, {}, atp.error()};
    return d->add(*this, std::move(*atp), savePath, paused, i2pOnly, stopAfterMetadata, {}, wantedFiles,
                  ownRoot.value_or(savePath.isEmpty()));
}

BtAddResult BtSession::addCreatedTorrent(const QByteArray& data, const QString& savePath)
{
    if (!d->ses)
        return {BtAddOutcome::NotRunning, {}, QStringLiteral("BitTorrent is off")};
    auto atp = BtAddSource::fromTorrentFile(data);
    if (!atp)
        return {BtAddOutcome::Invalid, {}, atp.error()};
    // the pieces were hashed from these files a moment ago (qBittorrent: seedMode)
    atp->flags |= lt::torrent_flags::seed_mode;
    return d->add(*this, std::move(*atp), savePath, false, std::nullopt, false);
}

std::expected<QByteArray, QString> BtSession::exportTorrent(const QString& id) const
{
    const auto ti = d->torrentFile(id);
    if (!ti || !ti->is_valid())
        return std::unexpected(d->rows.contains(id) ? QStringLiteral("the torrent has no metadata yet")
                                                    : QStringLiteral("unknown torrent"));
    lt::entry e;
    const auto info = ti->info_section();
    e["info"].preformatted().assign(info.data(), info.data() + info.size());
    // comment, creator, date: kept beside torrent_info since 2.1 (Impl::meta)
    if (const auto m = d->meta.find(id); m != d->meta.end()) {
        if (!m->second.comment.isEmpty())
            e["comment"] = m->second.comment.toStdString();
        if (!m->second.creator.isEmpty())
            e["created by"] = m->second.creator.toStdString();
        if (m->second.createdAt != 0)
            e["creation date"] = m->second.createdAt;
    }

    const lt::torrent_handle h = d->handle(id);
    if (!h.is_valid())
        return std::unexpected(QStringLiteral("the torrent is still being added"));
    // trackers and web seeds as now (edited ones too); sync calls, on a user's request only
    const std::vector<lt::announce_entry> trackers = h.trackers();
    const std::set<std::string> webSeeds = h.url_seeds();
    if (!trackers.empty()) {
        e["announce"] = trackers.front().url;
        auto& tiers = e["announce-list"].list();
        int tier = -1;
        for (const auto& t : trackers) {
            if (tiers.empty() || t.tier != tier) {
                tiers.emplace_back(lt::entry::list_type{});
                tier = t.tier;
            }
            tiers.back().list().emplace_back(t.url);
        }
    }
    if (!webSeeds.empty()) {
        auto& urls = e["url-list"].list();
        for (const auto& w : webSeeds)
            urls.emplace_back(w);
    }

    // BEP 52: a layer per file longer than a piece, keyed by its root
    if (ti->v2()) {
        const auto layers = h.piece_layers();
        const lt::file_storage& fs = ti->layout();
        if (int(layers.size()) != fs.num_files())
            return std::unexpected(QStringLiteral("the v2 piece hashes are not known yet"));
        auto& out = e["piece layers"].dict();
        for (const lt::file_index_t f : fs.file_range()) {
            if (fs.pad_file_at(f) || fs.file_size(f) <= fs.piece_length())
                continue;
            const auto& layer = layers[std::size_t(static_cast<int>(f))];
            if (int(layer.size()) != fs.file_num_pieces(f)
                || std::ranges::any_of(layer, [](const lt::sha256_hash& x) { return x.is_all_zeros(); }))
                return std::unexpected(QStringLiteral("the v2 piece hashes are not known yet"));
            std::string& bytes = out[fs.root(f).to_string()].string();
            for (const auto& x : layer)
                bytes += x.to_string();
        }
    }
    std::vector<char> buf;
    lt::bencode(std::back_inserter(buf), e);
    return QByteArray(buf.data(), qsizetype(buf.size()));
}

std::expected<BtTorrentPreview, QString> BtSession::inspectTorrentFile(const QByteArray& data)
{
    auto atp = BtAddSource::fromTorrentFile(data);
    if (!atp)
        return std::unexpected(atp.error());
    return BtTorrentView::preview(*atp);
}

QString BtSession::idOf(const QByteArray& torrentOrMagnet)
{
    const bool link = torrentOrMagnet.startsWith("magnet:") || torrentOrMagnet.startsWith("ed3k:");
    const auto atp = link ? BtAddSource::fromMagnet(QString::fromUtf8(torrentOrMagnet))
                          : BtAddSource::fromTorrentFile(torrentOrMagnet);
    if (!atp)
        return {};
    return BtTorrentView::idOf(atp->ti ? atp->ti->info_hashes() : atp->info_hashes);
}

BtAddResult BtSession::addMagnet(const QString& uri, const QString& savePath, bool paused, std::optional<bool> i2pOnly,
                                 std::optional<bool> stopAfterMetadata, std::optional<bool> ownRoot)
{
    if (!d->ses)
        return {BtAddOutcome::NotRunning, {}, QStringLiteral("BitTorrent is off")};
    auto atp = BtAddSource::fromMagnet(uri);
    if (!atp)
        return {BtAddOutcome::Invalid, {}, atp.error()};
    return d->add(*this, std::move(*atp), savePath, paused, i2pOnly, stopAfterMetadata, BtAddSource::ed3kLinkOf(uri), {},
                  ownRoot.value_or(savePath.isEmpty()));
}

BtAddResult BtSession::addCandidate(const QByteArray& torrentOrMagnet, const QString& savePath, const QString& rowMagnet)
{
    if (!d->ses)
        return {BtAddOutcome::NotRunning, {}, QStringLiteral("BitTorrent is off")};
    const bool isMagnet = torrentOrMagnet.size() >= 7
        && QString::fromLatin1(torrentOrMagnet.constData(), 7)
               .startsWith(QLatin1StringView("magnet:"), Qt::CaseInsensitive);
    auto atp = isMagnet ? BtAddSource::fromMagnet(QString::fromUtf8(torrentOrMagnet))
                        : BtAddSource::fromTorrentFile(torrentOrMagnet);
    if (!atp)
        return {BtAddOutcome::Invalid, {}, atp.error()};
    const QString id = BtTorrentView::idOf(atp->ti ? atp->ti->info_hashes() : atp->info_hashes);
    if (id.isEmpty() || !d->listedId(atp->ti ? atp->ti->info_hashes() : atp->info_hashes).isEmpty())
        return {BtAddOutcome::Duplicate, id, QStringLiteral("already in the list")};
    // report 87: a Meta API .torrent has no announce list; DHT alone found no peer there
    if (!atp->ti || !atp->ti->priv()) {
        const auto addTracker = [&atp](const std::string& url) {
            if (url.empty() || std::ranges::find(atp->trackers, url) != atp->trackers.end())
                return;
            atp->tracker_tiers.resize(atp->trackers.size(), 0);
            atp->trackers.push_back(url);
            atp->tracker_tiers.push_back(0);
        };
        if (!isMagnet && !rowMagnet.isEmpty())
            if (const auto link = BtAddSource::fromMagnet(rowMagnet))
                for (const std::string& url : link->trackers)
                    addTracker(url);
        // the default list (add() below) waits for a magnet's metadata, its privacy unknown till
        // then; one without any clearnet tracker is no private torrent's (those have no DHT):
        // it gets them at once, else only DHT could fetch its metadata
        // was: no clearnet tracker; that announced an I2P magnet in the clear while mixing
        if (isMagnet && atp->trackers.empty())
            for (const QString& url : d->settings.defaultTrackers)
                addTracker(url.trimmed().toStdString());
    }
    // every file at the default priority (no part file), no piece until setCandidatePieces()
    if (atp->ti)
        atp->piece_priorities.assign(static_cast<std::size_t>(atp->ti->num_pieces()), lt::dont_download);
    const bool magnet = !atp->ti;
    if (magnet)   // nothing wanted when the metadata comes, else every file runs until the feed asks
        atp->flags |= lt::torrent_flags::default_dont_download;
    d->candidates.insert(id);
    const BtAddResult r = d->add(*this, std::move(*atp), savePath, false, std::nullopt, false, {}, {});
    if (r.outcome != BtAddOutcome::Added)
        d->candidates.remove(id);
    else if (magnet)
        d->candidateMagnet.insert(id);
    return r;
}

bool BtSession::isCandidate(const QString& id) const
{
    return d->candidates.contains(id);
}

bool BtSession::setCandidatePieces(const QString& id, const QList<int>& pieces, const QList<int>& first)
{
    const auto h = d->handle(id);
    const auto ti = d->torrentFile(id);
    if (!d->candidates.contains(id) || !h.is_valid() || !ti || !ti->is_valid())
        return false;
    std::vector<lt::download_priority_t> prio(static_cast<std::size_t>(ti->num_pieces()), lt::dont_download);
    for (const int p : pieces)
        if (p >= 0 && p < ti->num_pieces())
            prio[static_cast<std::size_t>(p)] = lt::default_priority;
    for (const int p : first)
        if (p >= 0 && p < ti->num_pieces())
            prio[static_cast<std::size_t>(p)] = lt::top_priority;
    if (d->candidateMagnet.remove(id)) {
        // files at 0 keep their bytes in the part file: back to the default first. That job
        // resets the piece priorities when it returns, so the pieces wait for file_prio_alert,
        // no request meanwhile (upload mode)
        h.set_flags(lt::torrent_flags::upload_mode);
        h.prioritize_files(std::vector<lt::download_priority_t>(static_cast<std::size_t>(ti->num_files()), lt::default_priority));
        d->candidateHeld.insert(id, prio);
    } else if (const auto held = d->candidateHeld.find(id); held != d->candidateHeld.end()) {
        *held = prio;
    } else {
        h.prioritize_pieces(prio);
    }
    // what is really asked of libtorrent: in range, @p first too
    QList<int>& wanted = d->candidateWanted[id];
    wanted.clear();
    for (int p = 0; p < ti->num_pieces(); ++p)
        if (prio[static_cast<std::size_t>(p)] != lt::dont_download)
            wanted << p;
    if (d->candidateMisses(id) && d->candidateFinished.remove(id))
        d->reviveCandidate(h, id);
    return true;
}

bool BtSession::remove(const QString& id, bool deleteFiles)
{
    const auto h = d->handle(id);
    const auto pending = d->adding.find(id);
    if (!d->ses || (!h.is_valid() && pending == d->adding.end()))
        return false;
    const lt::info_hash_t hashes = d->hashesOf(id);
    const auto leaving = d->rows.find(id);
    const bool complete = leaving != d->rows.end() && isComplete(leaving->second);
    // links libtorrent has not answered yet may be made already: the originals count as linked
    if (const auto l = d->locating.find(id); l != d->locating.end() && l->second.renaming)
        d->located[id].insert(l->second.links.begin(), l->second.links.end());
    d->cancelLocate(id, deleteFiles ? Impl::LocateEnd::RemovedWithFiles : Impl::LocateEnd::Removed);
    d->storageHeld.remove(id);
    lt::remove_flags_t flags = deleteFiles ? lt::session_handle::delete_files : lt::remove_flags_t{};
    // libtorrent's delete_files follows renames to absolute paths: it would delete the user's
    // originals. Only what lies under the save path goes (torrent_deleted_alert).
    const auto linked = d->located.find(id);
    if (const auto ti = deleteFiles ? d->torrentFile(id) : nullptr; ti && ti->is_valid() && leaving != d->rows.end()) {
        DeleteAfter after{leaving->second.name, leaving->second.savePath, {}, linked != d->located.end()};
        if (after.linked)
            flags = lt::session_handle::delete_partfile;
        const lt::file_storage& fs = ti->layout();
        for (const lt::file_index_t f : fs.file_range())
            if (!fs.pad_file_at(f) && !(after.linked && linked->second.contains(int(f))))
                after.paths << d->filePath(id, fs, f, after.savePath);
        // being renamed: some may be at the new root already
        if (const auto r = d->renaming.find(id); r != d->renaming.end() && r->second.check == 0)
            for (const lt::file_index_t f : fs.file_range())
                if (!fs.pad_file_at(f) && !(after.linked && linked->second.contains(int(f))))
                    after.paths << QDir(after.savePath).filePath(rootedPath(fs, f, r->second.to));
        d->deleteAfter[id] = std::move(after);
    }
    if (linked != d->located.end()) {
        d->located.erase(linked);
        d->saveLocated();
    }
    if (h.is_valid())
        d->ses->remove_torrent(h, flags);
    else
        pending->second.removed = flags;   // removed when libtorrent has added it
    d->handles.erase(id);
    d->rows.erase(id);
    d->torrentDown.erase(id);
    d->torrentUp.erase(id);
    d->sessionUpBase.erase(id);
    if (d->limitOverride.remove(id))
        d->saveLimitOverride();
    d->metaStopped.remove(id);
    d->finishFlush.remove(id);
    d->finishDownload.remove(id);
    d->fileFlush.erase(id);
    d->flushing.erase(id);
    d->unflushed.erase(id);
    d->limits.erase(id);
    d->flushingPieces.erase(id);
    d->streamFocus.erase(id);
    d->have.erase(id);
    d->partial.erase(id);
    d->checkWaited.remove(id);
    d->checked.remove(id);
    d->checkSaved.erase(id);
    d->pendingPriorities.erase(id);
    d->details.erase(id);
    d->i2pNameMisses.erase(id);
    d->i2pEndpointWaits.erase(id);
    if (d->links.erase(id) > 0)
        d->saveLinks();
    if (d->stopAtMeta.remove(id))
        d->saveStops();
    const auto renaming = d->renaming.extract(id);
    d->forgetRoot(id, hashes);
    d->forgetI2pListWait(id);
    d->forgetDefaultListWait(id);
    if (auto* disk = d->io.load(); disk && d->joins.contains(id))
        disk->detach(hashes);
    d->joins.erase(id);
    if (d->seedLimits.erase(id) > 0)
        d->saveSeedLimits();
    if (d->categories.erase(id) > 0)
        d->saveCategories();
    d->i2pOnlySweep.remove(id);
    if (d->i2pOnly.erase(id) > 0) {
        d->peerGate.setStrict(hashes, false);
        d->saveI2pOnly();
    }
    d->forgetCandidate(id);
    if (!renaming.empty())
        renaming.mapped().done(QStringLiteral("The torrent was removed"));
    if (d->candidates.remove(id)) {
        emit candidateRemoved(id);
        return true;
    }
    BackgroundFileWriter::instance().removeWithBak(d->resumePath(id));
    emit torrentLeft(id, complete);
    emit torrentRemoved(id);
    return true;
}

bool BtSession::pause(const QString& id)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return false;
    h.unset_flags(lt::torrent_flags::auto_managed);
    h.pause();
    if (const auto held = d->storageHeld.find(id); held != d->storageHeld.end())
        held.value().resume = false;
    return true;
}

bool BtSession::resume(const QString& id, bool byUser)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return false;
    // only a seed the user resumes at its limit seeds past it
    if (auto it = d->rows.find(id); byUser && it != d->rows.end() && it->second.paused
        && it->second.wantedDone) {
        if (d->seedLimitHit(it->second).any() && !d->limitOverride.contains(id)) {
            d->limitOverride.insert(id);
            d->saveLimitOverride();
        }
    }
    d->metaStopped.remove(id);
    // disk gone: resumed only once it is back (a check of missing files finds no piece)
    if (d->storageHeld.contains(id)) {
        d->probeHeld(this, id, true);
        return true;
    }
    // a write error (disk full) is tried again
    h.clear_error();
    h.unset_flags(lt::torrent_flags::upload_mode);
    h.set_flags(lt::torrent_flags::auto_managed);
    h.resume();
    return true;
}

void BtSession::locateFiles(const QString& id, const QStringList& folders, std::function<void(std::optional<BtLocateReport>)> done)
{
    const auto h = d->handle(id);
    const auto ti = d->torrentFile(id);
    const auto row = d->rows.find(id);
    if (!h.is_valid() || !ti || !ti->is_valid() || row == d->rows.end() || d->locating.contains(id)
        || d->renaming.contains(id) || folders.isEmpty()) {
        done(std::nullopt);
        return;
    }
    const lt::file_storage& fs = ti->layout();
    const QBitArray have = havePieces(id);
    const auto linked = d->located.find(id);
    std::vector<int> targets;
    std::map<int, QString> current;
    for (const lt::file_index_t f : fs.file_range()) {
        if (fs.pad_file_at(f))
            continue;
        current[int(f)] = d->filePath(id, fs, f, row->second.savePath);
        if (fs.file_size(f) <= 0 || (linked != d->located.end() && linked->second.contains(int(f))))
            continue;
        const int first = int(fs.map_file(f, 0, 0).piece);
        const int last = int(fs.map_file(f, fs.file_size(f) - 1, 0).piece);
        bool complete = have.size() > last;
        for (int p = first; complete && p <= last; ++p)
            complete = have.testBit(p);
        if (!complete)
            targets.push_back(int(f));
    }
    if (targets.empty()) {
        done(BtLocateReport{});
        return;
    }
    auto& l = d->locating[id];
    l.run = ++d->locateRuns;
    l.done = std::move(done);
    const quint64 run = l.run;
    const auto cancel = l.cancel;
    auto guard = d->alive;
    HashReads::pool()->start([guard, this, id, run, cancel, ti, folders, targets, current] {
        BtLocateScan scan = locateTorrentFiles(*ti, folders, targets, current, cancel.get());
        Impl::postToSession(guard, this, [id, run, scan = std::move(scan)](BtSession* self) mutable {
            const auto it = self->d->locating.find(id);
            if (it == self->d->locating.end() || it->second.run != run)
                return;
            auto& st = it->second;
            st.report.files = scan.files;
            st.report.candidates = scan.candidates;
            st.report.hashed = scan.hashed;
            st.report.partial = scan.partial;
            st.links = scan.found;
            st.copies = scan.copies;
            self->locateCopyNext(id);
        });
    });
}

std::map<int, QString> BtSession::locatedFiles(const QString& id) const
{
    const auto it = d->located.find(id);
    return it == d->located.end() ? std::map<int, QString>{} : it->second;
}

bool BtSession::recheck(const QString& id)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return false;
    // disk gone: no check of missing files, rechecked once the folder is back
    if (d->storageHeld.contains(id)) {
        d->probeHeld(this, id, false);
        return true;
    }
    h.force_recheck();
    return true;
}

void BtSession::setLinksAskedHookForTests(std::function<void()> hook)
{
    d->linksAskedHook = std::move(hook);
}

QStringList BtSession::skipDeletedFile(const QString& path)
{
    QStringList emptied;
    if (!d->ses)
        return emptied;
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    constexpr Qt::CaseSensitivity kPathCase = Qt::CaseInsensitive;
#else
    constexpr Qt::CaseSensitivity kPathCase = Qt::CaseSensitive;
#endif
    const QString target = QDir::cleanPath(QDir::fromNativeSeparators(path));
    for (const auto& [id, h] : d->handles) {
        const auto row = d->rows.find(id);
        if (!h.is_valid() || row == d->rows.end())
            continue;
        const QString savePath = QDir::cleanPath(QDir::fromNativeSeparators(row->second.savePath));
        const auto linkedHere = d->located.find(id);
        const bool hasLinks = linkedHere != d->located.end();
        if (!hasLinks && (savePath.isEmpty() || !target.startsWith(savePath + u'/', kPathCase)))
            continue;
        const auto ti = d->torrentFile(id);
        if (!ti || !ti->is_valid())
            continue;
        const QString relative = target.mid(savePath.size() + 1);
        const QString root = d->rootOf(id);
        const lt::file_storage& fs = ti->layout();
        std::optional<lt::file_index_t> hit;
        for (const lt::file_index_t f : fs.file_range()) {
            // a file used in place is only at its found path
            if (hasLinks) {
                if (const auto l = linkedHere->second.find(int(f)); l != linkedHere->second.end()) {
                    if (!fs.pad_file_at(f) && QDir::cleanPath(QDir::fromNativeSeparators(l->second)).compare(target, kPathCase) == 0) {
                        hit = f;
                        break;
                    }
                    continue;
                }
            }
            if (!fs.pad_file_at(f) && target.startsWith(savePath + u'/', kPathCase)
                && QDir::fromNativeSeparators(rootedPath(fs, f, root)).compare(relative, kPathCase) == 0) {
                hit = f;
                break;
            }
        }
        if (!hit)
            continue;

        // a change still on its way counts: libtorrent updates its list only once the disk job is done
        const auto pending = d->pendingPriorities.find(id);
        std::vector<lt::download_priority_t> prio =
            pending != d->pendingPriorities.end() ? pending->second.priorities : h.get_file_priorities();
        prio.resize(static_cast<std::size_t>(fs.num_files()), lt::default_priority);
        prio[static_cast<std::size_t>(static_cast<int>(*hit))] = lt::dont_download;
        d->prioritizeFiles(h, id, prio);
        logInfo(QStringLiteral("BitTorrent: \"%1\" deleted, skipped in %2").arg(relative, row->second.name));

        bool wantsMore = false;
        for (const lt::file_index_t f : fs.file_range()) {
            if (!fs.pad_file_at(f) && fs.file_size(f) > 0
                && prio[static_cast<std::size_t>(static_cast<int>(f))] != lt::dont_download) {
                wantsMore = true;
                break;
            }
        }
        if (!wantsMore)
            emptied << id;

        // a skipped file's pieces stay "have" (served, and a read of the gone file errors
        // the torrent) until a recheck drops them; skipped, they are never fetched again
        d->recheckDue.insert(id);
        if (d->recheckDue.size() == 1) {
            constexpr int kRecheckDelayMs = 2000;   // a batch delete: one recheck per torrent
            QTimer::singleShot(kRecheckDelayMs, this, [this] {
                for (const QString& due : std::exchange(d->recheckDue, {})) {
                    if (const auto dh = d->handle(due); dh.is_valid()) {
                        dh.clear_error();
                        dh.force_recheck();
                    }
                }
            });
        }
    }
    return emptied;
}

bool BtSession::moveStorage(const QString& id, const QString& dir)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return false;
    const QString target = QDir::cleanPath(dir);
    if (auto it = d->rows.find(id); it != d->rows.end() && QDir::cleanPath(it->second.savePath) == target)
        return true;
    if (!QDir().mkpath(target)) {
        logError(QStringLiteral("BitTorrent: cannot create %1 to move a torrent there").arg(target));
        return false;
    }
    const auto from = d->rows.find(id);
    const QString name = from != d->rows.end() ? from->second.name : id;
    const QString oldDir = from != d->rows.end() ? from->second.savePath : QString();
    // its files are being renamed: two renames would mix
    if (d->locating.contains(id) || d->renaming.contains(id)) {
        logWarning(QStringLiteral("BitTorrent: not moved while its files are located or renamed: %1").arg(name));
        return false;
    }
    // another torrent's folder at the target: a root of its own first
    const QString root = d->roots.startMove(d->hashesOf(id), target, [&](const QString& r) {
        return QFileInfo::exists(QDir(target).filePath(r)) || (!oldDir.isEmpty() && QFileInfo::exists(QDir(oldDir).filePath(r)));
    });
    if (root.isEmpty()) {
        d->startMove(this, id, target);
        return true;
    }
    // was: the move asked right behind the renames: a file whose rename failed went into the
    // other torrent's folder
    d->startRootRename(this, id, root, [this, id, name, root, target](const QString& error) {
        if (error.isEmpty() && !d->stopping) {
            logInfo(QStringLiteral("BitTorrent: \"%1\" is taken in %2, moved there as \"%3\"")
                        .arg(name, QDir::toNativeSeparators(target), root));
            d->startMove(this, id, target);
            return;
        }
        d->roots.endMove(d->hashesOf(id), false);
        logError(QStringLiteral("BitTorrent: \"%1\" not moved to %2, renaming it to \"%3\" failed: %4")
                     .arg(name, QDir::toNativeSeparators(target), root, error.isEmpty() ? QStringLiteral("BitTorrent was stopped") : error));
    });
    return true;
}

bool BtSession::isRenaming(const QString& id) const
{
    return d->renaming.contains(id);
}

void BtSession::renameRoot(const QString& id, const QString& name, std::function<void(const QString& error)> done)
{
    const auto row = d->rows.find(id);
    if (!d->handle(id).is_valid() || row == d->rows.end())
        return done(QStringLiteral("No such torrent"));
    if (const auto ti = d->torrentFile(id); !ti || !ti->is_valid())
        return done(QStringLiteral("The torrent has no metadata yet"));
    if (row->second.name == name)
        return done({});
    bool bad = massrename::isInvalidFileName(name) || name != name.trimmed() || name.toUtf8().size() > 250;
#ifdef Q_OS_WIN
    bad = bad || name.endsWith(u'.');   // Windows drops it
#endif
    if (bad)
        return done(QStringLiteral("Not a valid file name"));
    if (d->locating.contains(id) || d->renaming.contains(id) || d->moving.contains(id))
        return done(QStringLiteral("The torrent's files are being moved, renamed or located"));
    // the disk is gone: libtorrent takes files it does not find as renamed
    const QDir dir(row->second.savePath);
    if (d->storageHeld.contains(id) || (row->second.done > 0 && !dir.exists()))
        return done(QStringLiteral("The torrent's folder is not there"));
    const auto others = d->roots.sharing(d->hashesOf(id), name);
    if (!others)
        return done(QStringLiteral("Another torrent uses this name"));
    const bool share = !others->empty();
    QStringList paths;
    if (share) {
        paths = d->rootedPaths(id, d->torrentFile(id)->layout(), name);
        if (const QString clash = d->sharingClash(paths, *others, name); !clash.isEmpty())
            return done(clash);
    } else if (QFileInfo::exists(dir.filePath(name))) {
        return done(QStringLiteral("There is already a file or folder of this name"));
    }
    if (!d->roots.startRename(d->hashesOf(id), name, share))
        return done(QStringLiteral("Another torrent uses this name"));
    auto ended = [name, old = row->second.name, done = std::move(done)](const QString& error) {
        if (error.isEmpty())
            logInfo(QStringLiteral("BitTorrent: \"%1\" renamed to \"%2\"").arg(old, name));
        else
            logWarning(QStringLiteral("BitTorrent: \"%1\" not renamed to \"%2\": %3").arg(old, name, error));
        done(error);
    };
    if (!share) {
        d->startRootRename(this, id, name, std::move(ended));
        return;
    }
    // files of nobody's torrent in that folder: one stat each, off this thread
    const int check = ++d->renameChecks;
    Impl::RootRename& r = d->renaming[id];
    r.to = name;
    r.check = check;
    r.done = std::move(ended);
    QThreadPool::globalInstance()->start([guard = d->alive, this, id, name, check, paths, savePath = row->second.savePath] {
        Impl::postToSession(guard, this, [id, name, check, clash = Impl::inTheWay(savePath, paths)](BtSession* self) {
            const auto it = self->d->renaming.find(id);
            if (it == self->d->renaming.end() || it->second.check != check)
                return;   // removed or stopped meanwhile
            if (!clash.isEmpty()) {
                self->d->endRenameCheck(id, QStringLiteral("There is already a file or folder of this name: %1").arg(clash));
                return;
            }
            auto then = std::move(it->second.done);
            self->d->renaming.erase(it);
            self->d->startRootRename(self, id, name, std::move(then));
        });
    });
}

bool BtSession::reannounce(const QString& id)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return false;
    h.force_reannounce();
    h.force_dht_announce();
    return true;
}

bool BtSession::setFilePriorities(const QString& id, const QList<int>& priorities)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return false;
    std::vector<lt::download_priority_t> prio;
    prio.reserve(static_cast<std::size_t>(priorities.size()));
    for (int p : priorities)
        prio.emplace_back(static_cast<std::uint8_t>(std::clamp(p, 0, 7)));
    d->prioritizeFiles(h, id, std::move(prio));
    return true;
}

bool BtSession::setCategory(const QString& id, int category)
{
    if (!d->handle(id).is_valid() && !d->adding.contains(id))
        return false;
    category = std::max(0, category);
    if (d->categoryOf(id) == category)
        return true;
    if (category == 0)
        d->categories.erase(id);
    else
        d->categories[id] = category;
    d->saveCategories();
    emit torrentChanged(id);
    return true;
}

int BtSession::category(const QString& id) const
{
    return d->categoryOf(id);
}

void BtSession::remapCategories(const std::function<int(int)>& remap)
{
    if (!d->ses) {
        remapCategoriesOnDisk(d->settings.stateDir, remap);
        return;
    }
    if (d->resumeReadPending)   // most are still on disk: loadCategories() does those
        d->categoryRemaps.push_back(remap);
    QStringList changed;
    for (auto it = d->categories.begin(); it != d->categories.end();) {
        const int to = remap(it->second);
        if (to == it->second) {
            ++it;
            continue;
        }
        changed << it->first;
        if (to <= 0) {
            it = d->categories.erase(it);
            continue;
        }
        it->second = to;
        ++it;
    }
    if (changed.isEmpty())
        return;
    d->saveCategories();
    for (const QString& id : std::as_const(changed))
        emit torrentChanged(id);
}

void BtSession::remapCategoriesOnDisk(const QString& stateDir, const std::function<int(int)>& remap)
{
    if (stateDir.isEmpty())
        return;
    const QString path = QDir(stateDir).filePath(kCategoriesFile);
    QJsonObject root = readJson(path).object();
    bool dirty = false;
    for (auto it = root.begin(); it != root.end();) {
        const int from = it.value().toInt();
        const int to = remap(from);
        if (to == from) {
            ++it;
            continue;
        }
        dirty = true;
        if (to <= 0) {
            it = root.erase(it);
            continue;
        }
        *it = to;
        ++it;
    }
    if (dirty)
        writeQueued(path, QJsonDocument(root).toJson(QJsonDocument::Indented));
}

std::optional<BtTorrentOptions> BtSession::options(const QString& id) const
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return std::nullopt;
    BtTorrentOptions o;
    if (auto it = d->seedLimits.find(id); it != d->seedLimits.end())
        o = it->second;
    // was: h.download_limit() etc., four waits on libtorrent's thread per poll
    const auto lim = d->limits.find(id);
    const Impl::Limits limits = lim != d->limits.end() ? lim->second : Impl::Limits{};
    o.downloadLimitKb = std::max(0, limits.down) / 1024;
    o.uploadLimitKb = std::max(0, limits.up) / 1024;
    const int peers = limits.peers;
    // 0 = the configured default per torrent
    o.maxPeers = peers <= 0 || peers >= kLtNoLimit || peers == d->settings.maxConnectionsPerTorrent ? 0 : peers;
    const int upSlots = limits.uploads;
    o.maxUploads = upSlots <= 0 || upSlots >= kLtNoLimit || upSlots == d->settings.maxUploadsPerTorrent ? 0 : upSlots;
    o.i2pMode = d->i2pModeOf(id);
    return o;
}

bool BtSession::setOptions(const QString& id, const BtTorrentOptions& options)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return false;
    // Every peer is in the session's class as well as the torrent's, so these never
    // exceed the session caps, which follow BitTorrent's share of the global limits.
    const auto kbToBytes = [](int kb) -> int {
        if (kb <= 0)
            return 0;
        const std::int64_t bytes = static_cast<std::int64_t>(kb) * 1024;
        return static_cast<int>(std::min<std::int64_t>(bytes, std::numeric_limits<int>::max()));
    };
    const Impl::Limits given{kbToBytes(options.downloadLimitKb), kbToBytes(options.uploadLimitKb),
                             options.maxPeers > 0 ? options.maxPeers : d->settings.maxConnectionsPerTorrent,
                             options.maxUploads > 0 ? options.maxUploads : Impl::uploadSlots(d->settings)};
    h.set_download_limit(given.down);
    h.set_upload_limit(given.up);
    h.set_max_connections(given.peers);
    h.set_max_uploads(given.uploads);
    d->limits[id] = given;
    if (options.i2pMode && *options.i2pMode != d->i2pModeOf(id))
        setI2pMode(id, *options.i2pMode);

    BtTorrentOptions limits;
    limits.ratioMode = options.ratioMode;
    // 0 = not given: the defaults the GUI offers
    limits.ratioPercent = options.ratioPercent > 0 ? options.ratioPercent : 100;
    limits.seedTimeMode = options.seedTimeMode;
    limits.seedTimeMinutes = options.seedTimeMinutes > 0 ? options.seedTimeMinutes : 60;
    limits.minSeedsMode = options.minSeedsMode;
    limits.minSeeds = options.minSeeds > 0 ? options.minSeeds : 2;
    const bool isDefault = limits.ratioMode == BtLimitMode::Global && limits.seedTimeMode == BtLimitMode::Global
                           && limits.minSeedsMode == BtLimitMode::Global;
    auto it = d->seedLimits.find(id);
    if (isDefault ? it != d->seedLimits.end() : (it == d->seedLimits.end() || !(it->second == limits))) {
        if (isDefault)
            d->seedLimits.erase(it);
        else
            d->seedLimits[id] = limits;
        // a new limit is the user's word: it applies again
        if (d->limitOverride.remove(id))
            d->saveLimitOverride();
        d->saveSeedLimits();
    }
    d->saveResume(h);
    return true;
}

void BtSession::setI2pMode(const QString& id, BtI2pMode mode)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return;
    const bool flag = mode == BtI2pMode::I2pOnly;
    h.set_flags(flag ? lt::torrent_flags::i2p_torrent : lt::torrent_flags_t{}, lt::torrent_flags::i2p_torrent);
    if (auto r = d->rows.find(id); r != d->rows.end())
        r->second.i2p = flag;
    // first: the clearnet trackers come back before Direct edits the list
    if (!flag)
        d->leaveI2pOnly(id, h);
    if (mode == BtI2pMode::Direct) {
        QStringList i2pUrls;
        for (const auto& a : d->ask(id, Impl::Ask::Trackers).trackers)
            if (BtAddSource::isI2pTracker(a.url))
                i2pUrls << QString::fromStdString(a.url);
        removeTrackers(id, i2pUrls);
        d->forgetI2pListWait(id);
        d->peerGate.drop(h.info_hashes(), BtPeerGate::Drop::I2p);
    } else {
        // private torrents keep their own trackers (as BtAddSource::applyI2p)
        if (const auto ti = d->torrentFile(id); ti && !ti->priv()) {
            addTrackers(id, d->settings.i2pTrackers);
        } else if (!ti) {
            // no metadata: same rule as a new magnet
            QStringList missing;
            bool ownTracker = false;
            const auto& current = d->ask(id, Impl::Ask::Trackers).trackers;
            for (const auto& a : current)
                ownTracker |= !d->settings.i2pTrackers.contains(QString::fromStdString(a.url));
            for (const QString& url : d->settings.i2pTrackers)
                if (std::ranges::find(current, url.toStdString(), &lt::announce_entry::url) == current.end())
                    missing << url;
            if (!flag && ownTracker) {
                d->i2pListWait.try_emplace(id);
            } else if (!missing.isEmpty()) {
                addTrackers(id, missing);
                d->i2pListWait[id] << missing;
            }
            d->saveI2pListWait();
        }
        if (flag) {
            d->enterI2pOnly(id, h);
            d->peerGate.drop(h.info_hashes(), BtPeerGate::Drop::Direct);
        }
    }
    d->saveResume(h);
    logInfo(QStringLiteral("BitTorrent: %1 now %2").arg(d->rows.contains(id) ? d->rows[id].name : id,
            mode == BtI2pMode::Direct ? QStringLiteral("direct only") : flag ? QStringLiteral("I2P only")
                                                                            : QStringLiteral("I2P and direct")));
}

bool BtSession::addTrackers(const QString& id, const QStringList& urls)
{
    return editTrackers(id, {urls, {}, false}).has_value();
}

bool BtSession::removeTrackers(const QString& id, const QStringList& urls)
{
    return editTrackers(id, {{}, urls, false}).has_value();
}

std::optional<bool> BtSession::editTrackers(const QString& id, const BtTrackerEdit& edit)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return std::nullopt;
    // the cache, not h.trackers(): that waits for libtorrent's thread
    const std::vector<lt::announce_entry> current = d->ask(id, Impl::Ask::Trackers).trackers;
    QList<BtTrackerEntry> before;
    before.reserve(static_cast<qsizetype>(current.size()));
    for (const auto& a : current)
        before.append({QString::fromStdString(a.url), static_cast<int>(a.tier)});
    QList<BtTrackerEntry> after = editTrackerList(before, edit);
    if (const auto strict = d->i2pOnly.find(id); strict != d->i2pOnly.end()) {
        // I2P only: a clearnet tracker waits until the torrent leaves it
        auto& aside = strict->second.trackers;
        bool setAside = false;
        for (const BtTrackerEntry& e : after) {
            if (BtAddSource::isI2pTracker(e.url.toStdString()))
                continue;
            const std::string url = e.url.toStdString();
            if (std::ranges::find(aside, url, &std::pair<std::string, int>::first) == aside.end())
                aside.emplace_back(url, e.tier);
            setAside = true;
        }
        after.removeIf([](const BtTrackerEntry& e) { return !BtAddSource::isI2pTracker(e.url.toStdString()); });
        if (setAside)
            d->saveI2pOnly();
    }
    {
        std::vector<std::string> urls;
        std::vector<int> tiers;
        for (const BtTrackerEntry& e : after) {
            urls.push_back(e.url.toStdString());
            tiers.push_back(e.tier);
        }
        BtAddSource::spreadI2pTiers(urls, tiers);
        for (qsizetype i = 0; i < after.size(); ++i)
            after[i].tier = tiers[static_cast<std::size_t>(i)];
    }
    if (after == before)
        return false;

    // kept entries keep their state; new ones start fresh
    std::vector<lt::announce_entry> next;
    next.reserve(static_cast<std::size_t>(after.size()));
    bool added = false;
    for (const BtTrackerEntry& e : after) {
        const auto old = std::ranges::find_if(current, [&e](const lt::announce_entry& a) {
            return QString::fromStdString(a.url) == e.url;
        });
        if (old != current.end()) {
            next.push_back(*old);
            next.back().tier = static_cast<std::uint8_t>(e.tier);
            continue;
        }
        lt::announce_entry a(e.url.toStdString());
        a.tier = static_cast<std::uint8_t>(e.tier);
        next.push_back(a);
        added = true;
    }
    h.replace_trackers(next);
    d->setCachedTrackers(id, next);
    // removed ones are not asked again once the I2P session is up
    if (const auto waits = d->i2pEndpointWaits.find(id); waits != d->i2pEndpointWaits.end()) {
        std::erase_if(waits->second, [&next](const std::string& url) {
            return std::ranges::find(next, url, &lt::announce_entry::url) == next.end();
        });
        if (waits->second.empty())
            d->i2pEndpointWaits.erase(waits);
    }
    if (added)
        h.force_reannounce();
    d->saveResume(h);
    return true;
}

QList<BtTorrentRow> BtSession::torrents() const
{
    QList<BtTorrentRow> out;
    out.reserve(static_cast<qsizetype>(d->rows.size()));
    for (const auto& [id, row] : d->rows) {
        if (d->candidates.contains(id))
            continue;
        out.append(row);
        out.back().i2pMode = static_cast<int>(d->cachedI2pModeOf(id));
        out.back().category = d->categoryOf(id);
        if (row.tracker.isEmpty())
            out.back().tracker = d->firstTrackerOf(id);
    }
    return out;
}

void BtSession::forEachTorrent(const std::function<void(const BtTorrentRow&)>& fn) const
{
    for (const auto& [id, row] : d->rows)
        if (!d->candidates.contains(id))
            fn(row);
}

std::optional<BtTorrentRow> BtSession::torrent(const QString& id) const
{
    auto it = d->rows.find(id);
    if (it == d->rows.end())
        return std::nullopt;
    BtTorrentRow row = it->second;
    row.i2pMode = static_cast<int>(d->cachedI2pModeOf(id));
    row.category = d->categoryOf(id);
    if (row.tracker.isEmpty())
        row.tracker = d->firstTrackerOf(id);
    return row;
}

QList<BtFileRow> BtSession::files(const QString& id) const
{
    if (!d->handle(id).is_valid() && !d->adding.contains(id))
        return {};
    return d->fileRows(id, d->ask(id, Impl::Ask::Files));
}

QList<BtFileRow> BtSession::filesWithPieces(const QString& id) const
{
    QList<BtFileRow> out = files(id);
    const auto hv = d->have.find(id);
    const auto ti = out.isEmpty() || hv == d->have.end() ? nullptr : d->torrentFile(id);
    if (!ti)
        return out;
    // peer counts are kept fresh only while the row shows its lackMap
    const auto dt = d->details.find(id);
    const std::vector<int> none;
    const std::vector<int>& avail = dt != d->details.end() && dt->second.lackWanted ? dt->second.availability : none;
    for (BtFileRow& f : out)
        if (!f.pad && f.done < f.size)
            BtTorrentView::filePieces(f, ti->layout(), hv->second, avail);
    return out;
}

std::optional<QList<BtFileRow>> BtSession::currentFiles(const QString& id) const
{
    if (!d->handle(id).is_valid())
        return QList<BtFileRow>{};
    Impl::Detail& dt = d->details[id];
    if (dt.progressCurrent)
        return d->fileRows(id, dt);
    // forced: the answer to an earlier ask may predate the change
    d->ask(id, Impl::Ask::Files, true);
    dt.filesWaited = true;
    return std::nullopt;
}

QList<BtSavedTorrent> BtSession::savedTorrents(const QString& stateDir, const QString& downloadDir)
{
    struct Candidate {
        bool canonical = false;
        QDateTime modified;
        lt::add_torrent_params atp;
    };
    std::map<QString, Candidate> byId;
    const QDir resumeDir(QDir(stateDir).filePath(kResumeDir));
    for (const QString& file : resumeDir.entryList({QStringLiteral("*") + kResumeSuffix}, QDir::Files)) {
        const QString path = resumeDir.filePath(file);
        lt::error_code ec;
        lt::add_torrent_params atp = readResumeOrBak(path, ec);
        if (ec || !atp.ti || !atp.ti->is_valid())
            continue;
        const QString id = BtTorrentView::idOf(atp.ti->info_hashes());
        if (id.isEmpty())
            continue;
        const QString v1Path = resumeDir.filePath(resumeName(id));
        const bool canonical = (file == resumeName(id))
                               || (QFileInfo::exists(v1Path) && QFileInfo(path) == QFileInfo(v1Path));
        const QDateTime modified = QFileInfo(path).lastModified();
        if (const auto it = byId.find(id); it != byId.end()) {
            const bool preferNew = (modified > it->second.modified)
                                   || (modified == it->second.modified && canonical && !it->second.canonical);
            if (preferNew)
                it->second = Candidate{canonical, modified, std::move(atp)};
        } else {
            byId.emplace(id, Candidate{canonical, modified, std::move(atp)});
        }
    }

    QList<BtSavedTorrent> out;
    out.reserve(static_cast<qsizetype>(byId.size()));
    for (const auto& [id, cand] : byId) {
        const lt::add_torrent_params& atp = cand.atp;
        const lt::torrent_info& ti = *atp.ti;
        const lt::file_storage& fs = ti.layout();
        const bool seed = static_cast<bool>(atp.flags & lt::torrent_flags::seed_mode);
        const auto have = [&](lt::piece_index_t p) {
            return seed || (static_cast<int>(p) < atp.have_pieces.size() && atp.have_pieces.get_bit(p));
        };
        BtSavedTorrent t;
        BtTorrentRow& r = t.row;
        r.id = id;
        const QString root = renamedRoot(fs, atp.renamed_files);
        r.name = root.isEmpty() ? QString::fromStdString(ti.name()) : root;
        r.savePath = atp.save_path.empty() ? downloadDir : QString::fromStdString(atp.save_path);
        r.state = BtState::Paused;
        r.isPrivate = ti.priv();
        r.i2p = static_cast<bool>(atp.flags & lt::torrent_flags::i2p_torrent);
        qint64 wanted = 0;
        qint64 wantedDone = 0;
        for (lt::file_index_t i : fs.file_range()) {
            BtFileRow f;
            f.index = static_cast<int>(i);
            f.path = rootedPath(fs, i, root).replace(QLatin1Char('\\'), QLatin1Char('/'));
            f.size = fs.file_size(i);
            f.pad = fs.pad_file_at(i);
            const auto idx = static_cast<std::size_t>(f.index);
            f.priority = idx < atp.file_priorities.size() ? static_cast<int>(static_cast<std::uint8_t>(atp.file_priorities[idx])) : 4;
            bool complete = true;
            if (f.size > 0) {
                const lt::piece_index_t first = fs.map_file(i, 0, 0).piece;
                const lt::piece_index_t last = fs.map_file(i, f.size - 1, 1).piece;
                for (lt::piece_index_t p = first; complete && p <= last; ++p)
                    complete = have(p);
            }
            f.done = complete ? f.size : 0;
            r.totalSize += f.pad ? 0 : f.size;
            r.haveBytes += f.pad ? 0 : f.done;
            if (!f.pad && f.priority > 0) {
                wanted += f.size;
                wantedDone += f.done;
            }
            t.files.append(f);
        }
        r.progress = wanted > 0 ? double(wantedDone) / double(wanted) : 1.0;
        out.append(std::move(t));
    }
    return out;
}

QList<BtPeerRow> BtSession::peers(const QString& id) const
{
    if (!d->handle(id).is_valid())
        return {};
    Impl::Detail& det = d->ask(id, Impl::Ask::Peers);
    QList<BtPeerRow> rows = BtTorrentView::peers(det.peers);
    std::map<QString, CounterRate> kept;
    for (BtPeerRow& r : rows) {
        auto node = det.peerDown.extract(r.address);
        CounterRate rate = node ? std::move(node.mapped()) : CounterRate{};
        rate.add(det.peersAt, r.downloaded);
        r.rateDown = Impl::fastRate(rate, r.rateDown);
        kept.emplace(r.address, std::move(rate));
    }
    det.peerDown = std::move(kept);   // gone peers dropped
    return rows;
}

QList<BtTrackerRow> BtSession::trackers(const QString& id) const
{
    if (!d->handle(id).is_valid() && !d->adding.contains(id))
        return {};
    return BtTorrentView::trackers(d->ask(id, Impl::Ask::Trackers).trackers);
}

QByteArray BtSession::availabilityMap(const QString& id) const
{
    if (!d->handle(id).is_valid())
        return {};
    return BtTorrentView::availabilityMap(d->ask(id, Impl::Ask::Availability).availability);
}

QList<BtListenEndpoint> BtSession::listenSockets() const
{
    d->pruneListenSockets();
    return d->listenSockets.sockets();
}

BtStatus BtSession::status() const
{
    BtStatus s;
    s.running = d->ses != nullptr;
    if (!s.running)
        return s;
    s.listenPort = d->listenSockets.tcpPort(d->wantedPort());
    s.listening = !d->listenSockets.isEmpty();
    s.dhtNodes = d->dhtNodes;
    for (const auto& [ep, n] : d->dhtNodesBySocket)
        (ep.address().is_v6() ? s.dhtNodesV6 : s.dhtNodesV4) += n;
    s.i2pEnabled = d->settings.i2pEnabled;
    s.i2pSam = d->settings.hasSam();
    s.i2pError = d->i2pError;
    s.i2pSamHost = d->settings.i2pSamHost;
    s.i2pSamPort = d->settings.i2pSamPort;
    s.i2pMixed = d->settings.i2pMixed;
    s.i2pTunnelLength = d->settings.i2pTunnelLength;
    s.i2pTunnelQuantity = d->settings.i2pTunnelQuantity;
    s.externalIPv4 = d->externalIPv4;
    s.externalIPv6 = d->externalIPv6;
    s.torrents = static_cast<int>(d->rows.size());
    for (const auto& [id, row] : d->rows) {
        s.rateDown += row.rateDown;
        s.rateUp += row.rateUp;
        if (row.i2p) {
            ++s.i2pTorrents;
            s.i2pPeers += row.peers;
        }
    }
    return s;
}

BtJoinDiskIo* BtSession::diskIo() const
{
    return d->io;
}

bool BtSession::attachJoin(const QString& id, std::shared_ptr<BtJoinSink> sink)
{
    if (!sink || (!d->handles.contains(id) && !d->adding.contains(id)))
        return false;
    d->joins[id] = std::move(sink);
    d->attachSink(id);
    return true;
}

void BtSession::detachJoin(const QString& id)
{
    const lt::info_hash_t hashes = d->hashesOf(id);
    if (auto* disk = d->io.load(); disk && (hashes.has_v1() || hashes.has_v2()))
        disk->detach(hashes);
    d->joins.erase(id);
}

QByteArray BtSession::infoSection(const QString& id) const
{
    const auto ti = d->torrentFile(id);
    if (!ti || !ti->is_valid())
        return {};
    const auto info = ti->info_section();
    return QByteArray(info.data(), qsizetype(info.size()));
}

std::optional<BtLayout> BtSession::layout(const QString& id) const
{
    const auto ti = d->torrentFile(id);
    const auto row = d->rows.find(id);
    if (!ti || !ti->is_valid() || row == d->rows.end())
        return std::nullopt;
    // was: status(query_save_path), a sync call; the row has it (no move_storage here)
    const lt::file_storage& fs = ti->layout();
    BtLayout out;
    out.pieceLength = ti->piece_length();
    out.pieces = ti->num_pieces();
    out.total = fs.total_size();
    for (const lt::file_index_t f : fs.file_range())
        out.files.append({d->filePath(id, fs, f, row->second.savePath), fs.file_size(f), fs.file_offset(f), fs.pad_file_at(f)});
    return out;
}

bool BtSession::addPiece(const QString& id, int piece, const QByteArray& data)
{
    const auto h = d->handle(id);
    if (!h.is_valid() || data.isEmpty())
        return false;
    // no overwrite_existing: blocks a peer already gave are skipped. Rewriting them into a piece
    // libtorrent has hashed but not flushed trips disk_cache.cpp:283 (and the bytes are the same)
    h.add_piece(lt::piece_index_t(piece), std::vector<char>(data.begin(), data.end()));
    return true;
}

void BtSession::requestPartialPieces(const QString& id)
{
    if (const auto h = d->handle(id); h.is_valid())
        h.post_download_queue();
}

QBitArray BtSession::partialPieces(const QString& id) const
{
    const auto it = d->partial.find(id);
    return it == d->partial.end() ? QBitArray() : it->second;
}

void BtSession::raisePieces(const QString& id, const QList<int>& pieces)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return;
    for (const int p : pieces)
        h.set_piece_deadline(lt::piece_index_t(p), 0);
}

std::optional<BtStreamSpan> BtSession::streamFrom(const QString& id, int fileIndex, qint64 offset, bool fetch)
{
    const auto file = d->previewFile(id, fileIndex);
    if (!file)
        return std::nullopt;

    BtStreamSpan out;
    out.path = file->path;
    out.name = file->name;
    out.size = file->size;
    if (out.size <= 0) {
        out.complete = true;
        return out;
    }
    out.complete = true;
    for (int p = file->firstPiece; p <= file->lastPiece && out.complete; ++p)
        out.complete = d->onDisk(id, p);
    if (out.complete) {
        out.availableEnd = out.size;
        out.hasBytes = true;
        return out;
    }
    // skipped: its bytes sit in libtorrent's part file
    for (int p = file->firstPiece; !file->skipped && p <= file->lastPiece && !out.hasBytes; ++p)
        out.hasBytes = d->onDisk(id, p);
    offset = std::clamp<qint64>(offset, 0, out.size);
    if (file->skipped) {
        out.skipped = true;
        out.availableEnd = offset;
        return out;
    }
    if (offset >= out.size) {
        out.availableEnd = offset;
        return out;
    }
    int p = static_cast<int>((file->base + offset) / file->pieceLength);
    while (p <= file->lastPiece && d->onDisk(id, p))
        ++p;
    out.availableEnd = std::clamp<qint64>(p * file->pieceLength - file->base, offset, out.size);
    if (!fetch)
        return out;

    // little left ahead of the player: the next pieces before all others
    constexpr qint64 kStreamLeadBytes = 32 * 1024 * 1024;
    const bool hungry = out.availableEnd - offset < kStreamLeadBytes;
    const int span = static_cast<int>(
        std::max<qint64>(2, (kStreamLeadBytes + file->pieceLength - 1) / file->pieceLength));
    d->fetchForPreview(id, p, hungry ? std::min(file->lastPiece, p + span - 1) : p - 1);
    return out;
}

std::optional<BtFilePreview> BtSession::filePreview(const QString& id, int fileIndex, bool fetch)
{
    const auto file = d->previewFile(id, fileIndex);
    if (!file)
        return std::nullopt;
    BtFilePreview out;
    out.index = file->index;
    out.path = file->path;
    out.name = file->name;
    out.size = file->size;
    for (int p = file->firstPiece; file->size > 0 && p <= file->lastPiece; ++p) {
        if (d->onDisk(id, p))
            continue;
        const qint64 from = std::max<qint64>(0, p * file->pieceLength - file->base);
        const qint64 to = std::min(file->size, (p + 1) * file->pieceLength - file->base) - 1;
        if (!out.gaps.isEmpty() && out.gaps.last().second + 1 == from)
            out.gaps.last().second = to;
        else
            out.gaps.append({from, to});
    }
    out.complete = out.gaps.isEmpty();
    out.skipped = !out.complete && file->skipped;
    if (fetch && !out.complete && !out.skipped) {
        // a listing reads whatever is there: all of the cache to disk
        if (const auto un = d->unflushed.find(id);
            un != d->unflushed.end() && !un->second.isEmpty() && !d->flushing.contains(id))
            if (const auto h = d->handle(id); h.is_valid())
                d->flush(h, id);
        // signatures at the start, ZIP and 7z directories at the end
        constexpr qint64 kEndBytes = 1024 * 1024;
        const auto pieceAt = [&](qint64 off) { return static_cast<int>((file->base + off) / file->pieceLength); };
        d->fetchForPreview(id, file->firstPiece, pieceAt(std::min(file->size, kEndBytes) - 1));
        d->fetchForPreview(id, pieceAt(std::max<qint64>(0, file->size - kEndBytes)), file->lastPiece);
    }
    return out;
}

bool BtSession::flushCache(const QString& id)
{
    const auto h = d->handle(id);
    if (!h.is_valid())
        return false;
    d->flush(h, id);
    return true;
}

QBitArray BtSession::havePieces(const QString& id) const
{
    // was: status(query_pieces), a sync call into libtorrent's thread
    const auto it = d->have.find(id);
    return it == d->have.end() ? QBitArray() : it->second;
}

bool BtSession::filesChecked(const QString& id) const
{
    return d->checked.contains(id);
}

QString BtSession::ed3kLink(const QString& id) const
{
    const auto it = d->links.find(id);
    return it == d->links.end() ? QString() : it->second;
}

void BtSession::drainAlerts()
{
    if (!d->ses)
        return;
    std::vector<lt::alert*> alerts;
    d->ses->pop_alerts(&alerts);
    // pointers die at the next pop_alerts(): copy what is kept
    for (lt::alert* a : alerts) {
        // No SAM: the placeholder bridge fails on each retry (1 s doubling to 5 min,
        // fix-i2p-reconnect-backoff.patch), not worth a log line each time
        if (lt::alert_cast<lt::i2p_alert>(a) && !d->settings.hasSam())
            continue;
        forwardAlert(a);
        // libtorrent posts nothing when the SAM session comes up: a .i2p tracker that got
        // past "waiting for the acceptor" proves it, so an old bridge error is over
        if (!d->i2pError.isEmpty()) {
            const auto* te = lt::alert_cast<lt::tracker_error_alert>(a);
            const auto* tr = lt::alert_cast<lt::tracker_reply_alert>(a);
            const lt::tracker_alert* ta = te ? static_cast<const lt::tracker_alert*>(te) : tr;
            if (ta && BtAddSource::isI2pTracker(ta->tracker_url())
                && !(te && te->error == lt::errors::no_i2p_endpoint)) {
                d->i2pError.clear();
                emit statusChanged();
            }
        }
        d->noteI2pName(a);
        if (auto* ss = lt::alert_cast<lt::session_stats_alert>(a)) {
            const auto counters = ss->counters();
            if (!d->rateClock.isValid())
                d->rateClock.start();
            const qint64 now = d->rateClock.elapsed();
            const auto at = [&counters](int idx) {
                return idx >= 0 && idx < counters.size() ? counters[idx] : std::int64_t(0);
            };
            const Impl::RateSample sample{now, at(d->recvIdx), at(d->sentIdx), at(d->recvPayloadIdx),
                                          at(d->sentPayloadIdx), at(d->failedIdx), at(d->redundantIdx)};
            const std::optional<Impl::RateSample> prev =
                d->rateSamples.empty() ? std::nullopt : std::optional(d->rateSamples.back());
            d->rateSamples.push_back(sample);
            while (d->rateSamples.size() > 2 && now - d->rateSamples.front().ms > kRateHistoryMs)
                d->rateSamples.pop_front();
            d->countSample(prev ? &*prev : nullptr, sample, at(d->peersIdx));
        } else if (auto* su = lt::alert_cast<lt::state_update_alert>(a)) {
            for (const lt::torrent_status& st : su->status) {
                BtTorrentRow row = d->row(st);
                const QString id = row.id;
                // queued for or in a (re)check: its pieces are unknown again
                if (st.state == lt::torrent_status::checking_files || st.state == lt::torrent_status::checking_resume_data)
                    d->checked.remove(id);
                if (!d->handles.contains(id))
                    continue;
                // file progress asked before this change is old now
                if (auto old = d->rows.find(id); old == d->rows.end() || old->second.done != row.done
                    || old->second.state != row.state)
                    if (auto dt = d->details.find(id); dt != d->details.end())
                        dt->second.progressCurrent = false;
                d->rows[id] = row;
                if (row.state == BtState::Moving)
                    d->probeMove(this, id);
                // every status update asks for the pieces (all flags)
                QBitArray& bits = d->have[id];
                bits.resize(st.pieces.size());
                for (int i = 0; i < st.pieces.size(); ++i)
                    bits.setBit(i, st.pieces.get_bit(lt::piece_index_t(i)));
                if (!d->candidates.contains(id))
                    emit torrentChanged(id);
                if (d->checkWaited.remove(id)) {
                    // with the checked pieces in have: a join sees both at once
                    d->checked.insert(id);
                    if (d->joins.contains(id))
                        emit torrentChecked(id);
                }
                if (!d->candidates.contains(id))
                    d->enforceSeedLimits(st, row);
                else if (const auto h = d->handle(id); h.is_valid() && st.num_peers > 0)
                    h.post_peer_info();   // candidatePeers
            }
        } else if (auto* at = lt::alert_cast<lt::add_torrent_alert>(a)) {
            const auto& p = at->params;
            const QString id = at->handle.is_valid() ? d->resolveId(at->handle.info_hashes())
                                                     : d->resolveId(p.ti ? p.ti->info_hashes() : p.info_hashes);
            const auto pending = d->adding.extract(id);
            const bool wasResuming = d->resuming.remove(id);
            if (at->error) {
                logWarning(QStringLiteral("BitTorrent: could not add: %1").arg(message(at)));
                // the row add() put up goes again
                if (!pending.empty() && !pending.mapped().removed && !d->handles.contains(id)) {
                    d->rows.erase(id);
                    d->torrentDown.erase(id);
                    d->torrentUp.erase(id);
                    d->sessionUpBase.erase(id);
                    d->details.erase(id);
                    if (d->links.erase(id) > 0)
                        d->saveLinks();
                    if (d->stopAtMeta.remove(id))
                        d->saveStops();
                    d->forgetRoot(id, pending.mapped().hashes);
                    d->forgetI2pListWait(id);
                    d->forgetDefaultListWait(id);
                    d->i2pOnlySweep.remove(id);
                    if (d->i2pOnly.erase(id) > 0) {
                        d->peerGate.setStrict(pending.mapped().hashes, false);
                        d->saveI2pOnly();
                    }
                    if (d->candidates.remove(id))
                        emit candidateRemoved(id);
                    else
                        emit torrentRemoved(id);
                }
                if (wasResuming && !d->handles.contains(id)) {
                    d->roots.release(p.ti ? p.ti->info_hashes() : p.info_hashes);
                    d->details.erase(id);
                    d->storageHeld.remove(id);
                }
                if (!d->handles.contains(id))
                    d->limits.erase(id);
                continue;
            }
            if (d->handles.contains(id))
                continue;
            if (!pending.empty() && pending.mapped().removed) {
                d->ses->remove_torrent(at->handle, *pending.mapped().removed);
                d->roots.release(pending.mapped().hashes);
                continue;
            }
            d->handles[id] = at->handle;
            d->noteMeta(id, p);
            d->seedDetail(id, p);
            if (!pending.empty() && pending.mapped().prioritiesChanged)
                d->prioritizeFiles(at->handle, id, d->details[id].priorities);
            d->applyPreviewPieces(at->handle, id);
            // was: row(handle.status()), a sync call per torrent; the real one follows
            d->rows[id] = d->row(addedStatus(p, at->handle, at->handle.info_hashes()));
            at->handle.post_status();
            d->attachSink(id);
            if (d->i2pOnlySweep.remove(id) && d->i2pOnly.contains(id))
                d->enterI2pOnly(id, at->handle);
            // added by add(): kept across a restart from now on
            if (!pending.empty())
                d->saveResume(at->handle);
            if (!d->candidates.contains(id))
                emit torrentAdded(id);
        } else if (auto* rd = lt::alert_cast<lt::save_resume_data_alert>(a)) {
            d->outstandingResume = std::max(0, d->outstandingResume - 1);
            const QString id = d->resolveId(rd->params.info_hashes);
            if (d->candidates.contains(id)) {   // never kept
                if (d->candidateRevive.remove(id) && rd->handle.is_valid()) {
                    lt::torrent_handle h = rd->handle;
                    std::set<lt::tcp::endpoint> peers = d->candidatePeers[id];
                    peers.insert(rd->params.peers.begin(), rd->params.peers.end());
                    if (!peers.empty() && !d->candidateI2p.contains(id))
                        h.clear_peers();
                    for (const auto& ep : peers)
                        h.connect_peer(ep);
                    h.force_reannounce();
                }
                continue;
            }
            d->noteMeta(id, rd->params);
            if (d->handles.contains(id) && !d->storageHeld.contains(id))
                writeLater(d->resumePath(id), std::move(rd->params));
        } else if (lt::alert_cast<lt::save_resume_data_failed_alert>(a)) {
            d->outstandingResume = std::max(0, d->outstandingResume - 1);
            // the next ask tries again
            if (const QString id = d->resolveId(lt::alert_cast<lt::save_resume_data_failed_alert>(a)->handle.info_hashes());
                d->candidateRevive.remove(id) && d->candidates.contains(id))
                d->candidateFinished.insert(id);
        } else if (auto* tf = lt::alert_cast<lt::torrent_finished_alert>(a)) {
            const QString id = d->resolveId(tf->handle.info_hashes());
            // stopped at metadata: nothing is wanted yet, not a finished download
            const bool download = !d->metaStopped.contains(id) && !d->candidates.contains(id);
            if (d->candidates.contains(id)) {
                // more may have been asked for before this was seen
                if (d->candidateMisses(id))
                    d->reviveCandidate(tf->handle, id);
                else
                    d->candidateFinished.insert(id);
            }
            // also posted for a seed loaded at start: only a download counts
            if (auto it = d->rows.find(id); download && it != d->rows.end()
                && (it->second.state == BtState::Downloading
                    || it->second.state == BtState::DownloadingMetadata)) {
                d->finishDownload.insert(id);
                if (BtCounters* c = Impl::counters())
                    ++c->torrentsCompleted;
                logInfo(QStringLiteral("BitTorrent: finished downloading %1").arg(it->second.name));
            }
            d->saveResume(tf->handle);
            // the last blocks may still be in the disk cache: announced once on disk
            if (download) {
                d->finishFlush.insert(id);
                d->flush(tf->handle, id);
            }
        } else if (auto* fc = lt::alert_cast<lt::file_completed_alert>(a)) {
            // shared once on disk: a later flush would change its date (rehash)
            const QString id = d->resolveId(fc->handle.info_hashes());
            const auto row = d->rows.find(id);
            if (d->candidates.contains(id) || !d->handles.contains(id) || row == d->rows.end())
                continue;
            const auto ti = d->torrentFile(id);
            if (!ti || fc->index >= ti->layout().end_file() || ti->layout().pad_file_at(fc->index))
                continue;
            d->fileFlush[id].append(QDir::cleanPath(d->filePath(id, ti->layout(), fc->index, row->second.savePath)));
            d->flush(fc->handle, id);
        } else if (auto* cf = lt::alert_cast<lt::cache_flushed_alert>(a)) {
            // also posted on removal: only a torrent still in the list
            const QString id = d->resolveId(cf->handle.info_hashes());
            const auto fl = d->flushing.find(id);
            if (fl != d->flushing.end() && --fl->second > 0)
                continue;   // a later ask still runs
            if (fl != d->flushing.end())
                d->flushing.erase(fl);
            d->flushingPieces.erase(id);
            const QStringList filesDone = d->fileFlush.contains(id) ? std::move(d->fileFlush[id]) : QStringList{};
            d->fileFlush.erase(id);
            if (d->handles.contains(id)) {
                for (const QString& path : filesDone)
                    emit fileCompleted(id, path);
                if (d->finishFlush.remove(id))
                    emit torrentFinished(id);
                if (d->finishDownload.remove(id))
                    emit downloadFinished(id);
                emit cacheFlushed(id);
            }
        } else if (auto* md = lt::alert_cast<lt::metadata_received_alert>(a)) {
            const QString id = d->resolveId(md->handle.info_hashes());
            d->roots.waitPlaced(md->handle.info_hashes());
            if (d->rootWait.remove(id))
                d->saveRootWait();
            if (const QString root = d->rootOf(id); !root.isEmpty()) {
                logInfo(QStringLiteral("BitTorrent: the name is taken by another torrent, saved as \"%1\"").arg(root));
                if (const auto row = d->rows.find(id); row != d->rows.end())
                    row->second.name = root;
            }
            if (const auto wait = d->i2pListWait.find(id); wait != d->i2pListWait.end()) {
                const QStringList added = wait->second;
                d->i2pListWait.erase(wait);
                d->saveI2pListWait();
                const auto ti = md->handle.torrent_file();
                const auto row = d->rows.find(id);
                const bool wantsList = d->settings.i2pEnabled
                                    && (d->settings.i2pMixed || (row != d->rows.end() && row->second.i2p));
                if (ti && ti->priv())
                    removeTrackers(id, added);
                else if (added.isEmpty() && wantsList)
                    addTrackers(id, d->settings.i2pTrackers);
            }
            if (d->defaultListWait.remove(id)) {
                d->saveDefaultListWait();
                // public now known; I2P only (set meanwhile too) keeps out, as at add
                const auto ti = md->handle.torrent_file();
                const auto row = d->rows.find(id);
                const bool i2p = row != d->rows.end() && row->second.i2p;
                if (ti && !ti->priv() && !i2p && !d->settings.defaultTrackers.isEmpty())
                    (void)editTrackers(id, {d->settings.defaultTrackers, {}, false, true});
            }
            if (d->stopAtMeta.contains(id))
                d->stopAtMetadata(md->handle, id);
            d->saveResume(md->handle);
            if (d->candidates.contains(id)) {
                emit candidateMetadata(id);   // sets its pieces at once
                continue;
            }
            d->applyPreviewPieces(md->handle, id);
            emit torrentChanged(id);
            emit metadataReceived(id);
        } else if (auto* pi = lt::alert_cast<lt::piece_info_alert>(a)) {
            const QString id = d->resolveId(pi->handle.info_hashes());
            const auto hv = d->have.find(id);
            if (hv == d->have.end() || hv->second.isEmpty())
                continue;
            QBitArray bits(hv->second.size());
            for (const lt::partial_piece_info& pp : pi->piece_info)
                if (pp.finished + pp.writing > 0 && int(pp.piece_index) < bits.size())
                    bits.setBit(int(pp.piece_index));
            d->partial[id] = std::move(bits);
        } else if (auto* pf = lt::alert_cast<lt::piece_finished_alert>(a)) {
            const QString id = d->resolveId(pf->handle.info_hashes());
            if (auto hv = d->have.find(id); hv != d->have.end() && int(pf->piece_index) < hv->second.size())
                hv->second.setBit(int(pf->piece_index));
            d->unflushed[id].insert(int(pf->piece_index));
            // was: joins only; candidate files (Ed3kCandidates) judge their pieces by it too
            // if (d->joins.contains(id))
            if (!d->candidates.contains(id))
                emit pieceResult(id, static_cast<int>(pf->piece_index), true);
            d->pieceCopied(this, id, int(pf->piece_index), true);
        } else if (auto* tc = lt::alert_cast<lt::torrent_checked_alert>(a)) {
            // torrentChecked once the pieces of the check are in (post_status asks all flags)
            const QString id = d->resolveId(tc->handle.info_hashes());
            if (d->joins.contains(id)) {
                d->checkWaited.insert(id);
                tc->handle.post_status();
            } else {
                d->checked.insert(id);
            }
        } else if (auto* fpr = lt::alert_cast<lt::file_progress_alert>(a)) {
            if (auto dt = d->details.find(d->resolveId(fpr->handle.info_hashes())); dt != d->details.end()) {
                dt->second.progress.assign(fpr->files.begin(), fpr->files.end());
                dt->second.progressCurrent = true;
                if (std::exchange(dt->second.filesWaited, false))
                    emit torrentChanged(dt->first);
            }
        } else if (auto* fps = lt::alert_cast<lt::file_priorities_alert>(a)) {
            if (auto dt = d->details.find(d->resolveId(fps->handle.info_hashes())); dt != d->details.end())
                dt->second.priorities.assign(fps->priorities.begin(), fps->priorities.end());
        } else if (auto* pia = lt::alert_cast<lt::peer_info_alert>(a)) {
            const QString id = d->resolveId(pia->handle.info_hashes());
            if (d->candidates.contains(id))
                for (auto& known = d->candidatePeers[id]; const lt::peer_info& p : pia->peer_info) {
                    if (p.flags & lt::peer_info::i2p_socket)
                        d->candidateI2p.insert(id);
                    else if ((p.flags & lt::peer_info::outgoing_connection) && known.size() < Impl::kMaxCandidatePeers)
                        known.insert(p.remote_endpoint());
                }
            if (auto dt = d->details.find(id); dt != d->details.end()) {
                dt->second.peers = pia->peer_info;
                dt->second.peersAt = d->rateNow();
            }
        } else if (auto* tl = lt::alert_cast<lt::tracker_list_alert>(a)) {
            if (auto dt = d->details.find(d->resolveId(tl->handle.info_hashes())); dt != d->details.end()) {
                Impl::Detail& detail = dt->second;
                detail.trackerAsks = std::max(detail.trackerAsks - 1, 0);
                if (detail.staleTrackerAsks > 0)
                    --detail.staleTrackerAsks;
                else
                    detail.trackers = tl->trackers;
            }
        } else if (auto* pa = lt::alert_cast<lt::piece_availability_alert>(a)) {
            const QString id = d->resolveId(pa->handle.info_hashes());
            if (auto dt = d->details.find(id); dt != d->details.end()) {
                dt->second.availability = pa->piece_availability;
                if (auto row = d->rows.find(id); row != d->rows.end() && dt->second.lackWanted) {
                    QByteArray map = BtTorrentView::lackMap(dt->second.pieces, dt->second.availability);
                    if (map != row->second.lackMap) {
                        row->second.lackMap = std::move(map);
                        if (!d->candidates.contains(id))
                            emit torrentChanged(id);
                    }
                }
            }
        } else if (auto* ls = lt::alert_cast<lt::listen_succeeded_alert>(a)) {
            // one per address and transport
            if (ls->socket_type == lt::socket_type_t::tcp || ls->socket_type == lt::socket_type_t::utp)
                d->noteListening(QString::fromStdString(ls->address.to_string()), static_cast<quint16>(ls->port),
                                 ls->socket_type == lt::socket_type_t::tcp);
            emit statusChanged();
        } else if (auto* ex = lt::alert_cast<lt::external_ip_alert>(a)) {
            const lt::address addr = ex->external_address;
            QString& slot = addr.is_v6() ? d->externalIPv6 : d->externalIPv4;
            if (const QString ip = QString::fromStdString(addr.to_string()); ip != slot) {
                slot = ip;
                emit statusChanged();
            }
        } else if (auto* lf = lt::alert_cast<lt::listen_failed_alert>(a)) {
            logWarning(QStringLiteral("BitTorrent: %1").arg(message(lf)));
            // out of file handles: libtorrent goes on accepting
            if (lf->socket_type != lt::socket_type_t::i2p && lf->error != boost::system::errc::too_many_files_open)
                d->listenSockets.failed(QString::fromStdString(lf->address.to_string()),
                                        lf->op == lt::operation_t::sock_accept);
            emit statusChanged();
        } else if (auto* ia = lt::alert_cast<lt::i2p_alert>(a)) {
            // libtorrent retries the SAM bridge itself (session_impl::schedule_i2p_reconnect).
            // No SAM: dropped at the top of the loop (placeholder bridge fails on purpose)
            const QString err = QString::fromStdString(ia->error.message());
            if (err != d->i2pError)
                logWarning(QStringLiteral("BitTorrent: I2P SAM bridge %1:%2: %3")
                               .arg(argStr(d->settings.i2pSamHost), argStr(d->settings.i2pSamPort), argStr(err)));
            d->i2pError = err;
            emit statusChanged();
        } else if (auto* pb = lt::alert_cast<lt::peer_blocked_alert>(a)) {
            // its line went to Torrent Verbose (forwardAlert, ip_block)
            if (pb->reason == lt::peer_blocked_alert::ip_filter)
                ++d->blockedPeers;
        } else if (auto* ds = lt::alert_cast<lt::dht_stats_alert>(a)) {
            // one alert per DHT instance; an empty endpoint = no DHT running
            const lt::udp::endpoint ep = ds->local_endpoint;
            if (ep == lt::udp::endpoint{}) {
                d->dhtNodesBySocket.clear();
            } else {
                int nodes = 0;
                for (const auto& bucket : ds->routing_table)
                    nodes += bucket.num_nodes;
                d->dhtNodesBySocket[ep] = nodes;
            }
            d->dhtNodes = 0;
            for (const auto& [_, n] : d->dhtNodesBySocket)
                d->dhtNodes += n;
            if (d->dhtNodes > 0)
                d->dhtSeen = QDateTime::currentSecsSinceEpoch();
        } else if (auto* fp = lt::alert_cast<lt::file_prio_alert>(a)) {
            const QString id = d->resolveId(fp->handle.info_hashes());
            d->filePrioritiesApplied(id);
            d->refocusPreviews(fp->handle, id);
            d->applyPreviewPieces(fp->handle, id);
            // a magnet candidate's files are back at the default: now its pieces
            if (const auto held = d->candidateHeld.find(id); held != d->candidateHeld.end()) {
                lt::torrent_handle h = fp->handle;
                h.prioritize_pieces(held.value());
                h.unset_flags(lt::torrent_flags::upload_mode);
                d->candidateHeld.erase(held);
            }
            if (fp->error)
                logWarning(QStringLiteral("BitTorrent: %1").arg(message(a)));
        } else if (auto* sm = lt::alert_cast<lt::storage_moved_alert>(a)) {
            const QString id = d->resolveId(sm->handle.info_hashes());
            const bool asked = d->moving.remove(id);
            d->moveEnded(id, sm->handle.info_hashes(), true);
            logInfo(QStringLiteral("BitTorrent: %1").arg(message(a)));
            // a write error stays with the torrent until cleared: it restarts at the new place.
            // A full disk is no error to libtorrent: it seeds only (upload mode) for a while.
            const auto row = d->rows.find(id);
            if (asked && sm->handle.is_valid()
                && ((row != d->rows.end() && row->second.state == BtState::Error)
                    || (sm->handle.flags() & lt::torrent_flags::upload_mode))) {
                sm->handle.clear_error();
                sm->handle.unset_flags(lt::torrent_flags::upload_mode);
                sm->handle.set_flags(lt::torrent_flags::auto_managed);
                sm->handle.resume();
            }
            d->saveResume(sm->handle);   // the new save_path survives a restart
            sm->handle.post_status();
            emit torrentChanged(id);
        } else if (auto* tp = lt::alert_cast<lt::torrent_paused_alert>(a)) {
            const QString id = d->resolveId(tp->handle.info_hashes());
            if (const auto l = d->locating.find(id); l != d->locating.end() && l->second.waitingPause)
                d->linkLocated(id);
        } else if (auto* fr = lt::alert_cast<lt::file_renamed_alert>(a)) {
            const QString id = d->resolveId(fr->handle.info_hashes());
            d->fileLinked(id, int(fr->index), true);
            d->rootFileRenamed(this, id, int(fr->index), {});
        } else if (auto* ff = lt::alert_cast<lt::file_rename_failed_alert>(a)) {
            logWarning(QStringLiteral("BitTorrent: %1").arg(message(a)));
            const QString id = d->resolveId(ff->handle.info_hashes());
            d->fileLinked(id, int(ff->index), false);
            const QString why = QString::fromStdString(ff->error.message());
            d->rootFileRenamed(this, id, int(ff->index), why.isEmpty() ? QStringLiteral("unknown error") : why);
        } else if (lt::alert_cast<lt::torrent_deleted_alert>(a) || lt::alert_cast<lt::torrent_delete_failed_alert>(a)) {
            const auto* del = lt::alert_cast<lt::torrent_deleted_alert>(a);
            const auto* bad = lt::alert_cast<lt::torrent_delete_failed_alert>(a);
            const lt::info_hash_t& hashes = del ? del->info_hashes : bad->info_hashes;
            auto after = d->deleteAfter.extract(d->resolveId(hashes));
            if (after.empty() && hashes.has_v2())
                after = d->deleteAfter.extract(BtTorrentView::idOf(lt::info_hash_t(hashes.v2)));
            // libtorrent's error is only its last one (often "directory not empty"), and an empty
            // one for a magnet without metadata: look which files stayed
            if (!after.empty() && (after.mapped().linked || (bad && bad->error)))
                QThreadPool::globalInstance()->start([job = std::move(after.mapped())] { finishDelete(job); });
            else if (after.empty() && bad && bad->error)
                logError(QStringLiteral("BitTorrent: %1").arg(message(a)));
        } else if (auto* mf = lt::alert_cast<lt::storage_moved_failed_alert>(a)) {
            const QString id = d->resolveId(mf->handle.info_hashes());
            d->moving.remove(id);
            d->moveEnded(id, mf->handle.info_hashes(), false);
            logError(QStringLiteral("BitTorrent: %1").arg(message(a)));
            mf->handle.post_status();
        } else if (lt::alert_cast<lt::torrent_error_alert>(a) || lt::alert_cast<lt::file_error_alert>(a)) {
            if (auto* fe = lt::alert_cast<lt::file_error_alert>(a)) {
                const QString id = d->resolveId(fe->handle.info_hashes());
                d->pendingPriorities.erase(id);
                d->probeFileError(this, id);
            }
            // performance alerts: Torrent tab only (forwardAlert), they repeat each second
            constexpr qint64 kFileErrorRepeatMs = 60'000;
            if (const QString line = message(a); line != d->lastFileError || !d->lastFileErrorAt.isValid()
                || d->lastFileErrorAt.elapsed() > kFileErrorRepeatMs) {
                d->lastFileError = line;
                d->lastFileErrorAt.start();
                logWarning(QStringLiteral("BitTorrent: %1").arg(line));
            }
        } else if (lt::alert_cast<lt::tracker_error_alert>(a) || lt::alert_cast<lt::hash_failed_alert>(a)) {
            if (auto* hf = lt::alert_cast<lt::hash_failed_alert>(a)) {
                if (BtCounters* c = Impl::counters())
                    ++c->hashFailures;
                const QString id = d->resolveId(hf->handle.info_hashes());
                // libtorrent counts failed bytes without a state update: ask for one (async,
                // status() would wait for libtorrent's thread)
                if (d->handles.contains(id))
                    hf->handle.post_status();
                // if (d->joins.contains(id))
                if (!d->candidates.contains(id))
                    emit pieceResult(id, static_cast<int>(hf->piece_index), false);
                d->pieceCopied(this, id, int(hf->piece_index), false);
            }
        }
    }
}

void BtSession::tick()
{
    if (!d->ses)
        return;
    d->ses->post_torrent_updates();
    d->ses->post_dht_stats();
    // was: need_save_resume_data() first, a sync call: froze the core while libtorrent's
    // thread was busy (report 27). only_if_modified checks on libtorrent's thread instead
    ++d->ticks;
    if (d->ticks % kDhtRetryTicks == 0)
        d->retryDhtNodes();
    if (d->ticks % std::max(1, d->settings.resumeSaveSecs) == 0) {
        auto flags = lt::torrent_handle::save_info_dict | lt::torrent_handle::if_metadata_changed
            | lt::torrent_handle::if_state_changed | lt::torrent_handle::if_config_changed
            | lt::torrent_handle::if_download_progress;
        if (d->ticks % kCountersEveryTicks == 0)
            flags |= lt::torrent_handle::if_counters_changed;
        for (const auto& [id, h] : d->handles) {
            if (!d->checkingFiles(id)) {
                d->checkSaved.erase(id);
                d->saveResume(h, flags);
                continue;
            }
            // libtorrent sees no change until a piece is good: a check that moved on is saved
            // anyway, a paused or queued one is not written again
            const double progress = d->rows[id].progress;
            const auto [last, first] = d->checkSaved.try_emplace(id, progress);
            const bool moved = first || last->second != progress;
            last->second = progress;
            d->saveResume(h, moved ? lt::resume_data_flags_t(lt::torrent_handle::save_info_dict) : flags);
        }
    }
    if (d->ticks % kI2pNameRetryTicks == 0)
        d->retryI2pNames();
    if (d->ticks % kI2pEndpointRetryTicks == 0)
        d->retryI2pEndpointWaits();
    if (d->ticks % kHeldProbeTicks == 0)
        for (const QString& id : d->storageHeld.keys())
            d->probeHeld(this, id, false);
}

BtAddResult BtSession::Impl::add(BtSession& q, lt::add_torrent_params atp, const QString& savePath, bool paused,
                                 std::optional<bool> i2pOnlyArg, std::optional<bool> stopAfterMetadata, const QString& link,
                                 const QList<int>& wanted, bool ownRoot)
{
    const lt::info_hash_t hashes = atp.ti ? atp.ti->info_hashes() : atp.info_hashes;
    // was: find_torrent(), a sync call; the list here knows it as well
    // the user adds a candidate's torrent: the candidate makes room
    if (const QString id = listedId(hashes); candidates.contains(id))
        (void)q.remove(id, true);
    if (const QString id = listedId(hashes); !id.isEmpty()) {
        // another file of a torrent already here: switch it on there
        if (!wanted.isEmpty())
            wantFiles(handle(id), id, wanted);
        return {BtAddOutcome::Duplicate, id, QStringLiteral("already in the list")};
    }
    // the last run's list still being read: this one is in it, its resume data must not be lost
    if (resumeReadPending)
        if (const QString id = BtTorrentView::idOf(hashes); QFileInfo::exists(resumePath(id)))
            return {BtAddOutcome::Duplicate, id, QStringLiteral("already in the list")};
    // only the picked files: the rest start skipped
    if (atp.ti && !wanted.isEmpty()) {
        const int files = atp.ti->num_files();
        std::vector<lt::download_priority_t> prio(static_cast<std::size_t>(files), lt::dont_download);
        bool any = false;
        for (const int f : wanted) {
            if (f >= 0 && f < files && !atp.ti->layout().pad_file_at(lt::file_index_t{f})) {
                prio[static_cast<std::size_t>(f)] = lt::default_priority;
                any = true;
            }
        }
        if (any)
            atp.file_priorities = std::move(prio);
    }
    atp.save_path = toLtPath(savePath.isEmpty() ? settings.downloadDir : savePath);
    if (paused) {
        atp.flags |= lt::torrent_flags::paused;
        atp.flags &= ~lt::torrent_flags::auto_managed;
    } else if (candidates.contains(BtTorrentView::idOf(hashes))) {
        // runs outside the queue: it must not take a user torrent's place
        atp.flags &= ~(lt::torrent_flags::auto_managed | lt::torrent_flags::paused);
    } else {
        atp.flags |= lt::torrent_flags::auto_managed;
        atp.flags &= ~lt::torrent_flags::paused;
    }
    defaultConnections(atp);
    I2pListWait listWait;
    const bool i2p = BtAddSource::applyI2p(atp, settings, i2pOnlyArg, &listWait);
    // asked for I2P only (not just an .i2p tracker): strict, also while the session mixes
    const bool strict = i2p && i2pOnlyArg.value_or(settings.i2pEnabled && settings.i2pOnlyNew);
    std::optional<I2pOnly> strictOf;
    if (strict) {
        strictOf.emplace();
        stripForI2pOnly(atp, *strictOf);
    }
    // was: none for candidates (hidden feeds); report 87: a Meta API .torrent has no announce
    // list, without DHT nodes it found no peer
    const bool defaultListHeld = BtAddSource::applyDefaultTrackers(atp, settings);
    const bool stopAtMetaPending = BtAddSource::applyStopAfterMetadata(atp, settings, stopAfterMetadata);
    const lt::add_torrent_params metaOf = [&atp] {
        lt::add_torrent_params p;
        p.comment = atp.comment;
        p.created_by = atp.created_by;
        p.creation_date = atp.creation_date;
        p.trackers = atp.trackers;
        p.tracker_tiers = atp.tracker_tiers;
        p.file_priorities = atp.file_priorities;
        return p;
    }();
    // was: add_torrent() and status(), sync calls: the row comes from the parameters,
    // the handle with the add_torrent_alert (drainAlerts)
    const QString id = BtTorrentView::idOf(hashes);
    if (id.isEmpty())
        return {BtAddOutcome::Invalid, {}, QStringLiteral("no info hash")};
    if (ownRoot) {
        roots.allow(hashes);
        if (!atp.ti) {
            rootWait.insert(id);
            saveRootWait();
        }
    }
    noteMeta(id, metaOf);
    seedDetail(id, metaOf);
    rows[id] = row(addedStatus(atp, {}, hashes));
    adding[id] = Adding{hashes, atp.ti, false, std::nullopt};
    if (!link.isEmpty()) {
        links[id] = link;
        saveLinks();
    }
    if (stopAtMetaPending) {
        stopAtMeta.insert(id);
        saveStops();
    }
    if (defaultListHeld) {
        defaultListWait.insert(id);
        saveDefaultListWait();
    }
    if (listWait.held || !listWait.added.empty()) {
        QStringList urls;
        for (const std::string& u : listWait.added)
            urls << QString::fromStdString(u);
        i2pListWait[id] = urls;
        saveI2pListWait();
    }
    if (strictOf) {
        i2pOnly[id] = std::move(*strictOf);
        i2pOnlySweep.insert(id);
        peerGate.setStrict(hashes, true);
        saveI2pOnly();
    }
    noteLimits(id, atp);
    dropDhtNames(atp);
    ses->async_add_torrent(std::move(atp));
    // the flag alone means I2P only unless the session mixes (i2pModeOf)
    if (candidates.contains(id))
        return {BtAddOutcome::Added, id, {}};
    logInfo(QStringLiteral("BitTorrent: added %1%2").arg(rows[id].name, !i2p ? QString()
                                                         : strict || !settings.i2pMixed ? QStringLiteral(" (I2P only)")
                                                                                        : QStringLiteral(" (I2P and direct)")));
    if (BtCounters* c = counters())
        ++c->torrentsAdded;
    return {BtAddOutcome::Added, id, {}};
}

void BtSession::Impl::wantFiles(const lt::torrent_handle& h, const QString& id, const QList<int>& wanted)
{
    const auto pendingAdd = adding.find(id);
    const auto ti = torrentFile(id);
    if (!ti)
        return;
    const int files = ti->num_files();
    // a change still on its way counts, not the state libtorrent reports before it
    const auto pending = pendingPriorities.find(id);
    std::vector<lt::download_priority_t> prio =
        pending != pendingPriorities.end() ? pending->second.priorities : details[id].priorities;
    prio.resize(static_cast<std::size_t>(files), lt::default_priority);
    bool changed = false;
    for (const int f : wanted) {
        if (f < 0 || f >= files || ti->layout().pad_file_at(lt::file_index_t{f}))
            continue;
        auto& p = prio[static_cast<std::size_t>(f)];
        if (p == lt::dont_download) {
            p = lt::default_priority;
            changed = true;
        }
    }
    if (!changed)
        return;
    if (h.is_valid()) {
        prioritizeFiles(h, id, std::move(prio));
    } else if (pendingAdd != adding.end()) {
        // still being added: sent when the handle comes
        details[id].priorities = std::move(prio);
        pendingAdd->second.prioritiesChanged = true;
    }
}

std::optional<BtSession::Impl::PreviewFile> BtSession::Impl::previewFile(const QString& id, int fileIndex)
{
    if (candidates.contains(id))
        return std::nullopt;
    const auto ti = torrentFile(id);
    const auto row = rows.find(id);
    if (!ti || !ti->is_valid() || row == rows.end())
        return std::nullopt;
    const lt::file_storage& fs = ti->layout();
    const auto nameOf = [&fs](lt::file_index_t f) {
        const auto name = fs.file_name(f);
        return QString::fromUtf8(name.data(), qsizetype(name.size()));
    };
    if (fileIndex < 0) {
        bool bestMedia = false;
        for (const lt::file_index_t f : fs.file_range()) {
            if (fs.pad_file_at(f))
                continue;
            const bool media = isPlayableMedia(nameOf(f));
            if (fileIndex < 0 || (media && !bestMedia)
                || (media == bestMedia && fs.file_size(f) > fs.file_size(lt::file_index_t(fileIndex)))) {
                fileIndex = static_cast<int>(f);
                bestMedia = media;
            }
        }
    }
    if (fileIndex < 0 || fileIndex >= fs.num_files() || fs.pad_file_at(lt::file_index_t(fileIndex)))
        return std::nullopt;
    const lt::file_index_t f(fileIndex);
    PreviewFile out;
    out.index = fileIndex;
    out.path = filePath(id, fs, f, row->second.savePath);
    out.name = nameOf(f);
    out.size = fs.file_size(f);
    out.base = fs.file_offset(f);
    out.pieceLength = ti->piece_length();
    out.firstPiece = static_cast<int>(out.base / out.pieceLength);
    out.lastPiece = static_cast<int>((out.base + std::max<qint64>(out.size, 1) - 1) / out.pieceLength);
    if (const auto dt = details.find(id); dt != details.end())
        if (const auto& prio = dt->second.priorities; std::size_t(fileIndex) < prio.size())
            out.skipped = prio[std::size_t(fileIndex)] == lt::dont_download;
    return out;
}

bool BtSession::Impl::hasPiece(const QString& id, int piece) const
{
    const auto hv = have.find(id);
    return hv != have.end() && piece < hv->second.size() && hv->second.testBit(piece);
}

bool BtSession::Impl::onDisk(const QString& id, int piece) const
{
    if (!hasPiece(id, piece))
        return false;
    const auto un = unflushed.find(id);
    const auto fl = flushingPieces.find(id);
    return (un == unflushed.end() || !un->second.contains(piece))
        && (fl == flushingPieces.end() || !fl->second.contains(piece));
}

void BtSession::Impl::fetchForPreview(const QString& id, int first, int last)
{
    const auto h = handle(id);
    if (!h.is_valid())
        return;
    // passed but in the write cache: on disk with the next flush
    if (const auto un = unflushed.find(id); un != unflushed.end() && !flushing.contains(id))
        for (int p = first; p <= std::max(first, last); ++p)
            if (un->second.contains(p)) {
                flush(h, id);
                break;
            }
    const auto now = std::chrono::steady_clock::now();
    auto& asked = streamFocus[id];
    int deadline = 0;
    for (int p = first; p <= last; ++p) {
        if (hasPiece(id, p))
            continue;
        if (asked.insert_or_assign(p, now).second)
            h.set_piece_deadline(lt::piece_index_t(p), deadline);
        deadline += kPreviewDeadlineStepMs;
    }
    bool dropped = false;
    for (auto it = asked.begin(); it != asked.end();) {
        if (hasPiece(id, it->first)) {
            it = asked.erase(it);
        } else if (now - it->second > kPreviewForget) {
            releasePreviewPiece(h, id, it->first);   // a seek left it behind
            it = asked.erase(it);
            dropped = true;
        } else {
            ++it;
        }
    }
    if (dropped)
        applyPreviewPieces(h, id);
}

void BtSession::Impl::refocusPreviews(const lt::torrent_handle& h, const QString& id)
{
    const auto focus = streamFocus.find(id);
    if (focus == streamFocus.end() || !h.is_valid())
        return;
    const auto now = std::chrono::steady_clock::now();
    auto& asked = focus->second;
    int deadline = 0;
    int previous = -1;
    for (auto it = asked.begin(); it != asked.end();) {
        const int piece = it->first;
        if (hasPiece(id, piece)) {
            it = asked.erase(it);
            continue;
        }
        // a deadline would fetch a file skipped meanwhile
        if (now - it->second > kPreviewForget || piecePriority(id, piece) == lt::dont_download) {
            releasePreviewPiece(h, id, piece);
            it = asked.erase(it);
            continue;
        }
        // head and tail are read at once: each run starts anew
        deadline = piece == previous + 1 ? deadline + kPreviewDeadlineStepMs : 0;
        h.set_piece_deadline(lt::piece_index_t(piece), deadline);
        previous = piece;
        ++it;
    }
}

lt::download_priority_t BtSession::Impl::piecePriority(const QString& id, int piece) const
{
    const auto ti = torrentFile(id);
    const auto dt = details.find(id);
    if (!ti || dt == details.end() || dt->second.priorities.empty())
        return lt::default_priority;
    const lt::piece_index_t p(piece);
    lt::download_priority_t best = lt::dont_download;
    for (const lt::file_slice& s : ti->layout().map_block(p, 0, ti->piece_size(p)))
        if (const auto i = std::size_t(int(s.file_index)); i < dt->second.priorities.size())
            best = std::max(best, dt->second.priorities[i]);
    return best;
}

void BtSession::Impl::releasePreviewPiece(const lt::torrent_handle& h, const QString& id, int piece)
{
    h.reset_piece_deadline(lt::piece_index_t(piece));   // leaves it at low priority
    h.piece_priority(lt::piece_index_t(piece), piecePriority(id, piece));
}

void BtSession::Impl::applyPreviewPieces(const lt::torrent_handle& h, const QString& id)
{
    if (candidates.contains(id))
        return;
    if (!settings.previewPiecesFirst || !h.is_valid())
        return;
    const auto ti = torrentFile(id);
    if (!ti || !ti->is_valid())
        return;
    const lt::file_storage& fs = ti->layout();
    const auto dt = details.find(id);
    const qint64 pieceLen = ti->piece_length();
    // ~ an eD2K preview part at each end, at least one piece
    constexpr qint64 kPreviewBytes = 9'728'000;
    const qint64 ends = std::max(pieceLen, kPreviewBytes);
    std::vector<std::pair<lt::piece_index_t, lt::download_priority_t>> raise;
    for (const lt::file_index_t f : fs.file_range()) {
        const auto i = static_cast<std::size_t>(static_cast<int>(f));
        if (fs.pad_file_at(f)
            || (dt != details.end() && i < dt->second.priorities.size() && dt->second.priorities[i] == lt::dont_download))
            continue;
        const qint64 size = fs.file_size(f);
        const auto name = fs.file_name(f);
        // as an eD2K download: only a file over two parts that needs its tail to play
        if (size <= 2 * kPreviewBytes
            || !PartFile::previewNeedsLastPart(QString::fromUtf8(name.data(), qsizetype(name.size()))))
            continue;
        const qint64 base = fs.file_offset(f);
        auto add = [&](qint64 from, qint64 to) {
            for (qint64 p = from / pieceLen; p <= to / pieceLen; ++p)
                raise.emplace_back(lt::piece_index_t(static_cast<int>(p)), lt::top_priority);
        };
        add(base, std::min(base + size, base + ends) - 1);
        add(std::max(base, base + size - ends), base + size - 1);
    }
    if (!raise.empty())
        h.prioritize_pieces(raise);
}

void BtSession::Impl::stopAtMetadata(const lt::torrent_handle& h, const QString& id)
{
    stopAtMeta.remove(id);
    saveStops();
    h.unset_flags(lt::torrent_flags::auto_managed);
    h.pause();
    const auto ti = h.torrent_file();
    if (ti)
        prioritizeFiles(h, id, std::vector<lt::download_priority_t>(static_cast<std::size_t>(ti->num_files()),
                                                                    lt::default_priority));
    metaStopped.insert(id);
    logInfo(QStringLiteral("BitTorrent: %1 stopped after its metadata: untick the files to skip, then resume")
                .arg(ti ? QString::fromStdString(ti->name()) : id));
}

void BtSession::Impl::noteI2pName(const lt::alert* a)
{
    const auto* ta = lt::alert_cast<lt::tracker_error_alert>(a);
    const auto* tr = lt::alert_cast<lt::tracker_reply_alert>(a);
    const lt::tracker_alert* t = ta ? static_cast<const lt::tracker_alert*>(ta) : tr;
    if (!t || !BtAddSource::isI2pTracker(t->tracker_url()))
        return;
    const QString id = resolveId(t->handle.info_hashes());
    const bool waits = ta && ta->error == lt::errors::no_i2p_endpoint && handles.contains(id);
    if (waits) {
        i2pEndpointWaits[id].insert(ta->tracker_url());
    } else if (auto it = i2pEndpointWaits.find(id); it != i2pEndpointWaits.end()) {
        it->second.erase(t->tracker_url());
        if (it->second.empty())
            i2pEndpointWaits.erase(it);
    }
    if (tr) {
        if (auto it = i2pNameMisses.find(id); it != i2pNameMisses.end()) {
            it->second.erase(t->tracker_url());
            if (it->second.empty())
                i2pNameMisses.erase(it);
        }
        return;
    }
    if (ta->error.category() == lt::i2p_category() && ta->error.value() == lt::i2p_error::invalid_key
        && handles.contains(id))
        i2pNameMisses[id].try_emplace(ta->tracker_url(), 0);
}

void BtSession::Impl::retryI2pNames()
{
    if (!settings.hasSam())
        return;
    for (auto it = i2pNameMisses.begin(); it != i2pNameMisses.end();) {
        const lt::torrent_handle h = handle(it->first);
        auto& urls = it->second;
        for (auto u = urls.begin(); u != urls.end();) {
            if (!h.is_valid() || ++u->second > kI2pNameRetries) {
                u = urls.erase(u);
                continue;
            }
            h.force_reannounce(0, u->first, lt::torrent_handle::ignore_min_interval);
            ++u;
        }
        it = urls.empty() ? i2pNameMisses.erase(it) : std::next(it);
    }
}

void BtSession::Impl::retryI2pEndpointWaits()
{
    if (!settings.hasSam()) {
        i2pEndpointWaits.clear();
        return;
    }
    for (auto it = i2pEndpointWaits.begin(); it != i2pEndpointWaits.end();) {
        const lt::torrent_handle h = handle(it->first);
        if (!h.is_valid()) {
            it = i2pEndpointWaits.erase(it);
            continue;
        }
        // a fail again while tunnels still build is cheap: no network, answered at once
        for (const std::string& url : it->second)
            h.force_reannounce(0, url, lt::torrent_handle::ignore_min_interval);
        ++it;
    }
}

void BtSession::Impl::loadSeedLimits(const QJsonDocument& doc)
{
    const QJsonObject root = doc.object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        const QJsonObject o = it.value().toObject();
        BtTorrentOptions limits;
        limits.ratioMode = limitMode(o.value(QStringLiteral("ratioMode")).toInt());
        limits.ratioPercent = std::max(1, o.value(QStringLiteral("ratioPercent")).toInt(100));
        limits.seedTimeMode = limitMode(o.value(QStringLiteral("seedTimeMode")).toInt());
        limits.seedTimeMinutes = std::max(1, o.value(QStringLiteral("seedTimeMinutes")).toInt(60));
        limits.minSeedsMode = limitMode(o.value(QStringLiteral("minSeedsMode")).toInt());
        limits.minSeeds = std::max(1, o.value(QStringLiteral("minSeeds")).toInt(2));
        seedLimits.try_emplace(it.key(), limits);
    }
}

void BtSession::Impl::loadCategories(const QJsonDocument& doc)
{
    const QJsonObject root = doc.object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        const int stored = it.value().toInt();
        int cat = stored;
        for (const auto& remap : categoryRemaps)
            cat = cat > 0 ? remap(cat) : cat;
        if (cat != stored)
            savesHeld = true;   // the file has the old numbers
        if (cat > 0)
            categories.try_emplace(it.key(), cat);
    }
    categoryRemaps.clear();
}

void BtSession::Impl::saveCategories() const
{
    if (holdSave())
        return;
    if (categories.empty()) {
        BackgroundFileWriter::instance().removeWithBak(categoriesPath());
        return;
    }
    QJsonObject root;
    for (const auto& [id, cat] : categories)
        root.insert(id, cat);
    writeQueued(categoriesPath(), QJsonDocument(root).toJson(QJsonDocument::Indented));
}

void BtSession::Impl::saveSeedLimits() const
{
    if (holdSave())
        return;
    QJsonObject root;
    for (const auto& [id, o] : seedLimits)
        root.insert(id, QJsonObject{
                            {QStringLiteral("ratioMode"), static_cast<int>(o.ratioMode)},
                            {QStringLiteral("ratioPercent"), o.ratioPercent},
                            {QStringLiteral("seedTimeMode"), static_cast<int>(o.seedTimeMode)},
                            {QStringLiteral("seedTimeMinutes"), o.seedTimeMinutes},
                            {QStringLiteral("minSeedsMode"), static_cast<int>(o.minSeedsMode)},
                            {QStringLiteral("minSeeds"), o.minSeeds},
                        });
    const QByteArray json = QJsonDocument(root).toJson(QJsonDocument::Indented);
    writeQueued(optionsPath(), json);
}

void BtSession::Impl::loadLimitOverride(const QJsonDocument& doc)
{
    const QJsonObject root = doc.object();
    const QJsonArray ids = root.value(QStringLiteral("torrents")).toArray();
    if (ids.isEmpty())
        return;
    // global limits changed since (BitTorrent off, YAML edited): they apply again
    if (root.value(QStringLiteral("seedRatioPercent")).toInt(-1) != settings.seedRatioPercent
        || root.value(QStringLiteral("seedTimeLimitMinutes")).toInt(-1) != settings.seedTimeLimitMinutes
        || root.value(QStringLiteral("seedMinSeeds")).toInt(-1) != settings.seedMinSeeds) {
        savesHeld = true;   // the file goes
        return;
    }
    for (const QJsonValue& id : ids)
        limitOverride.insert(id.toString());
}

void BtSession::Impl::saveLimitOverride() const
{
    if (holdSave())
        return;
    if (limitOverride.isEmpty()) {
        BackgroundFileWriter::instance().removeWithBak(limitOverridePath());
        return;
    }
    const QJsonObject root{
        {QStringLiteral("seedRatioPercent"), settings.seedRatioPercent},
        {QStringLiteral("seedTimeLimitMinutes"), settings.seedTimeLimitMinutes},
        {QStringLiteral("seedMinSeeds"), settings.seedMinSeeds},
        {QStringLiteral("torrents"), QJsonArray::fromStringList(limitOverride.values())},
    };
    writeQueued(limitOverridePath(), QJsonDocument(root).toJson(QJsonDocument::Indented));
}

void BtSession::Impl::loadI2pOnly(const QJsonDocument& doc)
{
    const QJsonObject root = doc.object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        const QJsonObject o = it.value().toObject();
        I2pOnly s;
        for (const QJsonValue& t : o.value(QStringLiteral("trackers")).toArray()) {
            const QJsonObject e = t.toObject();
            s.trackers.emplace_back(e.value(QStringLiteral("url")).toString().toStdString(),
                                    std::clamp(e.value(QStringLiteral("tier")).toInt(), 0, 255));
        }
        for (const QJsonValue& w : o.value(QStringLiteral("webSeeds")).toArray())
            s.webSeeds.push_back(w.toString().toStdString());
        const auto flags = lt::torrent_flags_t(static_cast<std::uint64_t>(o.value(QStringLiteral("flagsSet")).toInteger()));
        s.flagsSet = flags & kI2pOnlyOffOld;
        i2pOnly.try_emplace(it.key(), std::move(s));
    }
}

void BtSession::Impl::saveI2pOnly() const
{
    if (holdSave())
        return;
    QJsonObject root;
    for (const auto& [id, s] : i2pOnly) {
        if (candidates.contains(id))
            continue;   // not kept
        QJsonArray trackers;
        for (const auto& [url, tier] : s.trackers)
            trackers.append(QJsonObject{{QStringLiteral("url"), QString::fromStdString(url)}, {QStringLiteral("tier"), tier}});
        QJsonArray webSeeds;
        for (const std::string& w : s.webSeeds)
            webSeeds.append(QString::fromStdString(w));
        root.insert(id, QJsonObject{
                            {QStringLiteral("trackers"), trackers},
                            {QStringLiteral("webSeeds"), webSeeds},
                            {QStringLiteral("flagsSet"), static_cast<qint64>(static_cast<std::uint64_t>(s.flagsSet))},
                        });
    }
    if (root.isEmpty()) {
        BackgroundFileWriter::instance().removeWithBak(i2pOnlyPath());
        return;
    }
    writeQueued(i2pOnlyPath(), QJsonDocument(root).toJson(QJsonDocument::Indented));
}

void BtSession::Impl::stripForI2pOnly(lt::add_torrent_params& atp, I2pOnly& s)
{
    atp.tracker_tiers.resize(atp.trackers.size(), 0);
    std::vector<std::string> trackers;
    std::vector<int> tiers;
    for (std::size_t i = 0; i < atp.trackers.size(); ++i) {
        if (BtAddSource::isI2pTracker(atp.trackers[i])) {
            trackers.push_back(std::move(atp.trackers[i]));
            tiers.push_back(atp.tracker_tiers[i]);
        } else {
            s.trackers.emplace_back(std::move(atp.trackers[i]), atp.tracker_tiers[i]);
        }
    }
    atp.trackers = std::move(trackers);
    atp.tracker_tiers = std::move(tiers);
    s.webSeeds = std::move(atp.url_seeds);
    atp.url_seeds.clear();
    // names there go to the system DNS while the session mixes; DHT is off for it anyway
    atp.dht_nodes.clear();
    s.flagsSet = kI2pOnlyOff & ~atp.flags;
    atp.flags |= kI2pOnlyOff;
}

void BtSession::Impl::enterI2pOnly(const QString& id, const lt::torrent_handle& h)
{
    I2pOnly& s = i2pOnly[id];   // already strict: what came since goes aside too
    std::vector<lt::announce_entry> keep;
    bool moved = false;
    for (const lt::announce_entry& a : h.trackers()) {
        if (BtAddSource::isI2pTracker(a.url)) {
            keep.push_back(a);
            continue;
        }
        if (std::ranges::find(s.trackers, a.url, &std::pair<std::string, int>::first) == s.trackers.end())
            s.trackers.emplace_back(a.url, a.tier);
        moved = true;
    }
    if (moved) {
        h.replace_trackers(keep);
        setCachedTrackers(id, keep);
    }
    for (const std::string& w : h.url_seeds()) {
        if (std::ranges::find(s.webSeeds, w) == s.webSeeds.end())
            s.webSeeds.push_back(w);
        h.remove_url_seed(w);
    }
    s.flagsSet |= kI2pOnlyOff & ~h.flags();
    h.set_flags(kI2pOnlyOff, kI2pOnlyOff);
    // the peers found in the clear: never dialled
    lt::torrent_handle(h).clear_peers();
    peerGate.setStrict(h.info_hashes(), true);
    saveI2pOnly();
}

void BtSession::Impl::leaveI2pOnly(const QString& id, const lt::torrent_handle& h)
{
    const auto it = i2pOnly.find(id);
    if (it == i2pOnly.end())
        return;
    const I2pOnly s = std::move(it->second);
    i2pOnly.erase(it);
    i2pOnlySweep.remove(id);
    saveI2pOnly();
    peerGate.setStrict(h.info_hashes(), false);
    // only what it switched off: DHT, PEX and LSD as they were before
    h.set_flags({}, s.flagsSet);
    std::vector<lt::announce_entry> trackers = h.trackers();
    for (const auto& [url, tier] : s.trackers) {
        if (std::ranges::find(trackers, url, &lt::announce_entry::url) != trackers.end())
            continue;
        lt::announce_entry a(url);
        a.tier = static_cast<std::uint8_t>(tier);
        trackers.push_back(a);
    }
    std::ranges::stable_sort(trackers, {}, &lt::announce_entry::tier);
    h.replace_trackers(trackers);
    setCachedTrackers(id, trackers);
    for (const std::string& w : s.webSeeds)
        h.add_url_seed(w);
    h.force_reannounce();
    if (s.flagsSet & lt::torrent_flags::disable_dht)
        h.force_dht_announce();
}

void BtSession::Impl::enforceSeedLimits(const lt::torrent_status& st, const BtTorrentRow& row)
{
    // is_finished: a torrent with only some files wanted never is_seeding, yet uploads
    const bool done = row.wantedDone
                      && (st.state == lt::torrent_status::finished || st.state == lt::torrent_status::seeding);
    if (!done || row.paused || limitOverride.contains(row.id))
        return;
    const SeedLimitHit hit = seedLimitHit(row);
    if (!hit.any())
        return;
    st.handle.unset_flags(lt::torrent_flags::auto_managed);
    st.handle.pause();
    const QString what = hit.ratio  ? QStringLiteral("ratio")
                         : hit.time ? QStringLiteral("seed time")
                                    : QStringLiteral("minimum seeds");
    logInfo(QStringLiteral("BitTorrent: seeding of %1 stopped, %2 reached").arg(row.name, what));
}

BtSession::Impl::SeedLimitHit BtSession::Impl::seedLimitHit(const BtTorrentRow& row) const
{
    int ratioPercent = settings.seedRatioPercent;
    int seedMinutes = settings.seedTimeLimitMinutes;
    int minSeeds = settings.seedMinSeeds;
    if (auto it = seedLimits.find(row.id); it != seedLimits.end()) {
        if (it->second.ratioMode != BtLimitMode::Global)
            ratioPercent = it->second.ratioMode == BtLimitMode::Custom ? it->second.ratioPercent : 0;
        if (it->second.seedTimeMode != BtLimitMode::Global)
            seedMinutes = it->second.seedTimeMode == BtLimitMode::Custom ? it->second.seedTimeMinutes : 0;
        if (it->second.minSeedsMode != BtLimitMode::Global)
            minSeeds = it->second.minSeedsMode == BtLimitMode::Custom ? it->second.minSeeds : 0;
    }
    // same ratio as the Torrents list shows (#218), pad bytes left out
    const double ratio = shareRatio(row.uploaded, row.downloaded, row.haveBytes);
    return {ratioPercent > 0 && ratio != kShareRatioNone
                && (ratio == kShareRatioInfinite || ratio * 100.0 >= ratioPercent),
            seedMinutes > 0 && row.finishedSeconds >= qint64(seedMinutes) * 60,
            minSeeds > 0 && otherSeeds(row) >= minSeeds};
}

void BtSession::Impl::pruneListenSockets()
{
    if (listenSockets.isEmpty())
        return;
    QStringList local = settings.bindAddresses;
    if (local.isEmpty())
        for (const QHostAddress& a : QNetworkInterface::allAddresses())
            local << a.toString();
    listenSockets.keepOnly(local);
}

void BtSession::Impl::noteListening(const QString& address, quint16 port, bool tcp)
{
    // an alert from before the network was blocked
    if (settings.networkBlocked)
        return;
    const bool fresh = listenSockets.opened(address, port, tcp);
    pruneListenSockets();
    const quint16 wanted = wantedPort();
    if (fresh && wanted != 0 && port != wanted && BtListenSockets::isRoutable(address))
        logWarning(QStringLiteral("BitTorrent: port %1 is in use on %2, listening on port %3 there: "
                                  "a port forwarding to %1 does not reach it")
                       .arg(argStr(wanted), argStr(address), argStr(port)));
}

lt::settings_pack BtSession::Impl::pack(const BtSettings& s) const
{
    BtSettings resolved = s;
    if (resolved.listenPort == 0) {
        if (randomPort == 0)
            randomPort = freeTcpUdpPort();
        resolved.listenPort = randomPort;   // still 0 when none found: libtorrent picks
    }
    // nodes found meanwhile: no lookup is due any more
    resolved.dhtLookup = dhtLookupDue();
    lt::settings_pack p = BtSettingsMap::toPack(resolved);
    // no DHT state yet: a DHT started now would never take it (set_dht_state)
    if (dhtHeld)
        p.set_bool(lt::settings_pack::enable_dht, false);
    if (rateLimits) {
        p.set_int(lt::settings_pack::download_rate_limit, rateLimits->first);
        p.set_int(lt::settings_pack::upload_rate_limit, rateLimits->second);
    }
    return p;
}

void BtSession::Impl::noteSavedDht(const StateRead& st)
{
    dhtLookup = BtSettingsMap::dhtNodesExpired(st.dhtSeen, QDateTime::currentSecsSinceEpoch(), settings.dhtNodesMaxAgeDays);
    if (st.dht)
        keepDhtNodes(*st.dht, st.dhtSeen);
}

void BtSession::Impl::dropDhtNames(lt::add_torrent_params& atp) const
{
    BtSettings now = settings;
    now.dhtLookup = dhtLookupDue();
    if (BtSettingsMap::dhtNamesAllowed(now))
        return;
    BtSettingsMap::dropDhtNames(atp);
}

void BtSession::Impl::keepDhtNodes(const lt::dht::dht_state& state, qint64 seen)
{
    if (state.nodes.empty() && state.nodes6.empty())
        return;
    dhtKnownSeen = seen;
    dhtKnown = state.nodes;
    dhtKnown.insert(dhtKnown.end(), state.nodes6.begin(), state.nodes6.end());
}

// libtorrent tries the saved nodes once, when its DHT starts: with the proxy not up yet, or
// the DHT switched off and on, nothing was left to start from
void BtSession::Impl::retryDhtNodes()
{
    if (dhtNodes > 0 || dhtHeld || dhtKnown.empty() || !settings.dht || settings.networkBlocked
        || settings.proxyKind != BtSettings::ProxyKind::Socks5 || settings.proxyHost.isEmpty() || (dhtLookup && dhtSeen == 0))
        return;
    std::ranges::shuffle(dhtKnown, *QRandomGenerator::global());
    for (std::size_t i = 0; i < std::min(dhtKnown.size(), kDhtRetryNodes); ++i)
        ses->add_dht_node({dhtKnown[i].address().to_string(), dhtKnown[i].port()});   // numeric: no DNS
}

/// A session without nodes (DHT off, no network) leaves the saved ones and their stamp
void BtSession::Impl::saveDhtState()
{
    const QString path = QDir(settings.stateDir).filePath(kSessionFile);
    lt::session_params state = ses->session_state(lt::session_handle::save_dht_state);
    qint64 seen = dhtSeen;
    bool nodes = !state.dht_state.nodes.empty() || !state.dht_state.nodes6.empty();
    if (!nodes && !dhtKnown.empty()) {
        if (dhtSeen == 0)
            return;
        for (const lt::udp::endpoint& ep : dhtKnown)   // had some, then switched off
            (ep.address().is_v6() ? state.dht_state.nodes6 : state.dht_state.nodes).push_back(ep);
        nodes = true;
        // their own time: was this session's, old nodes looked fresh and never expired
        if (dhtKnownSeen != 0)
            seen = dhtKnownSeen;
    }
    lt::entry e = lt::write_session_params(state, lt::session_handle::save_dht_state);
    if (nodes)
        e[kDhtSeenKey] = seen != 0 ? seen : QDateTime::currentSecsSinceEpoch();
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), e);
    writeAtomic(path, out);
}

qint64 BtSession::Impl::rate(qint64 RateSample::*field, qint64 windowMs) const
{
    if (rateSamples.size() < 2)
        return 0;
    const RateSample& last = rateSamples.back();
    // the newest sample at least windowMs old, else the oldest
    const RateSample* first = &rateSamples.front();
    for (auto it = rateSamples.crbegin() + 1; it != rateSamples.crend(); ++it) {
        if (last.ms - it->ms >= windowMs) {
            first = &*it;
            break;
        }
    }
    const qint64 ms = last.ms - first->ms;
    return ms > 0 ? std::max<qint64>(0, last.*field - first->*field) * 1000 / ms : 0;
}

BtCounters* BtSession::Impl::counters()
{
    return theApp.statistics ? &theApp.statistics->btSession() : nullptr;
}

void BtSession::Impl::countSample(const RateSample* prev, const RateSample& now, qint64 peers) const
{
    BtCounters* c = counters();
    if (!c)
        return;
    const RateSample zero;
    const RateSample& p = prev ? *prev : zero;
    const auto delta = [&](qint64 RateSample::*field) {
        return static_cast<uint64>(std::max<qint64>(0, now.*field - p.*field));
    };
    const uint64 payloadDown = delta(&RateSample::recvPayload);
    const uint64 payloadUp = delta(&RateSample::sentPayload);
    c->payloadDownBytes += payloadDown;
    c->payloadUpBytes += payloadUp;
    c->wireDownBytes += delta(&RateSample::recv);
    c->wireUpBytes += delta(&RateSample::sent);
    c->failedBytes += delta(&RateSample::failed);
    c->redundantBytes += delta(&RateSample::redundant);
    raiseCounter(c->peakPeers, static_cast<uint64>(std::max<qint64>(0, peers)));
    if (!prev)
        return;   // no interval yet: no time, no rate
    const uint64 ms = static_cast<uint64>(std::max<qint64>(0, now.ms - p.ms));
    if (payloadDown > 0)
        c->downloadTimeMs += ms;
    if (payloadUp > 0)
        c->uploadTimeMs += ms;
    // over the demand() window: one 500 ms interval is too spiky for a record
    raiseCounter(c->maxDownRate, static_cast<uint64>(rate(&RateSample::recvPayload, kRateWindowMs)));
    raiseCounter(c->maxUpRate, static_cast<uint64>(rate(&RateSample::sentPayload, kRateWindowMs)));
}

void BtSession::locateCopyNext(const QString& id)
{
    const auto it = d->locating.find(id);
    if (it == d->locating.end())
        return;
    auto& l = it->second;
    const auto h = d->handle(id);
    const auto ti = d->torrentFile(id);
    const QBitArray have = havePieces(id);
    // the next pieces still missing, a batch in memory at a time
    constexpr qint64 kCopyBatch = 16 * 1024 * 1024;
    struct Job {
        int piece;
        int file;
        QString path;
    };
    std::vector<Job> jobs;
    qint64 bytes = 0;
    if (h.is_valid() && ti) {
        for (auto c = l.copies.begin(); c != l.copies.end() && bytes < kCopyBatch;) {
            auto& pieces = c->second.pieces;
            std::size_t k = 0;
            for (; k < pieces.size() && bytes < kCopyBatch; ++k) {
                const int p = pieces.at(k);
                if (p < have.size() && have.testBit(p))
                    continue;
                jobs.push_back({p, c->first, c->second.path});
                bytes += ti->piece_size(lt::piece_index_t(p));
            }
            pieces.erase(pieces.begin(), pieces.begin() + std::ptrdiff_t(k));
            c = pieces.empty() ? l.copies.erase(c) : std::next(c);
        }
    }
    if (jobs.empty()) {
        l.copies.clear();
        l.report.copied = int(l.copiedFiles.size());
        if (l.report.copied > 0)
            logInfo(QStringLiteral("BitTorrent: %1: proved pieces of %2 located file(s) copied into the download").arg(argStr(id), argStr(l.report.copied)));
        locateLink(id);
        return;
    }
    const quint64 run = l.run;
    const quint64 batch = ++l.copyBatch;
    const auto cancel = l.cancel;
    auto guard = d->alive;
    HashReads::pool()->start([guard, this, id, run, batch, cancel, ti, jobs = std::move(jobs)] {
        std::vector<std::tuple<int, int, std::vector<char>>> data;
        for (const auto& j : jobs) {
            if (cancel->load())
                return;
            auto piece = readLocatedPiece(*ti, j.piece, j.file, j.path);
            if (!piece.empty())
                data.emplace_back(j.piece, j.file, std::move(piece));
        }
        Impl::postToSession(guard, this, [id, run, batch, data = std::move(data)](BtSession* self) mutable {
            const auto it = self->d->locating.find(id);
            if (it == self->d->locating.end() || it->second.run != run || it->second.copyBatch != batch)
                return;
            const auto h = self->d->handle(id);
            if (!h.is_valid() || data.empty()) {
                self->locateCopyNext(id);
                return;
            }
            // libtorrent hashes each piece again before it writes it
            for (auto& [piece, file, pieceData] : data) {
                it->second.copyWait[piece] = file;
                h.add_piece(lt::piece_index_t(piece), std::move(pieceData));
            }
            // add_piece says nothing while checking, or for a piece a peer brought meanwhile
            constexpr int kCopyWaitMs = 60000;
            QPointer<BtSession> qself(self);
            QTimer::singleShot(kCopyWaitMs, self, [qself, id, run, batch] {
                if (!qself)
                    return;
                const auto w = qself->d->locating.find(id);
                if (w == qself->d->locating.end() || w->second.run != run || w->second.copyBatch != batch || w->second.copyWait.empty())
                    return;
                auto& l = w->second;
                const QBitArray have = qself->havePieces(id);
                std::erase_if(l.copyWait, [&](const auto& p) { return p.first < have.size() && have.testBit(p.first); });
                if (!l.copyWait.empty()) {
                    logWarning(QStringLiteral("BitTorrent: %1: pieces of located files not written; copy stopped").arg(id));
                    l.copyWait.clear();
                    l.copies.clear();
                }
                qself->locateCopyNext(id);
            });
        });
    });
}

void BtSession::locateLink(const QString& id)
{
    const auto it = d->locating.find(id);
    if (it == d->locating.end())
        return;
    auto& l = it->second;
    const auto handle = d->handle(id);
    if (l.links.empty() || !handle.is_valid()) {
        // nothing linked: no stop, no recheck
        l.wasPaused = true;
        d->finishLocate(id);
        return;
    }
    // stopped first: no write may land in a file while it changes place
    const auto flags = handle.flags();
    l.wasAuto = bool(flags & lt::torrent_flags::auto_managed);
    l.wasPaused = bool(flags & lt::torrent_flags::paused);
    l.stopped = true;
    handle.unset_flags(lt::torrent_flags::auto_managed);
    if (l.wasPaused) {
        d->linkLocated(id);
        return;
    }
    l.waitingPause = true;
    handle.pause();
    constexpr int kPauseWaitMs = 30000;
    const quint64 run = l.run;
    QPointer<BtSession> self(this);
    QTimer::singleShot(kPauseWaitMs, this, [self, id, run] {
        const auto w = self->d->locating.find(id);
        if (w == self->d->locating.end() || w->second.run != run || !w->second.waitingPause)
            return;
        logWarning(QStringLiteral("BitTorrent: %1 did not stop; files not linked").arg(id));
        w->second.report.failed += int(w->second.links.size());
        w->second.links.clear();
        self->d->finishLocate(id);
    });
}

void BtSession::noteUploadBan(const BtUploadBan& ban)
{
    QString reason;
    switch (ban.reason) {
    case BtUploadBan::Reason::None: return;
    case BtUploadBan::Reason::IpList: reason = QStringLiteral("in the IP filter"); break;
    case BtUploadBan::Reason::Client: reason = QStringLiteral("known leecher client (%1)").arg(ban.detail); break;
    case BtUploadBan::Reason::Behaviour: reason = ban.detail; break;
    }
    const QString id = d->resolveId(ban.hashes);
    logTorrentDebug([&]() -> QString {
        const auto row = torrent(id);
        return QStringLiteral("BitTorrent: no upload to %1 (%2), \"%3\": %4")
            .arg(ban.peer, ban.client, row ? row->name : id, reason);
    });
    emit uploadBanned(id, ban.peer, reason);
}

} // namespace eMule::bt
