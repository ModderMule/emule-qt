#pragma once

/// @file BtTypes.h
/// @brief What eMule::Bt hands out: plain Qt values, no libtorrent type (research doc §4).

#include <QByteArray>
#include <QDir>
#include <QList>
#include <QString>
#include <QStringList>

#include <array>
#include <optional>
#include <string>

namespace eMule::bt {

/// A folder as libtorrent wants it. Windows: libtorrent knows UNC only by leading backslashes;
/// Qt's "//nas/share" got a long-path prefix, became invalid, no write on a share worked.
[[nodiscard]] inline std::string toLtPath(const QString& dir)
{
    return QDir::toNativeSeparators(dir).toStdString();
}

/// When the behaviour check calls a peer a leecher (BtProgressLedger).
struct BtLeechLimits {
    /// smaller torrents are not checked, bytes
    qint64 minTorrentSize = 50'000'000;
    /// time a peer gets to report what it took
    qint64 graceMs = 30'000;
    /// how long its address gets no upload
    qint64 banMs = 24 * 3600 * 1000;
    /// peers of the local network too (tests)
    bool localPeers = false;
};

/// The session's settings, resolved by the daemon from Preferences.
struct BtSettings {
    quint16 listenPort = 6881;
    /// bind selection (bindAddress pref): listen and dial from these only; empty = all
    QStringList bindAddresses;
    /// the bound interface is gone: session paused, no socket at all
    bool networkBlocked = false;
    /// where new torrents are saved; never empty
    QString downloadDir;
    /// <config>/BT: session.dat and resume/
    QString stateDir;
    /// 0 = unlimited
    quint32 maxDownloadKb = 0;
    quint32 maxUploadKb = 0;
    bool dht = true;
    /// no tracker is asked; the torrents and their peers stay as they are
    bool holdTrackers = false;
    bool lsd = true;
    /// lsd also with bindAddresses set (LSD binds the wildcard regardless)
    bool lsdWhenBound = false;
    /// applied when the session starts
    bool pex = true;
    /// every tracker and tier; off = the first working tracker per tier
    bool announceToAll = false;
    /// 0 enabled (prefer), 1 forced, 2 disabled
    int encryption = 0;
    int maxActiveDownloads = 3;
    int maxActiveSeeds = 5;
    /// peer connections, session-wide and the default per torrent
    int maxConnections = 200;
    int maxConnectionsPerTorrent = 100;
    /// upload slots (unchoked peers), session-wide and per torrent; 0 = no limit
    int maxUploads = 20;
    int maxUploadsPerTorrent = 4;
    /// who keeps an upload slot while seeding: 0 round robin, 1 fastest upload, 2 anti-leech (#330)
    int seedChokingAlgorithm = 1;
    /// TCP next to uTP: 0 prefer TCP, 1 peer proportional (throttles TCP)
    int mixedModeAlgorithm = 0;
    /// longest wait for trackers to answer "stopped" when the session ends; 0 = not told
    int stopTrackerTimeoutSecs = 2;
    /// libtorrent's disk threads (aio_threads); 0 = its default. For tests.
    int diskThreads = 0;
    /// resume data of changed torrents and running checks saved this often. For tests.
    int resumeSaveSecs = 300;
    /// stop seeding at this ratio, percent; 0 = no limit
    int seedRatioPercent = 100;
    /// stop seeding after this long; 0 = no limit
    int seedTimeLimitMinutes = 0;
    /// stop seeding once the swarm has this many other seeds (tracker scrape); 0 = no limit
    int seedMinSeeds = 0;
    /// SOCKS5: the DHT's start servers are looked up (system DNS, around the proxy) only with no
    /// saved nodes or with ones older than this; 0 = at each start
    int dhtNodesMaxAgeDays = 30;
    /// set by BtSession: that lookup is due
    bool dhtLookup = true;
    /// "eMuleQt/0.6.26", and its numbers for the peer ID
    QString userAgent;
    int versionMajor = 0;
    int versionMinor = 0;
    int versionRevision = 0;

    // -- Proxy (the Proxy page, report 34) --
    /// kind of proxy; None = direct
    enum class ProxyKind : quint8 { None, Socks4, Socks5, Http };
    ProxyKind proxyKind = ProxyKind::None;
    QString proxyHost;
    quint16 proxyPort = 0;
    /// empty = no authentication
    QString proxyUser;
    QString proxyPassword;

    // -- I2P (libtorrent's SAM client) --
    /// I2P is on (a router mode is picked); torrents follow the I2P policy
    bool i2pEnabled = false;
    /// SAM bridge; port 0 = not (yet) reachable, no SAM session
    QString i2pSamHost;
    quint16 i2pSamPort = 0;
    /// I2P torrents may use clearnet peers too (allow_i2p_mixed)
    bool i2pMixed = false;
    /// new torrents are I2P only
    bool i2pOnlyNew = false;
    /// new torrents stop once their file list is known, to pick files first
    bool stopAfterMetadata = false;
    int i2pTunnelLength = 3;
    int i2pTunnelQuantity = 3;
    /// added to I2P torrents, and to all torrents while mixed
    QStringList i2pTrackers;
    /// added to new public torrents (not private, not I2P); magnets at metadata (#302)
    QStringList defaultTrackers;

    /// Torrent Verbose + btPeerConnectLog: peer connect failures and disconnects in the log
    bool peerConnectLog = false;
    /// "Download preview parts first": the first and last pieces of each wanted file
    /// that needs its tail to play (video, archives, ...) at top priority
    bool previewPiecesFirst = false;

    // -- Anti-leech (BtUploadGuard): no upload to a hit, the connection stays --
    /// compare what a peer took with the progress it reports
    bool antiLeech = false;
    /// known leecher clients by peer ID and client name
    bool banLeecherClients = false;
    /// none of it, the IP list included, for private tracker torrents (ALT)
    bool antiLeechSkipPrivate = true;
    BtLeechLimits leechLimits;

    /// A SAM bridge to use now: I2P on and the router reachable.
    [[nodiscard]] bool hasSam() const { return i2pEnabled && i2pSamPort != 0 && !i2pSamHost.isEmpty(); }
};

/// What a Locate Files run did (BtSession::locateFiles).
struct BtLocateReport {
    int files = 0;        ///< files looked at
    int candidates = 0;   ///< of a wanted size
    int hashed = 0;       ///< candidates hashed
    int linked = 0;       ///< torrent files now pointing at a found file
    int partial = 0;      ///< found by size, nothing proved: left alone
    int copied = 0;       ///< not proved whole: its proved pieces copied into the download
    int failed = 0;       ///< proved, but the link failed
};

/// One file of a torrent as a player reads it (BtSession::streamFrom).
struct BtStreamSpan {
    QString path;   ///< on disk
    QString name;
    qint64 size = 0;
    /// end of the bytes on disk from the asked offset on; == offset: none
    qint64 availableEnd = 0;
    bool complete = false;
    /// incomplete and priority 0: nothing more of it comes (its bytes are in libtorrent's
    /// part file, not at path)
    bool skipped = false;
    /// a piece of it is on disk, so its path must exist
    bool hasBytes = false;
};

/// One file of a torrent as the archive preview reads it (BtSession::filePreview).
struct BtFilePreview {
    int index = -1;
    QString path;   ///< on disk
    QString name;
    qint64 size = 0;
    QList<std::pair<qint64, qint64>> gaps;   ///< not on disk, inclusive ends
    bool complete = false;
    bool skipped = false;   ///< as BtStreamSpan::skipped
};

/// State of a torrent as the GUI shows it. Values are IPC: append only.
enum class BtState : quint8 {
    Queued = 0,
    CheckingFiles = 1,
    DownloadingMetadata = 2,
    Downloading = 3,
    Finished = 4,
    Seeding = 5,
    CheckingResume = 6,
    Paused = 7,
    Error = 8,
    Moving = 9,
};

struct BtTorrentRow {
    /// "bt:v1:<40 hex>" or "bt:v2:<64 hex>", upper case (BtIds)
    QString id;
    QString name;
    QString savePath;
    BtState state = BtState::Queued;
    /// wanted bytes and those done
    qint64 size = 0;
    qint64 done = 0;
    /// 0..1
    double progress = 0;
    qint64 rateDown = 0;
    qint64 rateUp = 0;
    int peers = 0;
    int seeds = 0;
    /// from the trackers' scrape: -1 = unknown
    int peersTotal = -1;
    int seedsTotal = -1;
    qint64 downloaded = 0;
    qint64 uploaded = 0;
    /// uploaded since this core started (BtSession baseline), not libtorrent's per-resume counter
    qint64 sessionUploaded = 0;
    /// bytes of pieces that failed their hash, and were fetched again
    qint64 failedBytes = 0;
    QString error;
    /// lower-case hex; empty when the torrent has none of that version
    QString hashV1;
    QString hashV2;
    bool paused = false;
    bool hasMetadata = false;
    bool isPrivate = false;
    qint64 addedAt = 0;      ///< Unix seconds
    qint64 completedAt = 0;  ///< Unix seconds, 0 = not yet
    qint64 seedingSeconds = 0;
    qint64 finishedSeconds = 0;   // all wanted files done, partial torrents too
    bool wantedDone = false;      // every wanted piece here; true while paused too
    int queuePosition = -1;
    /// part map: up to 256 buckets, each 0..255 = share of its pieces done
    QByteArray pieceMap;
    /// per bucket of pieceMap: 1 = (most of) its missing pieces are with no connected peer.
    /// Empty: none lack, or unknown
    QByteArray lackMap;
    int pieces = 0;
    int pieceLength = 0;
    int numFiles = 0;
    /// seconds left, -1 = unknown
    qint64 eta = -1;
    /// from the .torrent; empty / 0 when absent or no metadata yet
    QString comment;
    QString creator;
    qint64 createdAt = 0;    ///< Unix seconds
    /// last payload up or down, Unix seconds; 0 = never
    qint64 lastActivity = 0;
    /// time spent active (downloading or seeding)
    qint64 activeSeconds = 0;
    /// verified bytes of the whole torrent, wanted or not
    qint64 haveBytes = 0;
    /// the whole torrent, wanted or not
    qint64 totalSize = 0;
    /// copies in the swarm, from the connected peers (distributed_copies); -1 = unknown
    double availability = -1;
    /// I2P torrent (torrent_flags::i2p_torrent): I2P peers only unless mixed
    bool i2p = false;
    /// BtI2pMode the torrent runs in (Networks column, #261); set by BtSession::torrents()/torrent()
    int i2pMode = 0;
    /// share 0..1 of a running move (moveStorage) done; -1 = no move or not measured yet
    double moveProgress = -1;
    /// download category (Preferences::categories() index), 0 = none; set by BtSession::torrents()/torrent()
    int category = 0;
    /// announce URL of the tracker that answered last, else the first one; empty: none (Tracker column)
    QString tracker;
};

/// Every wanted byte is there (seeding, finished, or all done).
[[nodiscard]] inline bool isComplete(const BtTorrentRow& t)
{
    return t.state == BtState::Seeding || t.state == BtState::Finished
           || (t.hasMetadata && t.size > 0 && t.done >= t.size);
}

struct BtFileRow {
    int index = 0;
    /// relative to the save path, '/' separated
    QString path;
    qint64 size = 0;
    qint64 done = 0;
    /// libtorrent priority 0 (skip) .. 7 (top)
    int priority = 4;
    bool pad = false;
    /// share of the file's pieces some connected peer has, 0..1 (qBittorrent's
    /// Availability); -1 = N/A (libtorrent sends no piece counts while seeding)
    double availability = -1.0;
    /// some piece missing here is with no connected peer
    bool lacking = false;
    /// BtTorrentRow::pieceMap / lackMap of the file's own pieces: BtSession::filesWithPieces()
    /// only, for unfinished files
    QByteArray pieceMap;
    QByteArray lackMap;
};

/// A torrent of the last run, read from its resume data without a session (BT off)
struct BtSavedTorrent {
    BtTorrentRow row;    ///< id, name, savePath, isPrivate, i2p, progress, sizes; state Paused
    QList<BtFileRow> files;   ///< done = size when every piece of the file is there, else 0
};

struct BtPeerRow {
    QString address;  ///< "ip:port", or "<52 chars>.b32.i2p" for an I2P peer
    QString client;
    double progress = 0;
    qint64 rateDown = 0;
    qint64 rateUp = 0;
    qint64 downloaded = 0;
    qint64 uploaded = 0;
    bool seed = false;
    bool encrypted = false;
    bool utp = false;
    /// "tracker", "dht", "pex", "lsd", "resume", "incoming"
    QString source;
    /// status letters as in Transmission: T O D d U u K ? E h H X I, and P = over I2P
    QString flags;
    bool i2p = false;
    /// pieces the peer has, one bit per piece, LSB first; empty: no bitfield yet
    QByteArray have;
};

struct BtTrackerRow {
    QString url;
    int tier = 0;
    bool working = false;
    QString message;
    int seeds = -1;
    int peers = -1;
    /// completed downloads from the scrape; -1 = unknown
    int downloaded = -1;
    /// seconds until the next announce; -1 = none scheduled
    qint64 nextAnnounce = -1;
    /// announcing now
    bool updating = false;
    /// failed announces in a row
    int fails = 0;
    bool hasError = false;
};

/// How a per-torrent seed limit applies. Values are IPC: append only.
enum class BtLimitMode : quint8 {
    Global = 0,     ///< the BitTorrent options
    Unlimited = 1,
    Custom = 2,
};

/// Peers a torrent takes. Values are IPC: append only.
enum class BtI2pMode : quint8 {
    Direct = 0,    ///< no I2P trackers, I2P peers dropped
    I2pOnly = 1,   ///< I2P peers only; while the session mixes: no clearnet trackers, web seeds, DHT, ut_pex, LSD
    Mixed = 2,     ///< I2P trackers on a normal torrent: both kinds
};

/// Per-torrent options. Speeds and peers live in libtorrent's resume data, the seed
/// limits in BT/torrent-options.json, the I2P mode in the flag and trackers (strict I2P
/// only: BT/i2p-only.json).
struct BtTorrentOptions {
    /// KiB/s, 0 = no own limit
    int downloadLimitKb = 0;
    int uploadLimitKb = 0;
    /// 0 = the session default
    int maxPeers = 0;
    /// upload slots; 0 = the session default (#324)
    int maxUploads = 0;
    BtLimitMode ratioMode = BtLimitMode::Global;
    int ratioPercent = 100;
    BtLimitMode seedTimeMode = BtLimitMode::Global;
    int seedTimeMinutes = 0;
    BtLimitMode minSeedsMode = BtLimitMode::Global;
    int minSeeds = 0;
    /// nullopt = leave as is (a client that does not know the key)
    std::optional<BtI2pMode> i2pMode;

    bool operator==(const BtTorrentOptions&) const = default;
};

/// Outcome of an add. Values are IPC: append only.
enum class BtAddOutcome : quint8 {
    Added = 0,
    Duplicate = 1,
    Invalid = 2,
    NotRunning = 3,
    Failed = 4,
};

/// A .torrent read without adding it (search result Details).
struct BtTorrentPreview {
    QString id;        ///< BtIds id, as it would be once added
    QString name;
    QString hashV1;    ///< hex, empty for v2-only
    QString hashV2;    ///< hex, empty for v1-only
    qint64 totalSize = 0;
    int pieceLength = 0;
    int pieces = 0;
    bool isPrivate = false;
    QString comment;
    QString creator;
    qint64 createdAt = 0;   ///< unix seconds, 0 = unknown
    /// done and priority unset
    QList<BtFileRow> files;
    /// url and tier only
    QList<BtTrackerRow> trackers;
    QList<QString> webSeeds;
};

struct BtAddResult {
    BtAddOutcome outcome = BtAddOutcome::Failed;
    QString id;
    /// English, for the log; the GUI maps the outcome
    QString message;
};

/// A blocked IPv4 range from the app's IP filter, both ends included, host byte order.
struct BtIpRange4 {
    quint32 first = 0;
    quint32 last = 0;
};

/// A blocked IPv6 range, both ends included, network byte order.
struct BtIpRange6 {
    std::array<quint8, 16> first{};
    std::array<quint8, 16> last{};
};

/// What the engine asks of the shared lines (daemon's BandwidthCoordinator).
/// Rates are wire bytes, protocol included, as Usenet counts them.
struct BtDemand {
    /// a torrent downloading or fetching metadata
    bool downActive = false;
    /// a torrent with peers connected that may upload to them
    bool upActive = false;
    qint64 downRate = 0;        ///< bytes/s over ~2 s
    qint64 downRecent = 0;      ///< over ~0.5 s
    qint64 upRate = 0;
    qint64 upRecent = 0;
};

/// One open listen socket; UDP carries uTP and DHT.
struct BtListenEndpoint {
    QString address;
    quint16 port = 0;
    bool tcp = false;

    bool operator==(const BtListenEndpoint&) const = default;
};

struct BtStatus {
    bool running = false;
    /// TCP; one of them when it differs per address (BtSession::listenSockets)
    quint16 listenPort = 0;
    bool listening = false;
    int dhtNodes = 0;
    /// dhtNodes split by listen socket family
    int dhtNodesV4 = 0;
    int dhtNodesV6 = 0;
    int torrents = 0;
    qint64 rateDown = 0;
    qint64 rateUp = 0;
    /// I2P: on in the settings, SAM bridge set, and the last SAM error (empty = none)
    bool i2pEnabled = false;
    bool i2pSam = false;
    QString i2pError;
    /// SAM bridge in use and the tunnel shape (applied settings)
    QString i2pSamHost;
    quint16 i2pSamPort = 0;
    bool i2pMixed = false;
    int i2pTunnelLength = 0;
    int i2pTunnelQuantity = 0;
    /// I2P torrents and their connected peers
    int i2pTorrents = 0;
    int i2pPeers = 0;
    /// last external address libtorrent voted for (external_ip_alert); empty = none yet
    QString externalIPv4;
    QString externalIPv6;
};

} // namespace eMule::bt
