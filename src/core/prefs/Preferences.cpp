#include "pch.h"
/// @file Preferences.cpp
/// @brief Central preferences with YAML persistence — implementation.

#include "prefs/Preferences.h"
#include "net/SmtpClient.h"
#include "utils/AtomicFile.h"
#include "utils/OtherFunctions.h"
#include "utils/OwnerOnly.h"
#include "utils/PathUtils.h"

#include "app/AppConfig.h"
#include "client/BuddyRelayBudget.h"
#include "crypto/AesCbc.h"
#include "crypto/SecretCompare.h"
#include "net/DohResolver.h"
#include "net/EMSocket.h"
#include "net/ListenConflict.h"
#include "net/OwnAddress.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/CompletionCommand.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"

#include "specialdlp.h"

#include <QCborArray>
#include <QCborMap>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QTcpServer>
#include <QUdpSocket>
#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>

#include <yaml-cpp/yaml.h>

#include <expected>


namespace eMule {

namespace {

/// Bumped whenever load() gains a one-time migration; see the migration block at the end
/// of load().  Stored as `startVersion` in the YAML.
///   1 — video player resolved on first run
///   2 — ipFilterLevel raised off the legacy 100, which filtered nothing
///   3 — BitTorrent switched on: builds before it never compiled BT in, so a stored
///       `enabled: false` was only the old default
///   4 — incoming shared with its subfolders (torrents, Usenet, hoster packages; #124)
///   5 — MFC default nick (emule-project.net URL) replaced by ours
///   6 — NZB search file row downloads that file only
///   7 — hoster downloads at once: old default 2 raised to 8 (JD's default)
///   8 — ed3k LAN peers outside the speed limits: old default off
///   9 — ed3k credits: the public ledger and our chain node, where none was set
constexpr uint32 kCurrentPrefsVersion = 9;

/// See Preferences::usenetSubjectPatternsRevision().
///
/// Process-scope and never reset: load() replaces the whole Data object (and
/// does it again in its catch), so a member would go back to 0 and a cache
/// holding 0 would look fresh while its rules were stale. Starts at 1 so a
/// zero-initialised cache is always stale on first use.
std::atomic<quint64> g_subjectPatternRevision{1};

/// Bumps that revision on the way out of load(), whichever way load() leaves —
/// the first-run path, the success path and the catch all replace Data, so all
/// three have to invalidate. Declared *after* the write locker so it runs while
/// the lock is still held: a reader that gets in afterwards sees the new data
/// and the new number together.
struct SubjectRevisionBump {
    ~SubjectRevisionBump() { ++g_subjectPatternRevision; }
};

/// Normalise, drop the unusable, collapse duplicates, and enforce the cap.
///
/// Shared by the setter and the YAML loader: a hand-edited file is exactly as
/// capable of naming one server twice, or nine of them, as a stream of
/// configuration links is, and the rest of the code is written as though neither
/// can happen.
[[nodiscard]] QList<HttpCacheServerConfig>
sanitizeHttpCacheServers(const QList<HttpCacheServerConfig>& servers)
{
    QList<HttpCacheServerConfig> clean;

    for (const auto& server : servers) {
        HttpCacheServerConfig entry = server;
        entry.baseUrl = Preferences::normalizeHttpCacheBaseUrl(entry.baseUrl);
        entry.apiKey = entry.apiKey.trimmed();
        if (entry.baseUrl.isEmpty())
            continue;

        const auto duplicate = std::ranges::find_if(clean, [&entry](const auto& seen) {
            return seen.baseUrl == entry.baseUrl;
        });
        if (duplicate != clean.end())
            continue;

        clean.append(entry);
        if (clean.size() >= Preferences::kMaxHttpCacheServers)
            break;
    }

    return clean;
}

/// The website whose API playground may call the REST API (corsAllowedOrigins entry)
constexpr QLatin1StringView kWebsiteOrigin{"https://emule-qt.org"};

/// Case and a trailing slash do not count, as in WebServer::addCorsHeaders()
[[nodiscard]] bool isWebsiteOrigin(const QString& origin)
{
    QStringView o = QStringView(origin).trimmed();
    while (o.endsWith(u'/'))
        o.chop(1);
    return o.compare(kWebsiteOrigin, Qt::CaseInsensitive) == 0;
}

/// The origin list with the website on or off it; other entries stay
[[nodiscard]] QStringList withWebsiteOrigin(QStringList origins, bool allowed)
{
    if (!allowed)
        origins.removeIf(isWebsiteOrigin);
    else if (std::ranges::none_of(origins, isWebsiteOrigin))
        origins.append(QString(kWebsiteOrigin));
    return origins;
}

/// Do these two strings name the same directory? MFC's EqualPaths.
///
/// Compares resolved paths, not text: a category incoming dir and the global
/// one are the same folder whether or not one of them carries a trailing
/// separator or a "..". An empty string matches nothing, so an unset category
/// path never collides with a real directory.
[[nodiscard]] bool sameDirText(const QString& a, const QString& b)
{
    if (a.isEmpty() || b.isEmpty())
        return false;
    return QDir::cleanPath(QDir(a).absolutePath())
               .compare(QDir::cleanPath(QDir(b).absolutePath()), Qt::CaseInsensitive)
           == 0;
}

/// Trimmed @p value, or @p fallback when that leaves nothing.
QString urlOrDefault(const QString& value, QLatin1StringView fallback)
{
    const QString trimmed = value.trimmed();
    return trimmed.isEmpty() ? QString(fallback) : trimmed;
}

/// @p values trimmed, empty and duplicate ones dropped; @p fallback when nothing is left.
QStringList urlListOrDefault(const QStringList& values, const QStringList& fallback)
{
    QStringList out;
    for (const QString& v : values)
        if (const QString t = v.trimmed(); !t.isEmpty() && !out.contains(t))
            out << t;
    return out.isEmpty() ? fallback : out;
}

/// The YAML map in @p path, its bytes in @p raw; else what is wrong with the file.
/// AtomicFile does not sync: after a crash or power loss the rename can be on disk without
/// the data (an empty or zero-filled file). Via QFile: YAML::LoadFile opens the ANSI code
/// page path on Windows.
std::expected<YAML::Node, QString> readIntactYaml(const QString& path, QByteArray* raw = nullptr)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return std::unexpected(QStringLiteral("not readable (%1)").arg(f.errorString()));
    QByteArray bytes = f.readAll();
    if (bytes.trimmed().isEmpty())
        return std::unexpected(QStringLiteral("empty"));
    if (bytes.contains('\0'))
        return std::unexpected(QStringLiteral("zero bytes in it"));
    try {
        YAML::Node root = YAML::Load(bytes.toStdString());
        if (!root.IsMap())
            return std::unexpected(QStringLiteral("no settings map"));
        if (raw)
            *raw = std::move(bytes);
        return root;
    } catch (const YAML::Exception& ex) {
        return std::unexpected(QString::fromStdString(ex.what()));
    }
}

/// The last preferences file that loaded: what load() falls back to.
QString prefsBackupPath(const QString& filePath)
{
    return filePath + QStringLiteral(".bak");
}

/// Account secrets in it (key alongside): only the user reads it. A rename puts the
/// temporary file's access in place (Windows: the folder's inherited ACL), so after
/// every write.
void keepPrivate(const QString& path)
{
    QString error;
    if (QFile::exists(path) && !makeOwnerOnly(path, &error))
        logWarning(QStringLiteral("Preferences: %1").arg(error));
}

/// BackgroundFileWriter job for a preferences copy: written, then owner-only.
bool savePrivate(const QString& path, const QByteArray& data)
{
    if (!BackgroundFileWriter::saveFile(path, data))
        return false;
    keepPrivate(path);
    return true;
}


/// A port; @p fallback for what is none (a plain cast would wrap 70000 to 4464)
uint16 yamlPort(const YAML::Node& n, uint16 fallback)
{
    const int v = n.as<int>(fallback);
    return v >= 0 && v <= 65535 ? static_cast<uint16>(v) : fallback;
}

/// A count held to 16 bits before it is narrowed; validate() does the rest
uint16 yamlCount(const YAML::Node& n, uint16 fallback)
{
    return static_cast<uint16>(std::clamp(n.as<int>(fallback), 0, 65535));
}

QStringList yamlStrings(const YAML::Node& n, const QStringList& fallback)
{
    if (!n || !n.IsSequence())
        return fallback;
    QStringList out;
    for (const auto& v : n)
        if (const QString t = QString::fromStdString(v.as<std::string>("")).trimmed(); !t.isEmpty() && !out.contains(t))
            out.append(t);
    return out;
}

/// `ed3k: hoster: upload:` (docs/hoster-upload.local.md §6.7)
void readHosterUpload(const YAML::Node& up, Ed3kHosterUploadPrefs& u)
{
    const auto num = [&up](const char* key, int cur, int lo, int hi) { return std::clamp(up[key].as<int>(cur), lo, hi); };
    const auto text = [&up](const char* key, const QString& cur) { return QString::fromStdString(up[key].as<std::string>(cur.toStdString())); };
    u.enabled = up["enabled"].as<bool>(u.enabled);
    u.partSize = num("partSize", u.partSize, Ed3kHosterUploadPrefs::kPartSizeMin, Ed3kHosterUploadPrefs::kPartSizeMax);
    u.mode = num("mode", u.mode, 0, 1);
    u.archiver = num("archiver", u.archiver, 0, 1);
    u.archiverCommand = text("archiverCommand", u.archiverCommand).trimmed();
    u.password = text("password", u.password);
    u.hosts = yamlStrings(up["hosts"], u.hosts);
    u.copies = num("copies", u.copies, 1, 8);
    u.maxParallel = num("maxParallel", u.maxParallel, 1, 8);
    u.maxRate = num("maxRate", u.maxRate, 0, 1 << 22);
    u.rateShare = num("rateShare", u.rateShare, 1, 100);
    u.dayCapGB = num("dayCapGB", u.dayCapGB, 0, 1 << 20);
    u.keepVolumes = up["keepVolumes"].as<bool>(u.keepVolumes);
    u.reupload = up["reupload"].as<bool>(u.reupload);
    u.withdraw = up["withdraw"].as<bool>(u.withdraw);
    u.direct = up["direct"].as<bool>(u.direct);
    u.plainHttp = up["plainHttp"].as<bool>(u.plainHttp);
    u.autoUpload = up["auto"].as<bool>(u.autoUpload);
    u.autoChosen = up["autoChosen"].as<bool>(u.autoChosen);
    u.autoCategories = yamlStrings(up["autoCategories"], u.autoCategories);
    u.autoPopular = up["autoPopular"].as<bool>(u.autoPopular);
    u.autoMinRequests = num("autoMinRequests", u.autoMinRequests, 1, 1 << 20);
    u.autoDays = num("autoDays", u.autoDays, 1, 90);
    u.autoMaxSources = num("autoMaxSources", u.autoMaxSources, 0, 1 << 16);
    u.autoMinSizeMB = num("autoMinSizeMB", u.autoMinSizeMB, 0, 1 << 22);
    u.autoMaxSizeGB = num("autoMaxSizeGB", u.autoMaxSizeGB, 0, 1 << 14);
    u.autoMinAgeHours = num("autoMinAgeHours", u.autoMinAgeHours, 0, 24 * 365);
    u.autoExclude = text("autoExclude", u.autoExclude).trimmed();
    u.autoMaxJobs = num("autoMaxJobs", u.autoMaxJobs, 1, 1000);
}

void writeHosterUpload(YAML::Emitter& out, const Ed3kHosterUploadPrefs& u)
{
    const auto strings = [&out](const char* key, const QStringList& list) {
        out << YAML::Key << key << YAML::Value << YAML::BeginSeq;
        for (const QString& t : list)
            out << t.toStdString();
        out << YAML::EndSeq;
    };
    out << YAML::Key << "upload" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << u.enabled;
    out << YAML::Key << "partSize" << YAML::Value << u.partSize;
    out << YAML::Key << "mode" << YAML::Value << u.mode;
    out << YAML::Key << "archiver" << YAML::Value << u.archiver;
    out << YAML::Key << "archiverCommand" << YAML::Value << u.archiverCommand.toStdString();
    out << YAML::Key << "password" << YAML::Value << u.password.toStdString();
    strings("hosts", u.hosts);
    out << YAML::Key << "copies" << YAML::Value << u.copies;
    out << YAML::Key << "maxParallel" << YAML::Value << u.maxParallel;
    out << YAML::Key << "maxRate" << YAML::Value << u.maxRate;
    out << YAML::Key << "rateShare" << YAML::Value << u.rateShare;
    out << YAML::Key << "dayCapGB" << YAML::Value << u.dayCapGB;
    out << YAML::Key << "keepVolumes" << YAML::Value << u.keepVolumes;
    out << YAML::Key << "reupload" << YAML::Value << u.reupload;
    out << YAML::Key << "withdraw" << YAML::Value << u.withdraw;
    out << YAML::Key << "direct" << YAML::Value << u.direct;
    out << YAML::Key << "plainHttp" << YAML::Value << u.plainHttp;
    out << YAML::Key << "auto" << YAML::Value << u.autoUpload;
    out << YAML::Key << "autoChosen" << YAML::Value << u.autoChosen;
    strings("autoCategories", u.autoCategories);
    out << YAML::Key << "autoPopular" << YAML::Value << u.autoPopular;
    out << YAML::Key << "autoMinRequests" << YAML::Value << u.autoMinRequests;
    out << YAML::Key << "autoDays" << YAML::Value << u.autoDays;
    out << YAML::Key << "autoMaxSources" << YAML::Value << u.autoMaxSources;
    out << YAML::Key << "autoMinSizeMB" << YAML::Value << u.autoMinSizeMB;
    out << YAML::Key << "autoMaxSizeGB" << YAML::Value << u.autoMaxSizeGB;
    out << YAML::Key << "autoMinAgeHours" << YAML::Value << u.autoMinAgeHours;
    out << YAML::Key << "autoExclude" << YAML::Value << u.autoExclude.toStdString();
    out << YAML::Key << "autoMaxJobs" << YAML::Value << u.autoMaxJobs;
    out << YAML::EndMap;
}

} // namespace

// The SMTP password is stored AES-256-CBC encrypted in the YAML; the cipher now
// lives in crypto/AesCbc.h, shared with HTTP Cache chunk encryption.

// ---------------------------------------------------------------------------
// Data struct — all settings with default values
// ---------------------------------------------------------------------------

struct Preferences::Data {
    // General
    QString nick = QString(kWebsiteUrl);
    std::array<uint8, 16> userHash{};
    bool autoConnect = true;            // MFC off; deliberate, 2026-10: a headless daemon has nobody to press Connect
    bool reconnect = true;
    bool filterLANIPs = true;
    bool skipFirewalledChecksInLanMode = false;

    // Server connection
    bool natTraversal = true;           // LowID<->LowID rendezvous (net/natt)
    bool natDialUnlistedServers = true; // foreign callback via a source's unlisted server
    bool safeServerConnect = true;      // Limit to 1 concurrent connection attempt. MFC off; deliberate, 2026-10: servers blacklist an IP that logs in too often
    bool autoConnectStaticOnly = false; // Only connect to static servers
    bool useServerPriorities = true;    // Sort servers by priority before connecting
    bool addServersFromServer = true;   // Request server list from connected server. MFC off; deliberate, 2026-10: a new install knows few servers
    bool useUserSortedServerList = false; // Honor the user's manual server order at auto-connect
    uint32 serverOfferBatchSecs = 30;   // s, YAML only
    uint32 serverKeepAliveTimeout = 0;  // Keep-alive interval (ms), 0 = disabled

    // Network
    uint16 port = 0;              // 0 = random
    uint16 udpPort = 0;
    bool randomizePortsAtStart = false;
    uint16 randomPortMin = 50000;
    uint16 randomPortMax = 60000;
    bool connectionChecker = false;
    QString connectionCheckerUrl;          // empty = Kad only
    uint32 connectionCheckInterval = 30;   // s, YAML only
    bool udpPortFromFile = false;   // not saved: a stored 0 means "UDP off"
    uint16 serverUDPPort = 65535; // 65535 = random, 0 = disabled
    uint16 maxConnections = 500;
    // eMule 2026 bandwidth: modern OS handles hundreds of half-open connections. MFC default: 9
    uint16 maxHalfConnections = 50;
    uint16 maxServedBuddies = 0;   // Kad: firewalled nodes we relay for, 0 = auto; MFC serves 1
    uint16 buddyPingMinutes = Preferences::kDefaultBuddyPingMinutes;
    QString bindAddress;
    QString publicIPv6Override;
    // How many distinct peers must independently report the same public IPv6 (via their
    // client-to-client CT_MOD_YOUR_IP), within the window below, before we adopt it as ours
    // — used only when no eNode-go server has observed our egress. YAML-only, no UI.
    uint32 ipv6PublicPeerConfirmThreshold = 3;
    uint32 ipv6PublicPeerConfirmWindowSecs = 300;
    // The same idea for IPv4, fed by the address servers reflect back in the trailing field
    // of OP_GLOBSERVSTATRES — used only when neither Kad nor an ED2K session knows our
    // address. Two rather than three: in that state the obfuscated stat ping is what carries
    // the reflection, so the pool of servers able to vote at all is small. The window is long
    // because a given server is re-asked at most every UDPSERVSTATREASKTIME (4.5 h), and one
    // stat ping goes out every 5 s, so a large list still takes tens of minutes to sweep.
    // YAML-only, no UI.
    uint32 ipv4PublicServerConfirmThreshold = 2;
    uint32 ipv4PublicServerConfirmWindowSecs = 3600;
    // Alternate freed upload slots between IPv4 and IPv6 peers when both are waiting,
    // so a small IPv6 population isn't permanently outbid on score alone.
    bool separateIPv6Queue = false;   // YAML only, no GUI
    // Use the OS-preferred temporary IPv6 source instead of pinning the stable address.
    bool ipv6UsePrivacyAddress = false;
    // Operator says our IPv6 is reachable inbound: advertise it to peers without proof.
    // Config file only (no UI); a server probe that finds it closed still wins.
    bool ipv6AssumeReachable = false;
    // Redial a dual-stack server over IPv6 when its IPv4 session gave a LowID. IPv4 is
    // always tried first: only an IPv4 session can hand out a HighID.
    bool serverPreferIPv6 = true;

    // Bandwidth (KB/s)
    uint32 maxUpload = kDefaultMaxUpload;
    uint32 maxDownload = kDefaultMaxDownload;
    uint32 minUpload = 1;
    // Alternative speed ("turtle"): while on, these limits replace the stored pair
    bool altSpeed = false;
    uint32 altSpeedUp = 10;
    uint32 altSpeedDown = 50;
    // The global limits hold these networks too; off = only their own limits
    bool globalLimitUsenet = true;
    bool globalLimitBt = true;
    bool globalLimitHoster = true;

    // Scheduler layer on top of the stored limits. Runtime only, never saved.
    ScheduledLimits scheduled;
    uint32 maxGraphUploadRate = kDefaultMaxGraphUploadRate;
    uint32 maxGraphDownloadRate = kDefaultMaxGraphDownloadRate;

    // Encryption
    bool cryptLayerSupported = true;
    bool cryptLayerRequested = true;
    bool cryptLayerRequired = false;
    bool cryptLayerRequiredStrict = false;  // MFC hidden .ini option; ignores even server test callbacks
    bool natTraversalStrictObfuscation = false;  // QUIC NAT-T: no plain fallback
    uint8 cryptTCPPaddingLength = 128;

    // Proxy
    int proxyType = 0;  // PROXYTYPE_NOPROXY
    QString proxyHost;
    uint16 proxyPort = 1080;
    bool proxyEnablePassword = false;
    QString proxyUser;
    QString proxyPassword;
    QString proxyDohUrl = defaultDohUrl();   // country-flag DNS behind a proxy; "" = off
    QStringList proxyDohUrls;                // user-added DoH endpoints

    // Directories
    QString incomingDir;
    QStringList tempDirs;
    QString configDir;
    QString fileCommentsFilePath;
    QStringList sharedDirs;
    QStringList sharedDirsRecursive;   // of sharedDirs: new subfolders are shared too
    QStringList sharedDirsExcluded;    // unshared below one of those

    // Download categories. Never empty: index 0 is the implicit "All" category,
    // seeded here so no caller has to cope with a category-less eMule. MFC gets
    // the same guarantee from LoadCats' `i <= Count` loop, which runs once even
    // for a missing Category.ini (srchybrid/Preferences.cpp:2467).
    QList<DownloadCategory> categories{DownloadCategory{.title = QStringLiteral("All")}};

    // UPnP
    bool enableUPnP = true;             // MFC off; deliberate, 2026-10: most users sit behind a NAT router
    bool closeUPnPOnExit = true;
    uint32 portMapProtocols = 7;   // PCP | NAT-PMP | UPnP
    uint32 portMapLeaseSecs = 3600;
    bool portMapIPv6 = true;
    int portMapMethod = 0;         // learned: PortMapMethod::None
    QString portMapSecret;         // learned: hex, minted on first use

    // Logging
    bool logToDiskCore = false;    // daemon writes emulecored[_Verbose|_Kad].log
    bool logToDiskGui = false;     // GUI writes emuleqt[_Verbose|_Kad].log
    uint32 maxLogFileSize = 1048576; // 1 MB
    bool verbose = true;                // MFC off; deliberate, 2026-10: the log is how a daemon without a window is diagnosed
    bool logPublicIP = false;
    bool logFakeCheckShared = false;
    bool kadVerboseLog = true;
    bool serverVerboseLog = false;  // Gated server TCP/UDP/search handshake logging
    bool btVerboseLog = false;      // Torrent Verbose tab: emule.torrent debug lines
    bool btPeerConnectLog = false;  // with btVerboseLog: peer connect failures
    bool usenetVerboseLog = false;  // emule.usenet debug lines
    bool sharedFilesVerboseLog = false; // emule.sharedv: hashing, duplicates
    bool ussVerboseLog = false;     // emule.uss: Upload SpeedSense trace and pings
    bool hosterVerboseLog = false;  // Hoster Verbose tab: emule.hoster debug lines
    bool ed3kVerboseLog = false;    // ed3k Verbose tab: emule.ed3k debug lines, packmule Verbose level
    uint32 maxLogLines = 5000;  // Max lines kept per log tab in the GUI
    uint32 stallSleepGapSecs = 20;  // YAML only: watchdog tick this late = system slept, no stall report; 0 = off
    bool logSourceExchange = false;
    bool logBannedClients = true;
    bool logRatingDescReceived = true;
    bool logSecureIdent = true;
    bool logFilteredIPs = true;
    bool logFileSaving = false;
    bool logA4AF = false;
    bool logUlDlEvents = true;
    bool logRawSocketPackets = false;
    bool logMemoryUsage = false;
    bool logWebServer = false;
    bool enableIpcLog = false;        // GUI-only: show IPC tab in LogWidget
    bool showUsenetLog = true;        // GUI-only: show Usenet tab in LogWidget
    bool startCoreWithConsole = false; // GUI-only: launch daemon in terminal window

    // Files
    uint16 maxSourcesPerFile = 400;
    bool useICH = true;
    bool autoSharedFilesPriority = true;
    bool transferFullChunks = true;
    bool previewPrio = false;
    bool downloadSeeking = false;
    bool previewSkipsGaps = true;
    bool startNextPausedFile = false;
    bool startNextPausedFileSameCat = false;
    bool startNextPausedFileOnlySameCat = false;
    bool rememberDownloadedFiles = true;
    bool rememberCancelledFiles = true;
    // Once per start: known.met / sharedfiles.dat records not seen this long go. YAML-only, 0 = keep all
    uint32 staleRecordDays = 365;
    bool upgradeSharedFiles = true;   // read old shared files again after an update that needs it. YAML-only
    QStringList ownVolumeFolders;   // own drive + polled (folder-mounted cloud drives). YAML-only
    bool autoRenameToMajorityName = false;
    bool watchSharedDirs = true;   // OS file watcher on shared folders
    int sharedDirsPollMinutes = 5;   // network shares the watcher cannot see; 0 = never
    bool seenFileIndex = true;   // remember files seen in search results (seenfiles.db)
    QStringList archivePasswords;        // tried on encrypted archives, all networks
    QStringList skippedShareExtensions = Preferences::defaultSkippedShareExtensions();
    bool archiveRecursiveExtract = true; // unpack archives found inside archives

    // Transfer
    // eMule 2026 bandwidth: larger buffer reduces disk flush frequency at high download speeds. MFC default: 4194304 (4 MB)
    uint32 fileBufferSize = 16777216;   // 16 MB
    uint32 fileBufferTimeLimit = 60;    // seconds

    // Extended (PPgTweaks)
    bool useCreditSystem = true;     // Reward uploaders
    bool banRepeatChunkRequests = true; // Ban peers re-requesting a part sent twice
    bool a4afSaveCpu = false;        // Skip A4AF swap checks
    bool autoArchivePreviewStart = true; // Auto-scan archive contents in file details
    QString ed2kHostname;            // Hostname (or IPv6 literal) for own eD2K links
    bool ed2kLinkAdvertiseIPv6 = true; // Add our public IPv6 as an s6= source hint
    bool showExtControls = false;    // Show advanced mode controls in context menus. MFC off
    int commitFiles = 1;             // 0=never, 1=on shutdown, 2=always
    int hashingDiskLoad = 80;        // % of the time hashing may keep a disk busy (10-100, 100 = no limit)
    int extractMetaData = 1;         // 0=never, 1=MediaInfo library
    uint32 queueSize = 5000;         // Upload queue size (2000-50000)
    uint32 uploadSlotTargetRate = 0; // KiB/s per upload slot (12+, slider 12-384/1024), 0 = automatic
    uint32 powerShareMode = 0;        // PowerShareMode of files without their own: off
    uint32 powerShareOnSources = 2;   // automatic: on at this many complete sources or fewer
    uint32 powerShareOffSources = 5;  // automatic: off at this many or more
    uint32 powerShareStopCopies = 3;  // automatic: off after this many copies uploaded, 0 = never
    QString powerShareKeywords;       // automatic: only files with one of these in the name
    uint32 powerShareSlotPercent = 75; // most upload slots PowerShare takes while others wait
    bool completionCommandEnabled = false;   // Automation: run a program for a finished download
    QString completionCommand;
    uint32 completionCommandNetworks = CompletedDownload::AllNetworks;
    bool uploadUnderfillSlots = false; // open extra slots (up to 2x) while the upload limit is not reached; off on purpose

    // Upload SpeedSense (USS)
    bool dynUpEnabled = false;
    int dynUpPingTolerance = 500;        // % of lowest ping (min 100)
    int dynUpPingToleranceMs = 200;      // absolute tolerance in ms (min 1)
    bool dynUpUseMillisecondPingTolerance = false;
    int dynUpGoingUpDivider = 1000;      // speed increase slowness (min 1)
    int dynUpGoingDownDivider = 1000;    // speed decrease slowness (min 1)
    int dynUpNumberOfPings = 1;          // ring buffer size (min 1)

    bool allocFullFile = false;          // Pre-allocate disk space
#ifdef Q_OS_WIN
    // Windows-only Extended (PPgTweaks)
    bool sparsePartFiles = false;        // NTFS sparse file attribute
    bool resolveShellLinks = false;      // Follow .lnk files in shared dirs
    int multiUserSharing = 2;            // 0=per-user, 1=shared, 2=program-dir
#endif

    // Statistics (cumulative cross-session rates, KB/s)
    float connMaxDownRate = 0.0f;
    float connAvgDownRate = 0.0f;
    float connMaxAvgDownRate = 0.0f;
    float connAvgUpRate = 0.0f;
    float connMaxAvgUpRate = 0.0f;
    float connMaxUpRate = 0.0f;
    uint32 statsAverageMinutes = 5;  // averaging window for rate history
    uint32 graphsUpdateSec = 3;      // Graph sampling interval (0=disabled)
    uint32 statsUpdateSec = 5;       // Statistics tree update interval (0=disabled)
    bool fillGraphs = false;         // Draw filled graphs
    uint32 statsConnectionsMax = 100;   // Connections graph Y-axis scale
    uint32 statsConnectionsRatio = 3;   // Active connections ratio (1,2,3,4,5,10,20)
    uint32 statsSaveInterval = 60;      // Seconds between cumulative flushes (0=shutdown only)
    uint64 statsLastReset = 0;          // Wall clock of the last statistics reset (0=never)

    // Cumulative Statistics
    uint64 cumTotalUploaded = 0;
    uint64 cumTotalDownloaded = 0;
    uint64 cumTotalUploadedToFriend = 0;

    uint32 cumUpSuccessfulSessions = 0;
    uint32 cumUpFailedSessions = 0;
    uint32 cumUpAvgTime = 0;

    uint32 cumDownSuccessfulSessions = 0;
    uint32 cumDownFailedSessions = 0;
    uint32 cumDownCompletedFiles = 0;
    uint32 cumDownAvgTime = 0;

    uint64 cumUpOverheadTotal = 0;
    uint64 cumUpOverheadTotalPackets = 0;
    uint64 cumUpOverheadFileReq = 0;
    uint64 cumUpOverheadFileReqPackets = 0;
    uint64 cumUpOverheadSrcExch = 0;
    uint64 cumUpOverheadSrcExchPackets = 0;
    uint64 cumUpOverheadServer = 0;
    uint64 cumUpOverheadServerPackets = 0;
    uint64 cumUpOverheadKad = 0;
    uint64 cumUpOverheadKadPackets = 0;

    uint64 cumDownOverheadTotal = 0;
    uint64 cumDownOverheadTotalPackets = 0;
    uint64 cumDownOverheadFileReq = 0;
    uint64 cumDownOverheadFileReqPackets = 0;
    uint64 cumDownOverheadSrcExch = 0;
    uint64 cumDownOverheadSrcExchPackets = 0;
    uint64 cumDownOverheadServer = 0;
    uint64 cumDownOverheadServerPackets = 0;
    uint64 cumDownOverheadKad = 0;
    uint64 cumDownOverheadKadPackets = 0;

    uint32 cumConnPeak = 0;
    uint32 cumConnMaxLimitReached = 0;
    uint32 cumConnReconnects = 0;
    uint32 cumConnAvgConnections = 0;

    uint64 cumRunTime = 0;
    uint64 cumTransferTime = 0;
    uint64 cumUploadTime = 0;
    uint64 cumDownloadTime = 0;
    uint64 cumServerDuration = 0;

    uint64 cumCompressionGain = 0;
    uint64 cumCorruptionLoss = 0;
    uint32 cumIchPartsSaved = 0;

    // Per-client cumulative upload bytes
    uint64 cumUpEmule = 0;
    uint64 cumUpEDHybrid = 0;
    uint64 cumUpEDonkey = 0;
    uint64 cumUpAMule = 0;
    uint64 cumUpMLdonkey = 0;
    uint64 cumUpShareaza = 0;
    uint64 cumUpEMCompat = 0;
    uint64 cumUpEmuleQt = 0;

    // Per-client cumulative download bytes
    uint64 cumDownEmule = 0;
    uint64 cumDownEDHybrid = 0;
    uint64 cumDownEDonkey = 0;
    uint64 cumDownAMule = 0;
    uint64 cumDownMLdonkey = 0;
    uint64 cumDownShareaza = 0;
    uint64 cumDownEMCompat = 0;
    uint64 cumDownEmuleQt = 0;
    uint64 cumDownURL = 0;

    // Per-port cumulative bytes
    uint64 cumUpPort4662 = 0;
    uint64 cumUpPortOther = 0;
    uint64 cumDownPort4662 = 0;
    uint64 cumDownPortOther = 0;

    // Per-source cumulative upload bytes
    uint64 cumUpFromFile = 0;
    uint64 cumUpFromPartfile = 0;
    HttpCacheCounters cumHttpCache;
    UsenetCounters cumUsenet;
    IndexerCounters cumIndexer;
    KadCounters cumKad;
    NattCounters cumNatt;
    Ed2kRouteCounters cumEd2kRoute;
    BtCounters cumBt;
    HosterCounters cumHoster;
    Ed3kCounters cumEd3k;

    // Records
    uint32 recMaxWorkingServers = 0;
    uint32 recMaxUsersOnline = 0;
    uint32 recMaxFilesAvail = 0;
    uint64 recMaxSharedFiles = 0;
    uint64 recMaxSharedSize = 0;
    uint64 recMaxAvgFileSize = 0;
    uint64 recMaxLargestFile = 0;

    // Security
    // Threshold list entries are tested against, not the level assigned to a level-less
    // entry (that is IPFilter's kDefaultFilterLevel = 100).  MFC keeps the two apart and
    // ships 127 here (srchybrid/Preferences.cpp:2040); at 100 the test `level < 127`
    // would read `100 < 100` for every level-less entry and block nothing.
    uint32 ipFilterLevel = 127;  // lower = more restrictive
    bool ipFilterEnabled = true;  // off: eD2K ipfilter.dat not loaded
    bool useSafeKad = true;
    bool useFastKad = true;
    QString ipFilterUpdateUrl = Preferences::kDefaultIpFilterUpdateUrl;
    bool ipFilterAutoUpdate = false;
    int ipFilterUpdateDays = 1;
    qint64 ipFilterLastUpdate = 0;         // secs since epoch, last successful check
    QString appToken;
    QString bugReportApiKey;
    QString bugReportDomain;

    // IRC
    QString ircServer = QStringLiteral("irc.mindforge.org:6667");
    QString ircNick;
    bool ircEnableUTF8 = true;
    bool ircIgnorePingPong = false;      // MFC IRCIgnorePingPongMessages
    bool ircShowSmileys = true;          // MFC IRCEnableSmileys
    bool ircPlaySoundEvents = false;     // MFC IRCSoundEvents
    bool ircUsePerform = false;
    QString ircPerformString;
    bool ircConnectHelpChannel = true;
    bool ircLoadChannelList = true;
    bool ircAddTimestamp = true;
    bool ircIgnoreMiscInfoMessages = false;
    bool ircIgnoreJoinMessages = true;
    bool ircIgnorePartMessages = true;
    bool ircIgnoreQuitMessages = true;
    // eMule's CTCP extensions (MFC IRCAcceptLink, IRCAllowEmuleAddFriend, ...)
    bool ircAcceptLinks = true;
    bool ircAcceptLinksFriendsOnly = true;
    bool ircAllowEmuleAddFriend = true;
    bool ircIgnoreEmuleAddFriendMsgs = false;
    bool ircIgnoreEmuleSendLinkMsgs = false;
    bool ircUseChannelFilter = true;     // MFC IRCUseChannelFilter
    QString ircChannelFilter;

    // IPC Daemon
    bool ipcEnabled = true;
    uint16 ipcPort = 4712;
    QString ipcListenAddress = QStringLiteral("127.0.0.1");
    QString ipcDaemonPath;  // Empty = show dialog; "local" = connect to localhost
    int ipcRemotePollingMs = 1500;
    int ipcListenRecheckMinutes = 60;   // name listen value: re-resolve period, 0 = changes only
    bool ipcListenTemporaryIpv6 = false;   // name listen value: also bind privacy addresses
    QStringList ipcTokens;
    bool ipcTunnel = true;                 // paired phones over the ed3k tunnel
    bool ipcUPnP = false;                  // map the IPC port (opt-in: it opens the core to the Internet)
    QStringList ipcTunnelPeers;            // "<node id hex> <name>"

    // Web Server
    bool webServerEnabled = false;
    uint16 webServerPort = 4711;        // Classic eMule web server port
    QString webServerApiKey;
    QString webServerListenAddress;     // Empty = any
    bool webServerRestApiEnabled = false;
    bool webServerMcpEnabled = false;     // MCP endpoint (/mcp), own switch
    bool webServerMcpReadOnly = false;    // MCP: read-only tools only
    bool webServerGzipEnabled = true;
    QStringList webServerCorsAllowedOrigins;  // Empty = no CORS; "*" = any origin. YAML only
    bool webServerUPnP = false;
    QString webServerTemplatePath;
    int webServerSessionTimeout = 5;    // minutes
    bool webServerHttpsEnabled = false;
    QString webServerCertPath;
    QString webServerKeyPath;
    QString webServerAdminPassword;     // pbkdf2$… of the SHA-256 hex
    bool webServerAdminAllowHiLevFunc = false;
    bool webServerGuestEnabled = false;
    QString webServerGuestPassword;     // pbkdf2$… of the SHA-256 hex

    // Sonarr/Radarr bridge, Gluetun
    bool arrApiEnabled = false;
    QList<ArrInstance> arrInstances;
    int arrWantedPollMinutes = 60;      // 0 = no synthetic feed
    int arrSearchWaitSeconds = 30;
    bool gluetunEnabled = false;
    QString gluetunUrl = QStringLiteral("http://127.0.0.1:8000");
    QString gluetunApiKey;
    QString gluetunPortTarget = QStringLiteral("ed2k");   // ed2k | bt

    // Scheduler
    bool schedulerEnabled = false;

    // Kademlia
    bool kadEnabled = true;
    uint32 kadUDPKey = 0;  // 0 = generate random on first run
    QString nodesDatURL = Preferences::kDefaultNodesDatURL;  // URL for nodes.dat download
    // Cached Kad notes-search results (filenames/comments) shown on the File Details page.
    int kadFileNameExpiryDays = 30;   // drop cached entries older than this
    int kadFileNameMaxCount = 100;    // keep at most this many newest entries per file

    // Connection
    // eMule 2026 bandwidth: faster source finding on modern networks. MFC default: 20
    uint16 maxConsPerFive = 40;  // MAXCONPER5SEC — max connections per 5 seconds
    bool showOverhead = false;   // Show overhead bandwidth in status bar

    // Server management (extended)
    bool addServersFromClients = false; // Add a connecting peer's server; off in MFC (Preferences.cpp:2017)
    bool filterServerByIP = false;      // Apply IP filter to server addresses
    // Disable a server after N failed attempts (0 = never). MFC 1; deliberate, 2026-10: one failed
    // connect says little, and a wrongly disabled server is one the user has to find again.
    uint32 deadServerRetries = 20;
    bool removeDeadServers = true;      // remove a disabled server (MFC removes at the limit, #161)
    uint32 deadServerBlockDays = 7;     // removed ones stay out of the list this long; YAML-only, 0 = no block
    // A global UDP search stops asking eNode servers for catalogue rows (torrent, Usenet,
    // web, Kad) once this many servers have sent some; 0 asks every server. YAML-only, no UI.
    uint32 globalSearchCatalogueServers = 1;
    // Global UDP search stops asking servers once this many files are in; 0 = ask all (#92, #203)
    uint32 globalSearchMaxFiles = 2000;
    bool autoUpdateServerList = false;  // Auto-update server list from URL at startup
    QStringList serverListURLs = Preferences::defaultServerListURLs();  // server.met sources, tried in order
    bool smartLowIdCheck = true;        // Try another server if we get a LowID
    bool reachabilityWatch = false;     // #156: recheck LowID / Kad firewalled after 2, 10, 30, 60 min
    int64 lastHighIdAt = 0;             // epoch s of the last HighID / Kad open; gates the website port test
    bool manualServerHighPriority = false; // Set manually added servers to high priority

    // Network modes
    bool networkED2K = true;   // fresh install: every network on; a file without the key keeps it off
    bool disableEd2k = false;  // hard off: no eD2K server/Kad/peer traffic at all

    // Chat / Messages
    bool msgOnlyFriends = false;   // Only accept messages from friends
    // Only accept messages from secure-identified clients. Not MFC's option of this
    // name ("has a user name", on by default): stricter, hence off. Deliberate, 2026-10 (C87).
    bool msgSecure = false;
    bool useChatCaptchas = true;   // Require captcha for first messages
    bool enableSpamFilter = true;  // Enable keyword-based spam filter
    QString messageFilter = QStringLiteral("fastest download speed|fastest eMule");
    QString commentFilter = QStringLiteral("http://|https://|ftp://|www.|ftp.");
    bool showSmileys = true;
    bool indicateRatings = true;
    // chats: friends, IRC, ed3k rooms
    bool chatSound = false;         // a sound on a new message not on screen
    int chatAlert = 0;              // ChatAlert: flash the taskbar / bounce the dock
    bool chatUnreadBadge = true;    // red "!" on the toolbar buttons + status bar icon
    bool chatWebLinks = true;     // chats: web links clickable too (off: ed2k/ed3k/magnet only)
    bool chatModStar = false;       // room moderators: gold star, else "@"
    bool chatRoomPrivateMessages = false;   // ed3k room members may invite us to a private chat
    bool chatRoomMedia = true;      // room images shown (fetched by themselves)
    bool chatRoomVideos = false;    // room videos fetched by themselves too

    // Security (extended)
    bool useSecureIdent = true;  // Enable secure identity (RSA key exchange)
    bool antiLeecher = true;     // specialdlp checks on hello/info/chat (Xtreme DLP)
    int antiLeecherLevel = 0;    // 0 lite, 1 strict, 2 strict + Chinese
    bool clientAnalyzer = false; // behaviour score per user hash (WiZaRd's ClientAnalyzer)
    int viewSharedFilesAccess = 1;  // 0=nobody, 1=friends only, 2=everybody. MFC nobody; deliberate, 2026-10: friends are picked by the user

    // Download behavior
    bool autoDownloadPriority = true;  // Auto-adjust download priority by source count
    bool addNewFilesPaused = false;    // Pause newly added download files
    bool useSaveLoadSources = true;    // Remember a download's sources across restarts (SLS)
    bool rememberUploadQueue = true;   // Remember the upload queue across restarts (UQS)

    // Disk space
    bool checkDiskspace = true;          // Monitor free disk space. MFC off; deliberate, 2026-10: a full disk must wait, not fail
    uint64 minFreeDiskSpace = 20971520;  // 20 MB minimum free space

    // Search
    bool enableSearchResultFilter = true;  // Filter search result spam

    // GUI (General page)
    bool promptOnExit = true;
    bool startMinimized = false;
    bool showSplashScreen = true;
    QString language;             // Empty = system locale
    bool enableOnlineSignature = false;
    bool enableMiniMule = true;
    bool preventStandby = false;
    bool startWithOS = false;
    uint32 startVersion = 0;  // Migration counter: 0=first run, 1+=migrations applied
    bool versionCheckEnabled = true;
    int versionCheckDays = 2;          // Check interval in days (1-14). MFC 5; deliberate, 2026-10: releases are frequent
    bool newerPeersNotice = true;      // YAML only, see newerPeersNotice()
    bool bringToFrontOnLinkClick = true;

    // GUI (Display page)
    int depth3D = 5;                        // 0=flat, 5=round (MFC default)
    int tooltipDelay = 1;                   // seconds
    bool minimizeToTray = true;
    bool showTrayIcon = true;               // off = no tray icon, tray options inert
    bool closeToTray = false;               // close button hides to tray (qBittorrent); MFC quits
    bool xmasIcons = true;                  // YAML only, see xmasIcons()
    bool transferDoubleClick = true;
    bool showDwlPercentage = false;
    int downloadBarMode = 0;                // DownloadBarMode, 0 = MFC
    bool simpleUploadBar = false;           // false = MFC DrawUpStatusBar
    bool showNetworkNames = false;          // Networks columns: names, not icons
    int dateFormat = 0;                     // DateFormatMode, 0 = OS locale
    bool showActiveDownloadsBold = false;   // MFC ShowActiveDownloadsBold, INI only, off; MorphXT on
    bool showRatesInTitle = false;
    bool showStatusBarFreeSpace = false;   // #165, as qBittorrent: off
    bool showStatusBarSessionTotals = false;   // #223, session up/down beside free space
    int statusMessageSecs = 600;    // YAML only: status bar message goes after this long; 0 = stays
    bool showCatTabInfos = false;
    int categoryTabLimit = Preferences::kDefaultCategoryTabLimit;   // 0 = all as tabs
    bool categoryListGroups = true;
    QStringList categoryGroupSeparators = Preferences::defaultCategoryGroupSeparators();   // YAML only
    bool autoRemoveFinishedDownloads = false;
    bool showTransToolbar = true;
    bool showSpeedGraph = true;
    uint32 speedGraphTimeRangeMin = 15;
    bool storeSearches = true;
    bool disableKnownClientList = false;
    bool disableQueueList = false;
    bool useAutoCompletion = true;
    bool useOriginalIcons = true;
    QString logFont;  // Empty = system default; QFont::toString() format

    // IP2Country (MaxMind GeoLite2 download)
    int geoIpSource = 0;                   // GeoIpSource: 0 MaxMind, 1 DB-IP
    QString geoIpAccountId;
    QString geoIpLicenseKey;
    bool geoIpAutoUpdate = true;
    qint64 geoIpLastCheck = 0;             // secs since epoch, last successful check

    // Server validators of the last automatic download, by purpose ("ipfilter", ...)
    struct StoredValidators {
        QString url;
        HttpValidators validators;
    };
    QMap<QString, StoredValidators> downloadValidators;

    // GUI (Files page)
    bool watchClipboard4ED2KLinks = true;
    bool useAdvancedCalcRemainingTime = true;
    QString videoPlayerCommand;
    QString videoPlayerArgs;
    bool autoCleanupFilenames = false;
    QString filenameCleanups = QString::fromUtf16(kDefaultFilenameCleanups);
    // Mass Rename "Simple cleanup" (MorphXT SimpleCleanup*); flags = massrename::SimpleCleanupFlag
    int simpleCleanupOptions = 3;
    QString simpleCleanupSearch;
    QString simpleCleanupReplace;
    QStringList simpleCleanupSearchChars{QStringLiteral("\u00E4"), QStringLiteral("\u00F6"), QStringLiteral("\u00FC"), QStringLiteral("\u00C4"),
                                         QStringLiteral("\u00D6"), QStringLiteral("\u00DC"), QStringLiteral("\u00DF")};
    QStringList simpleCleanupReplaceChars{QStringLiteral("ae"), QStringLiteral("oe"), QStringLiteral("ue"), QStringLiteral("Ae"), QStringLiteral("Oe"), QStringLiteral("Ue"), QStringLiteral("ss")};

    // Notifications (GUI-side)
    int notifySoundType = 0;         // 0=noSound, 1=soundFile, 2=speech
    QString notifySoundFile;

    // Notifications (daemon-side)
    bool notifyOnLog = false;
    bool notifyOnChat = false;
    bool notifyOnChatMsg = false;
    bool notifyOnDownloadAdded = false;
    bool notifyOnDownloadFinished = false;
    bool notifyOpenFinishedOnClick = false;
    bool notifyOnNewVersion = false;
    bool notifyOnUrgent = false;
    bool notifyEmailEnabled = false;
    QString notifyEmailSmtpServer;
    uint16 notifyEmailSmtpPort = 25;    // MFC 0 (unset); deliberate, 2026-10: the SMTP port
    int notifyEmailSmtpAuth = 0;     // SmtpAuth: 0 none, 1 PLAIN, 2 LOGIN
    int notifyEmailSmtpSecurity = 0; // SmtpSecurity: 0 none, 1 SSL/TLS, 2 STARTTLS
    QString notifyEmailSmtpUser;
    QString notifyEmailSmtpPassword; // plaintext in memory, AES-encrypted in YAML
    QString notifyEmailRecipient;
    QString notifyEmailSender;
    QByteArray notifyEmailEncKey;    // 32-byte AES key, not exposed via getter

    // -- HTTP Cache ---------------------------------------------------------
    // Encrypted chunk offload; see docs/protocol/http-cache-spec.md. YAML-only
    // for now (no Options page) while the feature settles.
    bool httpCacheEnabled = false;
    bool httpCacheAllowDownload = true;
    bool httpCacheAllowUpload = true;
    bool httpCacheAllowRelay = true;
    bool httpCachePublishToKad = true;
    bool httpCacheFetchFromKad = true;
    QList<HttpCacheServerConfig> httpCacheServers;   // credentials AES-encrypted in YAML
    uint32 httpCacheMinClients = 2;
    uint32 httpCacheChunkTtlSeconds = 21600;
    uint64 httpCacheMaxPublishBytesPerDay = UINT64_C(2147483648);
    uint32 httpCachePublishRateKBs = 0;   // 0 = derive from the upload limit
    uint32 httpCacheMaxConcurrentPublishes = 1;
    uint32 httpCacheMaxConcurrentFetches = 2;

    // -- Usenet -------------------------------------------------------------
    // Provider passwords are AES-encrypted in the YAML under the same file key
    // as the SMTP password and the HTTP Cache API keys; see the save path.
    bool usenetEnabled = true;   // fresh install only; a file without it keeps it off
    QList<NewsServer> usenetServers;
    int usenetRetryIntervalSeconds = 60;
    int usenetDownloadSharePercent = 50;
    uint32 usenetMaxDownloadKb = 0;    // 0 = unlimited
    bool usenetPar2Repair = true;
    bool usenetPar2RenameFiles = true;
    bool usenetUnpack = true;
    bool usenetCleanupAfterUnpack = true;
    bool usenetDirectUnpack = true;
    bool usenetEncryptedPreview = true;
    QString usenetExternalUnpacker;    // empty = search PATH and the usual places
    int usenetHealthCheck = 1;         // 0 off, 1 sample, 2 full
    int usenetHealthMinPercent = 95;
    bool usenetAutoAddPaused = false;
    bool usenetMetaSelectedFileOnly = true;
    bool usenetPaused = false;
    bool usenetUseProxy = true;
    bool usenetSfvCheck = true;
    bool usenetDirect = false;         // NNTP skips the bound interface (VPN)
    bool usenetShareFiles = true;      // finished Usenet downloads shared on eD2K/Kad (and ed3k)
    int usenetUnrepairableAction = 1;  // 0 keep going, 1 pause, 2 fail
    bool usenetDeobfuscateNames = true;     // rename obfuscated payload to the job name
    int usenetPropagationDelayMinutes = 0;  // hold fresh posts, 0 = off
    bool usenetRetryOtherNzb = false;       // grab another NZB when a job fails
    int usenetEpisodeDupes = 0;             // 0 off, 1 refuse, 2 add paused
    int usenetUnwantedAction = 1;
    QString usenetUnwantedExtensions{Preferences::kDefaultUsenetUnwantedExtensions};
    QString usenetWatchDir;
    QString usenetDownloadDir;         // empty = incomingDir
    QList<UsenetSubjectPattern> usenetSubjectPatterns;   ///< empty = the built-ins

    // -- Indexers (newznab / torznab), a shared module's settings -------------
    QList<IndexerConfig> indexers;
    QList<IndexerFeed> indexerFeeds;
    int indexerResultLimit = 100;
    int indexerMaxPages = 3;
    int indexerTimeoutSeconds = 30;
    int indexerCapsRefreshDays = 7;
    bool indexerEnhanceFeed = true;
    bool indexerFeedFileLinks = true;

    // -- BitTorrent -----------------------------------------------------------
    bool btEnabled = true;
    bool btSingleTransfer = false;      // Transfers window only (ed3k joins), Torrents tab hidden
    bool btPeersInTransfers = false;    // joined torrents' peers in Transfers client lists
    bool usenetSingleTransfer = false;  // the same for Usenet
    QStringList singleTransferPaused;   // jobs those paused: "bt:<id>", "usenet:<id>"
    uint16 btListenPort = Preferences::kDefaultBtListenPort;
    QString btDownloadDir;             // empty = incomingDir
    bool btStopAfterMetadata = false;  // new torrents stop once their file list is known
    int btShareMode = 2;               // finished torrents shared on eD2K/Kad (and ed3k): 0 none, 1 public, 2 all
    bool btRemoveEmptiedTorrent = true; // Shared Files delete of a torrent's last wanted file removes the torrent
    bool btMetaSelectedFileOnly = true; // search file row of a torrent = that file only
    uint32 btMaxDownloadKb = 0;        // 0 = unlimited
    uint32 btMaxUploadKb = 0;
    bool btDht = true;
    int btDhtNodesMaxAgeDays = 30;     // yaml only
    bool btLsd = true;
    bool btLsdWhenBound = false;       // LSD binds 0.0.0.0:6771 even with an interface selected
    bool btPex = true;
    bool btAnnounceToAll = false;      // every tracker and tier, not 1 per tier
    int btEncryption = 0;              // 0 enabled, 1 forced, 2 disabled
    int btMaxActiveDownloads = 3;
    int btMaxActiveSeeds = 5;
    int btSeedRatioPercent = 100;      // 0 = no limit
    int btSeedTimeLimitMinutes = 0;    // 0 = no limit
    int btSeedMinSeeds = 0;            // 0 = no limit
    int btDownloadSharePercent = Preferences::kDefaultBtSharePercent;
    int btUploadSharePercent = Preferences::kDefaultBtSharePercent;
    int btMaxConnections = Preferences::kDefaultBtMaxConnections;
    int btMaxConnectionsPerTorrent = Preferences::kDefaultBtMaxConnectionsPerTorrent;
    int btMaxUploads = Preferences::kDefaultBtMaxUploads;                         // 0 = no limit
    int btMaxUploadsPerTorrent = Preferences::kDefaultBtMaxUploadsPerTorrent;     // 0 = no limit
    int btSeedChokingAlgorithm = 1;    // YAML only: 0 round robin, 1 fastest upload, 2 anti-leech
    int btMixedModeAlgorithm = 0;      // YAML only: 0 prefer TCP, 1 peer proportional
    int btStopTrackerTimeoutSecs = 2;  // YAML only: wait for trackers at stop, 0 = tell none
    bool btAntiLeech = false;
    bool btBanLeecherClients = false;
    bool btAntiLeechSkipPrivate = true;
    bool btIpFilter = false;
    QString btIpFilterUrl = Preferences::kDefaultBtIpFilterUrl;
    bool btIpFilterAutoUpdate = false;
    int btIpFilterUpdateDays = Preferences::kDefaultBtIpFilterUpdateDays;
    qint64 btIpFilterLastUpdate = 0;   // secs since epoch, last successful check
    bool btPortMapping = true;
    QStringList btPublicTrackers = Preferences::defaultBtPublicTrackers();   // Torrent Creator drop-down
    // added to new public torrents (#302) and candidates; was: empty. One so a torrent without
    // trackers never hangs on DHT alone (report 87); no migration, a saved list stays
    QStringList btDefaultTrackers{QStringLiteral("udp://tracker.opentrackr.org:1337/announce")};
    QString btWatchDir;   // .torrent watch folder, empty = off
    int btI2pMode = Preferences::kBtI2pOff;
    QString btI2pHost = QStringLiteral("127.0.0.1");
    uint16 btI2pPort = Preferences::kDefaultBtI2pSamPort;
    bool btI2pMixed = false;
    bool btI2pOnlyNew = false;
    bool btI2pEd3kJoin = true;
    int btI2pTunnelLength = 3;
    int btI2pTunnelQuantity = 3;
    QStringList btI2pTrackers = Preferences::defaultBtI2pTrackers();
    uint16 btI2pRouterPort = 0;        // 0 = random, resolved at load
    int btI2pShare = 50;
    bool btI2pBrowserProxy = false;
    QString btI2pBrowserProxyAddress = QStringLiteral("127.0.0.1");
    uint16 btI2pBrowserProxyPort = Preferences::kDefaultBtI2pBrowserProxyPort;
    bool btI2pStatusPage = false;
    uint16 btI2pStatusPagePort = Preferences::kDefaultBtI2pStatusPagePort;
    QString btI2pStatusPageUser;
    QString btI2pStatusPagePassword;

    // -- ed3k (packmule) ------------------------------------------------------
    bool ed3kEnabled = true;
    uint16 ed3kUdpPort = 0;            // 0 = random, resolved at load
    bool ed3kShareFiles = true;        // eMule's shared files over ed3k
    int ed3kHashCacheLowRamPercent = 20;  // free RAM below: the engine keeps only block hashes in use
    int ed3kHashRamMiB = 0;               // the engine's RAM for block hashes; 0 = auto
    int ed3kKadStoreMiB = 0;              // the engine's RAM for Kad records of others; 0 = by RAM at the node start
    bool ed3kKadFarEvict = true;          // full Kad store: a Store evicts far out-of-zone records first
    int ed3kDeletedFileDays = 365;        // deleted volumes' ALIAS records kept out (alias.md §3)
    bool ed3kRoomHistoryStore = true;     // recent room posts kept on disk across restarts
    int ed3kRoomHistoryMax = 5000;        // posts kept per room (memory + disk)
    bool ed3kRoomGateway = false;         // chat rooms held for phones (gateway.md)
    int ed3kRoomGatewayPuzzleBits = Preferences::kDefaultEd3kGatewayPuzzleBits;   // new accounts; 0 = none
    int ed3kRoomMediaCacheMiB = 200;      // room media disk cache
    int ed3kRoomMediaPerHour = 60;        // media fetched by itself per room and hour
    bool ed3kJointDownloads = true;    // eD2K downloads from ed3k too (§14.4)
    bool ed3kCandidates = true;        // bytes of same-size files of other networks (Ed3kCandidates); was false (#300)
    int ed3kCandidateSources = 100;    // only downloads with fewer sources look for candidates
    int ed3kCandidateAliasPercent = 50;  // of the file proven under both hashes: ed2k ALIAS published; 0 = only when complete
    bool ed3kShareUsenetPosts = true;  // off = hold back, usenet.md §6
    bool ed3kArchiveContents = true;   // hoster.md §6.1 contents records
    // was: false (limits held for LAN peers too); packmule's default again
    bool ed3kLanUnlimited = true;      // LAN peers outside the limits (lan-discovery.md §3 MAY)
    bool ed3kOwnSetsWatch = true;      // own sets' folders watched: a change publishes a new version
    bool ed3kAnonEd2k = false;         // ed2k joins under the anonymous key while hiding (hops.md §1)
    bool ed3kAnonTorrent = false;      // torrent joins under the anonymous key while hiding (hops.md §1)
    bool ed3kAnonUsenet = true;        // usenet joins under the anonymous key while hiding (hops.md §1)
    bool ed3kAnonHoster = true;        // hoster joins under the anonymous key while hiding (hops.md §1)
    bool ed3kJoinAskFiles = false;     // a set found for an ed3k download: ask which other files to add
    bool ed3kJoinPremiumHostersOnly = true;   // its hoster links only with a premium account
    QStringList ed3kCreditRpc{Ed3kCreditPrefs::kPublicRpc};   // JSON-RPC endpoints; empty = off
    QStringList ed3kDeclineUrls;       // decline lists fetched from URLs; empty = none
    QStringList ed3kChaintubeRpc;
    QStringList ed3kExtOff;            // extension names off at start
    bool ed3kLan = false;              // LAN discovery
    bool ed3kAutoIndexNode = false;    // dial eD2K servers' ST_ED3K index nodes
    bool ed3kKadOpenProof = true;      // eD2K Kad UDP open = ed3k IPv4 open, on a shared port
    bool ed3kForceOpen = false;        // operator: node reachable, no NAT tests (§9.2 first nodes)
    bool ed3kPlayFewRanges = true;     // a player waits: few block requests outstanding (§12.6), YAML only
    int ed3kHideFallbackDays = 14;     // hiding off this long: shares go to the node key (0 = never), YAML only
    bool ed3kHide = false;             // hiding (hops.md §1): new searches, downloads, shares anonymous
    bool ed3kAnonHttp = false;         // HTTP sources of anonymous downloads through the report proxy
    int ed3kBrowseAccess = 1;          // who may list our ed3k shares: 0 nobody, 1 friends, 2 everybody
    bool ed3kBrowseAnon = false;       // that list also names files of the anonymous key
    int ed3kHops = 1;                  // 0 to 3, every use (0: deniable, hops.md §2.6)
    int ed3kHopShare = 25;             // % of the upload limit for others' paths (§5)
    bool ed3kForward = true;           // forward for others also while not hiding (§5)
    // share reports under the anonymous key (subscription.md §5.3): only through this proxy
    int ed3kReportProxyType = 0;       // 0 off, PROXYTYPE_SOCKS5, PROXYTYPE_HTTP11
    QString ed3kReportProxyHost;
    int ed3kReportProxyPort = 0;
    QString ed3kReportProxyUser;
    QString ed3kReportProxyPassword;
    QStringList ed3kNodeLists;         // ed3k:nodes links (bootstrap.md §3)
    bool ed3kNodeListAuto = true;      // fetch lists by themselves (bootstrap.md §1)
    int ed3kNodeListMaxAgeDays = 30;   // §2 "MAY refuse"; 0 = no limit
    int ed3kMaxConnections = 1000;     // open ed3k connections; 0 = no limit
    int ed3kMaxSourcesPerFile = 800;   // streams + waits per ed3k download; 0 = no limit
    bool ed3kSeedFromEd2k = true;      // eD2K peers with a derived hash as seeds (§1 source 4)
    QStringList ed3kCacheServers;      // ed3k:cache links (http-source.md §4.1): credentials, encrypted in YAML
    uint16 ed3kSitePort = 0;           // website server (name.md §6.2); 0 = random, resolved at load
    Ed3kCreditPrefs ed3kCredit = Ed3kCreditPrefs::publicLedger();   // credit.md
    Ed3kChainPrefs ed3kChain;          // chaintube.md §4.2; none set by default
    Ed3kHosterPrefs ed3kHoster;        // hoster.md; on by default
    Ed3kMediaPrefs ed3kMedia;          // chaintube.md §5.6; off by default

    /// Runtime only — never loaded, never saved. -1 means "no split active", so
    /// maxDownloadForEd2k() falls back to the raw ceiling. Persisting it would
    /// let a crash mid-download leave the user throttled to a stale share with
    /// nothing in the UI to explain it.
    qint64 ed2kDownloadBudget = -1;
    qint64 ed2kUploadBudget = -1;       // runtime only, never saved

};

// ---------------------------------------------------------------------------
// Trivial-field accessor helpers
//
// Every trivial getter/setter routes through these so the read/write locking
// lives in exactly one place. T is deduced from the pointer-to-member, so the
// field type never has to be repeated. Defined here (not in the header)
// because Data is only complete in this translation unit and these are the
// only instantiation sites.
// ---------------------------------------------------------------------------

template<class T> T Preferences::get(T Data::*member) const
{
    QReadLocker lock(&m_lock);
    return (*m_data).*member;
}

template<class T> void Preferences::set(T Data::*member, const T& value)
{
    QWriteLocker lock(&m_lock);
    (*m_data).*member = value;
}

template<class T> T Preferences::getScheduled(T Data::*member,
                                              std::optional<T> ScheduledLimits::*over) const
{
    QReadLocker lock(&m_lock);
    return (m_data->scheduled.*over).value_or((*m_data).*member);
}

// ---------------------------------------------------------------------------
// Global instance
// ---------------------------------------------------------------------------

Preferences thePrefs;

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

Preferences::Preferences()
    : m_data(std::make_unique<Data>())
{
}

Preferences::~Preferences() = default;

// ---------------------------------------------------------------------------
// Defaults
// ---------------------------------------------------------------------------

void Preferences::setDefaults()
{
    QWriteLocker lock(&m_lock);
    m_data = std::make_unique<Data>();
}

// ---------------------------------------------------------------------------
// Getters / setters — General
// ---------------------------------------------------------------------------

QString Preferences::nick() const { return get(&Data::nick); }

void Preferences::setNick(const QString& val) { set(&Data::nick, val); }

QString Preferences::defaultNick() { return QString(kWebsiteUrl); }

bool Preferences::isMfcDefaultNick(const QString& nick)
{
    // MFC GetHomepageBaseURLForLevel() for all levels, plus the old http:// forms
    static const QRegularExpression re(
        QStringLiteral(R"(^https?://((www\d*\.)?emule-project\.(net|org|com)|www\.emuleproject\.net)"
                       R"(|emule\.sf\.net|sourceforge\.net/projects/emule)/?$)"),
        QRegularExpression::CaseInsensitiveOption);
    return re.match(nick.trimmed()).hasMatch();
}

std::array<uint8, 16> Preferences::userHash() const { return get(&Data::userHash); }

void Preferences::setUserHash(const std::array<uint8, 16>& val) { set(&Data::userHash, val); }

bool Preferences::autoConnect() const { return get(&Data::autoConnect); }

void Preferences::setAutoConnect(bool val) { set(&Data::autoConnect, val); }

bool Preferences::reconnect() const { return get(&Data::reconnect); }

void Preferences::setReconnect(bool val) { set(&Data::reconnect, val); }

bool Preferences::filterLANIPs() const { return get(&Data::filterLANIPs); }

void Preferences::setFilterLANIPs(bool val) { set(&Data::filterLANIPs, val); }

bool Preferences::skipFirewalledChecksInLanMode() const { return get(&Data::skipFirewalledChecksInLanMode); }

void Preferences::setSkipFirewalledChecksInLanMode(bool val) { set(&Data::skipFirewalledChecksInLanMode, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Server connection
// ---------------------------------------------------------------------------

bool Preferences::safeServerConnect() const { return get(&Data::safeServerConnect); }
bool Preferences::natTraversal() const { return get(&Data::natTraversal); }
void Preferences::setNatTraversal(bool val) { set(&Data::natTraversal, val); }
bool Preferences::natDialUnlistedServers() const { return get(&Data::natDialUnlistedServers); }
void Preferences::setNatDialUnlistedServers(bool val) { set(&Data::natDialUnlistedServers, val); }

void Preferences::setSafeServerConnect(bool val) { set(&Data::safeServerConnect, val); }

bool Preferences::autoConnectStaticOnly() const { return get(&Data::autoConnectStaticOnly); }

void Preferences::setAutoConnectStaticOnly(bool val) { set(&Data::autoConnectStaticOnly, val); }

bool Preferences::useServerPriorities() const { return get(&Data::useServerPriorities); }

void Preferences::setUseServerPriorities(bool val) { set(&Data::useServerPriorities, val); }

bool Preferences::addServersFromServer() const { return get(&Data::addServersFromServer); }

void Preferences::setAddServersFromServer(bool val) { set(&Data::addServersFromServer, val); }

bool Preferences::useUserSortedServerList() const { return get(&Data::useUserSortedServerList); }

void Preferences::setUseUserSortedServerList(bool val) { set(&Data::useUserSortedServerList, val); }

uint32 Preferences::serverOfferBatchSecs() const { return get(&Data::serverOfferBatchSecs); }
uint32 Preferences::serverKeepAliveTimeout() const { return get(&Data::serverKeepAliveTimeout); }

void Preferences::setServerKeepAliveTimeout(uint32 val) { set(&Data::serverKeepAliveTimeout, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Network
// ---------------------------------------------------------------------------

uint16 Preferences::port() const { return get(&Data::port); }

void Preferences::setPort(uint16 val) { set(&Data::port, val); }

uint16 Preferences::udpPort() const { return get(&Data::udpPort); }

bool Preferences::randomizePortsAtStart() const { return get(&Data::randomizePortsAtStart); }

void Preferences::setRandomizePortsAtStart(bool val) { set(&Data::randomizePortsAtStart, val); }

uint16 Preferences::randomPortMin() const { return get(&Data::randomPortMin); }

void Preferences::setRandomPortMin(uint16 val) { set(&Data::randomPortMin, std::max(val, kRandomPortFloor)); }

uint16 Preferences::randomPortMax() const { return get(&Data::randomPortMax); }

void Preferences::setRandomPortMax(uint16 val) { set(&Data::randomPortMax, std::max(val, kRandomPortFloor)); }

bool Preferences::connectionChecker() const { return get(&Data::connectionChecker); }

void Preferences::setConnectionChecker(bool val) { set(&Data::connectionChecker, val); }

QString Preferences::connectionCheckerUrl() const { return get(&Data::connectionCheckerUrl); }

void Preferences::setConnectionCheckerUrl(const QString& val) { set(&Data::connectionCheckerUrl, val.trimmed()); }

uint32 Preferences::connectionCheckInterval() const { return get(&Data::connectionCheckInterval); }

void Preferences::setConnectionCheckInterval(uint32 val)
{
    set(&Data::connectionCheckInterval,
        std::clamp(val, kConnectionCheckIntervalMin, kConnectionCheckIntervalMax));
}

void Preferences::setUdpPort(uint16 val) { set(&Data::udpPort, val); }

uint16 Preferences::serverUDPPort() const { return get(&Data::serverUDPPort); }

void Preferences::setServerUDPPort(uint16 val) { set(&Data::serverUDPPort, val); }

uint16 Preferences::maxConnections() const
{
    return getScheduled(&Data::maxConnections, &ScheduledLimits::maxConnections);
}

uint16 Preferences::configuredMaxConnections() const { return get(&Data::maxConnections); }

void Preferences::setMaxConnections(uint16 val) { set(&Data::maxConnections, val); }

uint16 Preferences::maxHalfConnections() const { return get(&Data::maxHalfConnections); }

void Preferences::setMaxHalfConnections(uint16 val) { set(&Data::maxHalfConnections, val); }

uint16 Preferences::maxServedBuddies() const { return get(&Data::maxServedBuddies); }
void Preferences::setMaxServedBuddies(uint16 val)
{
    set(&Data::maxServedBuddies, std::min<uint16>(val, kMaxServedBuddiesLimit));
}

uint16 Preferences::buddyPingMinutes() const { return get(&Data::buddyPingMinutes); }
void Preferences::setBuddyPingMinutes(uint16 val)
{
    set(&Data::buddyPingMinutes, std::clamp<uint16>(val, 1, kMaxBuddyPingMinutes));
}


uint16 Preferences::autoServedBuddies(uint32 uploadCapacityKiB)
{
    // A served buddy costs one idle connection and a few small relayed packets; the tiers
    // follow the line class, so a slow line keeps its connections for transfers.
    if (uploadCapacityKiB == 0)
        return kAssumedRelayServedBuddies;   // unknown capacity
    // Mbit/s -> KiB/s as the first start wizard converts (mbitToKiB): 1 Gbit/s = 122070
    constexpr auto kib = [](uint64 mbit) { return static_cast<uint32>(mbit * 1'000'000 / 8 / 1024); };
    if (uploadCapacityKiB < kib(4))
        return 4;
    if (uploadCapacityKiB < kib(20))
        return 8;
    if (uploadCapacityKiB < kib(100))
        return 16;
    if (uploadCapacityKiB < kib(500))
        return 32;
    if (uploadCapacityKiB < kib(1000))
        return 64;
    return kMaxServedBuddiesLimit;
}

uint16 Preferences::servedBuddyLimit() const
{
    const uint16 cap = std::max<uint16>(1, maxConnections() / 10);
    const uint16 wanted = maxServedBuddies() != 0 ? maxServedBuddies()
                                                  : autoServedBuddies(maxGraphUploadRate());
    return std::min(wanted, cap);
}

QString Preferences::bindAddress() const { return get(&Data::bindAddress); }

void Preferences::setBindAddress(const QString& val) { set(&Data::bindAddress, val); }

QString Preferences::publicIPv6Override() const { return get(&Data::publicIPv6Override); }

void Preferences::setPublicIPv6Override(const QString& val) { set(&Data::publicIPv6Override, val); }

uint32 Preferences::ipv6PublicPeerConfirmThreshold() const { return get(&Data::ipv6PublicPeerConfirmThreshold); }

void Preferences::setIpv6PublicPeerConfirmThreshold(uint32 val) { set(&Data::ipv6PublicPeerConfirmThreshold, val); }

uint32 Preferences::ipv6PublicPeerConfirmWindowSecs() const { return get(&Data::ipv6PublicPeerConfirmWindowSecs); }

void Preferences::setIpv6PublicPeerConfirmWindowSecs(uint32 val) { set(&Data::ipv6PublicPeerConfirmWindowSecs, val); }

uint32 Preferences::ipv4PublicServerConfirmThreshold() const { return get(&Data::ipv4PublicServerConfirmThreshold); }

void Preferences::setIpv4PublicServerConfirmThreshold(uint32 val) { set(&Data::ipv4PublicServerConfirmThreshold, val); }

uint32 Preferences::ipv4PublicServerConfirmWindowSecs() const { return get(&Data::ipv4PublicServerConfirmWindowSecs); }

void Preferences::setIpv4PublicServerConfirmWindowSecs(uint32 val) { set(&Data::ipv4PublicServerConfirmWindowSecs, val); }

bool Preferences::separateIPv6Queue() const { return get(&Data::separateIPv6Queue); }

void Preferences::setSeparateIPv6Queue(bool val) { set(&Data::separateIPv6Queue, val); }

bool Preferences::ipv6UsePrivacyAddress() const { return get(&Data::ipv6UsePrivacyAddress); }

void Preferences::setIpv6UsePrivacyAddress(bool val) { set(&Data::ipv6UsePrivacyAddress, val); }

bool Preferences::ipv6AssumeReachable() const { return get(&Data::ipv6AssumeReachable); }

void Preferences::setIpv6AssumeReachable(bool val) { set(&Data::ipv6AssumeReachable, val); }

bool Preferences::serverPreferIPv6() const { return get(&Data::serverPreferIPv6); }

void Preferences::setServerPreferIPv6(bool val) { set(&Data::serverPreferIPv6, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Bandwidth
// ---------------------------------------------------------------------------

uint32 Preferences::maxUpload() const
{
    if (altSpeed())
        return get(&Data::altSpeedUp);
    return getScheduled(&Data::maxUpload, &ScheduledLimits::maxUpload);
}

uint32 Preferences::configuredMaxUpload() const { return get(&Data::maxUpload); }

void Preferences::setMaxUpload(uint32 val) { set(&Data::maxUpload, val); }

uint32 Preferences::maxUploadLimit() const
{
    const uint32 val = maxUpload();
    return val ? val : UNLIMITED;
}

uint32 Preferences::uploadLineKB() const
{
    if (const uint32 limit = maxUploadLimit(); limit != UNLIMITED)
        return limit;
    const uint32 capacity = maxGraphUploadRate();
    return capacity && capacity != kDefaultMaxGraphUploadRate ? capacity : UNLIMITED;
}

uint32 Preferences::downloadSplitCapacity() const
{
    const uint32 capacity = maxGraphDownloadRate();
    return capacity == kDefaultMaxGraphDownloadRate ? 0 : capacity;
}

uint32 Preferences::maxDownload() const
{
    if (altSpeed())
        return get(&Data::altSpeedDown);
    return getScheduled(&Data::maxDownload, &ScheduledLimits::maxDownload);
}

bool Preferences::altSpeed() const { return get(&Data::altSpeed); }
void Preferences::setAltSpeed(bool on) { set(&Data::altSpeed, on); }
uint32 Preferences::altSpeedUp() const { return get(&Data::altSpeedUp); }
void Preferences::setAltSpeedUp(uint32 kb) { set(&Data::altSpeedUp, kb); }
uint32 Preferences::altSpeedDown() const { return get(&Data::altSpeedDown); }
void Preferences::setAltSpeedDown(uint32 kb) { set(&Data::altSpeedDown, kb); }
bool Preferences::globalLimitUsenet() const { return get(&Data::globalLimitUsenet); }
void Preferences::setGlobalLimitUsenet(bool on) { set(&Data::globalLimitUsenet, on); }
bool Preferences::globalLimitBt() const { return get(&Data::globalLimitBt); }
void Preferences::setGlobalLimitBt(bool on) { set(&Data::globalLimitBt, on); }
bool Preferences::globalLimitHoster() const { return get(&Data::globalLimitHoster); }
void Preferences::setGlobalLimitHoster(bool on) { set(&Data::globalLimitHoster, on); }

uint32 Preferences::configuredMaxDownload() const { return get(&Data::maxDownload); }

Preferences::ScheduledLimits Preferences::scheduledLimits() const
{
    return get(&Data::scheduled);
}

void Preferences::setScheduledLimits(const ScheduledLimits& limits)
{
    set(&Data::scheduled, limits);
}

void Preferences::setMaxDownload(uint32 val) { set(&Data::maxDownload, val); }

uint32 Preferences::minUpload() const { return get(&Data::minUpload); }

void Preferences::setMinUpload(uint32 val) { set(&Data::minUpload, val); }

uint32 Preferences::maxGraphUploadRate() const { return get(&Data::maxGraphUploadRate); }

void Preferences::setMaxGraphUploadRate(uint32 val) { set(&Data::maxGraphUploadRate, val); }

uint32 Preferences::maxGraphDownloadRate() const { return get(&Data::maxGraphDownloadRate); }

void Preferences::setMaxGraphDownloadRate(uint32 val) { set(&Data::maxGraphDownloadRate, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Encryption
// ---------------------------------------------------------------------------

bool Preferences::cryptLayerSupported() const { return get(&Data::cryptLayerSupported); }

void Preferences::setCryptLayerSupported(bool val) { set(&Data::cryptLayerSupported, val); }

bool Preferences::cryptLayerRequested() const { return get(&Data::cryptLayerRequested); }

void Preferences::setCryptLayerRequested(bool val) { set(&Data::cryptLayerRequested, val); }

bool Preferences::cryptLayerRequired() const { return get(&Data::cryptLayerRequired); }

void Preferences::setCryptLayerRequired(bool val) { set(&Data::cryptLayerRequired, val); }

bool Preferences::cryptLayerRequiredStrict() const { return get(&Data::cryptLayerRequiredStrict); }

void Preferences::setCryptLayerRequiredStrict(bool val) { set(&Data::cryptLayerRequiredStrict, val); }

bool Preferences::natTraversalStrictObfuscation() const { return get(&Data::natTraversalStrictObfuscation); }

void Preferences::setNatTraversalStrictObfuscation(bool val) { set(&Data::natTraversalStrictObfuscation, val); }

uint8 Preferences::cryptTCPPaddingLength() const { return get(&Data::cryptTCPPaddingLength); }

void Preferences::setCryptTCPPaddingLength(uint8 val) { set(&Data::cryptTCPPaddingLength, std::min(val, kMaxCryptTCPPadding)); }

// ---------------------------------------------------------------------------
// Getters / setters — Proxy
// ---------------------------------------------------------------------------

int Preferences::proxyType() const { return get(&Data::proxyType); }

void Preferences::setProxyType(int val) { set(&Data::proxyType, val); }

QString Preferences::proxyHost() const { return get(&Data::proxyHost); }

void Preferences::setProxyHost(const QString& val) { set(&Data::proxyHost, val); }

uint16 Preferences::proxyPort() const { return get(&Data::proxyPort); }

void Preferences::setProxyPort(uint16 val) { set(&Data::proxyPort, val); }

bool Preferences::proxyEnablePassword() const { return get(&Data::proxyEnablePassword); }

void Preferences::setProxyEnablePassword(bool val) { set(&Data::proxyEnablePassword, val); }

QString Preferences::proxyUser() const { return get(&Data::proxyUser); }

void Preferences::setProxyUser(const QString& val) { set(&Data::proxyUser, val); }

QString Preferences::proxyPassword() const { return get(&Data::proxyPassword); }

void Preferences::setProxyPassword(const QString& val) { set(&Data::proxyPassword, val); }

QString Preferences::proxyDohUrl() const { return get(&Data::proxyDohUrl); }

void Preferences::setProxyDohUrl(const QString& val)
{
    const QString url = val.trimmed();
    set(&Data::proxyDohUrl, url.isEmpty() || isValidDohUrl(url) ? url : defaultDohUrl());
}

QStringList Preferences::proxyDohUrls() const { return get(&Data::proxyDohUrls); }

void Preferences::setProxyDohUrls(const QStringList& val) { set(&Data::proxyDohUrls, cleanDohUrls(val)); }

QStringList Preferences::cleanDohUrls(const QStringList& urls)
{
    QStringList out;
    for (const QString& raw : urls) {
        const QString url = raw.trimmed();
        const bool builtIn = std::ranges::any_of(dohProviders(), [&url](const DohProvider& p) { return p.url == url; });
        if (isValidDohUrl(url) && !builtIn && !out.contains(url))
            out << url;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Getters / setters — Directories
// ---------------------------------------------------------------------------

QString Preferences::incomingDir() const { return get(&Data::incomingDir); }

void Preferences::setIncomingDir(const QString& val) { set(&Data::incomingDir, val); }

QStringList Preferences::tempDirs() const { return get(&Data::tempDirs); }

bool Preferences::isShareableDirectory(const QString& dir) const
{
    return isShareableDirectory(dir, configDir(), incomingDir(), tempDirs());
}

void Preferences::setTempDirs(const QStringList& val) { set(&Data::tempDirs, val); }

// ---------------------------------------------------------------------------
// Download categories
// ---------------------------------------------------------------------------

QList<DownloadCategory> Preferences::categories() const { return get(&Data::categories); }

void Preferences::setCategories(const QList<DownloadCategory>& val)
{
    // Sanitised before the lock is taken: the check needs the config, incoming
    // and temp directories, and reading those back here would re-enter a
    // non-recursive lock.
    set(&Data::categories,
        sanitizeCategories(val, configDir(), incomingDir(), tempDirs()));
}

int Preferences::categoryCount() const
{
    QReadLocker lock(&m_lock);
    return static_cast<int>(m_data->categories.size());
}

DownloadCategory Preferences::category(int index) const
{
    QReadLocker lock(&m_lock);
    if (index < 0 || index >= m_data->categories.size())
        return {};
    return m_data->categories.at(index);
}

QString Preferences::incomingDirForCategory(int index) const
{
    const QString path = category(index).incomingPath;

    // The existence test is not redundant with the load-time validation: the
    // user can delete or unmount the folder while eMule runs, and a download
    // that completes then still has to land somewhere. MFC makes the same
    // check at the same moment (srchybrid/PartFile.cpp:2840).
    if (!path.isEmpty() && QDir(path).exists())
        return path;

    return incomingDir();
}

QString Preferences::usenetDirForCategory(int index) const
{
    // a category's own folder; category 0 mirrors the global incoming dir
    const QString cat = category(index).incomingPath;
    // cached: asked by IPC polls on the main thread, a stat on a stuck network drive blocks
    if (index > 0 && !cat.isEmpty() && cachedDirExists(cat))
        return cat;
    // gone (unmounted disk): incoming, no mkpath on a bare mount point
    if (const QString dir = usenetDownloadDir(); !dir.isEmpty() && cachedDirExists(dir))
        return dir;
    return incomingDir();
}

void Preferences::logCategoryFallback(int index, const QString& usedDir, const QString& name) const
{
    const DownloadCategory cat = category(index);
    if (index <= 0 || cat.incomingPath.isEmpty() || samePath(cat.incomingPath, usedDir))
        return;
    logError(QStringLiteral("Category \"%1\": folder %2 is not available, \"%3\" goes to %4")
                 .arg(cat.displayName(), cat.incomingPath, name, usedDir));
}

QStringList Preferences::allIncomingDirs() const
{
    QStringList dirs;
    dirs.append(incomingDir());
    // the Usenet folder is shared like incoming (finished releases, all networks)
    if (const QString un = usenetDownloadDir(); !un.isEmpty() && !sameDirText(un, incomingDir()))
        dirs.append(un);

    for (const auto& cat : categories()) {
        if (cat.incomingPath.isEmpty())
            continue;
        // Two categories may legitimately point at one folder, and one of them
        // may point at the global incoming dir. Callers scan and path-match
        // over this list, so hand it to them already deduplicated — by path
        // identity, not by string equality: "~/Movies" and "~/Movies/" are one
        // directory and scanning it twice would hash every file twice.
        const bool seen = std::ranges::any_of(dirs, [&cat](const QString& known) {
            return sameDirText(known, cat.incomingPath);
        });
        if (!seen)
            dirs.append(cat.incomingPath);
    }

    return dirs;
}

quint32 Preferences::categoryColor(int index) const { return category(index).color; }

QString Preferences::configDir() const { return resolveConfigDir(get(&Data::configDir)); }

QString Preferences::resolveConfigDir(const QString& stored)
{
    // A --config override must redirect every consumer (server.met, nodes.dat,
    // known.met, ...), not just the preferences.yml lookup in main(). Read the
    // override here rather than writing it into m_data->configDir, so
    // saveImpl() keeps persisting the user's real path and a --config run
    // cannot leak its sandbox path into their preferences.yml.
    const QString overrideDir = AppConfig::configDirOverride();
    return overrideDir.isEmpty() ? stored : overrideDir;
}

void Preferences::setConfigDir(const QString& val)
{
    set(&Data::configDir, val);
    m_statsBackupState.store(-1, std::memory_order_relaxed);
}

QString Preferences::fileCommentsFilePath() const
{
    // MFC resolves this once in CPreferences::Init (srchybrid/Preferences.cpp:510).
    // Two sequential locks, never nested: get() and configDir() each take the read
    // lock and QReadWriteLock is not recursive.
    const QString stored = get(&Data::fileCommentsFilePath);
    if (!stored.isEmpty())
        return stored;
    return QDir(configDir()).filePath(QStringLiteral("fileinfo.ini"));
}

void Preferences::setFileCommentsFilePath(const QString& val) { set(&Data::fileCommentsFilePath, val); }

QStringList Preferences::sharedDirs() const { return get(&Data::sharedDirs); }

void Preferences::setSharedDirs(const QStringList& val) { set(&Data::sharedDirs, val); }

QStringList Preferences::sharedDirsRecursive() const { return get(&Data::sharedDirsRecursive); }

void Preferences::setSharedDirsRecursive(const QStringList& val) { set(&Data::sharedDirsRecursive, val); }

SharedDirSet Preferences::sharedDirSet() const
{
    QReadLocker lock(&m_lock);
    return {m_data->sharedDirs, m_data->sharedDirsRecursive, m_data->sharedDirsExcluded};
}

void Preferences::setSharedDirSet(const SharedDirSet& val)
{
    QWriteLocker lock(&m_lock);
    m_data->sharedDirs = val.dirs;
    m_data->sharedDirsRecursive = val.recursive;
    m_data->sharedDirsExcluded = val.excluded;
}

void Preferences::editSharedDirs(const SharedDirsEdit& edit)
{
    setSharedDirSet(applySharedDirsEdit(sharedDirSet(), edit));
}

// ---------------------------------------------------------------------------
// Getters / setters — UPnP
// ---------------------------------------------------------------------------

bool Preferences::enableUPnP() const { return get(&Data::enableUPnP); }

void Preferences::setEnableUPnP(bool val) { set(&Data::enableUPnP, val); }

bool Preferences::closeUPnPOnExit() const { return get(&Data::closeUPnPOnExit); }

void Preferences::setCloseUPnPOnExit(bool val) { set(&Data::closeUPnPOnExit, val); }

uint32 Preferences::portMapProtocols() const { return get(&Data::portMapProtocols); }

void Preferences::setPortMapProtocols(uint32 val) { set(&Data::portMapProtocols, val); }

uint32 Preferences::portMapLeaseSecs() const { return get(&Data::portMapLeaseSecs); }

void Preferences::setPortMapLeaseSecs(uint32 val) { set(&Data::portMapLeaseSecs, val); }

bool Preferences::portMapIPv6() const { return get(&Data::portMapIPv6); }

void Preferences::setPortMapIPv6(bool val) { set(&Data::portMapIPv6, val); }

int Preferences::portMapMethod() const { return get(&Data::portMapMethod); }

void Preferences::setPortMapMethod(int val) { set(&Data::portMapMethod, val); }

QString Preferences::portMapSecret() const { return get(&Data::portMapSecret); }

void Preferences::setPortMapSecret(const QString& val) { set(&Data::portMapSecret, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Logging
// ---------------------------------------------------------------------------

bool Preferences::logToDiskCore() const { return get(&Data::logToDiskCore); }

void Preferences::setLogToDiskCore(bool val) { set(&Data::logToDiskCore, val); }

bool Preferences::logToDiskGui() const { return get(&Data::logToDiskGui); }

void Preferences::setLogToDiskGui(bool val) { set(&Data::logToDiskGui, val); }

uint32 Preferences::maxLogFileSize() const { return get(&Data::maxLogFileSize); }

void Preferences::setMaxLogFileSize(uint32 val) { set(&Data::maxLogFileSize, val); }

bool Preferences::verbose() const { return get(&Data::verbose); }

void Preferences::setVerbose(bool val) { set(&Data::verbose, val); }

bool Preferences::logPublicIP() const { return get(&Data::logPublicIP); }

void Preferences::setLogPublicIP(bool val) { set(&Data::logPublicIP, val); }

bool Preferences::logFakeCheckShared() const { return get(&Data::logFakeCheckShared); }

void Preferences::setLogFakeCheckShared(bool val) { set(&Data::logFakeCheckShared, val); }

bool Preferences::kadVerboseLog() const { return get(&Data::kadVerboseLog); }

void Preferences::setKadVerboseLog(bool val) { set(&Data::kadVerboseLog, val); }

bool Preferences::serverVerboseLog() const { return get(&Data::serverVerboseLog); }

void Preferences::setServerVerboseLog(bool val) { set(&Data::serverVerboseLog, val); }

bool Preferences::btVerboseLog() const { return get(&Data::btVerboseLog); }

void Preferences::setBtVerboseLog(bool val) { set(&Data::btVerboseLog, val); }

bool Preferences::btPeerConnectLog() const { return get(&Data::btPeerConnectLog); }

void Preferences::setBtPeerConnectLog(bool val) { set(&Data::btPeerConnectLog, val); }

bool Preferences::usenetVerboseLog() const { return get(&Data::usenetVerboseLog); }

void Preferences::setUsenetVerboseLog(bool val) { set(&Data::usenetVerboseLog, val); }

bool Preferences::sharedFilesVerboseLog() const { return get(&Data::sharedFilesVerboseLog); }

void Preferences::setSharedFilesVerboseLog(bool val) { set(&Data::sharedFilesVerboseLog, val); }

bool Preferences::ussVerboseLog() const { return get(&Data::ussVerboseLog); }

void Preferences::setUssVerboseLog(bool val) { set(&Data::ussVerboseLog, val); }

bool Preferences::hosterVerboseLog() const { return get(&Data::hosterVerboseLog); }

void Preferences::setHosterVerboseLog(bool val) { set(&Data::hosterVerboseLog, val); }

bool Preferences::ed3kVerboseLog() const { return get(&Data::ed3kVerboseLog); }

void Preferences::setEd3kVerboseLog(bool val) { set(&Data::ed3kVerboseLog, val); }

uint32 Preferences::maxLogLines() const { return get(&Data::maxLogLines); }
uint32 Preferences::stallSleepGapSecs() const { return get(&Data::stallSleepGapSecs); }

void Preferences::setMaxLogLines(uint32 val) { set(&Data::maxLogLines, val); }


bool Preferences::logSourceExchange() const { return get(&Data::logSourceExchange); }

void Preferences::setLogSourceExchange(bool val) { set(&Data::logSourceExchange, val); }

bool Preferences::logBannedClients() const { return get(&Data::logBannedClients); }

void Preferences::setLogBannedClients(bool val) { set(&Data::logBannedClients, val); }

bool Preferences::logRatingDescReceived() const { return get(&Data::logRatingDescReceived); }

void Preferences::setLogRatingDescReceived(bool val) { set(&Data::logRatingDescReceived, val); }

bool Preferences::logSecureIdent() const { return get(&Data::logSecureIdent); }

void Preferences::setLogSecureIdent(bool val) { set(&Data::logSecureIdent, val); }

bool Preferences::logFilteredIPs() const { return get(&Data::logFilteredIPs); }

void Preferences::setLogFilteredIPs(bool val) { set(&Data::logFilteredIPs, val); }

bool Preferences::logFileSaving() const { return get(&Data::logFileSaving); }

void Preferences::setLogFileSaving(bool val) { set(&Data::logFileSaving, val); }

bool Preferences::logA4AF() const { return get(&Data::logA4AF); }

void Preferences::setLogA4AF(bool val) { set(&Data::logA4AF, val); }

bool Preferences::logUlDlEvents() const { return get(&Data::logUlDlEvents); }

void Preferences::setLogUlDlEvents(bool val) { set(&Data::logUlDlEvents, val); }

bool Preferences::logRawSocketPackets() const { return get(&Data::logRawSocketPackets); }

void Preferences::setLogRawSocketPackets(bool val) { set(&Data::logRawSocketPackets, val); }

bool Preferences::logMemoryUsage() const { return get(&Data::logMemoryUsage); }

void Preferences::setLogMemoryUsage(bool val) { set(&Data::logMemoryUsage, val); }

bool Preferences::logWebServer() const { return get(&Data::logWebServer); }

void Preferences::setLogWebServer(bool val) { set(&Data::logWebServer, val); }

bool Preferences::enableIpcLog() const { return get(&Data::enableIpcLog); }
void Preferences::setEnableIpcLog(bool val) { set(&Data::enableIpcLog, val); }
bool Preferences::showUsenetLog() const { return get(&Data::showUsenetLog); }
void Preferences::setShowUsenetLog(bool val) { set(&Data::showUsenetLog, val); }
bool Preferences::startCoreWithConsole() const { return get(&Data::startCoreWithConsole); }
void Preferences::setStartCoreWithConsole(bool val) { set(&Data::startCoreWithConsole, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Files
// ---------------------------------------------------------------------------

uint16 Preferences::maxSourcesPerFile() const
{
    return getScheduled(&Data::maxSourcesPerFile, &ScheduledLimits::maxSourcesPerFile);
}

uint16 Preferences::configuredMaxSourcesPerFile() const { return get(&Data::maxSourcesPerFile); }

void Preferences::setMaxSourcesPerFile(uint16 val) { set(&Data::maxSourcesPerFile, val); }

bool Preferences::useICH() const { return get(&Data::useICH); }

void Preferences::setUseICH(bool val) { set(&Data::useICH, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Transfer
// ---------------------------------------------------------------------------

uint32 Preferences::fileBufferSize() const { return get(&Data::fileBufferSize); }

void Preferences::setFileBufferSize(uint32 val) { set(&Data::fileBufferSize, val); }

uint32 Preferences::fileBufferTimeLimit() const { return get(&Data::fileBufferTimeLimit); }

void Preferences::setFileBufferTimeLimit(uint32 val) { set(&Data::fileBufferTimeLimit, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Extended (PPgTweaks)
// ---------------------------------------------------------------------------

bool Preferences::useCreditSystem() const { return get(&Data::useCreditSystem); }

void Preferences::setUseCreditSystem(bool val) { set(&Data::useCreditSystem, val); }

bool Preferences::banRepeatChunkRequests() const { return get(&Data::banRepeatChunkRequests); }

void Preferences::setBanRepeatChunkRequests(bool val) { set(&Data::banRepeatChunkRequests, val); }

bool Preferences::a4afSaveCpu() const { return get(&Data::a4afSaveCpu); }

void Preferences::setA4afSaveCpu(bool val) { set(&Data::a4afSaveCpu, val); }

bool Preferences::autoArchivePreviewStart() const { return get(&Data::autoArchivePreviewStart); }

void Preferences::setAutoArchivePreviewStart(bool val) { set(&Data::autoArchivePreviewStart, val); }

QString Preferences::ed2kHostname() const { return get(&Data::ed2kHostname); }

void Preferences::setEd2kHostname(const QString& val) { set(&Data::ed2kHostname, val); }

bool Preferences::ed2kLinkAdvertiseIPv6() const { return get(&Data::ed2kLinkAdvertiseIPv6); }

void Preferences::setEd2kLinkAdvertiseIPv6(bool val) { set(&Data::ed2kLinkAdvertiseIPv6, val); }

bool Preferences::showExtControls() const { return get(&Data::showExtControls); }

void Preferences::setShowExtControls(bool val) { set(&Data::showExtControls, val); }

int Preferences::commitFiles() const { return get(&Data::commitFiles); }

void Preferences::setCommitFiles(int val) { set(&Data::commitFiles, val); }

int Preferences::hashingDiskLoad() const { return get(&Data::hashingDiskLoad); }

void Preferences::setHashingDiskLoad(int val) { set(&Data::hashingDiskLoad, std::clamp(val, 10, 100)); }

int Preferences::extractMetaData() const { return get(&Data::extractMetaData); }

void Preferences::setExtractMetaData(int val) { set(&Data::extractMetaData, val); }

uint32 Preferences::queueSize() const { return get(&Data::queueSize); }

void Preferences::setQueueSize(uint32 val) { set(&Data::queueSize, val); }

uint32 Preferences::uploadSlotTargetRate() const { return get(&Data::uploadSlotTargetRate); }

void Preferences::setUploadSlotTargetRate(uint32 val)
{
    set(&Data::uploadSlotTargetRate, val ? std::clamp(val, kMinUploadSlotTargetRate, kMaxUploadSlotTargetRate) : 0);
}

uint32 Preferences::powerShareMode() const { return get(&Data::powerShareMode); }
void Preferences::setPowerShareMode(uint32 val) { set(&Data::powerShareMode, val <= 2 ? val : 0); }
uint32 Preferences::powerShareOnSources() const { return get(&Data::powerShareOnSources); }
void Preferences::setPowerShareOnSources(uint32 val) { set(&Data::powerShareOnSources, std::clamp<uint32>(val, 1, 500)); }
uint32 Preferences::powerShareOffSources() const { return get(&Data::powerShareOffSources); }
void Preferences::setPowerShareOffSources(uint32 val) { set(&Data::powerShareOffSources, std::clamp<uint32>(val, 2, 1000)); }
uint32 Preferences::powerShareStopCopies() const { return get(&Data::powerShareStopCopies); }
void Preferences::setPowerShareStopCopies(uint32 val) { set(&Data::powerShareStopCopies, std::min<uint32>(val, 1000)); }
QString Preferences::powerShareKeywords() const { return get(&Data::powerShareKeywords); }
void Preferences::setPowerShareKeywords(const QString& val) { set(&Data::powerShareKeywords, val.trimmed()); }
uint32 Preferences::powerShareSlotPercent() const { return get(&Data::powerShareSlotPercent); }
void Preferences::setPowerShareSlotPercent(uint32 val) { set(&Data::powerShareSlotPercent, std::clamp<uint32>(val, 10, 100)); }

bool Preferences::completionCommandEnabled() const { return get(&Data::completionCommandEnabled); }
void Preferences::setCompletionCommandEnabled(bool val) { set(&Data::completionCommandEnabled, val); }
QString Preferences::completionCommand() const { return get(&Data::completionCommand); }
void Preferences::setCompletionCommand(const QString& val) { set(&Data::completionCommand, val.trimmed().left(4096)); }
uint32 Preferences::completionCommandNetworks() const { return get(&Data::completionCommandNetworks); }
void Preferences::setCompletionCommandNetworks(uint32 val) { set(&Data::completionCommandNetworks, val & CompletedDownload::AllNetworks); }

bool Preferences::uploadUnderfillSlots() const { return get(&Data::uploadUnderfillSlots); }

void Preferences::setUploadUnderfillSlots(bool val) { set(&Data::uploadUnderfillSlots, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Upload SpeedSense (USS)
// ---------------------------------------------------------------------------

bool Preferences::dynUpEnabled() const { return get(&Data::dynUpEnabled); }

// MFC CPreferences::IsDynUpEnabled: with no line capacity given there is nothing else
// to size the upload by.
bool Preferences::isDynUpEnabled() const { return dynUpEnabled() || maxGraphUploadRate() == 0; }

void Preferences::setDynUpEnabled(bool val) { set(&Data::dynUpEnabled, val); }

int Preferences::dynUpPingTolerance() const { return get(&Data::dynUpPingTolerance); }

void Preferences::setDynUpPingTolerance(int val) { set(&Data::dynUpPingTolerance, val); }

int Preferences::dynUpPingToleranceMs() const { return get(&Data::dynUpPingToleranceMs); }

void Preferences::setDynUpPingToleranceMs(int val) { set(&Data::dynUpPingToleranceMs, val); }

bool Preferences::dynUpUseMillisecondPingTolerance() const { return get(&Data::dynUpUseMillisecondPingTolerance); }

void Preferences::setDynUpUseMillisecondPingTolerance(bool val) { set(&Data::dynUpUseMillisecondPingTolerance, val); }

int Preferences::dynUpGoingUpDivider() const { return get(&Data::dynUpGoingUpDivider); }

void Preferences::setDynUpGoingUpDivider(int val) { set(&Data::dynUpGoingUpDivider, val); }

int Preferences::dynUpGoingDownDivider() const { return get(&Data::dynUpGoingDownDivider); }

void Preferences::setDynUpGoingDownDivider(int val) { set(&Data::dynUpGoingDownDivider, val); }

int Preferences::dynUpNumberOfPings() const { return get(&Data::dynUpNumberOfPings); }

void Preferences::setDynUpNumberOfPings(int val) { set(&Data::dynUpNumberOfPings, val); }

bool Preferences::allocFullFile() const { return get(&Data::allocFullFile); }

void Preferences::setAllocFullFile(bool val) { set(&Data::allocFullFile, val); }

#ifdef Q_OS_WIN


bool Preferences::sparsePartFiles() const { return get(&Data::sparsePartFiles); }

void Preferences::setSparsePartFiles(bool val) { set(&Data::sparsePartFiles, val); }

bool Preferences::resolveShellLinks() const { return get(&Data::resolveShellLinks); }

void Preferences::setResolveShellLinks(bool val) { set(&Data::resolveShellLinks, val); }

int Preferences::multiUserSharing() const { return get(&Data::multiUserSharing); }

void Preferences::setMultiUserSharing(int val) { set(&Data::multiUserSharing, val); }

#endif // Q_OS_WIN

// ---------------------------------------------------------------------------
// Getters / setters — Statistics
// ---------------------------------------------------------------------------

float Preferences::connMaxDownRate() const { return get(&Data::connMaxDownRate); }

void Preferences::setConnMaxDownRate(float val) { set(&Data::connMaxDownRate, val); }

float Preferences::connAvgDownRate() const { return get(&Data::connAvgDownRate); }

void Preferences::setConnAvgDownRate(float val) { set(&Data::connAvgDownRate, val); }

float Preferences::connMaxAvgDownRate() const { return get(&Data::connMaxAvgDownRate); }

void Preferences::setConnMaxAvgDownRate(float val) { set(&Data::connMaxAvgDownRate, val); }

float Preferences::connAvgUpRate() const { return get(&Data::connAvgUpRate); }

void Preferences::setConnAvgUpRate(float val) { set(&Data::connAvgUpRate, val); }

float Preferences::connMaxAvgUpRate() const { return get(&Data::connMaxAvgUpRate); }

void Preferences::setConnMaxAvgUpRate(float val) { set(&Data::connMaxAvgUpRate, val); }

float Preferences::connMaxUpRate() const { return get(&Data::connMaxUpRate); }

void Preferences::setConnMaxUpRate(float val) { set(&Data::connMaxUpRate, val); }

uint32 Preferences::statsAverageMinutes() const { return get(&Data::statsAverageMinutes); }

void Preferences::setStatsAverageMinutes(uint32 val) { set(&Data::statsAverageMinutes, val); }

uint32 Preferences::graphsUpdateSec() const { return get(&Data::graphsUpdateSec); }

void Preferences::setGraphsUpdateSec(uint32 val) { set(&Data::graphsUpdateSec, val); }

uint32 Preferences::statsUpdateSec() const { return get(&Data::statsUpdateSec); }

void Preferences::setStatsUpdateSec(uint32 val) { set(&Data::statsUpdateSec, val); }

bool Preferences::fillGraphs() const { return get(&Data::fillGraphs); }

void Preferences::setFillGraphs(bool val) { set(&Data::fillGraphs, val); }

uint32 Preferences::statsConnectionsMax() const { return get(&Data::statsConnectionsMax); }

void Preferences::setStatsConnectionsMax(uint32 val) { set(&Data::statsConnectionsMax, val); }

uint32 Preferences::statsConnectionsRatio() const { return get(&Data::statsConnectionsRatio); }

void Preferences::setStatsConnectionsRatio(uint32 val) { set(&Data::statsConnectionsRatio, val); }

uint32 Preferences::statsSaveInterval() const { return get(&Data::statsSaveInterval); }

void Preferences::setStatsSaveInterval(uint32 val) { set(&Data::statsSaveInterval, val); }

uint64 Preferences::statsLastReset() const { return get(&Data::statsLastReset); }

void Preferences::setStatsLastReset(uint64 val) { set<uint64>(&Data::statsLastReset, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Cumulative Statistics
// ---------------------------------------------------------------------------

// Macro to reduce boilerplate for trivial getter/setter pairs. Routes through
// the get()/set() templates so locking lives in exactly one place.
#define PREF_GET_SET(Type, Name)                                     \
    Type Preferences::Name() const { return get(&Data::Name); }      \
    void Preferences::set##Name(Type val) { set<Type>(&Data::Name, val); }

// Helper with capital first letter for setter name
#define PREF_GS(Type, name, Name)                                    \
    Type Preferences::name() const { return get(&Data::name); }      \
    void Preferences::set##Name(Type val) { set<Type>(&Data::name, val); }

PREF_GS(uint64, cumTotalUploaded, CumTotalUploaded)
PREF_GS(uint64, cumTotalDownloaded, CumTotalDownloaded)
PREF_GS(uint64, cumTotalUploadedToFriend, CumTotalUploadedToFriend)

PREF_GS(uint32, cumUpSuccessfulSessions, CumUpSuccessfulSessions)
PREF_GS(uint32, cumUpFailedSessions, CumUpFailedSessions)
PREF_GS(uint32, cumUpAvgTime, CumUpAvgTime)

PREF_GS(uint32, cumDownSuccessfulSessions, CumDownSuccessfulSessions)
PREF_GS(uint32, cumDownFailedSessions, CumDownFailedSessions)
PREF_GS(uint32, cumDownCompletedFiles, CumDownCompletedFiles)
PREF_GS(uint32, cumDownAvgTime, CumDownAvgTime)

PREF_GS(uint64, cumUpOverheadTotal, CumUpOverheadTotal)
PREF_GS(uint64, cumUpOverheadTotalPackets, CumUpOverheadTotalPackets)
PREF_GS(uint64, cumUpOverheadFileReq, CumUpOverheadFileReq)
PREF_GS(uint64, cumUpOverheadFileReqPackets, CumUpOverheadFileReqPackets)
PREF_GS(uint64, cumUpOverheadSrcExch, CumUpOverheadSrcExch)
PREF_GS(uint64, cumUpOverheadSrcExchPackets, CumUpOverheadSrcExchPackets)
PREF_GS(uint64, cumUpOverheadServer, CumUpOverheadServer)
PREF_GS(uint64, cumUpOverheadServerPackets, CumUpOverheadServerPackets)
PREF_GS(uint64, cumUpOverheadKad, CumUpOverheadKad)
PREF_GS(uint64, cumUpOverheadKadPackets, CumUpOverheadKadPackets)

PREF_GS(uint64, cumDownOverheadTotal, CumDownOverheadTotal)
PREF_GS(uint64, cumDownOverheadTotalPackets, CumDownOverheadTotalPackets)
PREF_GS(uint64, cumDownOverheadFileReq, CumDownOverheadFileReq)
PREF_GS(uint64, cumDownOverheadFileReqPackets, CumDownOverheadFileReqPackets)
PREF_GS(uint64, cumDownOverheadSrcExch, CumDownOverheadSrcExch)
PREF_GS(uint64, cumDownOverheadSrcExchPackets, CumDownOverheadSrcExchPackets)
PREF_GS(uint64, cumDownOverheadServer, CumDownOverheadServer)
PREF_GS(uint64, cumDownOverheadServerPackets, CumDownOverheadServerPackets)
PREF_GS(uint64, cumDownOverheadKad, CumDownOverheadKad)
PREF_GS(uint64, cumDownOverheadKadPackets, CumDownOverheadKadPackets)

PREF_GS(uint32, cumConnPeak, CumConnPeak)
PREF_GS(uint32, cumConnMaxLimitReached, CumConnMaxLimitReached)
PREF_GS(uint32, cumConnReconnects, CumConnReconnects)
PREF_GS(uint32, cumConnAvgConnections, CumConnAvgConnections)

PREF_GS(uint64, cumRunTime, CumRunTime)
PREF_GS(uint64, cumTransferTime, CumTransferTime)
PREF_GS(uint64, cumUploadTime, CumUploadTime)
PREF_GS(uint64, cumDownloadTime, CumDownloadTime)
PREF_GS(uint64, cumServerDuration, CumServerDuration)

PREF_GS(uint64, cumCompressionGain, CumCompressionGain)
PREF_GS(uint64, cumCorruptionLoss, CumCorruptionLoss)
PREF_GS(uint32, cumIchPartsSaved, CumIchPartsSaved)

PREF_GS(uint64, cumUpEmule, CumUpEmule)
PREF_GS(uint64, cumUpEDHybrid, CumUpEDHybrid)
PREF_GS(uint64, cumUpEDonkey, CumUpEDonkey)
PREF_GS(uint64, cumUpAMule, CumUpAMule)
PREF_GS(uint64, cumUpMLdonkey, CumUpMLdonkey)
PREF_GS(uint64, cumUpShareaza, CumUpShareaza)
PREF_GS(uint64, cumUpEMCompat, CumUpEMCompat)
PREF_GS(uint64, cumUpEmuleQt, CumUpEmuleQt)

PREF_GS(uint64, cumDownEmule, CumDownEmule)
PREF_GS(uint64, cumDownEDHybrid, CumDownEDHybrid)
PREF_GS(uint64, cumDownEDonkey, CumDownEDonkey)
PREF_GS(uint64, cumDownAMule, CumDownAMule)
PREF_GS(uint64, cumDownMLdonkey, CumDownMLdonkey)
PREF_GS(uint64, cumDownShareaza, CumDownShareaza)
PREF_GS(uint64, cumDownEMCompat, CumDownEMCompat)
PREF_GS(uint64, cumDownEmuleQt, CumDownEmuleQt)
PREF_GS(uint64, cumDownURL, CumDownURL)

PREF_GS(uint64, cumUpPort4662, CumUpPort4662)
PREF_GS(uint64, cumUpPortOther, CumUpPortOther)
PREF_GS(uint64, cumDownPort4662, CumDownPort4662)
PREF_GS(uint64, cumDownPortOther, CumDownPortOther)

PREF_GS(uint64, cumUpFromFile, CumUpFromFile)
PREF_GS(uint64, cumUpFromPartfile, CumUpFromPartfile)
HttpCacheCounters Preferences::cumHttpCache() const { return get(&Data::cumHttpCache); }
void Preferences::setCumHttpCache(const HttpCacheCounters& val) { set(&Data::cumHttpCache, val); }

UsenetCounters Preferences::cumUsenet() const { return get(&Data::cumUsenet); }
void Preferences::setCumUsenet(const UsenetCounters& val) { set(&Data::cumUsenet, val); }
IndexerCounters Preferences::cumIndexer() const { return get(&Data::cumIndexer); }
void Preferences::setCumIndexer(const IndexerCounters& val) { set(&Data::cumIndexer, val); }
KadCounters Preferences::cumKad() const { return get(&Data::cumKad); }
void Preferences::setCumKad(const KadCounters& val) { set(&Data::cumKad, val); }
NattCounters Preferences::cumNatt() const { return get(&Data::cumNatt); }
void Preferences::setCumNatt(const NattCounters& val) { set(&Data::cumNatt, val); }
Ed2kRouteCounters Preferences::cumEd2kRoute() const { return get(&Data::cumEd2kRoute); }
void Preferences::setCumEd2kRoute(const Ed2kRouteCounters& val) { set(&Data::cumEd2kRoute, val); }
BtCounters Preferences::cumBt() const { return get(&Data::cumBt); }
void Preferences::setCumBt(const BtCounters& val) { set(&Data::cumBt, val); }
HosterCounters Preferences::cumHoster() const { return get(&Data::cumHoster); }
void Preferences::setCumHoster(const HosterCounters& val) { set(&Data::cumHoster, val); }
Ed3kCounters Preferences::cumEd3k() const { return get(&Data::cumEd3k); }
void Preferences::setCumEd3k(const Ed3kCounters& val) { set(&Data::cumEd3k, val); }

PREF_GS(uint32, recMaxWorkingServers, RecMaxWorkingServers)
PREF_GS(uint32, recMaxUsersOnline, RecMaxUsersOnline)
PREF_GS(uint32, recMaxFilesAvail, RecMaxFilesAvail)
PREF_GS(uint64, recMaxSharedFiles, RecMaxSharedFiles)
PREF_GS(uint64, recMaxSharedSize, RecMaxSharedSize)
PREF_GS(uint64, recMaxAvgFileSize, RecMaxAvgFileSize)
PREF_GS(uint64, recMaxLargestFile, RecMaxLargestFile)

#undef PREF_GET_SET
#undef PREF_GS

namespace {

// A statistics value as YAML: a counter block becomes a nested map keyed by its
// field walk, anything else is a plain scalar.
template<class T>
void emitStatValue(YAML::Emitter& out, const T& value)
{
    if constexpr (CounterBlock<T>) {
        out << YAML::BeginMap;
        T::forEachField([&](const char* key, uint64 T::* m, CounterAgg) {
            out << YAML::Key << key << YAML::Value << value.*m;
        });
        out << YAML::EndMap;
    } else {
        out << value;
    }
}

// The inverse. A missing node or key keeps @p fallback, like as<T>(fallback).
template<class T>
[[nodiscard]] T readStatValue(const YAML::Node& node, const T& fallback)
{
    if constexpr (CounterBlock<T>) {
        T out = fallback;
        if (node && node.IsMap()) {
            T::forEachField([&](const char* key, uint64 T::* m, CounterAgg) {
                out.*m = node[key].template as<uint64>(out.*m);
            });
        }
        return out;
    } else {
        return node.template as<T>(fallback);
    }
}

} // namespace

// The one and only list of what "cumulative statistics" means. Templated on the
// Data type so the same walk serves a mutating visitor (reset, restore) and a
// const one (backup); anything added to the cumulative block belongs here and
// nowhere else.
template<class D, class F>
void Preferences::forEachCumulativeStat(D& d, F&& f)
{
    f("cumTotalUploaded", d.cumTotalUploaded);
    f("cumTotalDownloaded", d.cumTotalDownloaded);
    f("cumTotalUploadedToFriend", d.cumTotalUploadedToFriend);

    f("cumUpSuccessfulSessions", d.cumUpSuccessfulSessions);
    f("cumUpFailedSessions", d.cumUpFailedSessions);
    f("cumUpAvgTime", d.cumUpAvgTime);
    f("cumDownSuccessfulSessions", d.cumDownSuccessfulSessions);
    f("cumDownFailedSessions", d.cumDownFailedSessions);
    f("cumDownCompletedFiles", d.cumDownCompletedFiles);
    f("cumDownAvgTime", d.cumDownAvgTime);

    f("cumUpOverheadTotal", d.cumUpOverheadTotal);
    f("cumUpOverheadTotalPackets", d.cumUpOverheadTotalPackets);
    f("cumUpOverheadFileReq", d.cumUpOverheadFileReq);
    f("cumUpOverheadFileReqPackets", d.cumUpOverheadFileReqPackets);
    f("cumUpOverheadSrcExch", d.cumUpOverheadSrcExch);
    f("cumUpOverheadSrcExchPackets", d.cumUpOverheadSrcExchPackets);
    f("cumUpOverheadServer", d.cumUpOverheadServer);
    f("cumUpOverheadServerPackets", d.cumUpOverheadServerPackets);
    f("cumUpOverheadKad", d.cumUpOverheadKad);
    f("cumUpOverheadKadPackets", d.cumUpOverheadKadPackets);

    f("cumDownOverheadTotal", d.cumDownOverheadTotal);
    f("cumDownOverheadTotalPackets", d.cumDownOverheadTotalPackets);
    f("cumDownOverheadFileReq", d.cumDownOverheadFileReq);
    f("cumDownOverheadFileReqPackets", d.cumDownOverheadFileReqPackets);
    f("cumDownOverheadSrcExch", d.cumDownOverheadSrcExch);
    f("cumDownOverheadSrcExchPackets", d.cumDownOverheadSrcExchPackets);
    f("cumDownOverheadServer", d.cumDownOverheadServer);
    f("cumDownOverheadServerPackets", d.cumDownOverheadServerPackets);
    f("cumDownOverheadKad", d.cumDownOverheadKad);
    f("cumDownOverheadKadPackets", d.cumDownOverheadKadPackets);

    f("cumConnPeak", d.cumConnPeak);
    f("cumConnMaxLimitReached", d.cumConnMaxLimitReached);
    f("cumConnReconnects", d.cumConnReconnects);
    f("cumConnAvgConnections", d.cumConnAvgConnections);

    f("cumRunTime", d.cumRunTime);
    f("cumTransferTime", d.cumTransferTime);
    f("cumUploadTime", d.cumUploadTime);
    f("cumDownloadTime", d.cumDownloadTime);
    f("cumServerDuration", d.cumServerDuration);

    f("cumCompressionGain", d.cumCompressionGain);
    f("cumCorruptionLoss", d.cumCorruptionLoss);
    f("cumIchPartsSaved", d.cumIchPartsSaved);

    f("cumUpEmule", d.cumUpEmule);
    f("cumUpEDHybrid", d.cumUpEDHybrid);
    f("cumUpEDonkey", d.cumUpEDonkey);
    f("cumUpAMule", d.cumUpAMule);
    f("cumUpMLdonkey", d.cumUpMLdonkey);
    f("cumUpShareaza", d.cumUpShareaza);
    f("cumUpEMCompat", d.cumUpEMCompat);
    f("cumUpEmuleQt", d.cumUpEmuleQt);

    f("cumDownEmule", d.cumDownEmule);
    f("cumDownEDHybrid", d.cumDownEDHybrid);
    f("cumDownEDonkey", d.cumDownEDonkey);
    f("cumDownAMule", d.cumDownAMule);
    f("cumDownMLdonkey", d.cumDownMLdonkey);
    f("cumDownShareaza", d.cumDownShareaza);
    f("cumDownEMCompat", d.cumDownEMCompat);
    f("cumDownEmuleQt", d.cumDownEmuleQt);
    f("cumDownURL", d.cumDownURL);

    f("cumUpPort4662", d.cumUpPort4662);
    f("cumUpPortOther", d.cumUpPortOther);
    f("cumDownPort4662", d.cumDownPort4662);
    f("cumDownPortOther", d.cumDownPortOther);

    f("cumUpFromFile", d.cumUpFromFile);
    f("cumUpFromPartfile", d.cumUpFromPartfile);

    // Whole blocks, written as nested maps (emitStatValue/readStatValue).
    f("cumHttpCache", d.cumHttpCache);
    f("cumUsenet", d.cumUsenet);
    f("cumIndexer", d.cumIndexer);
    f("cumKad", d.cumKad);
    f("cumNatt", d.cumNatt);
    f("cumEd2kRoute", d.cumEd2kRoute);
    f("cumBt", d.cumBt);
    f("cumHoster", d.cumHoster);
    f("cumEd3k", d.cumEd3k);

    // The cumulative rates are records rather than sums, but MFC clears them
    // with the rest (srchybrid/Preferences.cpp:1140-1163), so they travel with
    // the cumulative block through backup and restore too.
    f("connMaxDownRate", d.connMaxDownRate);
    f("connAvgDownRate", d.connAvgDownRate);
    f("connMaxAvgDownRate", d.connMaxAvgDownRate);
    f("connAvgUpRate", d.connAvgUpRate);
    f("connMaxAvgUpRate", d.connMaxAvgUpRate);
    f("connMaxUpRate", d.connMaxUpRate);
}

template<class D, class F>
void Preferences::forEachStatRecord(D& d, F&& f)
{
    f("recMaxWorkingServers", d.recMaxWorkingServers);
    f("recMaxUsersOnline", d.recMaxUsersOnline);
    f("recMaxFilesAvail", d.recMaxFilesAvail);
    f("recMaxSharedFiles", d.recMaxSharedFiles);
    f("recMaxSharedSize", d.recMaxSharedSize);
    f("recMaxAvgFileSize", d.recMaxAvgFileSize);
    f("recMaxLargestFile", d.recMaxLargestFile);
}

void Preferences::resetCumulativeStats(uint64 now)
{
    QWriteLocker lock(&m_lock);
    Data& d = *m_data;

    forEachCumulativeStat(d, [](const char*, auto& value) { value = {}; });
    d.statsLastReset = now;
}

QString Preferences::cumulativeStatsBackupPath() const
{
    // Next to the preferences file it mirrors, not next to configDir(): a
    // --config run must not reach into the default directory's backup.
    const QString dir = m_filePath.isEmpty() ? configDir() : QFileInfo(m_filePath).absolutePath();
    return dir + QStringLiteral("/statsbackup.yml");
}

bool Preferences::hasCumulativeStatsBackup() const
{
    // looked once; only backup/restore below change it while running
    int state = m_statsBackupState.load(std::memory_order_relaxed);
    if (state < 0) {
        state = QFileInfo::exists(cumulativeStatsBackupPath()) ? 1 : 0;
        m_statsBackupState.store(state, std::memory_order_relaxed);
    }
    return state == 1;
}

bool Preferences::backupCumulativeStats() const
{
    // Resolve the path before locking: it reads configDir(), which locks too, and
    // m_lock is not recursive.
    const QString path = cumulativeStatsBackupPath();
    QReadLocker lock(&m_lock);
    const bool ok = writeStatsBackup(*m_data, path);
    m_statsBackupState.store(-1, std::memory_order_relaxed);
    return ok;
}

bool Preferences::restoreCumulativeStats()
{
    const QString path = cumulativeStatsBackupPath();
    m_statsBackupState.store(-1, std::memory_order_relaxed);
    if (!QFileInfo::exists(path))
        return false;

    QWriteLocker lock(&m_lock);
    Data& d = *m_data;

    // Stash what we are about to overwrite before reading, so a restore can
    // itself be undone by restoring again (MFC renames statbkuptmp.ini over
    // statbkup.ini at the end of LoadStats, srchybrid/Preferences.cpp:1330-1334).
    const QString tmpPath = path + QStringLiteral(".undo");
    if (!writeStatsBackup(d, tmpPath))
        return false;

    // a damaged backup (crash before the OS wrote it) is not restored
    const auto parsed = readIntactYaml(path);
    if (!parsed) {
        logError(QStringLiteral("Failed to read statistics backup %1: %2").arg(path, parsed.error()));
        QFile::remove(tmpPath);
        return false;
    }

    try {
        const YAML::Node& root = *parsed;

        forEachCumulativeStat(d, [&root](const char* key, auto& value) {
            value = readStatValue(root[key], value);
        });

        // Records are merged, not overwritten: a record set after the reset is
        // still a record (MFC's "Smart Load For Restores", :1299).
        forEachStatRecord(d, [&root](const char* key, auto& value) {
            value = std::max(value, root[key].as<std::decay_t<decltype(value)>>(value));
        });

        d.statsLastReset = root["statsLastReset"].as<uint64>(d.statsLastReset);
    } catch (const YAML::Exception& ex) {
        logError(QStringLiteral("Failed to read statistics backup %1: %2")
                     .arg(path, QString::fromStdString(ex.what())));
        QFile::remove(tmpPath);
        return false;
    }

    QFile::remove(path);
    if (!QFile::rename(tmpPath, path)) {
        logError(QStringLiteral("Failed to swap the statistics backup: %1").arg(tmpPath));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Getters / setters — HTTP Cache
// ---------------------------------------------------------------------------

bool Preferences::httpCacheEnabled() const { return get(&Data::httpCacheEnabled); }

void Preferences::setHttpCacheEnabled(bool val) { set(&Data::httpCacheEnabled, val); }

bool Preferences::httpCacheAllowDownload() const { return get(&Data::httpCacheAllowDownload); }

void Preferences::setHttpCacheAllowDownload(bool val) { set(&Data::httpCacheAllowDownload, val); }

bool Preferences::httpCacheAllowUpload() const { return get(&Data::httpCacheAllowUpload); }

void Preferences::setHttpCacheAllowUpload(bool val) { set(&Data::httpCacheAllowUpload, val); }

bool Preferences::httpCacheAllowRelay() const { return get(&Data::httpCacheAllowRelay); }

void Preferences::setHttpCacheAllowRelay(bool val) { set(&Data::httpCacheAllowRelay, val); }

bool Preferences::httpCachePublishToKad() const { return get(&Data::httpCachePublishToKad); }

void Preferences::setHttpCachePublishToKad(bool val) { set(&Data::httpCachePublishToKad, val); }

bool Preferences::httpCacheFetchFromKad() const { return get(&Data::httpCacheFetchFromKad); }

void Preferences::setHttpCacheFetchFromKad(bool val) { set(&Data::httpCacheFetchFromKad, val); }

QString Preferences::normalizeHttpCacheBaseUrl(const QString& val)
{
    QString clean = val.trimmed();
    while (clean.endsWith(QLatin1Char('/')))
        clean.chop(1);
    return clean;
}

bool Preferences::usenetEnabled() const { return get(&Data::usenetEnabled); }
void Preferences::setUsenetEnabled(bool val) { set(&Data::usenetEnabled, val); }

QList<NewsServer> Preferences::usenetServers() const
{
    return get(&Data::usenetServers);
}

void Preferences::setUsenetServers(const QList<NewsServer>& val)
{
    // On the way in, so every reader — the pool, the Options page, the IPC
    // handler — sees the same sanitised view and none of them has to re-check.
    set(&Data::usenetServers, sanitizeUsenetServers(val));
}

int Preferences::usenetRetryIntervalSeconds() const
{
    return get(&Data::usenetRetryIntervalSeconds);
}

void Preferences::setUsenetRetryIntervalSeconds(int val)
{
    set(&Data::usenetRetryIntervalSeconds, std::max(0, val));
}

int Preferences::usenetDownloadSharePercent() const
{
    return get(&Data::usenetDownloadSharePercent);
}

void Preferences::setUsenetDownloadSharePercent(int val)
{
    set(&Data::usenetDownloadSharePercent, std::clamp(val, 1, 99));
}

uint32 Preferences::usenetMaxDownloadKb() const
{
    return getScheduled(&Data::usenetMaxDownloadKb, &ScheduledLimits::usenetMaxDownloadKb);
}
uint32 Preferences::configuredUsenetMaxDownloadKb() const { return get(&Data::usenetMaxDownloadKb); }
void Preferences::setUsenetMaxDownloadKb(uint32 val) { set(&Data::usenetMaxDownloadKb, val); }

bool Preferences::usenetPar2Repair() const
{
    return get(&Data::usenetPar2Repair);
}

void Preferences::setUsenetPar2Repair(bool val)
{
    set(&Data::usenetPar2Repair, val);
}

bool Preferences::usenetPar2RenameFiles() const
{
    return get(&Data::usenetPar2RenameFiles);
}

void Preferences::setUsenetPar2RenameFiles(bool val)
{
    set(&Data::usenetPar2RenameFiles, val);
}

bool Preferences::usenetUnpack() const
{
    return get(&Data::usenetUnpack);
}

void Preferences::setUsenetUnpack(bool val)
{
    set(&Data::usenetUnpack, val);
}

bool Preferences::usenetCleanupAfterUnpack() const
{
    return get(&Data::usenetCleanupAfterUnpack);
}

void Preferences::setUsenetCleanupAfterUnpack(bool val)
{
    set(&Data::usenetCleanupAfterUnpack, val);
}

bool Preferences::usenetDirectUnpack() const
{
    return get(&Data::usenetDirectUnpack);
}

void Preferences::setUsenetDirectUnpack(bool val)
{
    set(&Data::usenetDirectUnpack, val);
}

bool Preferences::usenetEncryptedPreview() const
{
    return get(&Data::usenetEncryptedPreview);
}

void Preferences::setUsenetEncryptedPreview(bool val)
{
    set(&Data::usenetEncryptedPreview, val);
}

QString Preferences::usenetExternalUnpacker() const
{
    return get(&Data::usenetExternalUnpacker);
}

void Preferences::setUsenetExternalUnpacker(const QString& val)
{
    set(&Data::usenetExternalUnpacker, val);
}

int Preferences::usenetHealthCheck() const
{
    return get(&Data::usenetHealthCheck);
}

void Preferences::setUsenetHealthCheck(int val)
{
    set(&Data::usenetHealthCheck, std::clamp(val, 0, 2));
}

int Preferences::usenetHealthMinPercent() const
{
    return get(&Data::usenetHealthMinPercent);
}

void Preferences::setUsenetHealthMinPercent(int val)
{
    // 0 disables the pause without disabling the figure — a reasonable thing to
    // want: see the number, never be stopped by it.
    set(&Data::usenetHealthMinPercent, std::clamp(val, 0, 100));
}

bool Preferences::usenetAutoAddPaused() const
{
    return get(&Data::usenetAutoAddPaused);
}

void Preferences::setUsenetAutoAddPaused(bool val)
{
    set(&Data::usenetAutoAddPaused, val);
}

bool Preferences::usenetMetaSelectedFileOnly() const
{
    return get(&Data::usenetMetaSelectedFileOnly);
}

void Preferences::setUsenetMetaSelectedFileOnly(bool val)
{
    set(&Data::usenetMetaSelectedFileOnly, val);
}

bool Preferences::usenetPaused() const
{
    return get(&Data::usenetPaused);
}

void Preferences::setUsenetPaused(bool val)
{
    set(&Data::usenetPaused, val);
}

bool Preferences::usenetUseProxy() const
{
    return get(&Data::usenetUseProxy);
}

void Preferences::setUsenetUseProxy(bool val)
{
    set(&Data::usenetUseProxy, val);
}

bool Preferences::usenetSfvCheck() const
{
    return get(&Data::usenetSfvCheck);
}

void Preferences::setUsenetSfvCheck(bool val)
{
    set(&Data::usenetSfvCheck, val);
}

bool Preferences::usenetDirect() const
{
    return get(&Data::usenetDirect);
}

void Preferences::setUsenetDirect(bool val)
{
    set(&Data::usenetDirect, val);
}

bool Preferences::usenetShareFiles() const { return get(&Data::usenetShareFiles); }
void Preferences::setUsenetShareFiles(bool val) { set(&Data::usenetShareFiles, val); }

int Preferences::usenetUnrepairableAction() const
{
    return get(&Data::usenetUnrepairableAction);
}

void Preferences::setUsenetUnrepairableAction(int val)
{
    // Indexes a three-entry combo; anything else would silently mean "keep going".
    set(&Data::usenetUnrepairableAction, std::clamp(val, 0, 2));
}

bool Preferences::usenetDeobfuscateNames() const { return get(&Data::usenetDeobfuscateNames); }
void Preferences::setUsenetDeobfuscateNames(bool val) { set(&Data::usenetDeobfuscateNames, val); }

int Preferences::usenetPropagationDelayMinutes() const
{
    return get(&Data::usenetPropagationDelayMinutes);
}

void Preferences::setUsenetPropagationDelayMinutes(int val)
{
    set(&Data::usenetPropagationDelayMinutes, std::clamp(val, 0, kMaxUsenetPropagationDelayMinutes));
}

bool Preferences::usenetRetryOtherNzb() const { return get(&Data::usenetRetryOtherNzb); }
void Preferences::setUsenetRetryOtherNzb(bool val) { set(&Data::usenetRetryOtherNzb, val); }

int Preferences::usenetEpisodeDupes() const { return get(&Data::usenetEpisodeDupes); }
void Preferences::setUsenetEpisodeDupes(int val) { set(&Data::usenetEpisodeDupes, std::clamp(val, 0, 2)); }

int Preferences::usenetUnwantedAction() const
{
    return get(&Data::usenetUnwantedAction);
}

void Preferences::setUsenetUnwantedAction(int val)
{
    set(&Data::usenetUnwantedAction, std::clamp(val, 0, 2));
}

QString Preferences::usenetUnwantedExtensions() const
{
    return get(&Data::usenetUnwantedExtensions);
}

void Preferences::setUsenetUnwantedExtensions(const QString& val)
{
    set(&Data::usenetUnwantedExtensions, val.trimmed());
}

QString Preferences::usenetWatchDir() const
{
    return get(&Data::usenetWatchDir);
}

void Preferences::setUsenetWatchDir(const QString& val)
{
    set(&Data::usenetWatchDir, sanitizeWatchDir(val, configDir(), incomingDir(), tempDirs()));
}

QString Preferences::usenetDownloadDir() const
{
    return get(&Data::usenetDownloadDir);
}

void Preferences::setUsenetDownloadDir(const QString& val)
{
    // inside temp/config: the share walk skips those, so it would never be shared
    const QString dir = sanitizeWatchDir(val, configDir(), {}, tempDirs());
    if (dir.isEmpty() && !val.trimmed().isEmpty())
        logWarning(QStringLiteral("Usenet download folder refused (inside temp or config): %1").arg(val));
    set(&Data::usenetDownloadDir, dir);
}

QList<UsenetSubjectPattern> Preferences::usenetSubjectPatterns() const
{
    return get(&Data::usenetSubjectPatterns);
}

void Preferences::setUsenetSubjectPatterns(const QList<UsenetSubjectPattern>& val)
{
    // Sanitised before the lock: m_lock is not recursive.
    const QList<UsenetSubjectPattern> clean = sanitizeSubjectPatterns(val);
    set(&Data::usenetSubjectPatterns, clean);
    ++g_subjectPatternRevision;
}

quint64 Preferences::usenetSubjectPatternsRevision()
{
    return g_subjectPatternRevision.load(std::memory_order_relaxed);
}

QList<UsenetSubjectPattern> Preferences::sanitizeSubjectPatterns(
    const QList<UsenetSubjectPattern>& patterns)
{
    QList<UsenetSubjectPattern> out;
    QSet<QString> seen;

    for (const UsenetSubjectPattern& p : patterns) {
        UsenetSubjectPattern clean = p;
        clean.name = clean.name.trimmed();

        // The pattern is *not* trimmed. A regex can legitimately end in a
        // literal space or in " $", and quietly editing what the user wrote is
        // the exact kind of helpfulness this whole preference exists to avoid.
        if (!clean.isValid())
            continue;
        if (seen.contains(clean.key()))
            continue;
        if (out.size() >= kMaxSubjectPatterns)
            break;

        seen.insert(clean.key());
        out.append(std::move(clean));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Indexers (newznab / torznab)
// ---------------------------------------------------------------------------

QList<IndexerConfig> Preferences::indexers() const
{
    return get(&Data::indexers);
}

QList<IndexerFeed> Preferences::indexerFeeds() const
{
    return get(&Data::indexerFeeds);
}

void Preferences::setIndexerFeeds(const QList<IndexerFeed>& val)
{
    set(&Data::indexerFeeds, sanitizeFeeds(val));
}

QList<IndexerFeed> Preferences::sanitizeFeeds(const QList<IndexerFeed>& feeds)
{
    QList<IndexerFeed> clean;
    QSet<QString> seen;

    for (const auto& feed : feeds) {
        IndexerFeed entry = feed;
        entry.name = entry.name.trimmed();
        entry.url = entry.url.trimmed();

        if (!entry.isValid())
            continue;
        if (seen.contains(entry.key()))
            continue;
        seen.insert(entry.key());

        // Clamped here and not only in the dialog. A hand-edited file naming one
        // minute would poll a public indexer ninety-six times an hour, and the
        // usual answer to that is a banned account rather than a warning.
        entry.intervalMinutes = std::max(entry.intervalMinutes, IndexerFeed::kMinIntervalMinutes);
        if (entry.minSize < 0)
            entry.minSize = 0;
        if (entry.maxSize < 0)
            entry.maxSize = 0;
        if (entry.maxAgeDays < 0)
            entry.maxAgeDays = 0;
        entry.historyLimit = std::clamp(entry.historyLimit, 1, IndexerFeed::kMaxHistory);

        clean.append(entry);
        if (clean.size() >= kMaxFeeds)
            break;
    }

    return clean;
}

void Preferences::setIndexers(const QList<IndexerConfig>& val)
{
    set(&Data::indexers, sanitizeIndexers(val));
}

int Preferences::indexerResultLimit() const { return get(&Data::indexerResultLimit); }
void Preferences::setIndexerResultLimit(int val)
{
    set(&Data::indexerResultLimit, std::clamp(val, 10, 1000));
}

int Preferences::indexerMaxPages() const { return get(&Data::indexerMaxPages); }
void Preferences::setIndexerMaxPages(int val)
{
    set(&Data::indexerMaxPages, std::clamp(val, 1, 20));
}

int Preferences::indexerTimeoutSeconds() const { return get(&Data::indexerTimeoutSeconds); }
void Preferences::setIndexerTimeoutSeconds(int val)
{
    set(&Data::indexerTimeoutSeconds, std::clamp(val, 5, 300));
}

bool Preferences::indexerEnhanceFeed() const { return get(&Data::indexerEnhanceFeed); }
void Preferences::setIndexerEnhanceFeed(bool val) { set(&Data::indexerEnhanceFeed, val); }
bool Preferences::indexerFeedFileLinks() const { return get(&Data::indexerFeedFileLinks); }
void Preferences::setIndexerFeedFileLinks(bool val) { set(&Data::indexerFeedFileLinks, val); }
int Preferences::indexerCapsRefreshDays() const { return get(&Data::indexerCapsRefreshDays); }
void Preferences::setIndexerCapsRefreshDays(int val)
{
    set(&Data::indexerCapsRefreshDays, std::clamp(val, 1, 365));
}

// -- BitTorrent ---------------------------------------------------------------

bool Preferences::btEnabled() const { return get(&Data::btEnabled); }
void Preferences::setBtEnabled(bool val) { set(&Data::btEnabled, val); }
bool Preferences::btSingleTransfer() const { return get(&Data::btSingleTransfer); }
void Preferences::setBtSingleTransfer(bool val) { set(&Data::btSingleTransfer, val); }
bool Preferences::btSingleTransferOn() const { return btSingleTransfer() && btEnabled() && ed3kEnabled(); }
bool Preferences::btPeersInTransfers() const { return get(&Data::btPeersInTransfers); }
void Preferences::setBtPeersInTransfers(bool val) { set(&Data::btPeersInTransfers, val); }
bool Preferences::usenetSingleTransfer() const { return get(&Data::usenetSingleTransfer); }
void Preferences::setUsenetSingleTransfer(bool val) { set(&Data::usenetSingleTransfer, val); }
bool Preferences::usenetSingleTransferOn() const { return usenetSingleTransfer() && usenetEnabled() && ed3kEnabled(); }
QStringList Preferences::singleTransferPaused() const { return get(&Data::singleTransferPaused); }
void Preferences::setSingleTransferPaused(const QStringList& val) { set(&Data::singleTransferPaused, val); }

uint16 Preferences::btListenPort() const { return get(&Data::btListenPort); }
void Preferences::setBtListenPort(uint16 val)
{
    set(&Data::btListenPort, val == 0 ? kDefaultBtListenPort : val);
}

QString Preferences::btDownloadDir() const { return get(&Data::btDownloadDir); }
void Preferences::setBtDownloadDir(const QString& val) { set(&Data::btDownloadDir, val.trimmed()); }

uint32 Preferences::btMaxDownloadKb() const
{
    return getScheduled(&Data::btMaxDownloadKb, &ScheduledLimits::btMaxDownloadKb);
}
uint32 Preferences::configuredBtMaxDownloadKb() const { return get(&Data::btMaxDownloadKb); }
void Preferences::setBtMaxDownloadKb(uint32 val) { set(&Data::btMaxDownloadKb, val); }

uint32 Preferences::btMaxUploadKb() const
{
    return getScheduled(&Data::btMaxUploadKb, &ScheduledLimits::btMaxUploadKb);
}
uint32 Preferences::configuredBtMaxUploadKb() const { return get(&Data::btMaxUploadKb); }
void Preferences::setBtMaxUploadKb(uint32 val) { set(&Data::btMaxUploadKb, val); }

bool Preferences::btStopAfterMetadata() const { return get(&Data::btStopAfterMetadata); }
void Preferences::setBtStopAfterMetadata(bool val) { set(&Data::btStopAfterMetadata, val); }
int Preferences::btShareMode() const { return get(&Data::btShareMode); }
bool Preferences::btRemoveEmptiedTorrent() const { return get(&Data::btRemoveEmptiedTorrent); }
void Preferences::setBtRemoveEmptiedTorrent(bool val) { set(&Data::btRemoveEmptiedTorrent, val); }
void Preferences::setBtShareMode(int val) { set(&Data::btShareMode, std::clamp(val, 0, 2)); }
bool Preferences::btMetaSelectedFileOnly() const { return get(&Data::btMetaSelectedFileOnly); }
void Preferences::setBtMetaSelectedFileOnly(bool val) { set(&Data::btMetaSelectedFileOnly, val); }
bool Preferences::btDht() const { return get(&Data::btDht); }
void Preferences::setBtDht(bool val) { set(&Data::btDht, val); }
int Preferences::btDhtNodesMaxAgeDays() const { return get(&Data::btDhtNodesMaxAgeDays); }

bool Preferences::btLsd() const { return get(&Data::btLsd); }
void Preferences::setBtLsd(bool val) { set(&Data::btLsd, val); }

bool Preferences::btLsdWhenBound() const { return get(&Data::btLsdWhenBound); }
void Preferences::setBtLsdWhenBound(bool val) { set(&Data::btLsdWhenBound, val); }

bool Preferences::btPex() const { return get(&Data::btPex); }
void Preferences::setBtPex(bool val) { set(&Data::btPex, val); }
bool Preferences::btAnnounceToAll() const { return get(&Data::btAnnounceToAll); }
void Preferences::setBtAnnounceToAll(bool val) { set(&Data::btAnnounceToAll, val); }

int Preferences::btEncryption() const { return get(&Data::btEncryption); }
void Preferences::setBtEncryption(int val) { set(&Data::btEncryption, std::clamp(val, 0, 2)); }

int Preferences::btMaxActiveDownloads() const { return get(&Data::btMaxActiveDownloads); }
void Preferences::setBtMaxActiveDownloads(int val)
{
    set(&Data::btMaxActiveDownloads, std::clamp(val, 1, 100));
}

int Preferences::btMaxActiveSeeds() const { return get(&Data::btMaxActiveSeeds); }
void Preferences::setBtMaxActiveSeeds(int val)
{
    set(&Data::btMaxActiveSeeds, std::clamp(val, 0, 100));
}

int Preferences::btSeedRatioPercent() const { return get(&Data::btSeedRatioPercent); }
void Preferences::setBtSeedRatioPercent(int val)
{
    set(&Data::btSeedRatioPercent, std::clamp(val, 0, kMaxBtSeedRatioPercent));
}

int Preferences::btSeedTimeLimitMinutes() const { return get(&Data::btSeedTimeLimitMinutes); }
void Preferences::setBtSeedTimeLimitMinutes(int val)
{
    set(&Data::btSeedTimeLimitMinutes, std::clamp(val, 0, kMaxBtSeedTimeLimitMinutes));
}

int Preferences::btSeedMinSeeds() const { return get(&Data::btSeedMinSeeds); }
void Preferences::setBtSeedMinSeeds(int val)
{
    set(&Data::btSeedMinSeeds, std::clamp(val, 0, kMaxBtSeedMinSeeds));
}

int Preferences::btDownloadSharePercent() const { return get(&Data::btDownloadSharePercent); }
void Preferences::setBtDownloadSharePercent(int val)
{
    set(&Data::btDownloadSharePercent, std::clamp(val, 1, 99));
}

int Preferences::btUploadSharePercent() const { return get(&Data::btUploadSharePercent); }
void Preferences::setBtUploadSharePercent(int val)
{
    set(&Data::btUploadSharePercent, std::clamp(val, 1, 99));
}

int Preferences::btMaxConnections() const { return get(&Data::btMaxConnections); }
void Preferences::setBtMaxConnections(int val)
{
    set(&Data::btMaxConnections, std::clamp(val, 2, kMaxBtConnections));
}

int Preferences::btMaxConnectionsPerTorrent() const { return get(&Data::btMaxConnectionsPerTorrent); }
void Preferences::setBtMaxConnectionsPerTorrent(int val)
{
    set(&Data::btMaxConnectionsPerTorrent, std::clamp(val, 2, kMaxBtConnections));
}

int Preferences::btMaxUploads() const { return get(&Data::btMaxUploads); }
void Preferences::setBtMaxUploads(int val)
{
    set(&Data::btMaxUploads, std::clamp(val, 0, kMaxBtConnections));
}

int Preferences::btMaxUploadsPerTorrent() const { return get(&Data::btMaxUploadsPerTorrent); }
void Preferences::setBtMaxUploadsPerTorrent(int val)
{
    set(&Data::btMaxUploadsPerTorrent, std::clamp(val, 0, kMaxBtConnections));
}

int Preferences::btSeedChokingAlgorithm() const { return get(&Data::btSeedChokingAlgorithm); }
int Preferences::btMixedModeAlgorithm() const { return get(&Data::btMixedModeAlgorithm); }
int Preferences::btStopTrackerTimeoutSecs() const { return get(&Data::btStopTrackerTimeoutSecs); }

bool Preferences::btPortMapping() const { return get(&Data::btPortMapping); }
void Preferences::setBtPortMapping(bool val) { set(&Data::btPortMapping, val); }

int Preferences::btI2pMode() const { return get(&Data::btI2pMode); }
void Preferences::setBtI2pMode(int val) { set(&Data::btI2pMode, std::clamp(val, kBtI2pOff, kBtI2pExternal)); }

QString Preferences::btI2pHost() const { return get(&Data::btI2pHost); }
void Preferences::setBtI2pHost(const QString& val)
{
    const QString host = val.trimmed();
    set(&Data::btI2pHost, host.isEmpty() ? QStringLiteral("127.0.0.1") : host);
}

uint16 Preferences::btI2pPort() const { return get(&Data::btI2pPort); }
void Preferences::setBtI2pPort(uint16 val) { set(&Data::btI2pPort, val == 0 ? kDefaultBtI2pSamPort : val); }

QString Preferences::btStateDir() const { return QDir(configDir()).filePath(QStringLiteral("BT")); }

bool Preferences::btAntiLeech() const { return get(&Data::btAntiLeech); }
void Preferences::setBtAntiLeech(bool val) { set(&Data::btAntiLeech, val); }

bool Preferences::btBanLeecherClients() const { return get(&Data::btBanLeecherClients); }
void Preferences::setBtBanLeecherClients(bool val) { set(&Data::btBanLeecherClients, val); }

bool Preferences::btAntiLeechSkipPrivate() const { return get(&Data::btAntiLeechSkipPrivate); }
void Preferences::setBtAntiLeechSkipPrivate(bool val) { set(&Data::btAntiLeechSkipPrivate, val); }

bool Preferences::btIpFilter() const { return get(&Data::btIpFilter); }
void Preferences::setBtIpFilter(bool val) { set(&Data::btIpFilter, val); }

QString Preferences::btIpFilterUrl() const { return get(&Data::btIpFilterUrl); }
void Preferences::setBtIpFilterUrl(const QString& val) { set(&Data::btIpFilterUrl, urlOrDefault(val, kDefaultBtIpFilterUrl)); }

bool Preferences::btIpFilterAutoUpdate() const { return get(&Data::btIpFilterAutoUpdate); }
void Preferences::setBtIpFilterAutoUpdate(bool val) { set(&Data::btIpFilterAutoUpdate, val); }

int Preferences::btIpFilterUpdateDays() const { return get(&Data::btIpFilterUpdateDays); }
void Preferences::setBtIpFilterUpdateDays(int val)
{
    set(&Data::btIpFilterUpdateDays, std::clamp(val, 1, kMaxBtIpFilterUpdateDays));
}

qint64 Preferences::btIpFilterLastUpdate() const { return get(&Data::btIpFilterLastUpdate); }
void Preferences::setBtIpFilterLastUpdate(qint64 val) { set(&Data::btIpFilterLastUpdate, val); }

bool Preferences::btI2pMixed() const { return get(&Data::btI2pMixed); }
void Preferences::setBtI2pMixed(bool val) { set(&Data::btI2pMixed, val); }

bool Preferences::btI2pOnlyNew() const { return get(&Data::btI2pOnlyNew); }
void Preferences::setBtI2pOnlyNew(bool val) { set(&Data::btI2pOnlyNew, val); }

bool Preferences::btI2pEd3kJoin() const { return get(&Data::btI2pEd3kJoin); }
void Preferences::setBtI2pEd3kJoin(bool val) { set(&Data::btI2pEd3kJoin, val); }

int Preferences::btI2pTunnelLength() const { return get(&Data::btI2pTunnelLength); }
void Preferences::setBtI2pTunnelLength(int val) { set(&Data::btI2pTunnelLength, std::clamp(val, 1, 7)); }

int Preferences::btI2pTunnelQuantity() const { return get(&Data::btI2pTunnelQuantity); }
void Preferences::setBtI2pTunnelQuantity(int val) { set(&Data::btI2pTunnelQuantity, std::clamp(val, 1, 16)); }

QStringList Preferences::btPublicTrackers() const { return get(&Data::btPublicTrackers); }
void Preferences::setBtPublicTrackers(const QStringList& val)
{
    QStringList out;
    for (const QString& u : val)
        if (const QString t = u.trimmed(); !t.isEmpty() && !out.contains(t))
            out << t;
    set(&Data::btPublicTrackers, out);
}

QString Preferences::btWatchDir() const { return get(&Data::btWatchDir); }
void Preferences::setBtWatchDir(const QString& val)
{
    set(&Data::btWatchDir, sanitizeWatchDir(val, configDir(), incomingDir(), tempDirs()));
}

QStringList Preferences::btDefaultTrackers() const { return get(&Data::btDefaultTrackers); }
void Preferences::setBtDefaultTrackers(const QStringList& val)
{
    QStringList out;
    for (const QString& u : val)
        if (const QString t = u.trimmed(); !t.isEmpty() && !out.contains(t))
            out << t;
    set(&Data::btDefaultTrackers, out);
}

QString Preferences::badAnnounceUrl(const QStringList& urls)
{
    static const QStringList schemes{QStringLiteral("http"), QStringLiteral("https"), QStringLiteral("udp")};
    for (const QString& url : urls) {
        const QUrl u(url.trimmed());
        if (!u.isValid() || u.host().isEmpty() || !schemes.contains(u.scheme().toLower()))
            return url;
    }
    return {};
}

QString Preferences::badWebUrl(const QStringList& urls)
{
    for (const QString& url : urls) {
        const QUrl u(url.trimmed());
        const QString scheme = u.scheme().toLower();
        if (!u.isValid() || u.host().isEmpty()
            || (scheme != QLatin1StringView("http") && scheme != QLatin1StringView("https")))
            return url;
    }
    return {};
}

QStringList Preferences::btI2pTrackers() const { return get(&Data::btI2pTrackers); }
void Preferences::setBtI2pTrackers(const QStringList& val)
{
    QStringList out;
    for (const QString& u : val)
        if (const QString t = u.trimmed(); !t.isEmpty() && !out.contains(t))
            out << t;
    set(&Data::btI2pTrackers, out);
}

uint16 Preferences::btI2pRouterPort() const { return get(&Data::btI2pRouterPort); }
void Preferences::setBtI2pRouterPort(uint16 val) { set(&Data::btI2pRouterPort, val); }

int Preferences::btI2pShare() const { return get(&Data::btI2pShare); }
void Preferences::setBtI2pShare(int val) { set(&Data::btI2pShare, std::clamp(val, 0, 100)); }
bool Preferences::btI2pBrowserProxy() const { return get(&Data::btI2pBrowserProxy); }
void Preferences::setBtI2pBrowserProxy(bool val) { set(&Data::btI2pBrowserProxy, val); }
QString Preferences::btI2pBrowserProxyAddress() const { return get(&Data::btI2pBrowserProxyAddress); }
void Preferences::setBtI2pBrowserProxyAddress(const QString& val)
{
    const QString a = val.trimmed();
    set(&Data::btI2pBrowserProxyAddress, QHostAddress(a).isNull() ? QStringLiteral("127.0.0.1") : a);
}
uint16 Preferences::btI2pBrowserProxyPort() const { return get(&Data::btI2pBrowserProxyPort); }
void Preferences::setBtI2pBrowserProxyPort(uint16 val)
{
    set(&Data::btI2pBrowserProxyPort, val != 0 ? val : kDefaultBtI2pBrowserProxyPort);
}
bool Preferences::btI2pStatusPage() const { return get(&Data::btI2pStatusPage); }
void Preferences::setBtI2pStatusPage(bool val) { set(&Data::btI2pStatusPage, val); }
uint16 Preferences::btI2pStatusPagePort() const { return get(&Data::btI2pStatusPagePort); }
void Preferences::setBtI2pStatusPagePort(uint16 val)
{
    set(&Data::btI2pStatusPagePort, val != 0 ? val : kDefaultBtI2pStatusPagePort);
}
QString Preferences::btI2pStatusPageUser() const { return get(&Data::btI2pStatusPageUser); }
void Preferences::setBtI2pStatusPageUser(const QString& val) { set(&Data::btI2pStatusPageUser, val.trimmed()); }
QString Preferences::btI2pStatusPagePassword() const { return get(&Data::btI2pStatusPagePassword); }
void Preferences::setBtI2pStatusPagePassword(const QString& val) { set(&Data::btI2pStatusPagePassword, val); }

QStringList Preferences::defaultBtPublicTrackers()
{
    // ngosang/trackerslist trackers_best.txt as of 2026-11 + discussion #212, best first
    return {
        QStringLiteral("udp://tracker.opentrackr.org:1337/announce"),
        QStringLiteral("udp://open.demonii.com:1337/announce"),
        QStringLiteral("udp://open.stealth.si:80/announce"),
        QStringLiteral("udp://tracker.torrent.eu.org:451/announce"),
        QStringLiteral("udp://open.tracker.cl:1337/announce"),
        QStringLiteral("udp://exodus.desync.com:6969/announce"),
        QStringLiteral("udp://explodie.org:6969/announce"),
        QStringLiteral("udp://tracker.qu.ax:6969/announce"),
        QStringLiteral("udp://tracker.dler.org:6969/announce"),
        QStringLiteral("udp://tracker-udp.gbitt.info:80/announce"),
        QStringLiteral("udp://tracker.bittor.pw:1337/announce"),
        QStringLiteral("udp://tracker.tryhackx.org:6969/announce"),
        QStringLiteral("udp://tracker.gmi.gd:6969/announce"),
        QStringLiteral("udp://tracker.ducks.party:1984/announce"),
        QStringLiteral("http://tracker.dler.com:6969/announce"),
        QStringLiteral("http://tracker.renfei.net:8080/announce"),
        QStringLiteral("https://tracker.gbitt.info:443/announce"),
    };
}

namespace {

/// Default list v0.7.8-v0.7.40, written to every profile: unchanged = never edited.
/// Newer defaults aren't saved, so no further lists belong here.
[[nodiscard]] bool isSavedOldI2pDefault(const QStringList& urls)
{
    static const QStringList old{
        QStringLiteral("http://btrackrqkjp6kgelov5a3uxisis77ofxqt5nvy5hvvtoybjpmq4q.b32.i2p/announce"),
        QStringLiteral("http://qimlze77z7w32lx2ntnwkuqslrzlsqy7774v3urueuarafyqik5a.b32.i2p:80/a"),
        QStringLiteral("http://opentracker.dg2.i2p:80/a"),
        QStringLiteral("http://opentracker.r4sas.i2p:80/a"),
        QStringLiteral("http://opentracker.simp.i2p:80/a"),
        QStringLiteral("http://opentracker.skank.i2p:80/a"),
        QStringLiteral("http://opentracker.eeptorrent.i2p:80/a"),
        QStringLiteral("http://opentracker.fattydove.i2p:80/a"),
        QStringLiteral("http://freetracker.i2p:7331/announce"),
        QStringLiteral("http://nyaaplus.i2p:80/announce"),
        QStringLiteral("http://sigmatracker.i2p:80/a"),
        QStringLiteral("http://tracker.insulaocculta.i2p/a"),
        QStringLiteral("http://tracker.nyaa2p.i2p:80/announce"),
        QStringLiteral("http://yet-another-public-tracker.i2p/announce"),
    };
    return urls == old;
}

} // namespace

QStringList Preferences::defaultBtI2pTrackers()
{
    // ngosang/trackerslist trackers_all_i2p.txt as of 2026-11; udp:// ones left out
    return {
        QStringLiteral("http://btrackrqkjp6kgelov5a3uxisis77ofxqt5nvy5hvvtoybjpmq4q.b32.i2p:80/announce"),
        QStringLiteral("http://freetracker.i2p:7331/announce"),
        QStringLiteral("http://kyu.i2p:80/a"),
        QStringLiteral("http://opentracker.dg2.i2p:80/a"),
        QStringLiteral("http://opentracker.fattydove.i2p:80/a"),
        QStringLiteral("http://opentracker.r4sas.i2p:80/a"),
        QStringLiteral("http://opentracker.skank.i2p:80/a"),
        QStringLiteral("http://tracker.insulaocculta.i2p:80/a"),
        QStringLiteral("http://trackergjmjgh6jfqjf5db6wagbgmfh3gp2msej7z4tpdjo5cuya.b32.i2p:80/announce"),
        QStringLiteral("http://yet-another-public-tracker.i2p:80/announce"),
    };
}

bool Preferences::ed3kEnabled() const { return get(&Data::ed3kEnabled); }
void Preferences::setEd3kEnabled(bool val) { set(&Data::ed3kEnabled, val); }

uint16 Preferences::ed3kUdpPort() const { return get(&Data::ed3kUdpPort); }
void Preferences::setEd3kUdpPort(uint16 val) { set(&Data::ed3kUdpPort, val); }

bool Preferences::ed3kShareFiles() const { return get(&Data::ed3kShareFiles); }
void Preferences::setEd3kShareFiles(bool val) { set(&Data::ed3kShareFiles, val); }
int Preferences::ed3kHashCacheLowRamPercent() const { return get(&Data::ed3kHashCacheLowRamPercent); }
void Preferences::setEd3kHashCacheLowRamPercent(int val) { set(&Data::ed3kHashCacheLowRamPercent, std::clamp(val, 0, 100)); }
int Preferences::ed3kHashRamMiB() const { return get(&Data::ed3kHashRamMiB); }
void Preferences::setEd3kHashRamMiB(int val) { set(&Data::ed3kHashRamMiB, std::clamp(val, 0, kMaxEd3kHashRamMiB)); }
int Preferences::ed3kKadStoreMiB() const { return get(&Data::ed3kKadStoreMiB); }
void Preferences::setEd3kKadStoreMiB(int val) { set(&Data::ed3kKadStoreMiB, std::clamp(val, 0, kMaxEd3kKadStoreMiB)); }
bool Preferences::ed3kKadFarEvict() const { return get(&Data::ed3kKadFarEvict); }
void Preferences::setEd3kKadFarEvict(bool val) { set(&Data::ed3kKadFarEvict, val); }
int Preferences::ed3kDeletedFileDays() const { return get(&Data::ed3kDeletedFileDays); }
void Preferences::setEd3kDeletedFileDays(int val) { set(&Data::ed3kDeletedFileDays, std::clamp(val, -1, kMaxEd3kDeletedFileDays)); }
bool Preferences::ed3kRoomHistoryStore() const { return get(&Data::ed3kRoomHistoryStore); }
void Preferences::setEd3kRoomHistoryStore(bool val) { set(&Data::ed3kRoomHistoryStore, val); }
int Preferences::ed3kRoomHistoryMax() const { return get(&Data::ed3kRoomHistoryMax); }
void Preferences::setEd3kRoomHistoryMax(int val)
{
    set(&Data::ed3kRoomHistoryMax, std::clamp(val, kMinEd3kRoomHistoryMax, kMaxEd3kRoomHistoryMax));
}
int Preferences::ed3kRoomMediaCacheMiB() const { return get(&Data::ed3kRoomMediaCacheMiB); }
void Preferences::setEd3kRoomMediaCacheMiB(int val)
{
    set(&Data::ed3kRoomMediaCacheMiB, std::clamp(val, kMinEd3kRoomMediaCacheMiB, kMaxEd3kRoomMediaCacheMiB));
}
int Preferences::ed3kRoomMediaPerHour() const { return get(&Data::ed3kRoomMediaPerHour); }
void Preferences::setEd3kRoomMediaPerHour(int val) { set(&Data::ed3kRoomMediaPerHour, std::clamp(val, 0, 100000)); }
bool Preferences::ed3kJointDownloads() const { return get(&Data::ed3kJointDownloads); }
void Preferences::setEd3kJointDownloads(bool val) { set(&Data::ed3kJointDownloads, val); }
bool Preferences::ed3kCandidates() const { return get(&Data::ed3kCandidates); }
void Preferences::setEd3kCandidates(bool val) { set(&Data::ed3kCandidates, val); }
int Preferences::ed3kCandidateSources() const { return get(&Data::ed3kCandidateSources); }
void Preferences::setEd3kCandidateSources(int val) { set(&Data::ed3kCandidateSources, std::clamp(val, 1, kMaxEd3kCandidateSources)); }
int Preferences::ed3kCandidateAliasPercent() const { return get(&Data::ed3kCandidateAliasPercent); }
void Preferences::setEd3kCandidateAliasPercent(int val) { set(&Data::ed3kCandidateAliasPercent, std::clamp(val, 0, 100)); }
bool Preferences::ed3kShareUsenetPosts() const { return get(&Data::ed3kShareUsenetPosts); }
void Preferences::setEd3kShareUsenetPosts(bool val) { set(&Data::ed3kShareUsenetPosts, val); }
bool Preferences::ed3kArchiveContents() const { return get(&Data::ed3kArchiveContents); }
bool Preferences::ed3kLanUnlimited() const { return get(&Data::ed3kLanUnlimited); }
void Preferences::setEd3kLanUnlimited(bool val) { set(&Data::ed3kLanUnlimited, val); }
bool Preferences::ed3kRoomGateway() const { return get(&Data::ed3kRoomGateway); }
void Preferences::setEd3kRoomGateway(bool val) { set(&Data::ed3kRoomGateway, val); }
int Preferences::ed3kRoomGatewayPuzzleBits() const { return get(&Data::ed3kRoomGatewayPuzzleBits); }
void Preferences::setEd3kRoomGatewayPuzzleBits(int val)
{
    set(&Data::ed3kRoomGatewayPuzzleBits, std::clamp(val, 0, kMaxEd3kGatewayPuzzleBits));
}
void Preferences::setEd3kArchiveContents(bool val) { set(&Data::ed3kArchiveContents, val); }
bool Preferences::ed3kAnonEd2k() const { return get(&Data::ed3kAnonEd2k); }
void Preferences::setEd3kAnonEd2k(bool val) { set(&Data::ed3kAnonEd2k, val); }
bool Preferences::ed3kAnonTorrent() const { return get(&Data::ed3kAnonTorrent); }
void Preferences::setEd3kAnonTorrent(bool val) { set(&Data::ed3kAnonTorrent, val); }
bool Preferences::ed3kAnonUsenet() const { return get(&Data::ed3kAnonUsenet); }
void Preferences::setEd3kAnonUsenet(bool val) { set(&Data::ed3kAnonUsenet, val); }
bool Preferences::ed3kAnonHoster() const { return get(&Data::ed3kAnonHoster); }
void Preferences::setEd3kAnonHoster(bool val) { set(&Data::ed3kAnonHoster, val); }
bool Preferences::ed3kJoinAskFiles() const { return get(&Data::ed3kJoinAskFiles); }
void Preferences::setEd3kJoinAskFiles(bool val) { set(&Data::ed3kJoinAskFiles, val); }
bool Preferences::ed3kJoinPremiumHostersOnly() const { return get(&Data::ed3kJoinPremiumHostersOnly); }
void Preferences::setEd3kJoinPremiumHostersOnly(bool val) { set(&Data::ed3kJoinPremiumHostersOnly, val); }
bool Preferences::ed3kOwnSetsWatch() const { return get(&Data::ed3kOwnSetsWatch); }
void Preferences::setEd3kOwnSetsWatch(bool val) { set(&Data::ed3kOwnSetsWatch, val); }

QStringList Preferences::ed3kDeclineUrls() const { return get(&Data::ed3kDeclineUrls); }
void Preferences::setEd3kDeclineUrls(const QStringList& urls) { set(&Data::ed3kDeclineUrls, urls); }
QStringList Preferences::ed3kCreditRpc() const { return get(&Data::ed3kCreditRpc); }
void Preferences::setEd3kCreditRpc(const QStringList& urls) { set(&Data::ed3kCreditRpc, urls); }
QStringList Preferences::ed3kChaintubeRpc() const { return get(&Data::ed3kChaintubeRpc); }
void Preferences::setEd3kChaintubeRpc(const QStringList& urls) { set(&Data::ed3kChaintubeRpc, urls); }
QStringList Preferences::ed3kExtOff() const { return get(&Data::ed3kExtOff); }
void Preferences::setEd3kExtOff(const QStringList& names) { set(&Data::ed3kExtOff, names); }
bool Preferences::ed3kLan() const { return get(&Data::ed3kLan); }
void Preferences::setEd3kLan(bool val) { set(&Data::ed3kLan, val); }
bool Preferences::ed3kForceOpen() const { return get(&Data::ed3kForceOpen); }
void Preferences::setEd3kForceOpen(bool val) { set(&Data::ed3kForceOpen, val); }

bool Preferences::ed3kKadOpenProof() const { return get(&Data::ed3kKadOpenProof); }
void Preferences::setEd3kKadOpenProof(bool val) { set(&Data::ed3kKadOpenProof, val); }
bool Preferences::ed3kPlayFewRanges() const { return get(&Data::ed3kPlayFewRanges); }
void Preferences::setEd3kPlayFewRanges(bool val) { set(&Data::ed3kPlayFewRanges, val); }
bool Preferences::ed3kAutoIndexNode() const { return get(&Data::ed3kAutoIndexNode); }
void Preferences::setEd3kAutoIndexNode(bool val) { set(&Data::ed3kAutoIndexNode, val); }
bool Preferences::ed3kHide() const { return get(&Data::ed3kHide); }
void Preferences::setEd3kHide(bool val) { set(&Data::ed3kHide, val); }
int Preferences::ed3kHideFallbackDays() const { return get(&Data::ed3kHideFallbackDays); }
void Preferences::setEd3kHideFallbackDays(int val) { set(&Data::ed3kHideFallbackDays, std::clamp(val, 0, 3650)); }
bool Preferences::ed3kAnonHttp() const { return get(&Data::ed3kAnonHttp); }
void Preferences::setEd3kAnonHttp(bool val) { set(&Data::ed3kAnonHttp, val); }
int Preferences::ed3kHops() const { return get(&Data::ed3kHops); }
void Preferences::setEd3kHops(int val) { set(&Data::ed3kHops, std::clamp(val, 0, 3)); }
int Preferences::ed3kHopShare() const { return get(&Data::ed3kHopShare); }
void Preferences::setEd3kHopShare(int val) { set(&Data::ed3kHopShare, std::clamp(val, 1, 100)); }
bool Preferences::ed3kForward() const { return get(&Data::ed3kForward); }
void Preferences::setEd3kForward(bool val) { set(&Data::ed3kForward, val); }
int Preferences::ed3kReportProxyType() const { return get(&Data::ed3kReportProxyType); }
void Preferences::setEd3kReportProxyType(int val) { set(&Data::ed3kReportProxyType, reportProxyType(val)); }
QString Preferences::ed3kReportProxyHost() const { return get(&Data::ed3kReportProxyHost); }
void Preferences::setEd3kReportProxyHost(const QString& val) { set(&Data::ed3kReportProxyHost, val.trimmed()); }
int Preferences::ed3kReportProxyPort() const { return get(&Data::ed3kReportProxyPort); }
void Preferences::setEd3kReportProxyPort(int val) { set(&Data::ed3kReportProxyPort, std::clamp(val, 0, 65535)); }
QString Preferences::ed3kReportProxyUser() const { return get(&Data::ed3kReportProxyUser); }
void Preferences::setEd3kReportProxyUser(const QString& val) { set(&Data::ed3kReportProxyUser, val); }
QString Preferences::ed3kReportProxyPassword() const { return get(&Data::ed3kReportProxyPassword); }
void Preferences::setEd3kReportProxyPassword(const QString& val) { set(&Data::ed3kReportProxyPassword, val); }

ProxySettings Preferences::ed3kReportProxy() const
{
    QReadLocker lock(&m_lock);
    ProxySettings ps;
    ps.type = m_data->ed3kReportProxyType;
    ps.host = m_data->ed3kReportProxyHost;
    ps.port = static_cast<uint16>(m_data->ed3kReportProxyPort);
    ps.useProxy = ps.type != PROXYTYPE_NOPROXY && !ps.host.isEmpty() && ps.port != 0;
    ps.enablePassword = !m_data->ed3kReportProxyUser.isEmpty();
    ps.user = m_data->ed3kReportProxyUser;
    ps.password = m_data->ed3kReportProxyPassword;
    return ps;
}

int Preferences::reportProxyType(int type)
{
    return type == PROXYTYPE_SOCKS5 || type == PROXYTYPE_HTTP11 ? type : PROXYTYPE_NOPROXY;
}
QStringList Preferences::ed3kNodeLists() const
{
    QStringList links = get(&Data::ed3kNodeLists);
    if (links.isEmpty())
        links << QString(kDefaultEd3kNodeList);
    return links;
}
void Preferences::setEd3kNodeLists(const QStringList& links)
{
    // the default alone stays unset, so a new default reaches it
    const bool onlyDefault = links.size() == 1 && links.front() == kDefaultEd3kNodeList;
    set(&Data::ed3kNodeLists, onlyDefault ? QStringList{} : links);
}
bool Preferences::ed3kNodeListAuto() const { return get(&Data::ed3kNodeListAuto); }
void Preferences::setEd3kNodeListAuto(bool val) { set(&Data::ed3kNodeListAuto, val); }
int Preferences::ed3kNodeListMaxAgeDays() const { return get(&Data::ed3kNodeListMaxAgeDays); }
void Preferences::setEd3kNodeListMaxAgeDays(int days) { set(&Data::ed3kNodeListMaxAgeDays, std::clamp(days, 0, 3650)); }
int Preferences::ed3kMaxConnections() const { return get(&Data::ed3kMaxConnections); }
void Preferences::setEd3kMaxConnections(int max) { set(&Data::ed3kMaxConnections, std::clamp(max, 0, 65535)); }
int Preferences::ed3kMaxSourcesPerFile() const { return get(&Data::ed3kMaxSourcesPerFile); }
void Preferences::setEd3kMaxSourcesPerFile(int max) { set(&Data::ed3kMaxSourcesPerFile, std::clamp(max, 0, 65535)); }
bool Preferences::ed3kSeedFromEd2k() const { return get(&Data::ed3kSeedFromEd2k); }
void Preferences::setEd3kSeedFromEd2k(bool val) { set(&Data::ed3kSeedFromEd2k, val); }
QStringList Preferences::ed3kCacheServers() const { return get(&Data::ed3kCacheServers); }
void Preferences::setEd3kCacheServers(const QStringList& links) { set(&Data::ed3kCacheServers, links); }
uint16 Preferences::ed3kSitePort() const { return get(&Data::ed3kSitePort); }
void Preferences::setEd3kSitePort(uint16 val) { set(&Data::ed3kSitePort, val); }
Ed3kCreditPrefs Preferences::ed3kCredit() const { return get(&Data::ed3kCredit); }
void Preferences::setEd3kCredit(const Ed3kCreditPrefs& val) { set(&Data::ed3kCredit, val); }

std::vector<Ed3kLedgerMove>& Ed3kCreditPrefs::ledgerMoves()
{
    // printed by `ed3k-chainctl migrate prepare`; an entry stays for good: old configs name its `from`
    static std::vector<Ed3kLedgerMove> moves{
        // the public ledger did not move so far (dev/ed3k-chainctl/docs/migration.md)
        // test network (Fuji), 2026-12-22
        {4672, QStringLiteral("0x8E973663b9547a2dBB6d05Aa194106C848f08847"), QStringLiteral("0x2fc27f69e4f7d270ed96e6aEF5B9A7527A47a032"), 1797939606, 1797941406},
    };
    return moves;
}

const Ed3kLedgerMove* Ed3kCreditPrefs::dueMove(qint64 now) const
{
    const auto& moves = ledgerMoves();
    const auto it = std::ranges::find_if(moves, [&](const Ed3kLedgerMove& m) {
        return m.chainId == chainId && m.switchAt <= now && contract.compare(m.from, Qt::CaseInsensitive) == 0;
    });
    return it == moves.end() ? nullptr : &*it;
}

bool Ed3kCreditPrefs::isPublicLedger() const
{
    if (chainId != kPublicChainId)
        return false;
    QString known = kPublicContract;
    if (contract.compare(known, Qt::CaseInsensitive) == 0)
        return true;
    // oldest first: one pass follows a chain of moves
    for (const Ed3kLedgerMove& m : ledgerMoves())
        if (m.chainId == chainId && (known.compare(m.from, Qt::CaseInsensitive) == 0 || known.compare(m.to, Qt::CaseInsensitive) == 0)) {
            if (contract.compare(m.from, Qt::CaseInsensitive) == 0 || contract.compare(m.to, Qt::CaseInsensitive) == 0)
                return true;
            known = m.to;
        }
    return false;
}

bool Preferences::applyEd3kCreditKey(Ed3kCreditPrefs& c, const QString& key, const QCborValue& val)
{
    // a u64 as a number or a decimal string; anything else keeps the value
    const auto u64 = [&val](uint64 old) -> uint64 {
        if (val.isInteger())
            return val.toInteger() < 0 ? old : static_cast<uint64>(val.toInteger());
        bool ok = false;
        const uint64 v = val.toString().trimmed().toULongLong(&ok);
        return ok ? v : old;
    };
    if (key == QLatin1StringView("ed3kCreditChainId"))
        c.chainId = u64(c.chainId);
    else if (key == QLatin1StringView("ed3kCreditContract"))
        c.contract = val.toString().trimmed();
    else if (key == QLatin1StringView("ed3kCreditQuorum"))
        c.quorum = static_cast<uint32>(std::clamp<uint64>(u64(c.quorum), 1, 16));
    else if (key == QLatin1StringView("ed3kCreditBidMaxPrice"))
        c.bidMaxPrice = u64(c.bidMaxPrice);
    else if (key == QLatin1StringView("ed3kCreditSellFloor"))
        c.sellFloor = std::max(u64(c.sellFloor), Ed3kCreditPrefs::kSellFloorMin);
    else if (key == QLatin1StringView("ed3kCreditSellSlots"))
        c.sellSlots = static_cast<uint32>(std::min<uint64>(u64(c.sellSlots), 1000));
    else if (key == QLatin1StringView("ed3kCreditAutoBid"))
        c.autoBid = val.toBool(c.autoBid);
    else if (key == QLatin1StringView("ed3kCreditAutoFactor"))
        c.autoFactor = (val.isDouble() || val.isInteger()) ? Ed3kCreditPrefs::autoFactorOf(val.toDouble()) : c.autoFactor;
    else if (key == QLatin1StringView("ed3kCreditAutoThreshold"))
        c.autoThreshold = std::max(u64(c.autoThreshold), Ed3kCreditPrefs::kAutoThresholdMin);
    else
        return false;
    return true;
}

Ed3kChainPrefs Preferences::ed3kChain() const { return get(&Data::ed3kChain); }
void Preferences::setEd3kChain(const Ed3kChainPrefs& val) { set(&Data::ed3kChain, val); }

bool Preferences::applyEd3kChainKey(Ed3kChainPrefs& c, const QString& key, const QCborValue& val)
{
    if (key == QLatin1StringView("ed3kChainId")) {
        // a u64 as a number or a decimal string; anything else keeps the value
        bool ok = val.isInteger() && val.toInteger() >= 0;
        uint64 v = ok ? static_cast<uint64>(val.toInteger()) : 0;
        if (!val.isInteger())
            v = val.toString().trimmed().toULongLong(&ok);
        if (ok)
            c.chainId = v;
    } else if (key == QLatin1StringView("ed3kChainContent")) {
        c.content = val.toString().trimmed();
    } else if (key == QLatin1StringView("ed3kChainComment")) {
        c.comment = val.toString().trimmed();
    } else if (key == QLatin1StringView("ed3kChainVote")) {
        c.vote = val.toString().trimmed();
    } else if (key == QLatin1StringView("ed3kChainForwarder")) {
        c.forwarder = val.toString().trimmed();
    } else {
        return false;
    }
    return true;
}

Ed3kMediaPrefs Preferences::ed3kMedia() const { return get(&Data::ed3kMedia); }
void Preferences::setEd3kMedia(const Ed3kMediaPrefs& val) { set(&Data::ed3kMedia, val); }

namespace {

/// a list as text (spaces, commas or new lines between) or a CBOR array of strings
QStringList mediaList(const QCborValue& val)
{
    QStringList out;
    const auto add = [&out](const QString& t) {
        for (const QString& part : t.split(QRegularExpression(QStringLiteral("[\\s,]+")), Qt::SkipEmptyParts))
            if (!out.contains(part))
                out << part;
    };
    if (val.isArray())
        for (const QCborValue& v : val.toArray())
            add(v.toString());
    else
        add(val.toString());
    return out;
}

} // namespace

bool Preferences::applyEd3kMediaKey(Ed3kMediaPrefs& m, const QString& key, const QCborValue& val)
{
    if (key == QLatin1StringView("ed3kMediaEnabled"))
        m.enabled = val.toBool(m.enabled);
    else if (key == QLatin1StringView("ed3kMediaPort"))
        m.port = static_cast<uint16>(std::clamp<qint64>(val.toInteger(m.port), 0, 65535));
    else if (key == QLatin1StringView("ed3kMediaBind"))
        m.bind = mediaList(val);
    else if (key == QLatin1StringView("ed3kMediaOrigins"))
        m.origins = mediaList(val);
    else if (key == QLatin1StringView("ed3kMediaHostNames"))
        m.hostNames = mediaList(val);
    else if (key == QLatin1StringView("ed3kMediaFetch"))
        m.fetch = int(std::clamp<qint64>(val.toInteger(m.fetch), Ed3kMediaPrefs::kFetchNone, Ed3kMediaPrefs::kFetchAny));
    else if (key == QLatin1StringView("ed3kMediaCacheMB"))
        m.cacheMB = int(std::clamp<qint64>(val.toInteger(m.cacheMB), 64, 16 * 1024 * 1024));
    else if (key == QLatin1StringView("ed3kMediaToken"))
        m.token = val.toString().trimmed();
    else
        return false;
    return true;
}

Ed3kHosterPrefs Preferences::ed3kHoster() const { return get(&Data::ed3kHoster); }
bool Preferences::hosterDownloadsOn() const { return ed3kEnabled() && ed3kHoster().enabled; }
bool Preferences::hosterSingleTransferOn() const { return hosterDownloadsOn() && ed3kHoster().singleTransfer; }
void Preferences::setEd3kHoster(const Ed3kHosterPrefs& val) { set(&Data::ed3kHoster, val); }

namespace {

/// {host, user, password?} rows; a row without password keeps the one in @p old
QList<Ed3kHosterAccount> hosterAccountsFromCbor(const QCborArray& rows, const QList<Ed3kHosterAccount>& old,
                                                bool needUser)
{
    QList<Ed3kHosterAccount> list;
    for (const QCborValue& v : rows) {
        const QCborMap m = v.toMap();
        Ed3kHosterAccount a{m.value(QStringLiteral("host")).toString().trimmed().toLower(),
                            m.value(QStringLiteral("user")).toString().trimmed(), {}};
        if (a.host.isEmpty() || (needUser && a.user.isEmpty()))
            continue;
        const auto o = std::ranges::find_if(old, [&a](const Ed3kHosterAccount& x) {
            return x.host == a.host && x.user == a.user;
        });
        if (m.contains(QStringLiteral("password")))
            a.password = m.value(QStringLiteral("password")).toString();
        else if (o != old.end())
            a.password = o->password;
        // upload key: absent keeps the stored one, empty clears it
        if (m.contains(QStringLiteral("uploadKey")))
            a.uploadKey = m.value(QStringLiteral("uploadKey")).toString().trimmed();
        else if (o != old.end())
            a.uploadKey = o->uploadKey;
        a.hasUploadKey = !a.uploadKey.isEmpty()
                         || (!m.contains(QStringLiteral("uploadKey")) && m.value(QStringLiteral("hasUploadKey")).toBool());
        // chunked uploads: absent keeps the stored choice
        a.chunkedUpload = m.value(QStringLiteral("chunkedUpload")).toBool(o != old.end() && o->chunkedUpload);
        // the session stays with an unchanged login
        if (o != old.end() && o->password == a.password)
            a.session = o->session;
        // proxy fields (proxy.md §2, §3): missing ones keep the stored value
        if (o != old.end()) {
            a.proxy = o->proxy;
            a.proxyShare = o->proxyShare;
            a.proxyReserve = o->proxyReserve;
            a.proxyFallbackCap = o->proxyFallbackCap;
        }
        a.proxy = m.value(QStringLiteral("proxy")).toBool(a.proxy);
        a.proxyShare = int(std::clamp<qint64>(m.value(QStringLiteral("proxyShare")).toInteger(a.proxyShare), 0, 100));
        a.proxyReserve = quint64(std::max<qint64>(m.value(QStringLiteral("proxyReserve")).toInteger(qint64(a.proxyReserve)), 0));
        a.proxyFallbackCap =
            quint64(std::max<qint64>(m.value(QStringLiteral("proxyFallbackCap")).toInteger(qint64(a.proxyFallbackCap)), 0));
        list.append(a);
    }
    return list;
}

/// host and user only: passwords stay in the daemon (hoster.md §3)
QCborArray hosterAccountsToCbor(const QList<Ed3kHosterAccount>& list, bool proxy = false)
{
    QCborArray out;
    for (const Ed3kHosterAccount& a : list) {
        QCborMap m{{QStringLiteral("host"), a.host}, {QStringLiteral("user"), a.user}};
        if (a.hasUploadKey || !a.uploadKey.isEmpty())
            m.insert(QStringLiteral("hasUploadKey"), true);
        if (a.chunkedUpload)
            m.insert(QStringLiteral("chunkedUpload"), true);
        if (proxy) {
            m.insert(QStringLiteral("proxy"), a.proxy);
            m.insert(QStringLiteral("proxyShare"), a.proxyShare);
            m.insert(QStringLiteral("proxyReserve"), qint64(a.proxyReserve));
            m.insert(QStringLiteral("proxyFallbackCap"), qint64(a.proxyFallbackCap));
        }
        out.append(m);
    }
    return out;
}

QStringList stringsFromCbor(const QCborValue& val)
{
    QStringList out;
    for (const QCborValue& v : val.toArray())
        if (const QString t = v.toString().trimmed(); !t.isEmpty() && !out.contains(t))
            out.append(t);
    return out;
}

QCborArray stringsToCbor(const QStringList& list)
{
    QCborArray out;
    for (const QString& t : list)
        out.append(t);
    return out;
}

/// ed3kHosterUpload* keys (docs/hoster-upload.local.md §6.7); false: not one of them
bool applyHosterUploadKey(Ed3kHosterUploadPrefs& u, QStringView key, const QCborValue& val)
{
    const auto num = [&val](int cur, int lo, int hi) { return int(std::clamp<qint64>(val.toInteger(cur), lo, hi)); };
    if (key == u"Enabled")
        u.enabled = val.toBool(u.enabled);
    else if (key == u"PartSize")
        u.partSize = num(u.partSize, Ed3kHosterUploadPrefs::kPartSizeMin, Ed3kHosterUploadPrefs::kPartSizeMax);
    else if (key == u"Mode")
        u.mode = num(u.mode, 0, 1);
    else if (key == u"Archiver")
        u.archiver = num(u.archiver, 0, 1);
    else if (key == u"ArchiverCommand")
        u.archiverCommand = val.toString().trimmed();
    else if (key == u"Password")
        u.password = val.toString();
    else if (key == u"Hosts")
        u.hosts = stringsFromCbor(val);
    else if (key == u"Copies")
        u.copies = num(u.copies, 1, 8);
    else if (key == u"MaxParallel")
        u.maxParallel = num(u.maxParallel, 1, 8);
    else if (key == u"MaxRate")
        u.maxRate = num(u.maxRate, 0, 1 << 22);
    else if (key == u"RateShare")
        u.rateShare = num(u.rateShare, 1, 100);
    else if (key == u"DayCap")
        u.dayCapGB = num(u.dayCapGB, 0, 1 << 20);
    else if (key == u"KeepVolumes")
        u.keepVolumes = val.toBool(u.keepVolumes);
    else if (key == u"Reupload")
        u.reupload = val.toBool(u.reupload);
    else if (key == u"Withdraw")
        u.withdraw = val.toBool(u.withdraw);
    else if (key == u"Direct")
        u.direct = val.toBool(u.direct);
    else if (key == u"PlainHttp")
        u.plainHttp = val.toBool(u.plainHttp);
    else if (key == u"Auto")
        u.autoUpload = val.toBool(u.autoUpload);
    else if (key == u"AutoChosen")
        u.autoChosen = val.toBool(u.autoChosen);
    else if (key == u"AutoCategories")
        u.autoCategories = stringsFromCbor(val);
    else if (key == u"AutoPopular")
        u.autoPopular = val.toBool(u.autoPopular);
    else if (key == u"AutoMinRequests")
        u.autoMinRequests = num(u.autoMinRequests, 1, 1 << 20);
    else if (key == u"AutoDays")
        u.autoDays = num(u.autoDays, 1, 90);
    else if (key == u"AutoMaxSources")
        u.autoMaxSources = num(u.autoMaxSources, 0, 1 << 16);
    else if (key == u"AutoMinSize")
        u.autoMinSizeMB = num(u.autoMinSizeMB, 0, 1 << 22);
    else if (key == u"AutoMaxSize")
        u.autoMaxSizeGB = num(u.autoMaxSizeGB, 0, 1 << 14);
    else if (key == u"AutoMinAge")
        u.autoMinAgeHours = num(u.autoMinAgeHours, 0, 24 * 365);
    else if (key == u"AutoExclude")
        u.autoExclude = val.toString().trimmed();
    else if (key == u"AutoMaxJobs")
        u.autoMaxJobs = num(u.autoMaxJobs, 1, 1000);
    else
        return false;
    return true;
}

void insertHosterUploadPrefs(QCborMap& prefs, const Ed3kHosterUploadPrefs& u)
{
    const auto put = [&prefs](const char* key, const QCborValue& v) {
        prefs.insert(QStringLiteral("ed3kHosterUpload") + QLatin1StringView(key), v);
    };
    put("Enabled", u.enabled);
    put("PartSize", u.partSize);
    put("Mode", u.mode);
    put("Archiver", u.archiver);
    put("ArchiverCommand", u.archiverCommand);
    put("Password", u.password);
    put("Hosts", stringsToCbor(u.hosts));
    put("Copies", u.copies);
    put("MaxParallel", u.maxParallel);
    put("MaxRate", u.maxRate);
    put("RateShare", u.rateShare);
    put("DayCap", u.dayCapGB);
    put("KeepVolumes", u.keepVolumes);
    put("Reupload", u.reupload);
    put("Withdraw", u.withdraw);
    put("Direct", u.direct);
    put("PlainHttp", u.plainHttp);
    put("Auto", u.autoUpload);
    put("AutoChosen", u.autoChosen);
    put("AutoCategories", stringsToCbor(u.autoCategories));
    put("AutoPopular", u.autoPopular);
    put("AutoMinRequests", u.autoMinRequests);
    put("AutoDays", u.autoDays);
    put("AutoMaxSources", u.autoMaxSources);
    put("AutoMinSize", u.autoMinSizeMB);
    put("AutoMaxSize", u.autoMaxSizeGB);
    put("AutoMinAge", u.autoMinAgeHours);
    put("AutoExclude", u.autoExclude);
    put("AutoMaxJobs", u.autoMaxJobs);
}

} // namespace

bool Preferences::applyEd3kHosterKey(Ed3kHosterPrefs& h, const QString& key, const QCborValue& val)
{
    if (static constexpr QLatin1StringView up{"ed3kHosterUpload"}; key.startsWith(up))
        return applyHosterUploadKey(h.upload, QStringView{key}.mid(up.size()), val);
    if (key == QLatin1StringView("ed3kHosterEnabled"))
        h.enabled = val.toBool(h.enabled);
    else if (key == QLatin1StringView("ed3kHosterSingleTransfer"))
        h.singleTransfer = val.toBool(h.singleTransfer);
    else if (key == QLatin1StringView("ed3kHosterJava"))
        h.java = val.toString().trimmed();
    else if (key == QLatin1StringView("ed3kHosterAutoJava"))
        h.autoJava = val.toBool(h.autoJava);
    else if (key == QLatin1StringView("ed3kHosterMaxStreams"))
        h.maxStreams = static_cast<uint32>(std::clamp<qint64>(val.toInteger(h.maxStreams), 1, 16));
    else if (key == QLatin1StringView("ed3kHosterMaxPerHoster"))
        h.maxPerHoster = static_cast<uint32>(std::clamp<qint64>(val.toInteger(h.maxPerHoster), 0, 16));
    else if (key == QLatin1StringView("ed3kHosterDownloadMaxRate"))
        h.downMaxRate = static_cast<int>(std::clamp<qint64>(val.toInteger(h.downMaxRate), 0, 1 << 22));
    else if (key == QLatin1StringView("ed3kHosterDownloadRateShare"))
        h.downRateShare = static_cast<int>(std::clamp<qint64>(val.toInteger(h.downRateShare), 1, 99));
    else if (key == QLatin1StringView("ed3kHosterPuzzles"))
        h.askPuzzles = val.toBool(h.askPuzzles);
    else if (key == QLatin1StringView("ed3kHosterGenericHttp"))
        h.genericHttp = val.toBool(h.genericHttp);
    else if (key == QLatin1StringView("ed3kHosterDirect"))
        h.direct = val.toBool(h.direct);
    else if (key == QLatin1StringView("ed3kHosterPublishLinks"))
        h.publishLinks = val.toBool(h.publishLinks);
    else if (key == QLatin1StringView("ed3kHosterFromPeers"))
        h.fromPeers = val.toBool(h.fromPeers);
    else if (key == QLatin1StringView("ed3kHosterFindOnEd3k"))
        h.findOnEd3k = val.toBool(h.findOnEd3k);
    else if (key == QLatin1StringView("ed3kHosterCheckSearchLinks"))
        h.checkSearchLinks = val.toBool(h.checkSearchLinks);
    else if (key == QLatin1StringView("ed3kHosterExtract"))
        h.extract = val.toBool(h.extract);
    else if (key == QLatin1StringView("ed3kHosterShareFiles"))
        h.shareFiles = val.toBool(h.shareFiles);
    else if (key == QLatin1StringView("ed3kHosterDeleteArchives"))
        h.deleteArchives = val.toBool(h.deleteArchives);
    else if (key == QLatin1StringView("ed3kHosterKeepWritesAtStop"))
        h.keepWritesAtStop = val.toBool(h.keepWritesAtStop);
    else if (key == QLatin1StringView("ed3kHosterClipboard"))
        h.clipboard = val.toBool(h.clipboard);
    else if (key == QLatin1StringView("ed3kHosterLinkGrabber"))
        h.linkGrabber = val.toBool(h.linkGrabber);
    else if (key == QLatin1StringView("ed3kHosterGrabAll"))
        h.grabAll = val.toBool(h.grabAll);
    else if (key == QLatin1StringView("ed3kHosterSolversEnabled"))
        h.solversEnabled = val.toBool(h.solversEnabled);
    else if (key == QLatin1StringView("ed3kHosterLocalOcr"))
        h.localOcr = val.toBool(h.localOcr);
    else if (key == QLatin1StringView("ed3kHosterDebridEnabled"))
        h.debridEnabled = val.toBool(h.debridEnabled);
    else if (key == QLatin1StringView("ed3kHosterAutoUpdate"))
        h.autoUpdate = val.toBool(h.autoUpdate);
    else if (key == QLatin1StringView("ed3kHosterProxyCache"))
        h.proxyCache = quint64(std::max<qint64>(val.toInteger(qint64(h.proxyCache)), 0));
    else if (key == QLatin1StringView("ed3kHosterProxyCacheSeed"))
        h.proxyCacheSeed = val.toBool(h.proxyCacheSeed);
    else if (key == QLatin1StringView("ed3kHosterProxyFloor"))
        h.proxyFloor = quint64(std::max<qint64>(val.toInteger(qint64(h.proxyFloor)), qint64(Ed3kHosterPrefs::kProxyPriceMin)));
    else if (key == QLatin1StringView("ed3kHosterProxyMaxSize"))
        h.proxyMaxSize = quint64(std::max<qint64>(val.toInteger(qint64(h.proxyMaxSize)), 0));
    else if (key == QLatin1StringView("ed3kHosterProxyCacheDir"))
        h.proxyCacheDir = val.toString().trimmed();
    else if (key == QLatin1StringView("ed3kHosterProxyDeny"))
        h.proxyDeny = val.toString().trimmed();
    else if (key == QLatin1StringView("ed3kHosterProxyBuy"))
        h.proxyBuy = int(std::clamp<qint64>(val.toInteger(h.proxyBuy), 0, 2));
    else if (key == QLatin1StringView("ed3kHosterProxyBuyMaxPrice"))
        h.proxyBuyMaxPrice = quint64(std::max<qint64>(val.toInteger(qint64(h.proxyBuyMaxPrice)), qint64(Ed3kHosterPrefs::kProxyPriceMin)));
    else if (key == QLatin1StringView("ed3kHosterProxyBuyRootlessCap"))
        h.proxyBuyRootlessCap = quint64(std::max<qint64>(val.toInteger(qint64(h.proxyBuyRootlessCap)), 0));
    else if (key == QLatin1StringView("ed3kHosterProxyBuyDayCap"))
        h.proxyBuyDayCap = quint64(std::max<qint64>(val.toInteger(qint64(h.proxyBuyDayCap)), 0));
    else if (key == QLatin1StringView("ed3kHosterProxyBuySamples"))
        h.proxyBuySamples = val.toBool(h.proxyBuySamples);
    else if (key == QLatin1StringView("ed3kHosterAccounts")) {
        if (val.isArray())
            h.accounts = hosterAccountsFromCbor(val.toArray(), h.accounts, true);
    } else if (key == QLatin1StringView("ed3kHosterSolvers")) {
        if (val.isArray())
            h.solvers = hosterAccountsFromCbor(val.toArray(), h.solvers, false);
    } else if (key == QLatin1StringView("ed3kHosterDebrid")) {
        if (val.isArray())
            h.debrid = hosterAccountsFromCbor(val.toArray(), h.debrid, false);
    } else
        return false;
    return true;
}

QStringList Preferences::ed3kExtensionNames()
{
    // the documents of extensions/*.md that a node may turn off (ED3K_EXT_*, Ed3kPlumbing);
    // credit has no switch (uploads always earn); ip-diversity is required, kad-datagram, key-puzzle and keyword-load are drafts
    return {QStringLiteral("alias"), QStringLiteral("bootstrap"), QStringLiteral("browse"),
            QStringLiteral("chaintube"), QStringLiteral("chat"),
            QStringLiteral("file-set"), QStringLiteral("filter-list"), QStringLiteral("flood-protection"),
            QStringLiteral("friend"), QStringLiteral("hidden-set"), QStringLiteral("hops"),
            QStringLiteral("hoster"), QStringLiteral("http-source"), QStringLiteral("lan-discovery"),
            QStringLiteral("live"), QStringLiteral("multi-author-set"), QStringLiteral("pubsub"),
            QStringLiteral("subscription"), QStringLiteral("torrent"), QStringLiteral("usenet"),
            QStringLiteral("room"), QStringLiteral("name"), QStringLiteral("proxy")};
}

QStringList Preferences::rpcUrlList(const QCborValue& value)
{
    QStringList out;
    if (value.isArray()) {
        for (const auto& v : value.toArray())
            out << v.toString().trimmed();
    } else {
        out = value.toString().split(QRegularExpression(QStringLiteral("[\\s,]+")), Qt::SkipEmptyParts);
    }
    out.removeAll(QString());
    return out;
}

uint32 Preferences::maxDownloadForEd2k() const
{
    const qint64 budget = get(&Data::ed2kDownloadBudget);
    return budget < 0 ? maxDownload() : static_cast<uint32>(budget);
}

void Preferences::setEd2kDownloadBudget(qint64 kbPerSecOrNegative)
{
    set(&Data::ed2kDownloadBudget, kbPerSecOrNegative < 0 ? qint64(-1) : kbPerSecOrNegative);
}

uint32 Preferences::ed2kUploadBudget() const
{
    const qint64 budget = get(&Data::ed2kUploadBudget);
    return budget < 0 ? UNLIMITED : static_cast<uint32>(budget);
}

void Preferences::setEd2kUploadBudget(qint64 kbPerSecOrNegative)
{
    set(&Data::ed2kUploadBudget, kbPerSecOrNegative < 0 ? qint64(-1) : kbPerSecOrNegative);
}

QString Preferences::usenetTempDir() const
{
    const QStringList dirs = tempDirs();
    if (dirs.isEmpty() || dirs.first().isEmpty())
        return {};
    return QDir(dirs.first()).filePath(QStringLiteral("Usenet"));
}

QString Preferences::hosterProxyTempDir() const
{
    const QStringList dirs = tempDirs();
    if (dirs.isEmpty() || dirs.first().isEmpty())
        return {};
    return QDir(dirs.first()).filePath(QStringLiteral("HosterProxy"));
}

bool Preferences::isUsenetTempPath(const QString& path) const
{
    const QString root = usenetTempDir();
    if (root.isEmpty() || path.isEmpty())
        return false;

    // Compare cleaned absolute paths so "temp/./Usenet" and a trailing slash both
    // land on the same string, and require a separator after the root so a
    // sibling directory named "Usenet Archive" does not match.
    const QString cleanRoot = QDir::cleanPath(QDir(root).absolutePath());
    const QString cleanPath = QDir::cleanPath(QFileInfo(path).absoluteFilePath());

    // Case-insensitive, matching SharedFileList::samePath and MFC's CompareNoCase.
    // For a guard whose job is to keep files *off* the network, the insensitive
    // comparison is also the conservative one: it can only ever exclude more.
    if (cleanPath.compare(cleanRoot, Qt::CaseInsensitive) == 0)
        return true;
    return cleanPath.startsWith(cleanRoot + QLatin1Char('/'), Qt::CaseInsensitive);
}

QList<HttpCacheServerConfig> Preferences::httpCacheServers() const
{
    return get(&Data::httpCacheServers);
}

void Preferences::setHttpCacheServers(const QList<HttpCacheServerConfig>& val)
{
    // Normalised and de-duplicated on the way in, so every later comparison — the
    // search in addOrUpdateHttpCacheServer(), the manager's per-server health map —
    // can be a plain string equality.
    set(&Data::httpCacheServers, sanitizeHttpCacheServers(val));
}

bool Preferences::addOrUpdateHttpCacheServer(const HttpCacheServerConfig& server)
{
    HttpCacheServerConfig entry = server;
    entry.baseUrl = normalizeHttpCacheBaseUrl(entry.baseUrl);
    entry.apiKey = entry.apiKey.trimmed();
    if (entry.baseUrl.isEmpty())
        return false;

    QWriteLocker lock(&m_lock);

    for (auto& existing : m_data->httpCacheServers) {
        if (existing.baseUrl != entry.baseUrl)
            continue;

        // Re-applying a link for a server we already have is how an operator
        // rotates its credential, so the key, the labels and the enabled flag are
        // all taken from the newer link. The position in the list is not: it is
        // the same server, and moving it would reshuffle the rotation.
        existing = entry;
        return true;
    }

    if (m_data->httpCacheServers.size() >= kMaxHttpCacheServers)
        return false;

    m_data->httpCacheServers.append(entry);
    return true;
}

HttpCacheServerAction Preferences::httpCacheServerAction(const QString& baseUrl,
                                                         const QString& apiKey) const
{
    const QString clean = normalizeHttpCacheBaseUrl(baseUrl);
    const QString key = apiKey.trimmed();

    QReadLocker lock(&m_lock);

    for (const auto& existing : m_data->httpCacheServers) {
        if (existing.baseUrl != clean)
            continue;

        // "Unchanged" has to mean the link would genuinely do nothing, which
        // includes the switches: a disabled entry, or uploads turned off
        // globally, is a link worth acting on even though the credential matches.
        const bool live = existing.enabled && m_data->httpCacheEnabled
            && m_data->httpCacheAllowUpload;
        return (existing.apiKey == key && live) ? HttpCacheServerAction::Unchanged
                                                : HttpCacheServerAction::UpdateKey;
    }

    return m_data->httpCacheServers.size() >= kMaxHttpCacheServers ? HttpCacheServerAction::Full
                                                                   : HttpCacheServerAction::Add;
}

uint32 Preferences::httpCacheMinClients() const
{
    // 1 is meaningful (single-peer testing), 0 is not — it would publish every
    // part of every shared file the moment anything was queued.
    return std::max(1u, get(&Data::httpCacheMinClients));
}

void Preferences::setHttpCacheMinClients(uint32 val)
{
    set(&Data::httpCacheMinClients, std::max(1u, val));
}

uint32 Preferences::httpCacheChunkTtlSeconds() const
{
    return get(&Data::httpCacheChunkTtlSeconds);
}

void Preferences::setHttpCacheChunkTtlSeconds(uint32 val)
{
    set(&Data::httpCacheChunkTtlSeconds, val);
}

uint64 Preferences::httpCacheMaxPublishBytesPerDay() const
{
    return get(&Data::httpCacheMaxPublishBytesPerDay);
}

void Preferences::setHttpCacheMaxPublishBytesPerDay(uint64 val)
{
    set(&Data::httpCacheMaxPublishBytesPerDay, val);
}

uint32 Preferences::httpCachePublishRateKBs() const
{
    return get(&Data::httpCachePublishRateKBs);
}

void Preferences::setHttpCachePublishRateKBs(uint32 val)
{
    set(&Data::httpCachePublishRateKBs, val);
}

uint32 Preferences::httpCacheMaxConcurrentPublishes() const
{
    return std::max(1u, get(&Data::httpCacheMaxConcurrentPublishes));
}

void Preferences::setHttpCacheMaxConcurrentPublishes(uint32 val)
{
    set(&Data::httpCacheMaxConcurrentPublishes, std::max(1u, val));
}

uint32 Preferences::httpCacheMaxConcurrentFetches() const
{
    return std::max(1u, get(&Data::httpCacheMaxConcurrentFetches));
}

void Preferences::setHttpCacheMaxConcurrentFetches(uint32 val)
{
    set(&Data::httpCacheMaxConcurrentFetches, std::max(1u, val));
}

// ---------------------------------------------------------------------------
// Getters / setters — Security
// ---------------------------------------------------------------------------

uint32 Preferences::ipFilterLevel() const { return get(&Data::ipFilterLevel); }

void Preferences::setIpFilterLevel(uint32 val) { set(&Data::ipFilterLevel, val); }

bool Preferences::ipFilterEnabled() const { return get(&Data::ipFilterEnabled); }

void Preferences::setIpFilterEnabled(bool val) { set(&Data::ipFilterEnabled, val); }


bool Preferences::useSafeKad() const { return get(&Data::useSafeKad); }

void Preferences::setUseSafeKad(bool val) { set(&Data::useSafeKad, val); }

bool Preferences::useFastKad() const { return get(&Data::useFastKad); }

void Preferences::setUseFastKad(bool val) { set(&Data::useFastKad, val); }

QString Preferences::ipFilterUpdateUrl() const { return get(&Data::ipFilterUpdateUrl); }

void Preferences::setIpFilterUpdateUrl(const QString& val)
{
    set(&Data::ipFilterUpdateUrl, urlOrDefault(val, kDefaultIpFilterUpdateUrl));
}

bool Preferences::ipFilterAutoUpdate() const { return get(&Data::ipFilterAutoUpdate); }

void Preferences::setIpFilterAutoUpdate(bool val) { set(&Data::ipFilterAutoUpdate, val); }

int Preferences::ipFilterUpdateDays() const { return get(&Data::ipFilterUpdateDays); }

void Preferences::setIpFilterUpdateDays(int val) { set(&Data::ipFilterUpdateDays, std::clamp(val, 1, 365)); }

qint64 Preferences::ipFilterLastUpdate() const { return get(&Data::ipFilterLastUpdate); }

void Preferences::setIpFilterLastUpdate(qint64 val) { set(&Data::ipFilterLastUpdate, val); }

QString Preferences::appToken() const { return get(&Data::appToken); }

void Preferences::setAppToken(const QString& val) { set(&Data::appToken, val); }

QString Preferences::bugReportApiKey() const { return get(&Data::bugReportApiKey); }

QString Preferences::bugReportDomain() const { return get(&Data::bugReportDomain); }

// ---------------------------------------------------------------------------
// Getters / setters — IRC
// ---------------------------------------------------------------------------

QString Preferences::ircServer() const { return get(&Data::ircServer); }

void Preferences::setIrcServer(const QString& val) { set(&Data::ircServer, val); }

QString Preferences::ircNick() const { return get(&Data::ircNick); }

void Preferences::setIrcNick(const QString& val) { set(&Data::ircNick, val); }

bool Preferences::ircEnableUTF8() const { return get(&Data::ircEnableUTF8); }

void Preferences::setIrcEnableUTF8(bool val) { set(&Data::ircEnableUTF8, val); }

bool Preferences::ircIgnorePingPong() const { return get(&Data::ircIgnorePingPong); }
void Preferences::setIrcIgnorePingPong(bool val) { set(&Data::ircIgnorePingPong, val); }
bool Preferences::ircShowSmileys() const { return get(&Data::ircShowSmileys); }
void Preferences::setIrcShowSmileys(bool val) { set(&Data::ircShowSmileys, val); }
bool Preferences::ircPlaySoundEvents() const { return get(&Data::ircPlaySoundEvents); }
void Preferences::setIrcPlaySoundEvents(bool val) { set(&Data::ircPlaySoundEvents, val); }

bool Preferences::ircUsePerform() const { return get(&Data::ircUsePerform); }

void Preferences::setIrcUsePerform(bool val) { set(&Data::ircUsePerform, val); }

QString Preferences::ircPerformString() const { return get(&Data::ircPerformString); }

void Preferences::setIrcPerformString(const QString& val) { set(&Data::ircPerformString, val); }

bool Preferences::ircConnectHelpChannel() const { return get(&Data::ircConnectHelpChannel); }

void Preferences::setIrcConnectHelpChannel(bool val) { set(&Data::ircConnectHelpChannel, val); }

bool Preferences::ircLoadChannelList() const { return get(&Data::ircLoadChannelList); }

void Preferences::setIrcLoadChannelList(bool val) { set(&Data::ircLoadChannelList, val); }

bool Preferences::ircAddTimestamp() const { return get(&Data::ircAddTimestamp); }

void Preferences::setIrcAddTimestamp(bool val) { set(&Data::ircAddTimestamp, val); }

bool Preferences::ircIgnoreMiscInfoMessages() const { return get(&Data::ircIgnoreMiscInfoMessages); }

void Preferences::setIrcIgnoreMiscInfoMessages(bool val) { set(&Data::ircIgnoreMiscInfoMessages, val); }

bool Preferences::ircIgnoreJoinMessages() const { return get(&Data::ircIgnoreJoinMessages); }

void Preferences::setIrcIgnoreJoinMessages(bool val) { set(&Data::ircIgnoreJoinMessages, val); }

bool Preferences::ircIgnorePartMessages() const { return get(&Data::ircIgnorePartMessages); }

void Preferences::setIrcIgnorePartMessages(bool val) { set(&Data::ircIgnorePartMessages, val); }

bool Preferences::ircIgnoreQuitMessages() const { return get(&Data::ircIgnoreQuitMessages); }

void Preferences::setIrcIgnoreQuitMessages(bool val) { set(&Data::ircIgnoreQuitMessages, val); }

bool Preferences::ircAcceptLinks() const { return get(&Data::ircAcceptLinks); }

void Preferences::setIrcAcceptLinks(bool val) { set(&Data::ircAcceptLinks, val); }

bool Preferences::ircAcceptLinksFriendsOnly() const { return get(&Data::ircAcceptLinksFriendsOnly); }

void Preferences::setIrcAcceptLinksFriendsOnly(bool val) { set(&Data::ircAcceptLinksFriendsOnly, val); }

bool Preferences::ircAllowEmuleAddFriend() const { return get(&Data::ircAllowEmuleAddFriend); }

void Preferences::setIrcAllowEmuleAddFriend(bool val) { set(&Data::ircAllowEmuleAddFriend, val); }

bool Preferences::ircIgnoreEmuleAddFriendMsgs() const { return get(&Data::ircIgnoreEmuleAddFriendMsgs); }

void Preferences::setIrcIgnoreEmuleAddFriendMsgs(bool val) { set(&Data::ircIgnoreEmuleAddFriendMsgs, val); }

bool Preferences::ircIgnoreEmuleSendLinkMsgs() const { return get(&Data::ircIgnoreEmuleSendLinkMsgs); }

void Preferences::setIrcIgnoreEmuleSendLinkMsgs(bool val) { set(&Data::ircIgnoreEmuleSendLinkMsgs, val); }

bool Preferences::ircUseChannelFilter() const { return get(&Data::ircUseChannelFilter); }

void Preferences::setIrcUseChannelFilter(bool val) { set(&Data::ircUseChannelFilter, val); }

QString Preferences::ircChannelFilter() const { return get(&Data::ircChannelFilter); }

void Preferences::setIrcChannelFilter(const QString& val) { set(&Data::ircChannelFilter, val); }

// ---------------------------------------------------------------------------
// Getters / setters — IPC Daemon
// ---------------------------------------------------------------------------

bool Preferences::ipcEnabled() const { return get(&Data::ipcEnabled); }

void Preferences::setIpcEnabled(bool val) { set(&Data::ipcEnabled, val); }

uint16 Preferences::ipcPort() const { return get(&Data::ipcPort); }

void Preferences::setIpcPort(uint16 val) { set(&Data::ipcPort, val); }

QString Preferences::ipcListenAddress() const { return get(&Data::ipcListenAddress); }

void Preferences::setIpcListenAddress(const QString& val) { set(&Data::ipcListenAddress, val); }

QHostAddress Preferences::ipcBindAddressOf(const QString& value)
{
    const QString v = value.trimmed();
    if (v == u'*')
        return QHostAddress(QHostAddress::Any);   // dual stack; "::" alone is IPv6 only
    const QHostAddress addr(v);
    return addr.isNull() ? QHostAddress(QHostAddress::LocalHost) : addr;   // a name too
}

std::optional<QList<QHostAddress>> Preferences::ipcBindAddressesOf(const QString& value)
{
    const QString v = value.trimmed();
    const QHostAddress first = ipcBindAddressOf(v);
    if (v.isEmpty() || !QHostAddress(v).isNull() || v == u'*')
        return QList{first};
    // A name: also its own addresses, so remote GUIs reach the core by it
    auto own = OwnAddress::ownBindAddressesOf(v, thePrefs.ipcListenTemporaryIpv6());
    if (!own)
        return std::nullopt;
    own->prepend(first);
    return own;
}

QString Preferences::ipcDialHostOf(const QString& value)
{
    const QHostAddress addr = ipcBindAddressOf(value);
    if (addr == QHostAddress::AnyIPv6)
        return QStringLiteral("::1");
    if (addr == QHostAddress::AnyIPv4 || addr == QHostAddress::Any || addr == QHostAddress::LocalHost)
        return QStringLiteral("127.0.0.1");   // a name too: the core listens there as well
    return value.trimmed();
}

bool Preferences::ipcPortReserved(const QString& host, uint16 port)
{
    QTcpServer probe;
    return !probe.listen(ipcBindAddressOf(host), port)
        && probe.serverError() == QAbstractSocket::SocketAccessError;
}

uint16 Preferences::freeIpcPort(const QString& host, uint16 from, const QList<uint16>& avoid)
{
    const QHostAddress address = ipcBindAddressOf(host);
    const auto usable = [&](uint16 port) {
        QTcpServer probe;
        return port != 0 && !avoid.contains(port) && probe.listen(address, port);
    };
    for (uint32 port = from + 1u; port <= 65535u && port <= from + 300u; ++port) {
        if (usable(static_cast<uint16>(port)))
            return static_cast<uint16>(port);
    }
    for (int tries = 0; tries < 50; ++tries) {
        if (const uint16 port = randomPort({}); usable(port))
            return port;
    }
    return 0;
}

uint16 Preferences::savedIpcPort(const QString& filePath)
{
    const auto root = readIntactYaml(filePath);
    if (!root)
        return 0;
    try {
        if (const auto ipc = (*root)["ipc"])
            return static_cast<uint16>(std::clamp(ipc["port"].as<int>(0), 0, 65535));
    } catch (const YAML::Exception&) {
    }
    return 0;
}

QString Preferences::ipcDaemonPath() const { return get(&Data::ipcDaemonPath); }

void Preferences::setIpcDaemonPath(const QString& val) { set(&Data::ipcDaemonPath, val); }

int Preferences::ipcRemotePollingMs() const { return get(&Data::ipcRemotePollingMs); }

int Preferences::ipcListenRecheckMinutes() const { return get(&Data::ipcListenRecheckMinutes); }
bool Preferences::ipcListenTemporaryIpv6() const { return get(&Data::ipcListenTemporaryIpv6); }
void Preferences::setIpcListenTemporaryIpv6(bool val) { set(&Data::ipcListenTemporaryIpv6, val); }

void Preferences::setIpcRemotePollingMs(int val)
{
    QWriteLocker lock(&m_lock);
    m_data->ipcRemotePollingMs = std::clamp(val, 200, 10000);
}

QStringList Preferences::ipcTokens() const { return get(&Data::ipcTokens); }

void Preferences::setIpcTokens(const QStringList& val) { set(&Data::ipcTokens, val); }

bool Preferences::ipcTunnel() const { return get(&Data::ipcTunnel); }
bool Preferences::ipcUPnP() const { return get(&Data::ipcUPnP); }
void Preferences::setIpcUPnP(bool val) { set(&Data::ipcUPnP, val); }
void Preferences::setIpcTunnel(bool val) { set(&Data::ipcTunnel, val); }

QStringList Preferences::ipcTunnelPeers() const { return get(&Data::ipcTunnelPeers); }
void Preferences::setIpcTunnelPeers(const QStringList& val) { set(&Data::ipcTunnelPeers, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Web Server
// ---------------------------------------------------------------------------

bool Preferences::webServerEnabled() const { return get(&Data::webServerEnabled); }

void Preferences::setWebServerEnabled(bool val) { set(&Data::webServerEnabled, val); }

uint16 Preferences::webServerPort() const { return get(&Data::webServerPort); }

void Preferences::setWebServerPort(uint16 val) { set(&Data::webServerPort, val); }

QString Preferences::webServerApiKey() const { return get(&Data::webServerApiKey); }

void Preferences::setWebServerApiKey(const QString& val)
{
    // Never empty: an empty key would be no key. Clearing it asks for a new one.
    set(&Data::webServerApiKey, val.trimmed().isEmpty() ? generateApiKey() : val.trimmed());
}

QString Preferences::webServerListenAddress() const { return get(&Data::webServerListenAddress); }

void Preferences::setWebServerListenAddress(const QString& val) { set(&Data::webServerListenAddress, val); }

bool Preferences::webServerRestApiEnabled() const { return get(&Data::webServerRestApiEnabled); }

void Preferences::setWebServerRestApiEnabled(bool val) { set(&Data::webServerRestApiEnabled, val); }

bool Preferences::webServerMcpEnabled() const { return get(&Data::webServerMcpEnabled); }
void Preferences::setWebServerMcpEnabled(bool val) { set(&Data::webServerMcpEnabled, val); }

bool Preferences::webServerMcpReadOnly() const { return get(&Data::webServerMcpReadOnly); }
void Preferences::setWebServerMcpReadOnly(bool val) { set(&Data::webServerMcpReadOnly, val); }

bool Preferences::webServerGzipEnabled() const { return get(&Data::webServerGzipEnabled); }

void Preferences::setWebServerGzipEnabled(bool val) { set(&Data::webServerGzipEnabled, val); }

bool Preferences::arrApiEnabled() const { return get(&Data::arrApiEnabled); }
void Preferences::setArrApiEnabled(bool val) { set(&Data::arrApiEnabled, val); }
QList<ArrInstance> Preferences::arrInstances() const { return get(&Data::arrInstances); }
void Preferences::setArrInstances(const QList<ArrInstance>& val) { set(&Data::arrInstances, val); }
int Preferences::arrWantedPollMinutes() const { return get(&Data::arrWantedPollMinutes); }
void Preferences::setArrWantedPollMinutes(int val) { set(&Data::arrWantedPollMinutes, std::clamp(val, 0, 1440)); }
int Preferences::arrSearchWaitSeconds() const { return get(&Data::arrSearchWaitSeconds); }
void Preferences::setArrSearchWaitSeconds(int val) { set(&Data::arrSearchWaitSeconds, std::clamp(val, 5, 90)); }
bool Preferences::gluetunEnabled() const { return get(&Data::gluetunEnabled); }
void Preferences::setGluetunEnabled(bool val) { set(&Data::gluetunEnabled, val); }
QString Preferences::gluetunUrl() const { return get(&Data::gluetunUrl); }
void Preferences::setGluetunUrl(const QString& val) { set(&Data::gluetunUrl, val.trimmed()); }
QString Preferences::gluetunApiKey() const { return get(&Data::gluetunApiKey); }
void Preferences::setGluetunApiKey(const QString& val) { set(&Data::gluetunApiKey, val.trimmed()); }
QString Preferences::gluetunPortTarget() const { return get(&Data::gluetunPortTarget); }
void Preferences::setGluetunPortTarget(const QString& val)
{
    set(&Data::gluetunPortTarget, val == QLatin1StringView("bt") ? QStringLiteral("bt") : QStringLiteral("ed2k"));
}

QStringList Preferences::webServerCorsAllowedOrigins() const { return get(&Data::webServerCorsAllowedOrigins); }

void Preferences::setWebServerCorsAllowedOrigins(const QStringList& val) { set(&Data::webServerCorsAllowedOrigins, val); }

bool Preferences::webServerWebsitePlayground() const
{
    return std::ranges::any_of(webServerCorsAllowedOrigins(), isWebsiteOrigin);
}

void Preferences::setWebServerWebsitePlayground(bool val)
{
    setWebServerCorsAllowedOrigins(withWebsiteOrigin(webServerCorsAllowedOrigins(), val));
}

bool Preferences::webServerUPnP() const { return get(&Data::webServerUPnP); }

void Preferences::setWebServerUPnP(bool val) { set(&Data::webServerUPnP, val); }

QString Preferences::webServerTemplatePath() const { return get(&Data::webServerTemplatePath); }

void Preferences::setWebServerTemplatePath(const QString& val) { set(&Data::webServerTemplatePath, val); }

int Preferences::webServerSessionTimeout() const { return get(&Data::webServerSessionTimeout); }

void Preferences::setWebServerSessionTimeout(int val) { set(&Data::webServerSessionTimeout, val); }

bool Preferences::webServerHttpsEnabled() const { return get(&Data::webServerHttpsEnabled); }

void Preferences::setWebServerHttpsEnabled(bool val) { set(&Data::webServerHttpsEnabled, val); }

QString Preferences::webServerCertPath() const { return get(&Data::webServerCertPath); }

void Preferences::setWebServerCertPath(const QString& val) { set(&Data::webServerCertPath, val); }

QString Preferences::webServerKeyPath() const { return get(&Data::webServerKeyPath); }

void Preferences::setWebServerKeyPath(const QString& val) { set(&Data::webServerKeyPath, val); }

QString Preferences::webServerAdminPassword() const { return get(&Data::webServerAdminPassword); }

// A bare SHA-256 hex (what the GUI sends) is stored as PBKDF2 of it.
void Preferences::setWebServerAdminPassword(const QString& val)
{
    set(&Data::webServerAdminPassword, upgradeWebPasswordHash(val));
}

bool Preferences::webServerAdminAllowHiLevFunc() const { return get(&Data::webServerAdminAllowHiLevFunc); }

void Preferences::setWebServerAdminAllowHiLevFunc(bool val) { set(&Data::webServerAdminAllowHiLevFunc, val); }

bool Preferences::webServerGuestEnabled() const { return get(&Data::webServerGuestEnabled); }

void Preferences::setWebServerGuestEnabled(bool val) { set(&Data::webServerGuestEnabled, val); }

QString Preferences::webServerGuestPassword() const { return get(&Data::webServerGuestPassword); }

void Preferences::setWebServerGuestPassword(const QString& val)
{
    set(&Data::webServerGuestPassword, upgradeWebPasswordHash(val));
}

// ---------------------------------------------------------------------------
// Getters / setters — Scheduler
// ---------------------------------------------------------------------------

bool Preferences::schedulerEnabled() const { return get(&Data::schedulerEnabled); }

void Preferences::setSchedulerEnabled(bool val) { set(&Data::schedulerEnabled, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Kademlia
// ---------------------------------------------------------------------------

bool Preferences::kadEnabled() const { return get(&Data::kadEnabled); }

void Preferences::setKadEnabled(bool val) { set(&Data::kadEnabled, val); }

uint32 Preferences::kadUDPKey() const { return get(&Data::kadUDPKey); }

void Preferences::setKadUDPKey(uint32 val) { set(&Data::kadUDPKey, val); }

QString Preferences::nodesDatURL() const { return get(&Data::nodesDatURL); }

void Preferences::setNodesDatURL(const QString& val)
{
    set(&Data::nodesDatURL, urlOrDefault(val, kDefaultNodesDatURL));
}

int Preferences::kadFileNameExpiryDays() const { return get(&Data::kadFileNameExpiryDays); }

void Preferences::setKadFileNameExpiryDays(int val) { set(&Data::kadFileNameExpiryDays, val); }

int Preferences::kadFileNameMaxCount() const { return get(&Data::kadFileNameMaxCount); }

void Preferences::setKadFileNameMaxCount(int val) { set(&Data::kadFileNameMaxCount, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Connection
// ---------------------------------------------------------------------------

uint16 Preferences::maxConsPerFive() const
{
    return getScheduled(&Data::maxConsPerFive, &ScheduledLimits::maxConsPerFive);
}

uint16 Preferences::configuredMaxConsPerFive() const { return get(&Data::maxConsPerFive); }

void Preferences::setMaxConsPerFive(uint16 val) { set(&Data::maxConsPerFive, val); }

bool Preferences::showOverhead() const { return get(&Data::showOverhead); }

void Preferences::setShowOverhead(bool val) { set(&Data::showOverhead, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Server management (extended)
// ---------------------------------------------------------------------------

bool Preferences::addServersFromClients() const { return get(&Data::addServersFromClients); }

void Preferences::setAddServersFromClients(bool val) { set(&Data::addServersFromClients, val); }

bool Preferences::filterServerByIP() const { return get(&Data::filterServerByIP); }

void Preferences::setFilterServerByIP(bool val) { set(&Data::filterServerByIP, val); }

uint32 Preferences::deadServerRetries() const { return get(&Data::deadServerRetries); }

void Preferences::setDeadServerRetries(uint32 val) { set(&Data::deadServerRetries, val); }

bool Preferences::removeDeadServers() const { return get(&Data::removeDeadServers); }

void Preferences::setRemoveDeadServers(bool val) { set(&Data::removeDeadServers, val); }

uint32 Preferences::deadServerBlockDays() const { return get(&Data::deadServerBlockDays); }

void Preferences::setDeadServerBlockDays(uint32 val) { set(&Data::deadServerBlockDays, val); }

uint32 Preferences::staleRecordDays() const { return get(&Data::staleRecordDays); }

bool Preferences::upgradeSharedFiles() const { return get(&Data::upgradeSharedFiles); }

void Preferences::setUpgradeSharedFiles(bool val) { set(&Data::upgradeSharedFiles, val); }

QStringList Preferences::ownVolumeFolders() const { return get(&Data::ownVolumeFolders); }

uint32 Preferences::globalSearchCatalogueServers() const { return get(&Data::globalSearchCatalogueServers); }

void Preferences::setGlobalSearchCatalogueServers(uint32 val)
{
    set(&Data::globalSearchCatalogueServers, std::min<uint32>(val, 99));
}

uint32 Preferences::globalSearchMaxFiles() const { return get(&Data::globalSearchMaxFiles); }

void Preferences::setGlobalSearchMaxFiles(uint32 val)
{
    set(&Data::globalSearchMaxFiles, std::min<uint32>(val, kGlobalSearchMaxFilesLimit));
}

bool Preferences::autoUpdateServerList() const { return get(&Data::autoUpdateServerList); }

void Preferences::setAutoUpdateServerList(bool val) { set(&Data::autoUpdateServerList, val); }

QStringList Preferences::serverListURLs() const { return get(&Data::serverListURLs); }

void Preferences::setServerListURLs(const QStringList& val)
{
    set(&Data::serverListURLs, urlListOrDefault(val, defaultServerListURLs()));
}

QStringList Preferences::defaultServerListURLs()
{
    return {QString(kOldDefaultServerListURL),
            QStringLiteral("http://ed2k.sharing-devils.to/server.met")};
}

bool Preferences::smartLowIdCheck() const { return get(&Data::smartLowIdCheck); }

void Preferences::setSmartLowIdCheck(bool val) { set(&Data::smartLowIdCheck, val); }

bool Preferences::reachabilityWatch() const { return get(&Data::reachabilityWatch); }

void Preferences::setReachabilityWatch(bool val) { set(&Data::reachabilityWatch, val); }

int64 Preferences::lastHighIdAt() const { return get(&Data::lastHighIdAt); }

void Preferences::setLastHighIdAt(int64 epochSecs) { set(&Data::lastHighIdAt, epochSecs); }

bool Preferences::manualServerHighPriority() const { return get(&Data::manualServerHighPriority); }

void Preferences::setManualServerHighPriority(bool val) { set(&Data::manualServerHighPriority, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Network modes
// ---------------------------------------------------------------------------

bool Preferences::networkED2K() const { return get(&Data::networkED2K); }

void Preferences::setNetworkED2K(bool val) { set(&Data::networkED2K, val); }

bool Preferences::disableEd2k() const { return get(&Data::disableEd2k); }

void Preferences::setDisableEd2k(bool val) { set(&Data::disableEd2k, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Chat / Messages
// ---------------------------------------------------------------------------

bool Preferences::msgOnlyFriends() const { return get(&Data::msgOnlyFriends); }

void Preferences::setMsgOnlyFriends(bool val) { set(&Data::msgOnlyFriends, val); }

bool Preferences::msgSecure() const { return get(&Data::msgSecure); }

void Preferences::setMsgSecure(bool val) { set(&Data::msgSecure, val); }

bool Preferences::useChatCaptchas() const { return get(&Data::useChatCaptchas); }

void Preferences::setUseChatCaptchas(bool val) { set(&Data::useChatCaptchas, val); }

bool Preferences::enableSpamFilter() const { return get(&Data::enableSpamFilter); }

void Preferences::setEnableSpamFilter(bool val) { set(&Data::enableSpamFilter, val); }

QString Preferences::messageFilter() const { return get(&Data::messageFilter); }

void Preferences::setMessageFilter(const QString& val) { set(&Data::messageFilter, val); }

QString Preferences::commentFilter() const { return get(&Data::commentFilter); }

void Preferences::setCommentFilter(const QString& val) { set(&Data::commentFilter, val); }

bool Preferences::showSmileys() const { return get(&Data::showSmileys); }

void Preferences::setShowSmileys(bool val) { set(&Data::showSmileys, val); }

bool Preferences::chatSound() const { return get(&Data::chatSound); }
void Preferences::setChatSound(bool val) { set(&Data::chatSound, val); }
int Preferences::chatAlert() const { return get(&Data::chatAlert); }
void Preferences::setChatAlert(int val) { set(&Data::chatAlert, std::clamp(val, 0, 2)); }
bool Preferences::chatUnreadBadge() const { return get(&Data::chatUnreadBadge); }
void Preferences::setChatUnreadBadge(bool val) { set(&Data::chatUnreadBadge, val); }
bool Preferences::chatWebLinks() const { return get(&Data::chatWebLinks); }
void Preferences::setChatWebLinks(bool val) { set(&Data::chatWebLinks, val); }
bool Preferences::chatModStar() const { return get(&Data::chatModStar); }
void Preferences::setChatModStar(bool val) { set(&Data::chatModStar, val); }
bool Preferences::chatRoomPrivateMessages() const { return get(&Data::chatRoomPrivateMessages); }
void Preferences::setChatRoomPrivateMessages(bool val) { set(&Data::chatRoomPrivateMessages, val); }
bool Preferences::chatRoomMedia() const { return get(&Data::chatRoomMedia); }
void Preferences::setChatRoomMedia(bool val) { set(&Data::chatRoomMedia, val); }
bool Preferences::chatRoomVideos() const { return get(&Data::chatRoomVideos); }
void Preferences::setChatRoomVideos(bool val) { set(&Data::chatRoomVideos, val); }

bool Preferences::indicateRatings() const { return get(&Data::indicateRatings); }

void Preferences::setIndicateRatings(bool val) { set(&Data::indicateRatings, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Security (extended)
// ---------------------------------------------------------------------------

bool Preferences::useSecureIdent() const { return get(&Data::useSecureIdent); }

void Preferences::setUseSecureIdent(bool val) { set(&Data::useSecureIdent, val); }

bool Preferences::antiLeecher() const { return get(&Data::antiLeecher); }

void Preferences::setAntiLeecher(bool val) { set(&Data::antiLeecher, val); }

int Preferences::antiLeecherLevel() const { return get(&Data::antiLeecherLevel); }

void Preferences::setAntiLeecherLevel(int val) { set(&Data::antiLeecherLevel, std::clamp(val, 0, 2)); }

// Strict + Chinese = verycd-tag, the widest VeryCD/easyMule rule set
int Preferences::antiLeecherVariant() const
{
    return antiLeecherLevel() == 2 ? SDLP_VARIANT_VERYCD_TAG : SDLP_VARIANT_LITE;
}

bool Preferences::antiLeecherSoftReduceScore() const { return antiLeecherLevel() == 0; }

bool Preferences::clientAnalyzer() const { return get(&Data::clientAnalyzer); }

void Preferences::setClientAnalyzer(bool val) { set(&Data::clientAnalyzer, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Shared file visibility
// ---------------------------------------------------------------------------

int Preferences::viewSharedFilesAccess() const { return get(&Data::viewSharedFilesAccess); }

void Preferences::setViewSharedFilesAccess(int val) { set(&Data::viewSharedFilesAccess, val); }

int Preferences::ed3kBrowseAccess() const { return get(&Data::ed3kBrowseAccess); }

void Preferences::setEd3kBrowseAccess(int val) { set(&Data::ed3kBrowseAccess, std::clamp(val, 0, 2)); }

bool Preferences::ed3kBrowseAnon() const { return get(&Data::ed3kBrowseAnon); }

void Preferences::setEd3kBrowseAnon(bool val) { set(&Data::ed3kBrowseAnon, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Download behavior
// ---------------------------------------------------------------------------

bool Preferences::autoDownloadPriority() const { return get(&Data::autoDownloadPriority); }

void Preferences::setAutoDownloadPriority(bool val) { set(&Data::autoDownloadPriority, val); }

bool Preferences::addNewFilesPaused() const { return get(&Data::addNewFilesPaused); }

void Preferences::setAddNewFilesPaused(bool val) { set(&Data::addNewFilesPaused, val); }

bool Preferences::useSaveLoadSources() const { return get(&Data::useSaveLoadSources); }

void Preferences::setUseSaveLoadSources(bool val) { set(&Data::useSaveLoadSources, val); }

bool Preferences::rememberUploadQueue() const { return get(&Data::rememberUploadQueue); }

void Preferences::setRememberUploadQueue(bool val) { set(&Data::rememberUploadQueue, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Files (extended)
// ---------------------------------------------------------------------------

bool Preferences::autoSharedFilesPriority() const { return get(&Data::autoSharedFilesPriority); }

void Preferences::setAutoSharedFilesPriority(bool val) { set(&Data::autoSharedFilesPriority, val); }

bool Preferences::transferFullChunks() const { return get(&Data::transferFullChunks); }

void Preferences::setTransferFullChunks(bool val) { set(&Data::transferFullChunks, val); }

bool Preferences::previewPrio() const { return get(&Data::previewPrio); }

void Preferences::setPreviewPrio(bool val) { set(&Data::previewPrio, val); }

bool Preferences::downloadSeeking() const { return get(&Data::downloadSeeking); }

void Preferences::setDownloadSeeking(bool val) { set(&Data::downloadSeeking, val); }

bool Preferences::previewSkipsGaps() const { return get(&Data::previewSkipsGaps); }

void Preferences::setPreviewSkipsGaps(bool val) { set(&Data::previewSkipsGaps, val); }

bool Preferences::startNextPausedFile() const { return get(&Data::startNextPausedFile); }

void Preferences::setStartNextPausedFile(bool val) { set(&Data::startNextPausedFile, val); }

bool Preferences::startNextPausedFileSameCat() const { return get(&Data::startNextPausedFileSameCat); }

void Preferences::setStartNextPausedFileSameCat(bool val) { set(&Data::startNextPausedFileSameCat, val); }

bool Preferences::startNextPausedFileOnlySameCat() const { return get(&Data::startNextPausedFileOnlySameCat); }

void Preferences::setStartNextPausedFileOnlySameCat(bool val) { set(&Data::startNextPausedFileOnlySameCat, val); }

bool Preferences::rememberDownloadedFiles() const { return get(&Data::rememberDownloadedFiles); }

void Preferences::setRememberDownloadedFiles(bool val) { set(&Data::rememberDownloadedFiles, val); }

bool Preferences::rememberCancelledFiles() const { return get(&Data::rememberCancelledFiles); }

void Preferences::setRememberCancelledFiles(bool val) { set(&Data::rememberCancelledFiles, val); }

bool Preferences::autoRenameToMajorityName() const { return get(&Data::autoRenameToMajorityName); }

void Preferences::setAutoRenameToMajorityName(bool val) { set(&Data::autoRenameToMajorityName, val); }

bool Preferences::watchSharedDirs() const { return get(&Data::watchSharedDirs); }

void Preferences::setWatchSharedDirs(bool val) { set(&Data::watchSharedDirs, val); }

int Preferences::sharedDirsPollMinutes() const { return get(&Data::sharedDirsPollMinutes); }

void Preferences::setSharedDirsPollMinutes(int val)
{
    set(&Data::sharedDirsPollMinutes, std::clamp(val, 0, kSharedDirsPollMinutesMax));
}


bool Preferences::seenFileIndex() const { return get(&Data::seenFileIndex); }
void Preferences::setSeenFileIndex(bool val) { set(&Data::seenFileIndex, val); }

QStringList Preferences::archivePasswords() const { return get(&Data::archivePasswords); }

void Preferences::setArchivePasswords(const QStringList& val)
{
    // one per entry, no blanks, no repeats; order kept (tried first to last)
    QStringList clean;
    for (const QString& pw : val) {
        if (!pw.isEmpty() && !clean.contains(pw))
            clean.append(pw);
    }
    set(&Data::archivePasswords, clean);
}

QStringList Preferences::skippedShareExtensions() const { return get(&Data::skippedShareExtensions); }

void Preferences::setSkippedShareExtensions(const QStringList& val)
{
    set(&Data::skippedShareExtensions, normalizedExtensions(val));
}

QStringList Preferences::defaultSkippedShareExtensions()
{
    return QStringList{
        QStringLiteral(".dctmp"),        // DC++ / AirDC++
        QStringLiteral(".crdownload"),   // Chrome, Edge
        QStringLiteral(".opdownload"),   // Opera
        QStringLiteral(".partial"),      // old IE / Edge
        QStringLiteral(".!ut"),          // uTorrent
        QStringLiteral(".!qb"),          // qBittorrent
        QStringLiteral(".!bt"),          // BitTorrent / BitComet
        QStringLiteral(".bc!"),          // BitComet
        QStringLiteral(".aria2"),        // aria2 control file
        QStringLiteral(".filepart"),     // WinSCP
        QStringLiteral(".xltd"),         // Xunlei / Thunder
        QStringLiteral(".icloud"),       // iCloud placeholder, no data
        QStringLiteral(".tmp"),
        QStringLiteral(".temp"),
        QStringLiteral(".!sync"),        // Resilio Sync
        QStringLiteral(".td"),           // Thunder
        QStringLiteral(".download"),     // Safari (file form)
        QStringLiteral(".swp"),          // vim swap
        QStringLiteral(".bak"),
        QStringLiteral(".lnk"),          // Windows shortcut
        QStringLiteral(".ds_store"),     // macOS Finder
        QStringLiteral(".thumbs.db"),    // Windows thumbnail cache (whole name Thumbs.db)
        QStringLiteral(".ehthumbs.db"),  // Windows Media Center thumbnails
        QStringLiteral(".desktop.ini"),  // Windows folder settings
    } + defaultSkippedShareFolders() + defaultSkippedSecrets();
}

QStringList Preferences::defaultSkippedShareFolders()
{
    // no spaces: the Options field splits on them
    return {
        QStringLiteral("@eadir/"),             // Synology thumbnails, media index
        QStringLiteral("#recycle/"),           // Synology recycle bin
        QStringLiteral("#snapshot/"),          // Synology snapshots
        QStringLiteral("@recycle/"),           // QNAP recycle bin
        QStringLiteral("@recently-snapshot/"), // QNAP snapshots
        QStringLiteral(".@__thumb/"),          // QNAP / Asustor thumbnails
        QStringLiteral(".streams/"),           // QNAP media streams
        QStringLiteral(".wdmc/"),              // WD My Cloud thumbnails
        QStringLiteral(".snapshot/"),          // NetApp / NAS snapshots
        QStringLiteral(".zfs/"),               // ZFS snapshots (TrueNAS)
        QStringLiteral(".dav/"),               // Mountain Duck cache
        QStringLiteral(".appledouble/"),       // AFP/SMB resource forks
        QStringLiteral(".appledb/"),
        QStringLiteral(".appledesktop/"),
        QStringLiteral(".temporaryitems/"),    // macOS
        QStringLiteral(".trashes/"),
        QStringLiteral(".spotlight-v100/"),
        QStringLiteral(".fseventsd/"),
        QStringLiteral(".documentrevisions-v100/"),
        QStringLiteral("$recycle.bin/"),       // Windows recycle bin
        QStringLiteral("lost+found/"),         // Linux fsck
        QStringLiteral(".thumbnails/"),        // Linux thumbnail cache
        QStringLiteral(".stversions/"),        // Syncthing old versions
        QStringLiteral(".sync/"),              // Resilio Sync archive
    };
}

QStringList Preferences::defaultSkippedSecrets()
{
    // not ".key": also Apple Keynote (isSensitiveName() warns about the unclear ones)
    return {
        QStringLiteral(".ssh/"),
        QStringLiteral(".gnupg/"),
        QStringLiteral("id_rsa"),
        QStringLiteral("id_ed25519"),
        QStringLiteral(".kdbx"),   // KeePass
        QStringLiteral(".ppk"),    // PuTTY key
        QStringLiteral(".env"),
    };
}

QStringList Preferences::normalizedExtensions(const QStringList& val)
{
    QStringList clean;
    for (QString ext : val) {
        ext = ext.trimmed().toLower();
        ext.replace(u'\\', u'/');
        const bool folder = ext.endsWith(u'/');
        while (ext.endsWith(u'/'))
            ext.chop(1);
        if (ext.isEmpty() || ext == QLatin1String("."))
            continue;
        if (folder) {
            if (ext.contains(u'/'))
                continue;   // a folder name, not a path
            ext.append(u'/');
        }
        if (!clean.contains(ext))
            clean.append(ext);
    }
    return clean;
}

bool Preferences::hasSkippedExtension(const QString& fileName, const QStringList& exts)
{
    // ".thumbs.db" (inner dot) also matches the whole name "Thumbs.db";
    // "synoindex_media_info" (no dot) matches any name ending so, the whole name too
    return std::ranges::any_of(exts, [&](const QString& e) {
        if (e.endsWith(u'/'))
            return false;
        if (fileName.endsWith(e, Qt::CaseInsensitive))
            return true;
        const QStringView name = QStringView(e).mid(1);
        return e.startsWith(u'.') && name.contains(u'.')
            && fileName.compare(name, Qt::CaseInsensitive) == 0;
    });
}

bool Preferences::isSkippedFolder(QStringView dirName, const QStringList& exts)
{
    return std::ranges::any_of(exts, [&](const QString& e) {
        return e.endsWith(u'/') && QStringView(e).chopped(1).compare(dirName, Qt::CaseInsensitive) == 0;
    });
}

bool Preferences::inSkippedFolder(const QString& dirPath, const QStringList& exts)
{
    if (!std::ranges::any_of(exts, [](const QString& e) { return e.endsWith(u'/'); }))
        return false;
    const QString path = QDir::fromNativeSeparators(dirPath);
    for (const QStringView part : QStringView(path).split(u'/', Qt::SkipEmptyParts))
        if (isSkippedFolder(part, exts))
            return true;
    return false;
}

bool Preferences::archiveRecursiveExtract() const { return get(&Data::archiveRecursiveExtract); }
void Preferences::setArchiveRecursiveExtract(bool val) { set(&Data::archiveRecursiveExtract, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Disk space
// ---------------------------------------------------------------------------

bool Preferences::checkDiskspace() const { return get(&Data::checkDiskspace); }

void Preferences::setCheckDiskspace(bool val) { set(&Data::checkDiskspace, val); }

uint64 Preferences::minFreeDiskSpace() const { return get(&Data::minFreeDiskSpace); }

void Preferences::setMinFreeDiskSpace(uint64 val) { set(&Data::minFreeDiskSpace, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Search
// ---------------------------------------------------------------------------

bool Preferences::enableSearchResultFilter() const { return get(&Data::enableSearchResultFilter); }

void Preferences::setEnableSearchResultFilter(bool val) { set(&Data::enableSearchResultFilter, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Network detection
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Getters / setters — GUI (General page)
// ---------------------------------------------------------------------------

bool Preferences::promptOnExit() const { return get(&Data::promptOnExit); }

void Preferences::setPromptOnExit(bool val) { set(&Data::promptOnExit, val); }

bool Preferences::startMinimized() const { return get(&Data::startMinimized); }

void Preferences::setStartMinimized(bool val) { set(&Data::startMinimized, val); }

bool Preferences::showSplashScreen() const { return get(&Data::showSplashScreen); }

void Preferences::setShowSplashScreen(bool val) { set(&Data::showSplashScreen, val); }

QString Preferences::language() const { return get(&Data::language); }

void Preferences::setLanguage(const QString& val) { set(&Data::language, val); }

bool Preferences::enableOnlineSignature() const { return get(&Data::enableOnlineSignature); }

void Preferences::setEnableOnlineSignature(bool val) { set(&Data::enableOnlineSignature, val); }

bool Preferences::enableMiniMule() const { return get(&Data::enableMiniMule); }

void Preferences::setEnableMiniMule(bool val) { set(&Data::enableMiniMule, val); }

bool Preferences::preventStandby() const { return get(&Data::preventStandby); }

void Preferences::setPreventStandby(bool val) { set(&Data::preventStandby, val); }

bool Preferences::startWithOS() const { return get(&Data::startWithOS); }

void Preferences::setStartWithOS(bool val) { set(&Data::startWithOS, val); }

uint32 Preferences::startVersion() const { return get(&Data::startVersion); }

void Preferences::setStartVersion(uint32 val) { set(&Data::startVersion, val); }

bool Preferences::newerPeersNotice() const { return get(&Data::newerPeersNotice); }

bool Preferences::versionCheckEnabled() const { return get(&Data::versionCheckEnabled); }

void Preferences::setVersionCheckEnabled(bool val) { set(&Data::versionCheckEnabled, val); }

int Preferences::versionCheckDays() const { return get(&Data::versionCheckDays); }

void Preferences::setVersionCheckDays(int val)
{
    QWriteLocker lock(&m_lock);
    m_data->versionCheckDays = std::clamp(val, 1, 14);
}

bool Preferences::bringToFrontOnLinkClick() const { return get(&Data::bringToFrontOnLinkClick); }

void Preferences::setBringToFrontOnLinkClick(bool val) { set(&Data::bringToFrontOnLinkClick, val); }

// ---------------------------------------------------------------------------
// Getters / setters — GUI (Display page)
// ---------------------------------------------------------------------------

int Preferences::depth3D() const { return get(&Data::depth3D); }

void Preferences::setDepth3D(int val) { set(&Data::depth3D, val); }

int Preferences::tooltipDelay() const { return get(&Data::tooltipDelay); }

void Preferences::setTooltipDelay(int val) { set(&Data::tooltipDelay, val); }

bool Preferences::minimizeToTray() const { return get(&Data::minimizeToTray); }

void Preferences::setMinimizeToTray(bool val) { set(&Data::minimizeToTray, val); }

bool Preferences::showTrayIcon() const { return get(&Data::showTrayIcon); }

void Preferences::setShowTrayIcon(bool val) { set(&Data::showTrayIcon, val); }

bool Preferences::closeToTray() const { return get(&Data::closeToTray); }

void Preferences::setCloseToTray(bool val) { set(&Data::closeToTray, val); }

bool Preferences::xmasIcons() const { return get(&Data::xmasIcons); }

void Preferences::setXmasIcons(bool val) { set(&Data::xmasIcons, val); }

bool Preferences::transferDoubleClick() const { return get(&Data::transferDoubleClick); }

void Preferences::setTransferDoubleClick(bool val) { set(&Data::transferDoubleClick, val); }

bool Preferences::showDwlPercentage() const { return get(&Data::showDwlPercentage); }

void Preferences::setShowDwlPercentage(bool val) { set(&Data::showDwlPercentage, val); }

int Preferences::downloadBarMode() const { return get(&Data::downloadBarMode); }

void Preferences::setDownloadBarMode(int val) { set(&Data::downloadBarMode, std::clamp(val, 0, 2)); }

bool Preferences::simpleUploadBar() const { return get(&Data::simpleUploadBar); }

void Preferences::setSimpleUploadBar(bool val) { set(&Data::simpleUploadBar, val); }

bool Preferences::showNetworkNames() const { return get(&Data::showNetworkNames); }

void Preferences::setShowNetworkNames(bool val) { set(&Data::showNetworkNames, val); }

int Preferences::dateFormat() const { return get(&Data::dateFormat); }

void Preferences::setDateFormat(int val) { set(&Data::dateFormat, std::clamp(val, 0, 2)); }

bool Preferences::showActiveDownloadsBold() const { return get(&Data::showActiveDownloadsBold); }

void Preferences::setShowActiveDownloadsBold(bool val) { set(&Data::showActiveDownloadsBold, val); }

bool Preferences::showRatesInTitle() const { return get(&Data::showRatesInTitle); }

void Preferences::setShowRatesInTitle(bool val) { set(&Data::showRatesInTitle, val); }

bool Preferences::showStatusBarFreeSpace() const { return get(&Data::showStatusBarFreeSpace); }

void Preferences::setShowStatusBarFreeSpace(bool val) { set(&Data::showStatusBarFreeSpace, val); }

bool Preferences::showStatusBarSessionTotals() const { return get(&Data::showStatusBarSessionTotals); }

void Preferences::setShowStatusBarSessionTotals(bool val) { set(&Data::showStatusBarSessionTotals, val); }

int Preferences::statusMessageSecs() const { return get(&Data::statusMessageSecs); }

bool Preferences::showCatTabInfos() const { return get(&Data::showCatTabInfos); }

void Preferences::setShowCatTabInfos(bool val) { set(&Data::showCatTabInfos, val); }

int Preferences::categoryTabLimit() const { return get(&Data::categoryTabLimit); }

void Preferences::setCategoryTabLimit(int val) { set(&Data::categoryTabLimit, std::clamp(val, 0, kMaxCategories)); }

bool Preferences::categoryListGroups() const { return get(&Data::categoryListGroups); }

void Preferences::setCategoryListGroups(bool val) { set(&Data::categoryListGroups, val); }

QStringList Preferences::categoryGroupSeparators() const { return get(&Data::categoryGroupSeparators); }

QStringList Preferences::defaultCategoryGroupSeparators()
{
    return {QStringLiteral("/"), QStringLiteral("\\"), QStringLiteral(" - "), QStringLiteral(" \u2013 "),
            QStringLiteral(" \u2014 "), QStringLiteral(":"), QStringLiteral("\uFF1A"), QStringLiteral("|"),
            QStringLiteral(">")};
}

bool Preferences::autoRemoveFinishedDownloads() const { return get(&Data::autoRemoveFinishedDownloads); }

void Preferences::setAutoRemoveFinishedDownloads(bool val) { set(&Data::autoRemoveFinishedDownloads, val); }

bool Preferences::showTransToolbar() const { return get(&Data::showTransToolbar); }

void Preferences::setShowTransToolbar(bool val) { set(&Data::showTransToolbar, val); }

bool Preferences::showSpeedGraph() const { return get(&Data::showSpeedGraph); }

void Preferences::setShowSpeedGraph(bool val) { set(&Data::showSpeedGraph, val); }

uint32 Preferences::speedGraphTimeRangeMin() const { return get(&Data::speedGraphTimeRangeMin); }

void Preferences::setSpeedGraphTimeRangeMin(uint32 val) { set(&Data::speedGraphTimeRangeMin, val); }

bool Preferences::storeSearches() const { return get(&Data::storeSearches); }

void Preferences::setStoreSearches(bool val) { set(&Data::storeSearches, val); }

bool Preferences::disableKnownClientList() const { return get(&Data::disableKnownClientList); }

void Preferences::setDisableKnownClientList(bool val) { set(&Data::disableKnownClientList, val); }

bool Preferences::disableQueueList() const { return get(&Data::disableQueueList); }

void Preferences::setDisableQueueList(bool val) { set(&Data::disableQueueList, val); }

bool Preferences::useAutoCompletion() const { return get(&Data::useAutoCompletion); }

void Preferences::setUseAutoCompletion(bool val) { set(&Data::useAutoCompletion, val); }

bool Preferences::useOriginalIcons() const { return get(&Data::useOriginalIcons); }

void Preferences::setUseOriginalIcons(bool val) { set(&Data::useOriginalIcons, val); }

int Preferences::geoIpSource() const { return get(&Data::geoIpSource); }

void Preferences::setGeoIpSource(int val) { set(&Data::geoIpSource, std::clamp(val, 0, 1)); }

QString Preferences::geoIpAccountId() const { return get(&Data::geoIpAccountId); }

void Preferences::setGeoIpAccountId(const QString& val) { set(&Data::geoIpAccountId, val); }

QString Preferences::geoIpLicenseKey() const { return get(&Data::geoIpLicenseKey); }

void Preferences::setGeoIpLicenseKey(const QString& val) { set(&Data::geoIpLicenseKey, val); }

bool Preferences::geoIpAutoUpdate() const { return get(&Data::geoIpAutoUpdate); }

void Preferences::setGeoIpAutoUpdate(bool val) { set(&Data::geoIpAutoUpdate, val); }

qint64 Preferences::geoIpLastCheck() const { return get(&Data::geoIpLastCheck); }

void Preferences::setGeoIpLastCheck(qint64 val) { set(&Data::geoIpLastCheck, val); }

HttpValidators Preferences::downloadValidators(const QString& key, const QString& url) const
{
    QReadLocker lock(&m_lock);
    const auto it = m_data->downloadValidators.constFind(key);
    if (it == m_data->downloadValidators.cend() || it->url != url)
        return {};
    return it->validators;
}

void Preferences::setDownloadValidators(const QString& key, const QString& url,
                                        const HttpValidators& validators)
{
    QWriteLocker lock(&m_lock);
    if (validators.isEmpty())
        m_data->downloadValidators.remove(key);
    else
        m_data->downloadValidators.insert(key, {url, validators});
}

QString Preferences::logFont() const { return get(&Data::logFont); }

void Preferences::setLogFont(const QString& val) { set(&Data::logFont, val); }

// ---------------------------------------------------------------------------
// Getters / setters — GUI (Files page)
// ---------------------------------------------------------------------------

bool Preferences::watchClipboard4ED2KLinks() const { return get(&Data::watchClipboard4ED2KLinks); }

void Preferences::setWatchClipboard4ED2KLinks(bool val) { set(&Data::watchClipboard4ED2KLinks, val); }

bool Preferences::useAdvancedCalcRemainingTime() const { return get(&Data::useAdvancedCalcRemainingTime); }

void Preferences::setUseAdvancedCalcRemainingTime(bool val) { set(&Data::useAdvancedCalcRemainingTime, val); }

QString Preferences::videoPlayerCommand() const { return get(&Data::videoPlayerCommand); }

void Preferences::setVideoPlayerCommand(const QString& val) { set(&Data::videoPlayerCommand, val); }

QString Preferences::videoPlayerArgs() const { return get(&Data::videoPlayerArgs); }

void Preferences::setVideoPlayerArgs(const QString& val) { set(&Data::videoPlayerArgs, val); }

bool Preferences::autoCleanupFilenames() const { return get(&Data::autoCleanupFilenames); }

void Preferences::setAutoCleanupFilenames(bool val) { set(&Data::autoCleanupFilenames, val); }

QString Preferences::filenameCleanups() const { return get(&Data::filenameCleanups); }
int Preferences::simpleCleanupOptions() const { return get(&Data::simpleCleanupOptions); }
void Preferences::setSimpleCleanupOptions(int val) { set(&Data::simpleCleanupOptions, val); }
QString Preferences::simpleCleanupSearch() const { return get(&Data::simpleCleanupSearch); }
void Preferences::setSimpleCleanupSearch(const QString& val) { set(&Data::simpleCleanupSearch, val); }
QString Preferences::simpleCleanupReplace() const { return get(&Data::simpleCleanupReplace); }
void Preferences::setSimpleCleanupReplace(const QString& val) { set(&Data::simpleCleanupReplace, val); }
QStringList Preferences::simpleCleanupSearchChars() const { return get(&Data::simpleCleanupSearchChars); }
void Preferences::setSimpleCleanupSearchChars(const QStringList& val) { set(&Data::simpleCleanupSearchChars, val); }
QStringList Preferences::simpleCleanupReplaceChars() const { return get(&Data::simpleCleanupReplaceChars); }
void Preferences::setSimpleCleanupReplaceChars(const QStringList& val) { set(&Data::simpleCleanupReplaceChars, val); }

void Preferences::setFilenameCleanups(const QString& val) { set(&Data::filenameCleanups, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Notifications (GUI-side)
// ---------------------------------------------------------------------------

int Preferences::notifySoundType() const { return get(&Data::notifySoundType); }

void Preferences::setNotifySoundType(int val) { set(&Data::notifySoundType, val); }

QString Preferences::notifySoundFile() const { return get(&Data::notifySoundFile); }

void Preferences::setNotifySoundFile(const QString& val) { set(&Data::notifySoundFile, val); }

// ---------------------------------------------------------------------------
// Getters / setters — Notifications (daemon-side)
// ---------------------------------------------------------------------------

bool Preferences::notifyOnLog() const { return get(&Data::notifyOnLog); }

void Preferences::setNotifyOnLog(bool val) { set(&Data::notifyOnLog, val); }

bool Preferences::notifyOnChat() const { return get(&Data::notifyOnChat); }

void Preferences::setNotifyOnChat(bool val) { set(&Data::notifyOnChat, val); }

bool Preferences::notifyOnChatMsg() const { return get(&Data::notifyOnChatMsg); }

void Preferences::setNotifyOnChatMsg(bool val) { set(&Data::notifyOnChatMsg, val); }

bool Preferences::notifyOnDownloadAdded() const { return get(&Data::notifyOnDownloadAdded); }

void Preferences::setNotifyOnDownloadAdded(bool val) { set(&Data::notifyOnDownloadAdded, val); }

bool Preferences::notifyOnDownloadFinished() const { return get(&Data::notifyOnDownloadFinished); }

void Preferences::setNotifyOnDownloadFinished(bool val) { set(&Data::notifyOnDownloadFinished, val); }

bool Preferences::notifyOpenFinishedOnClick() const { return get(&Data::notifyOpenFinishedOnClick); }

void Preferences::setNotifyOpenFinishedOnClick(bool val) { set(&Data::notifyOpenFinishedOnClick, val); }

bool Preferences::notifyOnNewVersion() const { return get(&Data::notifyOnNewVersion); }

void Preferences::setNotifyOnNewVersion(bool val) { set(&Data::notifyOnNewVersion, val); }

bool Preferences::notifyOnUrgent() const { return get(&Data::notifyOnUrgent); }

void Preferences::setNotifyOnUrgent(bool val) { set(&Data::notifyOnUrgent, val); }

bool Preferences::notifyEmailEnabled() const { return get(&Data::notifyEmailEnabled); }

void Preferences::setNotifyEmailEnabled(bool val) { set(&Data::notifyEmailEnabled, val); }

QString Preferences::notifyEmailSmtpServer() const { return get(&Data::notifyEmailSmtpServer); }

void Preferences::setNotifyEmailSmtpServer(const QString& val) { set(&Data::notifyEmailSmtpServer, val); }

uint16 Preferences::notifyEmailSmtpPort() const { return get(&Data::notifyEmailSmtpPort); }

void Preferences::setNotifyEmailSmtpPort(uint16 val) { set(&Data::notifyEmailSmtpPort, val); }

int Preferences::notifyEmailSmtpAuth() const { return get(&Data::notifyEmailSmtpAuth); }

void Preferences::setNotifyEmailSmtpAuth(int val) { set(&Data::notifyEmailSmtpAuth, val); }

int Preferences::notifyEmailSmtpSecurity() const { return get(&Data::notifyEmailSmtpSecurity); }

void Preferences::setNotifyEmailSmtpSecurity(int val) { set(&Data::notifyEmailSmtpSecurity, std::clamp(val, 0, 2)); }

QString Preferences::notifyEmailSmtpUser() const { return get(&Data::notifyEmailSmtpUser); }

void Preferences::setNotifyEmailSmtpUser(const QString& val) { set(&Data::notifyEmailSmtpUser, val); }

QString Preferences::notifyEmailSmtpPassword() const { return get(&Data::notifyEmailSmtpPassword); }

void Preferences::setNotifyEmailSmtpPassword(const QString& val) { set(&Data::notifyEmailSmtpPassword, val); }

QString Preferences::notifyEmailRecipient() const { return get(&Data::notifyEmailRecipient); }

void Preferences::setNotifyEmailRecipient(const QString& val) { set(&Data::notifyEmailRecipient, val); }

QString Preferences::notifyEmailSender() const { return get(&Data::notifyEmailSender); }

void Preferences::setNotifyEmailSender(const QString& val) { set(&Data::notifyEmailSender, val); }

// ---------------------------------------------------------------------------
// IPC sync
// ---------------------------------------------------------------------------

QCborMap Preferences::toIpcMap() const
{
    // Limits go out as stored, not as scheduled: Options sends them back on Apply
    QCborMap prefs;
    prefs.insert(QStringLiteral("nick"), nick());
    prefs.insert(QStringLiteral("port"), port());
    prefs.insert(QStringLiteral("udpPort"), udpPort());
    prefs.insert(QStringLiteral("randomizePortsAtStart"), randomizePortsAtStart());
    prefs.insert(QStringLiteral("randomPortMin"), randomPortMin());
    prefs.insert(QStringLiteral("randomPortMax"), randomPortMax());
    prefs.insert(QStringLiteral("connectionChecker"), connectionChecker());
    prefs.insert(QStringLiteral("connectionCheckerUrl"), connectionCheckerUrl());
    prefs.insert(QStringLiteral("bindAddress"), bindAddress());
    prefs.insert(QStringLiteral("maxUpload"), static_cast<qint64>(configuredMaxUpload()));
    prefs.insert(QStringLiteral("maxDownload"), static_cast<qint64>(configuredMaxDownload()));
    prefs.insert(QStringLiteral("altSpeed"), altSpeed());
    prefs.insert(QStringLiteral("altSpeedUp"), static_cast<qint64>(altSpeedUp()));
    prefs.insert(QStringLiteral("altSpeedDown"), static_cast<qint64>(altSpeedDown()));
    prefs.insert(QStringLiteral("globalLimitUsenet"), globalLimitUsenet());
    prefs.insert(QStringLiteral("globalLimitBt"), globalLimitBt());
    prefs.insert(QStringLiteral("globalLimitHoster"), globalLimitHoster());
    // read-only: the pair in force (turtle and schedule applied)
    prefs.insert(QStringLiteral("inForceUpload"), static_cast<qint64>(maxUpload()));
    prefs.insert(QStringLiteral("inForceDownload"), static_cast<qint64>(maxDownload()));
    prefs.insert(QStringLiteral("maxGraphDownloadRate"), static_cast<qint64>(maxGraphDownloadRate()));
    prefs.insert(QStringLiteral("maxGraphUploadRate"), static_cast<qint64>(maxGraphUploadRate()));
    prefs.insert(QStringLiteral("maxConnections"), static_cast<qint64>(configuredMaxConnections()));
    prefs.insert(QStringLiteral("maxSourcesPerFile"), static_cast<qint64>(configuredMaxSourcesPerFile()));
    prefs.insert(QStringLiteral("autoConnect"), autoConnect());
    prefs.insert(QStringLiteral("reconnect"), reconnect());
    prefs.insert(QStringLiteral("showOverhead"), showOverhead());
    prefs.insert(QStringLiteral("networkED2K"), networkED2K());
    prefs.insert(QStringLiteral("disableEd2k"), disableEd2k());
    prefs.insert(QStringLiteral("kadEnabled"), kadEnabled());
    prefs.insert(QStringLiteral("schedulerEnabled"), schedulerEnabled());
    prefs.insert(QStringLiteral("enableUPnP"), enableUPnP());
    prefs.insert(QStringLiteral("separateIPv6Queue"), separateIPv6Queue());
    prefs.insert(QStringLiteral("ipv6UsePrivacyAddress"), ipv6UsePrivacyAddress());
    // the GUI runs the check, also one on a remote core
    prefs.insert(QStringLiteral("versionCheckEnabled"), versionCheckEnabled());
    prefs.insert(QStringLiteral("versionCheckDays"), static_cast<qint64>(versionCheckDays()));

    // Server
    prefs.insert(QStringLiteral("safeServerConnect"), safeServerConnect());
    prefs.insert(QStringLiteral("natTraversal"), natTraversal());
    prefs.insert(QStringLiteral("natDialUnlistedServers"), natDialUnlistedServers());
    prefs.insert(QStringLiteral("autoConnectStaticOnly"), autoConnectStaticOnly());
    prefs.insert(QStringLiteral("useServerPriorities"), useServerPriorities());
    prefs.insert(QStringLiteral("addServersFromServer"), addServersFromServer());
    prefs.insert(QStringLiteral("useUserSortedServerList"), useUserSortedServerList());
    prefs.insert(QStringLiteral("addServersFromClients"), addServersFromClients());
    prefs.insert(QStringLiteral("deadServerRetries"), static_cast<qint64>(deadServerRetries()));
    prefs.insert(QStringLiteral("removeDeadServers"), removeDeadServers());
    prefs.insert(QStringLiteral("globalSearchMaxFiles"), static_cast<qint64>(globalSearchMaxFiles()));
    prefs.insert(QStringLiteral("autoUpdateServerList"), autoUpdateServerList());
    prefs.insert(QStringLiteral("serverListURLs"), serverListURLs().join(QLatin1Char(' ')));
    prefs.insert(QStringLiteral("nodesDatURL"), nodesDatURL());
    prefs.insert(QStringLiteral("smartLowIdCheck"), smartLowIdCheck());
    prefs.insert(QStringLiteral("reachabilityWatch"), reachabilityWatch());
    prefs.insert(QStringLiteral("serverPreferIPv6"), serverPreferIPv6());
    prefs.insert(QStringLiteral("manualServerHighPriority"), manualServerHighPriority());

    // Proxy
    prefs.insert(QStringLiteral("proxyType"), proxyType());
    prefs.insert(QStringLiteral("proxyHost"), proxyHost());
    prefs.insert(QStringLiteral("proxyPort"), static_cast<qint64>(proxyPort()));
    prefs.insert(QStringLiteral("proxyEnablePassword"), proxyEnablePassword());
    prefs.insert(QStringLiteral("proxyUser"), proxyUser());
    prefs.insert(QStringLiteral("proxyPassword"), proxyPassword());
    prefs.insert(QStringLiteral("proxyDohUrl"), proxyDohUrl());
    prefs.insert(QStringLiteral("proxyDohUrls"), QCborArray::fromStringList(proxyDohUrls()));

    // Files page (daemon-side)
    prefs.insert(QStringLiteral("addNewFilesPaused"), addNewFilesPaused());
    prefs.insert(QStringLiteral("useSaveLoadSources"), useSaveLoadSources());
    prefs.insert(QStringLiteral("autoDownloadPriority"), autoDownloadPriority());
    prefs.insert(QStringLiteral("autoSharedFilesPriority"), autoSharedFilesPriority());
    prefs.insert(QStringLiteral("transferFullChunks"), transferFullChunks());
    prefs.insert(QStringLiteral("previewPrio"), previewPrio());
    prefs.insert(QStringLiteral("downloadSeeking"), downloadSeeking());
    prefs.insert(QStringLiteral("previewSkipsGaps"), previewSkipsGaps());
    prefs.insert(QStringLiteral("startNextPausedFile"), startNextPausedFile());
    prefs.insert(QStringLiteral("startNextPausedFileSameCat"), startNextPausedFileSameCat());
    prefs.insert(QStringLiteral("startNextPausedFileOnlySameCat"), startNextPausedFileOnlySameCat());
    prefs.insert(QStringLiteral("rememberDownloadedFiles"), rememberDownloadedFiles());
    prefs.insert(QStringLiteral("rememberCancelledFiles"), rememberCancelledFiles());
    prefs.insert(QStringLiteral("autoRenameToMajorityName"), autoRenameToMajorityName());
    prefs.insert(QStringLiteral("watchSharedDirs"), watchSharedDirs());
    prefs.insert(QStringLiteral("sharedDirsPollMinutes"), sharedDirsPollMinutes());
    prefs.insert(QStringLiteral("seenFileIndex"), seenFileIndex());
    prefs.insert(QStringLiteral("archivePasswords"), QCborArray::fromStringList(archivePasswords()));
    prefs.insert(QStringLiteral("skippedShareExtensions"), QCborArray::fromStringList(skippedShareExtensions()));
    prefs.insert(QStringLiteral("archiveRecursiveExtract"), archiveRecursiveExtract());

    // Notifications (daemon-side)
    prefs.insert(QStringLiteral("notifyOnLog"), notifyOnLog());
    prefs.insert(QStringLiteral("notifyOnChat"), notifyOnChat());
    prefs.insert(QStringLiteral("notifyOnChatMsg"), notifyOnChatMsg());
    prefs.insert(QStringLiteral("notifyOnDownloadAdded"), notifyOnDownloadAdded());
    prefs.insert(QStringLiteral("notifyOnDownloadFinished"), notifyOnDownloadFinished());
    prefs.insert(QStringLiteral("notifyOpenFinishedOnClick"), notifyOpenFinishedOnClick());
    prefs.insert(QStringLiteral("notifyOnNewVersion"), notifyOnNewVersion());
    prefs.insert(QStringLiteral("notifyOnUrgent"), notifyOnUrgent());
    prefs.insert(QStringLiteral("notifyEmailEnabled"), notifyEmailEnabled());
    prefs.insert(QStringLiteral("notifyEmailSmtpServer"), notifyEmailSmtpServer());
    prefs.insert(QStringLiteral("notifyEmailSmtpPort"), static_cast<qint64>(notifyEmailSmtpPort()));
    prefs.insert(QStringLiteral("notifyEmailSmtpAuth"), notifyEmailSmtpAuth());
    prefs.insert(QStringLiteral("notifyEmailSmtpSecurity"), notifyEmailSmtpSecurity());
    prefs.insert(QStringLiteral("notifyEmailSmtpUser"), notifyEmailSmtpUser());
    prefs.insert(QStringLiteral("notifyEmailSmtpPassword"), notifyEmailSmtpPassword());
    prefs.insert(QStringLiteral("notifyEmailRecipient"), notifyEmailRecipient());
    prefs.insert(QStringLiteral("notifyEmailSender"), notifyEmailSender());

    // Messages and Comments
    prefs.insert(QStringLiteral("msgOnlyFriends"), msgOnlyFriends());
    prefs.insert(QStringLiteral("enableSpamFilter"), enableSpamFilter());
    prefs.insert(QStringLiteral("useChatCaptchas"), useChatCaptchas());
    prefs.insert(QStringLiteral("messageFilter"), messageFilter());
    prefs.insert(QStringLiteral("commentFilter"), commentFilter());

    // Security
    prefs.insert(QStringLiteral("filterServerByIP"), filterServerByIP());
    prefs.insert(QStringLiteral("ipFilterLevel"), static_cast<qint64>(ipFilterLevel()));
    prefs.insert(QStringLiteral("ipFilterEnabled"), ipFilterEnabled());
    prefs.insert(QStringLiteral("viewSharedFilesAccess"), viewSharedFilesAccess());
    prefs.insert(QStringLiteral("cryptLayerSupported"), cryptLayerSupported());
    prefs.insert(QStringLiteral("cryptLayerRequested"), cryptLayerRequested());
    prefs.insert(QStringLiteral("cryptLayerRequired"), cryptLayerRequired());
    prefs.insert(QStringLiteral("cryptLayerRequiredStrict"), cryptLayerRequiredStrict());
    prefs.insert(QStringLiteral("cryptTCPPaddingLength"), static_cast<qint64>(cryptTCPPaddingLength()));
    prefs.insert(QStringLiteral("natTraversalStrictObfuscation"), natTraversalStrictObfuscation());
    prefs.insert(QStringLiteral("useSafeKad"), useSafeKad());
    prefs.insert(QStringLiteral("useFastKad"), useFastKad());
    prefs.insert(QStringLiteral("useSecureIdent"), useSecureIdent());
    prefs.insert(QStringLiteral("antiLeecher"), antiLeecher());
    prefs.insert(QStringLiteral("antiLeecherLevel"), antiLeecherLevel());
    prefs.insert(QStringLiteral("clientAnalyzer"), clientAnalyzer());
    prefs.insert(QStringLiteral("enableSearchResultFilter"), enableSearchResultFilter());
    prefs.insert(QStringLiteral("ipFilterUpdateUrl"), ipFilterUpdateUrl());
    prefs.insert(QStringLiteral("ipFilterAutoUpdate"), ipFilterAutoUpdate());
    prefs.insert(QStringLiteral("ipFilterUpdateDays"), ipFilterUpdateDays());
    prefs.insert(QStringLiteral("ipFilterLastUpdate"), ipFilterLastUpdate());
    prefs.insert(QStringLiteral("geoIpSource"), geoIpSource());
    prefs.insert(QStringLiteral("geoIpAccountId"), geoIpAccountId());
    prefs.insert(QStringLiteral("geoIpLicenseKey"), geoIpLicenseKey());
    prefs.insert(QStringLiteral("geoIpAutoUpdate"), geoIpAutoUpdate());
    prefs.insert(QStringLiteral("geoIpLastCheck"), geoIpLastCheck());
    prefs.insert(QStringLiteral("appToken"), appToken());

    // Usenet. The server list travels over GetNewsServers=720 instead, because
    // it carries credentials and needs the password-withholding rules.
    prefs.insert(QStringLiteral("usenetEnabled"), usenetEnabled());
    prefs.insert(QStringLiteral("usenetSingleTransfer"), usenetSingleTransfer());
    prefs.insert(QStringLiteral("usenetRetryIntervalSeconds"),
                 static_cast<qint64>(usenetRetryIntervalSeconds()));
    prefs.insert(QStringLiteral("usenetDownloadSharePercent"),
                 static_cast<qint64>(usenetDownloadSharePercent()));
    prefs.insert(QStringLiteral("usenetMaxDownloadKb"), static_cast<qint64>(configuredUsenetMaxDownloadKb()));
    prefs.insert(QStringLiteral("usenetPar2Repair"), usenetPar2Repair());
    prefs.insert(QStringLiteral("usenetPar2RenameFiles"), usenetPar2RenameFiles());
    prefs.insert(QStringLiteral("usenetUnpack"), usenetUnpack());
    prefs.insert(QStringLiteral("usenetCleanupAfterUnpack"), usenetCleanupAfterUnpack());
    prefs.insert(QStringLiteral("usenetDirectUnpack"), usenetDirectUnpack());
    prefs.insert(QStringLiteral("usenetEncryptedPreview"), usenetEncryptedPreview());
    prefs.insert(QStringLiteral("usenetExternalUnpacker"), usenetExternalUnpacker());
    prefs.insert(QStringLiteral("usenetHealthCheck"), static_cast<qint64>(usenetHealthCheck()));
    prefs.insert(QStringLiteral("usenetHealthMinPercent"),
                 static_cast<qint64>(usenetHealthMinPercent()));
    prefs.insert(QStringLiteral("usenetAutoAddPaused"), usenetAutoAddPaused());
    prefs.insert(QStringLiteral("usenetMetaSelectedFileOnly"), usenetMetaSelectedFileOnly());
    // GUI writes it with SetUsenetPaused; REST through SetPreferences
    prefs.insert(QStringLiteral("usenetPaused"), usenetPaused());
    prefs.insert(QStringLiteral("usenetUseProxy"), usenetUseProxy());
    prefs.insert(QStringLiteral("usenetSfvCheck"), usenetSfvCheck());
    prefs.insert(QStringLiteral("usenetDirect"), usenetDirect());
    prefs.insert(QStringLiteral("usenetShareFiles"), usenetShareFiles());
    prefs.insert(QStringLiteral("usenetUnrepairableAction"),
                 static_cast<qint64>(usenetUnrepairableAction()));
    prefs.insert(QStringLiteral("usenetDeobfuscateNames"), usenetDeobfuscateNames());
    prefs.insert(QStringLiteral("usenetPropagationDelayMinutes"),
                 static_cast<qint64>(usenetPropagationDelayMinutes()));
    prefs.insert(QStringLiteral("usenetRetryOtherNzb"), usenetRetryOtherNzb());
    prefs.insert(QStringLiteral("usenetEpisodeDupes"), static_cast<qint64>(usenetEpisodeDupes()));
    prefs.insert(QStringLiteral("usenetUnwantedAction"),
                 static_cast<qint64>(usenetUnwantedAction()));
    prefs.insert(QStringLiteral("usenetUnwantedExtensions"), usenetUnwantedExtensions());
    prefs.insert(QStringLiteral("usenetWatchDir"), usenetWatchDir());
    prefs.insert(QStringLiteral("usenetDownloadDir"), usenetDownloadDir());

    // Indexers — the four search settings only. The account list travels over
    // GetIndexers=700 instead, because it carries API keys and needs the
    // key-withholding rules.
    prefs.insert(QStringLiteral("indexerResultLimit"), static_cast<qint64>(indexerResultLimit()));
    prefs.insert(QStringLiteral("indexerMaxPages"), static_cast<qint64>(indexerMaxPages()));
    prefs.insert(QStringLiteral("indexerTimeoutSeconds"),
                 static_cast<qint64>(indexerTimeoutSeconds()));
    prefs.insert(QStringLiteral("indexerCapsRefreshDays"),
                 static_cast<qint64>(indexerCapsRefreshDays()));
    prefs.insert(QStringLiteral("indexerEnhanceFeed"), indexerEnhanceFeed());
    prefs.insert(QStringLiteral("indexerFeedFileLinks"), indexerFeedFileLinks());

    // BitTorrent
    prefs.insert(QStringLiteral("btEnabled"), btEnabled());
    prefs.insert(QStringLiteral("btSingleTransfer"), btSingleTransfer());
    prefs.insert(QStringLiteral("btPeersInTransfers"), btPeersInTransfers());
    prefs.insert(QStringLiteral("btListenPort"), static_cast<qint64>(btListenPort()));
    prefs.insert(QStringLiteral("btDownloadDir"), btDownloadDir());
    prefs.insert(QStringLiteral("btMaxDownloadKb"), static_cast<qint64>(configuredBtMaxDownloadKb()));
    prefs.insert(QStringLiteral("btMaxUploadKb"), static_cast<qint64>(configuredBtMaxUploadKb()));
    prefs.insert(QStringLiteral("btStopAfterMetadata"), btStopAfterMetadata());
    prefs.insert(QStringLiteral("btShareMode"), btShareMode());
    prefs.insert(QStringLiteral("btMetaSelectedFileOnly"), btMetaSelectedFileOnly());
    prefs.insert(QStringLiteral("btDht"), btDht());
    prefs.insert(QStringLiteral("btLsd"), btLsd());
    prefs.insert(QStringLiteral("btPex"), btPex());
    prefs.insert(QStringLiteral("btAnnounceToAll"), btAnnounceToAll());
    prefs.insert(QStringLiteral("btEncryption"), static_cast<qint64>(btEncryption()));
    prefs.insert(QStringLiteral("btMaxActiveDownloads"),
                 static_cast<qint64>(btMaxActiveDownloads()));
    prefs.insert(QStringLiteral("btMaxActiveSeeds"), static_cast<qint64>(btMaxActiveSeeds()));
    prefs.insert(QStringLiteral("btSeedRatioPercent"), static_cast<qint64>(btSeedRatioPercent()));
    prefs.insert(QStringLiteral("btSeedTimeLimitMinutes"),
                 static_cast<qint64>(btSeedTimeLimitMinutes()));
    prefs.insert(QStringLiteral("btSeedMinSeeds"), static_cast<qint64>(btSeedMinSeeds()));
    prefs.insert(QStringLiteral("btDownloadSharePercent"),
                 static_cast<qint64>(btDownloadSharePercent()));
    prefs.insert(QStringLiteral("btUploadSharePercent"),
                 static_cast<qint64>(btUploadSharePercent()));
    prefs.insert(QStringLiteral("btMaxConnections"), static_cast<qint64>(btMaxConnections()));
    prefs.insert(QStringLiteral("btMaxConnectionsPerTorrent"),
                 static_cast<qint64>(btMaxConnectionsPerTorrent()));
    prefs.insert(QStringLiteral("btMaxUploads"), static_cast<qint64>(btMaxUploads()));
    prefs.insert(QStringLiteral("btMaxUploadsPerTorrent"),
                 static_cast<qint64>(btMaxUploadsPerTorrent()));
    prefs.insert(QStringLiteral("btPortMapping"), btPortMapping());
    prefs.insert(QStringLiteral("btAntiLeech"), btAntiLeech());
    prefs.insert(QStringLiteral("btBanLeecherClients"), btBanLeecherClients());
    prefs.insert(QStringLiteral("btAntiLeechSkipPrivate"), btAntiLeechSkipPrivate());
    prefs.insert(QStringLiteral("btIpFilter"), btIpFilter());
    prefs.insert(QStringLiteral("btIpFilterUrl"), btIpFilterUrl());
    prefs.insert(QStringLiteral("btIpFilterAutoUpdate"), btIpFilterAutoUpdate());
    prefs.insert(QStringLiteral("btIpFilterUpdateDays"), static_cast<qint64>(btIpFilterUpdateDays()));
    prefs.insert(QStringLiteral("btIpFilterLastUpdate"), btIpFilterLastUpdate());
    prefs.insert(QStringLiteral("btI2pMode"), static_cast<qint64>(btI2pMode()));
    prefs.insert(QStringLiteral("btI2pHost"), btI2pHost());
    prefs.insert(QStringLiteral("btI2pPort"), static_cast<qint64>(btI2pPort()));
    prefs.insert(QStringLiteral("btI2pMixed"), btI2pMixed());
    prefs.insert(QStringLiteral("btI2pOnlyNew"), btI2pOnlyNew());
    prefs.insert(QStringLiteral("btI2pEd3kJoin"), btI2pEd3kJoin());
    prefs.insert(QStringLiteral("btI2pTunnelLength"), static_cast<qint64>(btI2pTunnelLength()));
    prefs.insert(QStringLiteral("btI2pTunnelQuantity"), static_cast<qint64>(btI2pTunnelQuantity()));
    prefs.insert(QStringLiteral("btI2pTrackers"), btI2pTrackers().join(QLatin1Char(' ')));
    prefs.insert(QStringLiteral("btPublicTrackers"), btPublicTrackers().join(QLatin1Char(' ')));
    prefs.insert(QStringLiteral("btDefaultTrackers"), btDefaultTrackers().join(QLatin1Char(' ')));
    prefs.insert(QStringLiteral("btWatchDir"), btWatchDir());
    prefs.insert(QStringLiteral("btI2pRouterPort"), static_cast<qint64>(btI2pRouterPort()));
    prefs.insert(QStringLiteral("btI2pShare"), static_cast<qint64>(btI2pShare()));
    prefs.insert(QStringLiteral("btI2pBrowserProxy"), btI2pBrowserProxy());
    prefs.insert(QStringLiteral("btI2pBrowserProxyPort"), static_cast<qint64>(btI2pBrowserProxyPort()));
    prefs.insert(QStringLiteral("btI2pStatusPage"), btI2pStatusPage());
    prefs.insert(QStringLiteral("btI2pStatusPagePort"), static_cast<qint64>(btI2pStatusPagePort()));
    prefs.insert(QStringLiteral("btI2pStatusPageUser"), btI2pStatusPageUser());
    prefs.insert(QStringLiteral("btI2pStatusPagePassword"), btI2pStatusPagePassword());

    // ed3k
    prefs.insert(QStringLiteral("ed3kEnabled"), ed3kEnabled());
    prefs.insert(QStringLiteral("ed3kUdpPort"), static_cast<qint64>(ed3kUdpPort()));
    prefs.insert(QStringLiteral("ed3kHashCacheLowRamPercent"), static_cast<qint64>(ed3kHashCacheLowRamPercent()));
    prefs.insert(QStringLiteral("ed3kHashRamMiB"), static_cast<qint64>(ed3kHashRamMiB()));
    prefs.insert(QStringLiteral("ed3kKadStoreMiB"), static_cast<qint64>(ed3kKadStoreMiB()));
    prefs.insert(QStringLiteral("ed3kKadFarEvict"), ed3kKadFarEvict());
    prefs.insert(QStringLiteral("ed3kRoomHistoryStore"), ed3kRoomHistoryStore());
    prefs.insert(QStringLiteral("chatRoomPrivateMessages"), chatRoomPrivateMessages());
    prefs.insert(QStringLiteral("ed3kRoomHistoryMax"), static_cast<qint64>(ed3kRoomHistoryMax()));
    prefs.insert(QStringLiteral("ed3kJointDownloads"), ed3kJointDownloads());
    prefs.insert(QStringLiteral("ed3kCandidates"), ed3kCandidates());
    prefs.insert(QStringLiteral("ed3kShareUsenetPosts"), ed3kShareUsenetPosts());
    prefs.insert(QStringLiteral("ed3kArchiveContents"), ed3kArchiveContents());
    prefs.insert(QStringLiteral("ed3kLanUnlimited"), ed3kLanUnlimited());
    prefs.insert(QStringLiteral("ed3kRoomGateway"), ed3kRoomGateway());
    prefs.insert(QStringLiteral("ed3kRoomGatewayPuzzleBits"), static_cast<qint64>(ed3kRoomGatewayPuzzleBits()));
    prefs.insert(QStringLiteral("ed3kOwnSetsWatch"), ed3kOwnSetsWatch());
    prefs.insert(QStringLiteral("ed3kAnonEd2k"), ed3kAnonEd2k());
    prefs.insert(QStringLiteral("ed3kAnonTorrent"), ed3kAnonTorrent());
    prefs.insert(QStringLiteral("ed3kAnonUsenet"), ed3kAnonUsenet());
    prefs.insert(QStringLiteral("ed3kAnonHoster"), ed3kAnonHoster());
    prefs.insert(QStringLiteral("ed3kJoinAskFiles"), ed3kJoinAskFiles());
    prefs.insert(QStringLiteral("ed3kJoinPremiumHostersOnly"), ed3kJoinPremiumHostersOnly());
    prefs.insert(QStringLiteral("ed3kCreditRpc"), ed3kCreditRpc().join(QLatin1Char(' ')));
    prefs.insert(QStringLiteral("ed3kChaintubeRpc"), ed3kChaintubeRpc().join(QLatin1Char(' ')));
    prefs.insert(QStringLiteral("ed3kExtOff"), ed3kExtOff().join(QLatin1Char(' ')));
    prefs.insert(QStringLiteral("ed3kLan"), ed3kLan());
    prefs.insert(QStringLiteral("ed3kForceOpen"), ed3kForceOpen());
    prefs.insert(QStringLiteral("ed3kKadOpenProof"), ed3kKadOpenProof());
    prefs.insert(QStringLiteral("ed3kAutoIndexNode"), ed3kAutoIndexNode());
    prefs.insert(QStringLiteral("ed3kHide"), ed3kHide());
    prefs.insert(QStringLiteral("ed3kAnonHttp"), ed3kAnonHttp());
    prefs.insert(QStringLiteral("ed3kBrowseAccess"), static_cast<qint64>(ed3kBrowseAccess()));
    prefs.insert(QStringLiteral("ed3kBrowseAnon"), ed3kBrowseAnon());
    prefs.insert(QStringLiteral("ed3kHops"), static_cast<qint64>(ed3kHops()));
    prefs.insert(QStringLiteral("ed3kHopShare"), static_cast<qint64>(ed3kHopShare()));
    prefs.insert(QStringLiteral("ed3kForward"), ed3kForward());
    prefs.insert(QStringLiteral("ed3kReportProxyType"), static_cast<qint64>(ed3kReportProxyType()));
    prefs.insert(QStringLiteral("ed3kReportProxyHost"), ed3kReportProxyHost());
    prefs.insert(QStringLiteral("ed3kReportProxyPort"), static_cast<qint64>(ed3kReportProxyPort()));
    prefs.insert(QStringLiteral("ed3kReportProxyUser"), ed3kReportProxyUser());
    prefs.insert(QStringLiteral("ed3kReportProxyPassword"), ed3kReportProxyPassword());
    prefs.insert(QStringLiteral("ed3kNodeLists"), ed3kNodeLists().join(QLatin1Char(' ')));
    prefs.insert(QStringLiteral("ed3kNodeListAuto"), ed3kNodeListAuto());
    prefs.insert(QStringLiteral("ed3kNodeListMaxAgeDays"), static_cast<qint64>(ed3kNodeListMaxAgeDays()));
    prefs.insert(QStringLiteral("ed3kMaxConnections"), static_cast<qint64>(ed3kMaxConnections()));
    prefs.insert(QStringLiteral("ed3kMaxSourcesPerFile"), static_cast<qint64>(ed3kMaxSourcesPerFile()));
    prefs.insert(QStringLiteral("ed3kSeedFromEd2k"), ed3kSeedFromEd2k());
    prefs.insert(QStringLiteral("ed3kSitePort"), static_cast<qint64>(ed3kSitePort()));
    {
        const Ed3kCreditPrefs c = ed3kCredit();
        // u64 as a string: a chain ID may not fit a CBOR signed int
        prefs.insert(QStringLiteral("ed3kCreditChainId"), QString::number(c.chainId));
        prefs.insert(QStringLiteral("ed3kCreditContract"), c.contract);
        prefs.insert(QStringLiteral("ed3kCreditQuorum"), static_cast<qint64>(c.quorum));
        prefs.insert(QStringLiteral("ed3kCreditBidMaxPrice"), static_cast<qint64>(std::min<uint64>(c.bidMaxPrice, INT64_MAX)));
        prefs.insert(QStringLiteral("ed3kCreditSellFloor"), static_cast<qint64>(std::min<uint64>(c.sellFloor, INT64_MAX)));
        prefs.insert(QStringLiteral("ed3kCreditSellSlots"), static_cast<qint64>(c.sellSlots));
        prefs.insert(QStringLiteral("ed3kCreditAutoBid"), c.autoBid);
        prefs.insert(QStringLiteral("ed3kCreditAutoFactor"), c.autoFactor / 10.0);
        prefs.insert(QStringLiteral("ed3kCreditAutoThreshold"), static_cast<qint64>(std::min<uint64>(c.autoThreshold, INT64_MAX)));
    }
    {
        const Ed3kChainPrefs c = ed3kChain();
        prefs.insert(QStringLiteral("ed3kChainId"), QString::number(c.chainId));   // a u64: as text
        prefs.insert(QStringLiteral("ed3kChainContent"), c.content);
        prefs.insert(QStringLiteral("ed3kChainComment"), c.comment);
        prefs.insert(QStringLiteral("ed3kChainVote"), c.vote);
        prefs.insert(QStringLiteral("ed3kChainForwarder"), c.forwarder);
    }
    {
        const Ed3kMediaPrefs m = ed3kMedia();
        prefs.insert(QStringLiteral("ed3kMediaEnabled"), m.enabled);
        prefs.insert(QStringLiteral("ed3kMediaPort"), static_cast<qint64>(m.port));
        prefs.insert(QStringLiteral("ed3kMediaBind"), m.bind.join(QLatin1Char(' ')));
        prefs.insert(QStringLiteral("ed3kMediaOrigins"), m.origins.join(QLatin1Char(' ')));
        prefs.insert(QStringLiteral("ed3kMediaHostNames"), m.hostNames.join(QLatin1Char(' ')));
        prefs.insert(QStringLiteral("ed3kMediaFetch"), static_cast<qint64>(m.fetch));
        prefs.insert(QStringLiteral("ed3kMediaCacheMB"), static_cast<qint64>(m.cacheMB));
        prefs.insert(QStringLiteral("ed3kMediaToken"), m.token);
    }
    {
        const Ed3kHosterPrefs h = ed3kHoster();
        prefs.insert(QStringLiteral("ed3kHosterEnabled"), h.enabled);
        prefs.insert(QStringLiteral("ed3kHosterSingleTransfer"), h.singleTransfer);
        prefs.insert(QStringLiteral("ed3kHosterJava"), h.java);
        prefs.insert(QStringLiteral("ed3kHosterAutoJava"), h.autoJava);
        prefs.insert(QStringLiteral("ed3kHosterMaxStreams"), static_cast<qint64>(h.maxStreams));
        prefs.insert(QStringLiteral("ed3kHosterMaxPerHoster"), static_cast<qint64>(h.maxPerHoster));
        prefs.insert(QStringLiteral("ed3kHosterDownloadMaxRate"), static_cast<qint64>(h.downMaxRate));
        prefs.insert(QStringLiteral("ed3kHosterDownloadRateShare"), static_cast<qint64>(h.downRateShare));
        prefs.insert(QStringLiteral("ed3kHosterPuzzles"), h.askPuzzles);
        prefs.insert(QStringLiteral("ed3kHosterGenericHttp"), h.genericHttp);
        prefs.insert(QStringLiteral("ed3kHosterDirect"), h.direct);
        prefs.insert(QStringLiteral("ed3kHosterPublishLinks"), h.publishLinks);
        prefs.insert(QStringLiteral("ed3kHosterFromPeers"), h.fromPeers);
        prefs.insert(QStringLiteral("ed3kHosterFindOnEd3k"), h.findOnEd3k);
        prefs.insert(QStringLiteral("ed3kHosterCheckSearchLinks"), h.checkSearchLinks);
        prefs.insert(QStringLiteral("ed3kHosterExtract"), h.extract);
        prefs.insert(QStringLiteral("ed3kHosterShareFiles"), h.shareFiles);
        prefs.insert(QStringLiteral("ed3kHosterDeleteArchives"), h.deleteArchives);
        prefs.insert(QStringLiteral("ed3kHosterKeepWritesAtStop"), h.keepWritesAtStop);
        prefs.insert(QStringLiteral("ed3kHosterClipboard"), h.clipboard);
        prefs.insert(QStringLiteral("ed3kHosterLinkGrabber"), h.linkGrabber);
        prefs.insert(QStringLiteral("ed3kHosterGrabAll"), h.grabAll);
        prefs.insert(QStringLiteral("ed3kHosterAutoUpdate"), h.autoUpdate);
        prefs.insert(QStringLiteral("ed3kHosterAccounts"), hosterAccountsToCbor(h.accounts, true));
        prefs.insert(QStringLiteral("ed3kHosterProxyCache"), qint64(h.proxyCache));
        prefs.insert(QStringLiteral("ed3kHosterProxyCacheSeed"), h.proxyCacheSeed);
        prefs.insert(QStringLiteral("ed3kHosterProxyFloor"), qint64(h.proxyFloor));
        prefs.insert(QStringLiteral("ed3kHosterProxyMaxSize"), qint64(h.proxyMaxSize));
        prefs.insert(QStringLiteral("ed3kHosterProxyCacheDir"), h.proxyCacheDir);
        prefs.insert(QStringLiteral("ed3kHosterProxyBuy"), h.proxyBuy);
        prefs.insert(QStringLiteral("ed3kHosterProxyBuyMaxPrice"), qint64(h.proxyBuyMaxPrice));
        prefs.insert(QStringLiteral("ed3kHosterProxyBuyRootlessCap"), qint64(h.proxyBuyRootlessCap));
        prefs.insert(QStringLiteral("ed3kHosterProxyBuyDayCap"), qint64(h.proxyBuyDayCap));
        prefs.insert(QStringLiteral("ed3kHosterProxyBuySamples"), h.proxyBuySamples);
        prefs.insert(QStringLiteral("ed3kHosterProxyDeny"), h.proxyDeny);
        prefs.insert(QStringLiteral("ed3kHosterSolversEnabled"), h.solversEnabled);
        prefs.insert(QStringLiteral("ed3kHosterLocalOcr"), h.localOcr);
        prefs.insert(QStringLiteral("ed3kHosterSolvers"), hosterAccountsToCbor(h.solvers));
        prefs.insert(QStringLiteral("ed3kHosterDebridEnabled"), h.debridEnabled);
        prefs.insert(QStringLiteral("ed3kHosterDebrid"), hosterAccountsToCbor(h.debrid));
        insertHosterUploadPrefs(prefs, h.upload);
    }

    // Statistics
    prefs.insert(QStringLiteral("statsAverageMinutes"), static_cast<qint64>(statsAverageMinutes()));
    prefs.insert(QStringLiteral("graphsUpdateSec"), static_cast<qint64>(graphsUpdateSec()));
    prefs.insert(QStringLiteral("statsUpdateSec"), static_cast<qint64>(statsUpdateSec()));
    prefs.insert(QStringLiteral("fillGraphs"), fillGraphs());
    prefs.insert(QStringLiteral("statsConnectionsMax"), static_cast<qint64>(statsConnectionsMax()));
    prefs.insert(QStringLiteral("statsConnectionsRatio"), static_cast<qint64>(statsConnectionsRatio()));

    // Extended (PPgTweaks)
    prefs.insert(QStringLiteral("maxConsPerFive"), static_cast<qint64>(configuredMaxConsPerFive()));
    prefs.insert(QStringLiteral("maxHalfConnections"), static_cast<qint64>(maxHalfConnections()));
    prefs.insert(QStringLiteral("maxServedBuddies"), static_cast<qint64>(maxServedBuddies()));
    prefs.insert(QStringLiteral("serverKeepAliveTimeout"), static_cast<qint64>(serverKeepAliveTimeout()));
    prefs.insert(QStringLiteral("filterLANIPs"), filterLANIPs());
    prefs.insert(QStringLiteral("skipFirewalledChecksInLanMode"), skipFirewalledChecksInLanMode());
    prefs.insert(QStringLiteral("checkDiskspace"), checkDiskspace());
    prefs.insert(QStringLiteral("minFreeDiskSpace"), static_cast<qint64>(minFreeDiskSpace()));
    prefs.insert(QStringLiteral("logToDiskCore"), logToDiskCore());
    prefs.insert(QStringLiteral("logToDiskGui"), logToDiskGui());
    prefs.insert(QStringLiteral("verbose"), verbose());
    prefs.insert(QStringLiteral("serverVerboseLog"), serverVerboseLog());
    prefs.insert(QStringLiteral("btVerboseLog"), btVerboseLog());
    prefs.insert(QStringLiteral("btPeerConnectLog"), btPeerConnectLog());
    prefs.insert(QStringLiteral("usenetVerboseLog"), usenetVerboseLog());
    prefs.insert(QStringLiteral("sharedFilesVerboseLog"), sharedFilesVerboseLog());
    prefs.insert(QStringLiteral("ussVerboseLog"), ussVerboseLog());
    prefs.insert(QStringLiteral("hosterVerboseLog"), hosterVerboseLog());
    prefs.insert(QStringLiteral("ed3kVerboseLog"), ed3kVerboseLog());
    prefs.insert(QStringLiteral("logPublicIP"), logPublicIP());
    prefs.insert(QStringLiteral("logFakeCheckShared"), logFakeCheckShared());
    prefs.insert(QStringLiteral("closeUPnPOnExit"), closeUPnPOnExit());
    prefs.insert(QStringLiteral("portMapProtocols"), static_cast<int>(portMapProtocols()));
    prefs.insert(QStringLiteral("portMapIPv6"), portMapIPv6());
    prefs.insert(QStringLiteral("portMapLeaseSecs"), static_cast<int>(portMapLeaseSecs()));
    prefs.insert(QStringLiteral("fileBufferSize"), static_cast<qint64>(fileBufferSize()));
    prefs.insert(QStringLiteral("useCreditSystem"), useCreditSystem());
    prefs.insert(QStringLiteral("a4afSaveCpu"), a4afSaveCpu());
    prefs.insert(QStringLiteral("autoArchivePreviewStart"), autoArchivePreviewStart());
    prefs.insert(QStringLiteral("ed2kHostname"), ed2kHostname());
    prefs.insert(QStringLiteral("ed2kLinkAdvertiseIPv6"), ed2kLinkAdvertiseIPv6());
    prefs.insert(QStringLiteral("showExtControls"), showExtControls());
    prefs.insert(QStringLiteral("commitFiles"), commitFiles());
    prefs.insert(QStringLiteral("hashingDiskLoad"), hashingDiskLoad());
    prefs.insert(QStringLiteral("extractMetaData"), extractMetaData());
    prefs.insert(QStringLiteral("logSourceExchange"), logSourceExchange());
    prefs.insert(QStringLiteral("logBannedClients"), logBannedClients());
    prefs.insert(QStringLiteral("logRatingDescReceived"), logRatingDescReceived());
    prefs.insert(QStringLiteral("logSecureIdent"), logSecureIdent());
    prefs.insert(QStringLiteral("logFilteredIPs"), logFilteredIPs());
    prefs.insert(QStringLiteral("logFileSaving"), logFileSaving());
    prefs.insert(QStringLiteral("logA4AF"), logA4AF());
    prefs.insert(QStringLiteral("logUlDlEvents"), logUlDlEvents());
    prefs.insert(QStringLiteral("logRawSocketPackets"), logRawSocketPackets());
    prefs.insert(QStringLiteral("logMemoryUsage"), logMemoryUsage());
    prefs.insert(QStringLiteral("logWebServer"), logWebServer());
    prefs.insert(QStringLiteral("startCoreWithConsole"), startCoreWithConsole());
    prefs.insert(QStringLiteral("queueSize"), static_cast<qint64>(queueSize()));
    prefs.insert(QStringLiteral("uploadSlotTargetRate"), static_cast<qint64>(uploadSlotTargetRate()));
    prefs.insert(QStringLiteral("uploadUnderfillSlots"), uploadUnderfillSlots());
    prefs.insert(QStringLiteral("powerShareMode"), static_cast<qint64>(powerShareMode()));
    prefs.insert(QStringLiteral("powerShareOnSources"), static_cast<qint64>(powerShareOnSources()));
    prefs.insert(QStringLiteral("powerShareOffSources"), static_cast<qint64>(powerShareOffSources()));
    prefs.insert(QStringLiteral("powerShareStopCopies"), static_cast<qint64>(powerShareStopCopies()));
    prefs.insert(QStringLiteral("powerShareKeywords"), powerShareKeywords());
    prefs.insert(QStringLiteral("powerShareSlotPercent"), static_cast<qint64>(powerShareSlotPercent()));
    prefs.insert(QStringLiteral("rememberUploadQueue"), rememberUploadQueue());
    prefs.insert(QStringLiteral("completionCommandEnabled"), completionCommandEnabled());
    prefs.insert(QStringLiteral("completionCommand"), completionCommand());
    prefs.insert(QStringLiteral("completionCommandNetworks"), static_cast<qint64>(completionCommandNetworks()));
    // USS
    prefs.insert(QStringLiteral("dynUpEnabled"), dynUpEnabled());
    prefs.insert(QStringLiteral("dynUpPingTolerance"), static_cast<qint64>(dynUpPingTolerance()));
    prefs.insert(QStringLiteral("dynUpPingToleranceMs"), static_cast<qint64>(dynUpPingToleranceMs()));
    prefs.insert(QStringLiteral("dynUpUseMillisecondPingTolerance"), dynUpUseMillisecondPingTolerance());
    prefs.insert(QStringLiteral("dynUpGoingUpDivider"), static_cast<qint64>(dynUpGoingUpDivider()));
    prefs.insert(QStringLiteral("dynUpGoingDownDivider"), static_cast<qint64>(dynUpGoingDownDivider()));
    prefs.insert(QStringLiteral("dynUpNumberOfPings"), static_cast<qint64>(dynUpNumberOfPings()));
    prefs.insert(QStringLiteral("minUpload"), static_cast<qint64>(minUpload()));
    prefs.insert(QStringLiteral("allocFullFile"), allocFullFile());
#ifdef Q_OS_WIN
    prefs.insert(QStringLiteral("sparsePartFiles"), sparsePartFiles());
    prefs.insert(QStringLiteral("resolveShellLinks"), resolveShellLinks());
    prefs.insert(QStringLiteral("multiUserSharing"), multiUserSharing());
#endif

    // Directories
    prefs.insert(QStringLiteral("incomingDir"), incomingDir());
    QCborArray tempArr;
    for (const auto& t : tempDirs())
        tempArr.append(t);
    prefs.insert(QStringLiteral("tempDirs"), tempArr);
    QCborArray sharedArr;
    for (const auto& s : sharedDirs())
        sharedArr.append(s);
    prefs.insert(QStringLiteral("sharedDirs"), sharedArr);
    prefs.insert(QStringLiteral("sharedDirsRecursive"), QCborArray::fromStringList(sharedDirsRecursive()));

    // Web Server
    prefs.insert(QStringLiteral("webServerEnabled"), webServerEnabled());
    prefs.insert(QStringLiteral("webServerPort"), static_cast<qint64>(webServerPort()));
    prefs.insert(QStringLiteral("webServerApiKey"), webServerApiKey());
    prefs.insert(QStringLiteral("webServerListenAddress"), webServerListenAddress());
    prefs.insert(QStringLiteral("webServerRestApiEnabled"), webServerRestApiEnabled());
    prefs.insert(QStringLiteral("webServerMcpEnabled"), webServerMcpEnabled());
    prefs.insert(QStringLiteral("webServerMcpReadOnly"), webServerMcpReadOnly());
    prefs.insert(QStringLiteral("webServerWebsitePlayground"), webServerWebsitePlayground());
    prefs.insert(QStringLiteral("webServerGzipEnabled"), webServerGzipEnabled());
    prefs.insert(QStringLiteral("webServerUPnP"), webServerUPnP());
    prefs.insert(QStringLiteral("ipcUPnP"), ipcUPnP());
    prefs.insert(QStringLiteral("ipcListenAddress"), ipcListenAddress());   // read-only here
    prefs.insert(QStringLiteral("webServerTemplatePath"), webServerTemplatePath());
    prefs.insert(QStringLiteral("webServerSessionTimeout"), static_cast<qint64>(webServerSessionTimeout()));
    prefs.insert(QStringLiteral("webServerHttpsEnabled"), webServerHttpsEnabled());
    prefs.insert(QStringLiteral("webServerCertPath"), webServerCertPath());
    prefs.insert(QStringLiteral("webServerKeyPath"), webServerKeyPath());
    // Password hashes never leave the core; only whether one is set.
    prefs.insert(QStringLiteral("webServerAdminPasswordSet"), !webServerAdminPassword().isEmpty());
    prefs.insert(QStringLiteral("webServerAdminAllowHiLevFunc"), webServerAdminAllowHiLevFunc());
    prefs.insert(QStringLiteral("webServerGuestEnabled"), webServerGuestEnabled());
    prefs.insert(QStringLiteral("webServerGuestPasswordSet"), !webServerGuestPassword().isEmpty());
    // Sonarr/Radarr bridge, Gluetun
    prefs.insert(QStringLiteral("arrApiEnabled"), arrApiEnabled());
    QCborArray arrList;
    for (const ArrInstance& a : arrInstances()) {
        arrList.append(QCborMap{{QStringLiteral("name"), a.name}, {QStringLiteral("kind"), a.kind},
                                {QStringLiteral("url"), a.url}, {QStringLiteral("apiKey"), a.apiKey},
                                {QStringLiteral("enabled"), a.enabled}});
    }
    prefs.insert(QStringLiteral("arrInstances"), arrList);
    prefs.insert(QStringLiteral("arrWantedPollMinutes"), static_cast<qint64>(arrWantedPollMinutes()));
    prefs.insert(QStringLiteral("arrSearchWaitSeconds"), static_cast<qint64>(arrSearchWaitSeconds()));
    prefs.insert(QStringLiteral("gluetunEnabled"), gluetunEnabled());
    prefs.insert(QStringLiteral("gluetunUrl"), gluetunUrl());
    prefs.insert(QStringLiteral("gluetunApiKey"), gluetunApiKey());
    prefs.insert(QStringLiteral("gluetunPortTarget"), gluetunPortTarget());

    // Display and Files pages. Not here, as they belong to the GUI's machine: tray, icons,
    // log font, video player, clipboard (CoreAttachment::saveGuiOwnPrefs)
    prefs.insert(QStringLiteral("depth3D"), static_cast<qint64>(depth3D()));
    prefs.insert(QStringLiteral("tooltipDelay"), static_cast<qint64>(tooltipDelay()));
    prefs.insert(QStringLiteral("transferDoubleClick"), transferDoubleClick());
    prefs.insert(QStringLiteral("showDwlPercentage"), showDwlPercentage());
    prefs.insert(QStringLiteral("downloadBarMode"), static_cast<qint64>(downloadBarMode()));
    prefs.insert(QStringLiteral("simpleUploadBar"), simpleUploadBar());
    prefs.insert(QStringLiteral("showNetworkNames"), showNetworkNames());
    prefs.insert(QStringLiteral("showActiveDownloadsBold"), showActiveDownloadsBold());
    prefs.insert(QStringLiteral("showRatesInTitle"), showRatesInTitle());
    prefs.insert(QStringLiteral("showStatusBarFreeSpace"), showStatusBarFreeSpace());
    prefs.insert(QStringLiteral("showStatusBarSessionTotals"), showStatusBarSessionTotals());
    prefs.insert(QStringLiteral("showCatTabInfos"), showCatTabInfos());
    prefs.insert(QStringLiteral("categoryTabLimit"), static_cast<qint64>(categoryTabLimit()));
    prefs.insert(QStringLiteral("categoryListGroups"), categoryListGroups());
    prefs.insert(QStringLiteral("autoRemoveFinishedDownloads"), autoRemoveFinishedDownloads());
    prefs.insert(QStringLiteral("showTransToolbar"), showTransToolbar());
    prefs.insert(QStringLiteral("showSpeedGraph"), showSpeedGraph());
    prefs.insert(QStringLiteral("speedGraphTimeRangeMin"), static_cast<qint64>(speedGraphTimeRangeMin()));
    prefs.insert(QStringLiteral("storeSearches"), storeSearches());
    prefs.insert(QStringLiteral("disableKnownClientList"), disableKnownClientList());
    prefs.insert(QStringLiteral("disableQueueList"), disableQueueList());
    prefs.insert(QStringLiteral("useAutoCompletion"), useAutoCompletion());
    prefs.insert(QStringLiteral("useAdvancedCalcRemainingTime"), useAdvancedCalcRemainingTime());
    prefs.insert(QStringLiteral("autoCleanupFilenames"), autoCleanupFilenames());
    prefs.insert(QStringLiteral("filenameCleanups"), filenameCleanups());
    prefs.insert(QStringLiteral("simpleCleanupOptions"), static_cast<qint64>(simpleCleanupOptions()));
    prefs.insert(QStringLiteral("simpleCleanupSearch"), simpleCleanupSearch());
    prefs.insert(QStringLiteral("simpleCleanupReplace"), simpleCleanupReplace());
    prefs.insert(QStringLiteral("simpleCleanupSearchChars"), QCborArray::fromStringList(simpleCleanupSearchChars()));
    prefs.insert(QStringLiteral("simpleCleanupReplaceChars"), QCborArray::fromStringList(simpleCleanupReplaceChars()));
    return prefs;
}

void Preferences::updateFromCbor(const QCborMap& p)
{
    QWriteLocker lock(&m_lock);
    // Connection / General
    m_data->nick             = p.value(QStringLiteral("nick")).toString();
    m_data->port             = static_cast<uint16>(p.value(QStringLiteral("port")).toInteger());
    m_data->udpPort          = static_cast<uint16>(p.value(QStringLiteral("udpPort")).toInteger());
    m_data->randomizePortsAtStart = p.value(QStringLiteral("randomizePortsAtStart")).toBool(false);
    m_data->randomPortMin    = static_cast<uint16>(p.value(QStringLiteral("randomPortMin")).toInteger(50000));
    m_data->randomPortMax    = static_cast<uint16>(p.value(QStringLiteral("randomPortMax")).toInteger(60000));
    m_data->connectionChecker = p.value(QStringLiteral("connectionChecker")).toBool(false);
    m_data->connectionCheckerUrl = p.value(QStringLiteral("connectionCheckerUrl")).toString();
    m_data->bindAddress      = p.value(QStringLiteral("bindAddress")).toString();
    m_data->maxUpload        = static_cast<uint32>(p.value(QStringLiteral("maxUpload")).toInteger());
    m_data->maxDownload      = static_cast<uint32>(p.value(QStringLiteral("maxDownload")).toInteger());
    m_data->altSpeed         = p.value(QStringLiteral("altSpeed")).toBool();
    m_data->altSpeedUp       = static_cast<uint32>(p.value(QStringLiteral("altSpeedUp")).toInteger(m_data->altSpeedUp));
    m_data->altSpeedDown     = static_cast<uint32>(p.value(QStringLiteral("altSpeedDown")).toInteger(m_data->altSpeedDown));
    m_data->globalLimitUsenet = p.value(QStringLiteral("globalLimitUsenet")).toBool(true);
    m_data->globalLimitBt = p.value(QStringLiteral("globalLimitBt")).toBool(true);
    m_data->globalLimitHoster = p.value(QStringLiteral("globalLimitHoster")).toBool(true);
    m_data->maxGraphDownloadRate = static_cast<uint32>(p.value(QStringLiteral("maxGraphDownloadRate")).toInteger());
    m_data->maxGraphUploadRate   = static_cast<uint32>(p.value(QStringLiteral("maxGraphUploadRate")).toInteger());
    m_data->maxConnections   = static_cast<uint16>(p.value(QStringLiteral("maxConnections")).toInteger());
    m_data->maxSourcesPerFile = static_cast<uint16>(p.value(QStringLiteral("maxSourcesPerFile")).toInteger());
    m_data->autoConnect      = p.value(QStringLiteral("autoConnect")).toBool();
    m_data->reconnect        = p.value(QStringLiteral("reconnect")).toBool();
    m_data->showOverhead     = p.value(QStringLiteral("showOverhead")).toBool();
    m_data->networkED2K      = p.value(QStringLiteral("networkED2K")).toBool();
    m_data->disableEd2k      = p.value(QStringLiteral("disableEd2k")).toBool();
    m_data->kadEnabled       = p.value(QStringLiteral("kadEnabled")).toBool();
    m_data->schedulerEnabled = p.value(QStringLiteral("schedulerEnabled")).toBool();
    m_data->enableUPnP       = p.value(QStringLiteral("enableUPnP")).toBool();
    // Defaults to true, so a missing key (older daemon) must NOT read back as false.
    m_data->separateIPv6Queue = p.value(QStringLiteral("separateIPv6Queue")).toBool(false);
    m_data->ipv6UsePrivacyAddress = p.value(QStringLiteral("ipv6UsePrivacyAddress")).toBool(false);
    // missing key (older daemon): keep the local value
    m_data->versionCheckEnabled = p.value(QStringLiteral("versionCheckEnabled")).toBool(m_data->versionCheckEnabled);
    m_data->versionCheckDays = static_cast<int>(
        std::clamp<qint64>(p.value(QStringLiteral("versionCheckDays")).toInteger(m_data->versionCheckDays), 1, 14));
    m_data->newerPeersNotice = p.value(QStringLiteral("newerPeersNotice")).toBool(m_data->newerPeersNotice);

    // Server
    m_data->safeServerConnect       = p.value(QStringLiteral("safeServerConnect")).toBool();
    m_data->natTraversal            = p.value(QStringLiteral("natTraversal")).toBool(true);
    m_data->natDialUnlistedServers  = p.value(QStringLiteral("natDialUnlistedServers")).toBool(true);
    m_data->autoConnectStaticOnly   = p.value(QStringLiteral("autoConnectStaticOnly")).toBool();
    m_data->useServerPriorities     = p.value(QStringLiteral("useServerPriorities")).toBool();
    m_data->addServersFromServer    = p.value(QStringLiteral("addServersFromServer")).toBool();
    m_data->useUserSortedServerList = p.value(QStringLiteral("useUserSortedServerList")).toBool();
    m_data->addServersFromClients   = p.value(QStringLiteral("addServersFromClients")).toBool();
    m_data->deadServerRetries       = static_cast<uint32>(p.value(QStringLiteral("deadServerRetries")).toInteger());
    m_data->removeDeadServers       = p.value(QStringLiteral("removeDeadServers")).toBool(true);
    m_data->globalSearchMaxFiles    = static_cast<uint32>(p.value(QStringLiteral("globalSearchMaxFiles")).toInteger(2000));
    m_data->autoUpdateServerList    = p.value(QStringLiteral("autoUpdateServerList")).toBool();
    m_data->serverListURLs          = urlListOrDefault(rpcUrlList(p.value(QStringLiteral("serverListURLs"))),
                                                       defaultServerListURLs());
    m_data->nodesDatURL             = urlOrDefault(p.value(QStringLiteral("nodesDatURL")).toString(),
                                                   kDefaultNodesDatURL);
    m_data->smartLowIdCheck         = p.value(QStringLiteral("smartLowIdCheck")).toBool();
    m_data->reachabilityWatch       = p.value(QStringLiteral("reachabilityWatch")).toBool();
    m_data->serverPreferIPv6        = p.value(QStringLiteral("serverPreferIPv6")).toBool(true);
    m_data->manualServerHighPriority = p.value(QStringLiteral("manualServerHighPriority")).toBool();

    // Proxy
    m_data->proxyType           = static_cast<int>(p.value(QStringLiteral("proxyType")).toInteger());
    m_data->proxyHost           = p.value(QStringLiteral("proxyHost")).toString();
    m_data->proxyPort           = static_cast<uint16>(p.value(QStringLiteral("proxyPort")).toInteger());
    m_data->proxyEnablePassword = p.value(QStringLiteral("proxyEnablePassword")).toBool();
    m_data->proxyUser           = p.value(QStringLiteral("proxyUser")).toString();
    m_data->proxyPassword       = p.value(QStringLiteral("proxyPassword")).toString();
    if (const QCborValue v = p.value(QStringLiteral("proxyDohUrl")); v.isString()) {
        const QString url = v.toString().trimmed();
        m_data->proxyDohUrl = url.isEmpty() || isValidDohUrl(url) ? url : defaultDohUrl();
    }
    if (const QCborValue v = p.value(QStringLiteral("proxyDohUrls")); v.isArray()) {
        QStringList urls;
        for (const QCborValue& u : v.toArray())
            urls << u.toString();
        m_data->proxyDohUrls = cleanDohUrls(urls);
    }

    // Files
    m_data->addNewFilesPaused             = p.value(QStringLiteral("addNewFilesPaused")).toBool();
    // Defaults to true: an older peer that omits the key must not silently disable SLS.
    m_data->useSaveLoadSources            = p.value(QStringLiteral("useSaveLoadSources")).toBool(true);
    m_data->rememberUploadQueue           = p.value(QStringLiteral("rememberUploadQueue")).toBool(true);
    m_data->autoDownloadPriority          = p.value(QStringLiteral("autoDownloadPriority")).toBool();
    m_data->autoSharedFilesPriority       = p.value(QStringLiteral("autoSharedFilesPriority")).toBool();
    m_data->transferFullChunks            = p.value(QStringLiteral("transferFullChunks")).toBool();
    m_data->previewPrio                   = p.value(QStringLiteral("previewPrio")).toBool();
    m_data->downloadSeeking               = p.value(QStringLiteral("downloadSeeking")).toBool();
    m_data->previewSkipsGaps              = p.value(QStringLiteral("previewSkipsGaps")).toBool(true);
    m_data->startNextPausedFile           = p.value(QStringLiteral("startNextPausedFile")).toBool();
    m_data->startNextPausedFileSameCat    = p.value(QStringLiteral("startNextPausedFileSameCat")).toBool();
    m_data->startNextPausedFileOnlySameCat = p.value(QStringLiteral("startNextPausedFileOnlySameCat")).toBool();
    m_data->rememberDownloadedFiles       = p.value(QStringLiteral("rememberDownloadedFiles")).toBool();
    m_data->rememberCancelledFiles        = p.value(QStringLiteral("rememberCancelledFiles")).toBool();
    m_data->autoRenameToMajorityName      = p.value(QStringLiteral("autoRenameToMajorityName")).toBool(false);
    m_data->watchSharedDirs               = p.value(QStringLiteral("watchSharedDirs")).toBool(true);
    m_data->sharedDirsPollMinutes         = std::clamp(static_cast<int>(p.value(QStringLiteral("sharedDirsPollMinutes")).toInteger(5)),
                                                       0, kSharedDirsPollMinutesMax);
    m_data->seenFileIndex                 = p.value(QStringLiteral("seenFileIndex")).toBool(true);
    if (p.contains(QStringLiteral("archivePasswords"))) {
        m_data->archivePasswords.clear();   // under m_lock: no setter here
        for (const QCborValue& v : p.value(QStringLiteral("archivePasswords")).toArray()) {
            const QString pw = v.toString();
            if (!pw.isEmpty() && !m_data->archivePasswords.contains(pw))
                m_data->archivePasswords.append(pw);
        }
    }
    if (p.contains(QStringLiteral("skippedShareExtensions"))) {
        QStringList exts;   // under m_lock: no setter here
        for (const QCborValue& v : p.value(QStringLiteral("skippedShareExtensions")).toArray())
            exts.append(v.toString());
        m_data->skippedShareExtensions = normalizedExtensions(exts);
    }
    m_data->archiveRecursiveExtract       = p.value(QStringLiteral("archiveRecursiveExtract")).toBool(true);

    // Notifications
    m_data->notifyOnLog              = p.value(QStringLiteral("notifyOnLog")).toBool();
    m_data->notifyOnChat             = p.value(QStringLiteral("notifyOnChat")).toBool();
    m_data->notifyOnChatMsg          = p.value(QStringLiteral("notifyOnChatMsg")).toBool();
    m_data->notifyOnDownloadAdded    = p.value(QStringLiteral("notifyOnDownloadAdded")).toBool();
    m_data->notifyOnDownloadFinished = p.value(QStringLiteral("notifyOnDownloadFinished")).toBool();
    m_data->notifyOpenFinishedOnClick = p.value(QStringLiteral("notifyOpenFinishedOnClick")).toBool();
    m_data->notifyOnNewVersion       = p.value(QStringLiteral("notifyOnNewVersion")).toBool();
    m_data->notifyOnUrgent           = p.value(QStringLiteral("notifyOnUrgent")).toBool();
    m_data->notifyEmailEnabled       = p.value(QStringLiteral("notifyEmailEnabled")).toBool();
    m_data->notifyEmailSmtpServer    = p.value(QStringLiteral("notifyEmailSmtpServer")).toString();
    m_data->notifyEmailSmtpPort      = static_cast<uint16>(p.value(QStringLiteral("notifyEmailSmtpPort")).toInteger());
    m_data->notifyEmailSmtpAuth      = static_cast<int>(p.value(QStringLiteral("notifyEmailSmtpAuth")).toInteger());
    m_data->notifyEmailSmtpSecurity  = std::clamp(static_cast<int>(p.value(QStringLiteral("notifyEmailSmtpSecurity")).toInteger()), 0, 2);
    m_data->notifyEmailSmtpUser      = p.value(QStringLiteral("notifyEmailSmtpUser")).toString();
    m_data->notifyEmailSmtpPassword  = p.value(QStringLiteral("notifyEmailSmtpPassword")).toString();
    m_data->notifyEmailRecipient     = p.value(QStringLiteral("notifyEmailRecipient")).toString();
    m_data->notifyEmailSender        = p.value(QStringLiteral("notifyEmailSender")).toString();

    // Messages and Comments
    m_data->msgOnlyFriends    = p.value(QStringLiteral("msgOnlyFriends")).toBool();
    m_data->enableSpamFilter  = p.value(QStringLiteral("enableSpamFilter")).toBool();
    m_data->useChatCaptchas   = p.value(QStringLiteral("useChatCaptchas")).toBool();
    m_data->messageFilter     = p.value(QStringLiteral("messageFilter")).toString();
    m_data->commentFilter     = p.value(QStringLiteral("commentFilter")).toString();

    // Security
    m_data->filterServerByIP          = p.value(QStringLiteral("filterServerByIP")).toBool();
    m_data->ipFilterLevel             = static_cast<uint32>(p.value(QStringLiteral("ipFilterLevel")).toInteger());
    m_data->ipFilterEnabled           = p.value(QStringLiteral("ipFilterEnabled")).toBool(true);
    m_data->viewSharedFilesAccess     = static_cast<int>(p.value(QStringLiteral("viewSharedFilesAccess")).toInteger());
    m_data->cryptLayerSupported       = p.value(QStringLiteral("cryptLayerSupported")).toBool();
    m_data->cryptLayerRequested       = p.value(QStringLiteral("cryptLayerRequested")).toBool();
    m_data->cryptLayerRequired        = p.value(QStringLiteral("cryptLayerRequired")).toBool();
    m_data->cryptLayerRequiredStrict  = p.value(QStringLiteral("cryptLayerRequiredStrict")).toBool();
    m_data->cryptTCPPaddingLength     = static_cast<uint8>(
        std::clamp<qint64>(p.value(QStringLiteral("cryptTCPPaddingLength")).toInteger(128), 0, kMaxCryptTCPPadding));
    m_data->natTraversalStrictObfuscation = p.value(QStringLiteral("natTraversalStrictObfuscation")).toBool();
    m_data->useSecureIdent            = p.value(QStringLiteral("useSecureIdent")).toBool();
    m_data->antiLeecher               = p.value(QStringLiteral("antiLeecher")).toBool(true);
    m_data->antiLeecherLevel          = std::clamp(static_cast<int>(p.value(QStringLiteral("antiLeecherLevel")).toInteger()), 0, 2);
    m_data->clientAnalyzer            = p.value(QStringLiteral("clientAnalyzer")).toBool(false);
    m_data->enableSearchResultFilter  = p.value(QStringLiteral("enableSearchResultFilter")).toBool();
    m_data->useSafeKad                = p.value(QStringLiteral("useSafeKad")).toBool();
    m_data->useFastKad                = p.value(QStringLiteral("useFastKad")).toBool();
    m_data->ipFilterUpdateUrl         = urlOrDefault(p.value(QStringLiteral("ipFilterUpdateUrl")).toString(),
                                                     kDefaultIpFilterUpdateUrl);
    m_data->ipFilterAutoUpdate        = p.value(QStringLiteral("ipFilterAutoUpdate")).toBool(false);
    m_data->ipFilterUpdateDays        = std::clamp(static_cast<int>(
        p.value(QStringLiteral("ipFilterUpdateDays")).toInteger(1)), 1, 365);
    m_data->ipFilterLastUpdate        = p.value(QStringLiteral("ipFilterLastUpdate")).toInteger();
    m_data->geoIpSource               = std::clamp(static_cast<int>(
        p.value(QStringLiteral("geoIpSource")).toInteger(0)), 0, 1);
    m_data->geoIpAccountId            = p.value(QStringLiteral("geoIpAccountId")).toString();
    m_data->geoIpLicenseKey           = p.value(QStringLiteral("geoIpLicenseKey")).toString();
    m_data->geoIpAutoUpdate           = p.value(QStringLiteral("geoIpAutoUpdate")).toBool(true);
    m_data->geoIpLastCheck            = p.value(QStringLiteral("geoIpLastCheck")).toInteger();
    m_data->appToken                  = p.value(QStringLiteral("appToken")).toString();
    m_data->usenetEnabled             = p.value(QStringLiteral("usenetEnabled")).toBool();
    m_data->usenetSingleTransfer      = p.value(QStringLiteral("usenetSingleTransfer")).toBool(false);
    m_data->usenetRetryIntervalSeconds =
        int(p.value(QStringLiteral("usenetRetryIntervalSeconds")).toInteger(60));
    m_data->usenetMaxDownloadKb = static_cast<uint32>(std::clamp<qint64>(
        p.value(QStringLiteral("usenetMaxDownloadKb")).toInteger(), 0, std::numeric_limits<uint32>::max()));
    m_data->usenetMetaSelectedFileOnly =
        p.value(QStringLiteral("usenetMetaSelectedFileOnly")).toBool(true);
    m_data->usenetShareFiles          = p.value(QStringLiteral("usenetShareFiles")).toBool(true);
    m_data->usenetDownloadDir         = p.value(QStringLiteral("usenetDownloadDir")).toString();
    m_data->usenetDirect              = p.value(QStringLiteral("usenetDirect")).toBool(false);

    // BitTorrent. Defaults for a key an older daemon does not send.
    {
        constexpr qint64 kMaxU32 = std::numeric_limits<uint32>::max();
        const auto num = [&p](const char* key, qint64 def, qint64 lo, qint64 hi) {
            return std::clamp(p.value(QLatin1StringView(key)).toInteger(def), lo, hi);
        };
        m_data->btEnabled     = p.value(QStringLiteral("btEnabled")).toBool(true);
        m_data->btSingleTransfer = p.value(QStringLiteral("btSingleTransfer")).toBool(false);
        m_data->btPeersInTransfers = p.value(QStringLiteral("btPeersInTransfers")).toBool(false);
        m_data->btListenPort  = static_cast<uint16>(
            num("btListenPort", kDefaultBtListenPort, 1, 65535));
        m_data->btDownloadDir = p.value(QStringLiteral("btDownloadDir")).toString();
        m_data->btWatchDir = p.value(QStringLiteral("btWatchDir")).toString();
        m_data->btMaxDownloadKb = static_cast<uint32>(num("btMaxDownloadKb", 0, 0, kMaxU32));
        m_data->btMaxUploadKb   = static_cast<uint32>(num("btMaxUploadKb", 0, 0, kMaxU32));
        m_data->btStopAfterMetadata = p.value(QStringLiteral("btStopAfterMetadata")).toBool(false);
        m_data->btShareMode = static_cast<int>(num("btShareMode", 2, 0, 2));
        m_data->btMetaSelectedFileOnly =
            p.value(QStringLiteral("btMetaSelectedFileOnly")).toBool(true);
        m_data->btDht = p.value(QStringLiteral("btDht")).toBool(true);
        m_data->btLsd = p.value(QStringLiteral("btLsd")).toBool(true);
        m_data->btPex = p.value(QStringLiteral("btPex")).toBool(true);
        m_data->btAnnounceToAll = p.value(QStringLiteral("btAnnounceToAll")).toBool(false);
        m_data->btEncryption = int(num("btEncryption", 0, 0, 2));
        m_data->btMaxActiveDownloads = int(num("btMaxActiveDownloads", 3, 1, 100));
        m_data->btMaxActiveSeeds = int(num("btMaxActiveSeeds", 5, 0, 100));
        m_data->btSeedRatioPercent =
            int(num("btSeedRatioPercent", 100, 0, kMaxBtSeedRatioPercent));
        m_data->btSeedTimeLimitMinutes =
            int(num("btSeedTimeLimitMinutes", 0, 0, kMaxBtSeedTimeLimitMinutes));
        m_data->btSeedMinSeeds = int(num("btSeedMinSeeds", 0, 0, kMaxBtSeedMinSeeds));
        m_data->btDownloadSharePercent =
            int(num("btDownloadSharePercent", kDefaultBtSharePercent, 1, 99));
        m_data->btUploadSharePercent =
            int(num("btUploadSharePercent", kDefaultBtSharePercent, 1, 99));
        m_data->btMaxConnections =
            int(num("btMaxConnections", kDefaultBtMaxConnections, 2, kMaxBtConnections));
        m_data->btMaxConnectionsPerTorrent = int(num("btMaxConnectionsPerTorrent",
            kDefaultBtMaxConnectionsPerTorrent, 2, kMaxBtConnections));
        m_data->btMaxUploads =
            int(num("btMaxUploads", kDefaultBtMaxUploads, 0, kMaxBtConnections));
        m_data->btMaxUploadsPerTorrent = int(num("btMaxUploadsPerTorrent",
            kDefaultBtMaxUploadsPerTorrent, 0, kMaxBtConnections));
        m_data->btPortMapping = p.value(QStringLiteral("btPortMapping")).toBool(true);
        m_data->btAntiLeech = p.value(QStringLiteral("btAntiLeech")).toBool(false);
        m_data->btBanLeecherClients = p.value(QStringLiteral("btBanLeecherClients")).toBool(false);
        m_data->btAntiLeechSkipPrivate = p.value(QStringLiteral("btAntiLeechSkipPrivate")).toBool(true);
        m_data->btIpFilter = p.value(QStringLiteral("btIpFilter")).toBool(false);
        m_data->btIpFilterUrl = urlOrDefault(p.value(QStringLiteral("btIpFilterUrl")).toString(), kDefaultBtIpFilterUrl);
        m_data->btIpFilterAutoUpdate = p.value(QStringLiteral("btIpFilterAutoUpdate")).toBool(false);
        m_data->btIpFilterUpdateDays =
            int(num("btIpFilterUpdateDays", kDefaultBtIpFilterUpdateDays, 1, kMaxBtIpFilterUpdateDays));
        m_data->btIpFilterLastUpdate = p.value(QStringLiteral("btIpFilterLastUpdate")).toInteger();
        m_data->btI2pMode = int(num("btI2pMode", kBtI2pOff, kBtI2pOff, kBtI2pExternal));
        m_data->btI2pHost = p.value(QStringLiteral("btI2pHost")).toString(QStringLiteral("127.0.0.1"));
        m_data->btI2pPort = static_cast<uint16>(num("btI2pPort", kDefaultBtI2pSamPort, 1, 65535));
        m_data->btI2pMixed = p.value(QStringLiteral("btI2pMixed")).toBool(false);
        m_data->btI2pOnlyNew = p.value(QStringLiteral("btI2pOnlyNew")).toBool(false);
        m_data->btI2pEd3kJoin = p.value(QStringLiteral("btI2pEd3kJoin")).toBool(true);
        m_data->btI2pTunnelLength = int(num("btI2pTunnelLength", 3, 1, 7));
        m_data->btI2pTunnelQuantity = int(num("btI2pTunnelQuantity", 3, 1, 16));
        if (p.contains(QStringLiteral("btI2pTrackers")))
            m_data->btI2pTrackers = rpcUrlList(p.value(QStringLiteral("btI2pTrackers")));
        if (p.contains(QStringLiteral("btPublicTrackers")))
            m_data->btPublicTrackers = rpcUrlList(p.value(QStringLiteral("btPublicTrackers")));
        if (p.contains(QStringLiteral("btDefaultTrackers")))
            m_data->btDefaultTrackers = rpcUrlList(p.value(QStringLiteral("btDefaultTrackers")));
        m_data->btI2pRouterPort = static_cast<uint16>(num("btI2pRouterPort", 0, 0, 65535));
        m_data->btI2pShare = int(num("btI2pShare", 50, 0, 100));
        m_data->btI2pBrowserProxy = p.value(QStringLiteral("btI2pBrowserProxy")).toBool(false);
        m_data->btI2pBrowserProxyPort =
            static_cast<uint16>(num("btI2pBrowserProxyPort", kDefaultBtI2pBrowserProxyPort, 1, 65535));
        m_data->btI2pStatusPage = p.value(QStringLiteral("btI2pStatusPage")).toBool(false);
        m_data->btI2pStatusPagePort =
            static_cast<uint16>(num("btI2pStatusPagePort", kDefaultBtI2pStatusPagePort, 1, 65535));
        m_data->btI2pStatusPageUser = p.value(QStringLiteral("btI2pStatusPageUser")).toString();
        m_data->btI2pStatusPagePassword = p.value(QStringLiteral("btI2pStatusPagePassword")).toString();
    }

    // ed3k. Defaults for a key an older daemon does not send.
    m_data->ed3kEnabled = p.value(QStringLiteral("ed3kEnabled")).toBool(true);
    m_data->ed3kUdpPort = static_cast<uint16>(
        std::clamp<qint64>(p.value(QStringLiteral("ed3kUdpPort")).toInteger(0), 0, 65535));
    m_data->ed3kHashCacheLowRamPercent =
        static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kHashCacheLowRamPercent")).toInteger(20), 0, 100));
    m_data->ed3kHashRamMiB =
        static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kHashRamMiB")).toInteger(0), 0, kMaxEd3kHashRamMiB));
    m_data->ed3kKadStoreMiB =
        static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kKadStoreMiB")).toInteger(0), 0, kMaxEd3kKadStoreMiB));
    m_data->ed3kKadFarEvict = p.value(QStringLiteral("ed3kKadFarEvict")).toBool(true);
    m_data->ed3kRoomHistoryStore = p.value(QStringLiteral("ed3kRoomHistoryStore")).toBool(true);
    m_data->chatRoomPrivateMessages = p.value(QStringLiteral("chatRoomPrivateMessages")).toBool(false);
    m_data->ed3kRoomHistoryMax = static_cast<int>(std::clamp<qint64>(
        p.value(QStringLiteral("ed3kRoomHistoryMax")).toInteger(5000), kMinEd3kRoomHistoryMax, kMaxEd3kRoomHistoryMax));
    m_data->ed3kRoomGateway = p.value(QStringLiteral("ed3kRoomGateway")).toBool(false);
    m_data->ed3kRoomGatewayPuzzleBits = static_cast<int>(std::clamp<qint64>(
        p.value(QStringLiteral("ed3kRoomGatewayPuzzleBits")).toInteger(kDefaultEd3kGatewayPuzzleBits), 0, kMaxEd3kGatewayPuzzleBits));
    m_data->ed3kJointDownloads = p.value(QStringLiteral("ed3kJointDownloads")).toBool(true);
    m_data->ed3kCandidates = p.value(QStringLiteral("ed3kCandidates")).toBool(true);
    m_data->ed3kShareUsenetPosts = p.value(QStringLiteral("ed3kShareUsenetPosts")).toBool(true);
    m_data->ed3kArchiveContents = p.value(QStringLiteral("ed3kArchiveContents")).toBool(true);
    m_data->ed3kLanUnlimited = p.value(QStringLiteral("ed3kLanUnlimited")).toBool(m_data->ed3kLanUnlimited);
    m_data->ed3kOwnSetsWatch = p.value(QStringLiteral("ed3kOwnSetsWatch")).toBool(true);
    m_data->ed3kAnonEd2k = p.value(QStringLiteral("ed3kAnonEd2k")).toBool(m_data->ed3kAnonEd2k);
    m_data->ed3kAnonTorrent = p.value(QStringLiteral("ed3kAnonTorrent")).toBool(m_data->ed3kAnonTorrent);
    m_data->ed3kAnonUsenet = p.value(QStringLiteral("ed3kAnonUsenet")).toBool(m_data->ed3kAnonUsenet);
    m_data->ed3kAnonHoster = p.value(QStringLiteral("ed3kAnonHoster")).toBool(m_data->ed3kAnonHoster);
    m_data->ed3kJoinAskFiles = p.value(QStringLiteral("ed3kJoinAskFiles")).toBool(m_data->ed3kJoinAskFiles);
    m_data->ed3kJoinPremiumHostersOnly = p.value(QStringLiteral("ed3kJoinPremiumHostersOnly")).toBool(m_data->ed3kJoinPremiumHostersOnly);
    m_data->ed3kCreditRpc = rpcUrlList(p.value(QStringLiteral("ed3kCreditRpc")));
    m_data->ed3kChaintubeRpc = rpcUrlList(p.value(QStringLiteral("ed3kChaintubeRpc")));
    m_data->ed3kExtOff = rpcUrlList(p.value(QStringLiteral("ed3kExtOff")));
    m_data->ed3kLan = p.value(QStringLiteral("ed3kLan")).toBool(false);
    m_data->ed3kForceOpen = p.value(QStringLiteral("ed3kForceOpen")).toBool(false);
    m_data->ed3kKadOpenProof = p.value(QStringLiteral("ed3kKadOpenProof")).toBool(true);
    m_data->ed3kAutoIndexNode = p.value(QStringLiteral("ed3kAutoIndexNode")).toBool(false);
    m_data->ed3kHide = p.value(QStringLiteral("ed3kHide")).toBool(false);
    m_data->ed3kAnonHttp = p.value(QStringLiteral("ed3kAnonHttp")).toBool(false);
    m_data->ed3kBrowseAccess = static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kBrowseAccess")).toInteger(1), 0, 2));
    m_data->ed3kBrowseAnon = p.value(QStringLiteral("ed3kBrowseAnon")).toBool(false);
    m_data->ed3kHops = static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kHops")).toInteger(1), 0, 3));
    m_data->ed3kHopShare = static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kHopShare")).toInteger(25), 1, 100));
    m_data->ed3kForward = p.value(QStringLiteral("ed3kForward")).toBool(true);
    m_data->ed3kReportProxyType = reportProxyType(static_cast<int>(p.value(QStringLiteral("ed3kReportProxyType")).toInteger(0)));
    m_data->ed3kReportProxyHost = p.value(QStringLiteral("ed3kReportProxyHost")).toString().trimmed();
    m_data->ed3kReportProxyPort = static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kReportProxyPort")).toInteger(0), 0, 65535));
    m_data->ed3kReportProxyUser = p.value(QStringLiteral("ed3kReportProxyUser")).toString();
    m_data->ed3kReportProxyPassword = p.value(QStringLiteral("ed3kReportProxyPassword")).toString();
    m_data->ed3kNodeLists = rpcUrlList(p.value(QStringLiteral("ed3kNodeLists")));
    m_data->ed3kNodeListAuto = p.value(QStringLiteral("ed3kNodeListAuto")).toBool(true);
    m_data->ed3kNodeListMaxAgeDays =
        static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kNodeListMaxAgeDays")).toInteger(30), 0, 3650));
    m_data->ed3kMaxConnections =
        static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kMaxConnections")).toInteger(1000), 0, 65535));
    m_data->ed3kMaxSourcesPerFile =
        static_cast<int>(std::clamp<qint64>(p.value(QStringLiteral("ed3kMaxSourcesPerFile")).toInteger(800), 0, 65535));
    m_data->ed3kSeedFromEd2k = p.value(QStringLiteral("ed3kSeedFromEd2k")).toBool(true);
    m_data->ed3kSitePort = static_cast<uint16>(
        std::clamp<qint64>(p.value(QStringLiteral("ed3kSitePort")).toInteger(0), 0, 65535));
    {
        // defaults for a key an older daemon does not send
        Ed3kCreditPrefs c;
        c.useCredits = m_data->ed3kCredit.useCredits;   // YAML only
        c.visibleReadS = m_data->ed3kCredit.visibleReadS;   // YAML only
        for (auto it = p.cbegin(); it != p.cend(); ++it)
            applyEd3kCreditKey(c, it.key().toString(), it.value());
        m_data->ed3kCredit = c;
        Ed3kChainPrefs ch;
        for (auto it = p.cbegin(); it != p.cend(); ++it)
            applyEd3kChainKey(ch, it.key().toString(), it.value());
        m_data->ed3kChain = ch;
        Ed3kHosterPrefs h;
        for (auto it = p.cbegin(); it != p.cend(); ++it)
            applyEd3kHosterKey(h, it.key().toString(), it.value());
        m_data->ed3kHoster = h;
        Ed3kMediaPrefs media;
        media.followsPerMinute = m_data->ed3kMedia.followsPerMinute;   // YAML only
        media.fetchMaxMB = m_data->ed3kMedia.fetchMaxMB;               // YAML only
        media.fetchRetries = m_data->ed3kMedia.fetchRetries;           // YAML only
        media.seed = m_data->ed3kMedia.seed;                           // YAML only
        media.seedUrl = m_data->ed3kMedia.seedUrl;                     // YAML only
        for (auto it = p.cbegin(); it != p.cend(); ++it)
            applyEd3kMediaKey(media, it.key().toString(), it.value());
        m_data->ed3kMedia = media;
    }

    // Statistics
    m_data->statsAverageMinutes   = static_cast<uint32>(p.value(QStringLiteral("statsAverageMinutes")).toInteger());
    m_data->graphsUpdateSec       = static_cast<uint32>(p.value(QStringLiteral("graphsUpdateSec")).toInteger());
    m_data->statsUpdateSec        = static_cast<uint32>(p.value(QStringLiteral("statsUpdateSec")).toInteger());
    m_data->fillGraphs            = p.value(QStringLiteral("fillGraphs")).toBool();
    m_data->statsConnectionsMax   = static_cast<uint32>(p.value(QStringLiteral("statsConnectionsMax")).toInteger());
    m_data->statsConnectionsRatio = static_cast<uint32>(p.value(QStringLiteral("statsConnectionsRatio")).toInteger());

    // Display and Files pages; a key the core does not send keeps its value
    m_data->depth3D = static_cast<int>(p.value(QStringLiteral("depth3D")).toInteger(m_data->depth3D));
    m_data->tooltipDelay = static_cast<int>(p.value(QStringLiteral("tooltipDelay")).toInteger(m_data->tooltipDelay));
    m_data->transferDoubleClick = p.value(QStringLiteral("transferDoubleClick")).toBool(m_data->transferDoubleClick);
    m_data->showDwlPercentage = p.value(QStringLiteral("showDwlPercentage")).toBool(m_data->showDwlPercentage);
    m_data->downloadBarMode = std::clamp(static_cast<int>(p.value(QStringLiteral("downloadBarMode")).toInteger(m_data->downloadBarMode)), 0, 2);
    m_data->simpleUploadBar = p.value(QStringLiteral("simpleUploadBar")).toBool(m_data->simpleUploadBar);
    m_data->showNetworkNames = p.value(QStringLiteral("showNetworkNames")).toBool(m_data->showNetworkNames);
    m_data->showActiveDownloadsBold = p.value(QStringLiteral("showActiveDownloadsBold")).toBool(m_data->showActiveDownloadsBold);
    m_data->showRatesInTitle = p.value(QStringLiteral("showRatesInTitle")).toBool(m_data->showRatesInTitle);
    m_data->showStatusBarFreeSpace = p.value(QStringLiteral("showStatusBarFreeSpace")).toBool(m_data->showStatusBarFreeSpace);
    m_data->showStatusBarSessionTotals = p.value(QStringLiteral("showStatusBarSessionTotals")).toBool(m_data->showStatusBarSessionTotals);
    m_data->showCatTabInfos = p.value(QStringLiteral("showCatTabInfos")).toBool(m_data->showCatTabInfos);
    m_data->categoryTabLimit = std::clamp(static_cast<int>(p.value(QStringLiteral("categoryTabLimit")).toInteger(m_data->categoryTabLimit)), 0, kMaxCategories);
    m_data->categoryListGroups = p.value(QStringLiteral("categoryListGroups")).toBool(m_data->categoryListGroups);
    m_data->autoRemoveFinishedDownloads = p.value(QStringLiteral("autoRemoveFinishedDownloads")).toBool(m_data->autoRemoveFinishedDownloads);
    m_data->showTransToolbar = p.value(QStringLiteral("showTransToolbar")).toBool(m_data->showTransToolbar);
    m_data->showSpeedGraph = p.value(QStringLiteral("showSpeedGraph")).toBool(m_data->showSpeedGraph);
    m_data->speedGraphTimeRangeMin = static_cast<uint32>(p.value(QStringLiteral("speedGraphTimeRangeMin")).toInteger(m_data->speedGraphTimeRangeMin));
    m_data->storeSearches = p.value(QStringLiteral("storeSearches")).toBool(m_data->storeSearches);
    m_data->disableKnownClientList = p.value(QStringLiteral("disableKnownClientList")).toBool(m_data->disableKnownClientList);
    m_data->disableQueueList = p.value(QStringLiteral("disableQueueList")).toBool(m_data->disableQueueList);
    m_data->useAutoCompletion = p.value(QStringLiteral("useAutoCompletion")).toBool(m_data->useAutoCompletion);
    m_data->useAdvancedCalcRemainingTime = p.value(QStringLiteral("useAdvancedCalcRemainingTime")).toBool(m_data->useAdvancedCalcRemainingTime);
    m_data->autoCleanupFilenames = p.value(QStringLiteral("autoCleanupFilenames")).toBool(m_data->autoCleanupFilenames);
    m_data->filenameCleanups = p.value(QStringLiteral("filenameCleanups")).toString(m_data->filenameCleanups);
    m_data->simpleCleanupOptions = static_cast<int>(p.value(QStringLiteral("simpleCleanupOptions")).toInteger(m_data->simpleCleanupOptions));
    m_data->simpleCleanupSearch = p.value(QStringLiteral("simpleCleanupSearch")).toString(m_data->simpleCleanupSearch);
    m_data->simpleCleanupReplace = p.value(QStringLiteral("simpleCleanupReplace")).toString(m_data->simpleCleanupReplace);
    for (const auto& [key, list] : {std::pair{QStringLiteral("simpleCleanupSearchChars"), &m_data->simpleCleanupSearchChars},
                                    std::pair{QStringLiteral("simpleCleanupReplaceChars"), &m_data->simpleCleanupReplaceChars}}) {
        if (!p.contains(key))
            continue;
        list->clear();
        for (const QCborValue& v : p.value(key).toArray())
            list->append(v.toString());
    }

    // Extended (PPgTweaks)
    m_data->maxConsPerFive              = static_cast<uint16>(p.value(QStringLiteral("maxConsPerFive")).toInteger());
    m_data->maxHalfConnections          = static_cast<uint16>(p.value(QStringLiteral("maxHalfConnections")).toInteger());
    m_data->maxServedBuddies            = static_cast<uint16>(p.value(QStringLiteral("maxServedBuddies")).toInteger(0));
    m_data->serverKeepAliveTimeout      = static_cast<uint32>(p.value(QStringLiteral("serverKeepAliveTimeout")).toInteger());
    m_data->filterLANIPs                = p.value(QStringLiteral("filterLANIPs")).toBool();
    m_data->skipFirewalledChecksInLanMode = p.value(QStringLiteral("skipFirewalledChecksInLanMode")).toBool();
    m_data->checkDiskspace              = p.value(QStringLiteral("checkDiskspace")).toBool();
    m_data->minFreeDiskSpace            = static_cast<uint64>(p.value(QStringLiteral("minFreeDiskSpace")).toInteger());
    m_data->logToDiskCore               = p.value(QStringLiteral("logToDiskCore")).toBool();
    m_data->logToDiskGui                = p.value(QStringLiteral("logToDiskGui")).toBool();
    m_data->verbose                     = p.value(QStringLiteral("verbose")).toBool();
    m_data->logPublicIP                 = p.value(QStringLiteral("logPublicIP")).toBool();
    m_data->logFakeCheckShared          = p.value(QStringLiteral("logFakeCheckShared")).toBool();
    m_data->serverVerboseLog            = p.value(QStringLiteral("serverVerboseLog")).toBool();
    m_data->btVerboseLog                = p.value(QStringLiteral("btVerboseLog")).toBool();
    m_data->btPeerConnectLog            = p.value(QStringLiteral("btPeerConnectLog")).toBool();
    m_data->usenetVerboseLog            = p.value(QStringLiteral("usenetVerboseLog")).toBool();
    m_data->sharedFilesVerboseLog       = p.value(QStringLiteral("sharedFilesVerboseLog")).toBool();
    m_data->ussVerboseLog               = p.value(QStringLiteral("ussVerboseLog")).toBool();
    m_data->hosterVerboseLog            = p.value(QStringLiteral("hosterVerboseLog")).toBool();
    m_data->ed3kVerboseLog              = p.value(QStringLiteral("ed3kVerboseLog")).toBool();
    m_data->closeUPnPOnExit             = p.value(QStringLiteral("closeUPnPOnExit")).toBool();
    m_data->fileBufferSize              = static_cast<uint32>(p.value(QStringLiteral("fileBufferSize")).toInteger());
    m_data->useCreditSystem             = p.value(QStringLiteral("useCreditSystem")).toBool();
    m_data->a4afSaveCpu                 = p.value(QStringLiteral("a4afSaveCpu")).toBool();
    m_data->autoArchivePreviewStart     = p.value(QStringLiteral("autoArchivePreviewStart")).toBool();
    m_data->ed2kHostname                = p.value(QStringLiteral("ed2kHostname")).toString();
    m_data->ed2kLinkAdvertiseIPv6       = p.value(QStringLiteral("ed2kLinkAdvertiseIPv6")).toBool();
    m_data->showExtControls             = p.value(QStringLiteral("showExtControls")).toBool();
    m_data->commitFiles                 = static_cast<int>(p.value(QStringLiteral("commitFiles")).toInteger());
    m_data->hashingDiskLoad             = std::clamp(static_cast<int>(p.value(QStringLiteral("hashingDiskLoad")).toInteger(80)), 10, 100);
    m_data->extractMetaData             = static_cast<int>(p.value(QStringLiteral("extractMetaData")).toInteger());
    m_data->logSourceExchange           = p.value(QStringLiteral("logSourceExchange")).toBool();
    m_data->logBannedClients            = p.value(QStringLiteral("logBannedClients")).toBool();
    m_data->logRatingDescReceived       = p.value(QStringLiteral("logRatingDescReceived")).toBool();
    m_data->logSecureIdent              = p.value(QStringLiteral("logSecureIdent")).toBool();
    m_data->logFilteredIPs              = p.value(QStringLiteral("logFilteredIPs")).toBool();
    m_data->logFileSaving               = p.value(QStringLiteral("logFileSaving")).toBool();
    m_data->logA4AF                     = p.value(QStringLiteral("logA4AF")).toBool();
    m_data->logUlDlEvents               = p.value(QStringLiteral("logUlDlEvents")).toBool();
    m_data->logRawSocketPackets         = p.value(QStringLiteral("logRawSocketPackets")).toBool();
    m_data->logMemoryUsage              = p.value(QStringLiteral("logMemoryUsage")).toBool();
    m_data->logWebServer                = p.value(QStringLiteral("logWebServer")).toBool();
    m_data->queueSize                   = static_cast<uint32>(p.value(QStringLiteral("queueSize")).toInteger());
    m_data->uploadSlotTargetRate        = static_cast<uint32>(p.value(QStringLiteral("uploadSlotTargetRate")).toInteger());
    m_data->uploadUnderfillSlots        = p.value(QStringLiteral("uploadUnderfillSlots")).toBool(false);
    m_data->powerShareMode = static_cast<uint32>(p.value(QStringLiteral("powerShareMode")).toInteger(0));
    m_data->powerShareOnSources = static_cast<uint32>(p.value(QStringLiteral("powerShareOnSources")).toInteger(2));
    m_data->powerShareOffSources = static_cast<uint32>(p.value(QStringLiteral("powerShareOffSources")).toInteger(5));
    m_data->powerShareStopCopies = static_cast<uint32>(p.value(QStringLiteral("powerShareStopCopies")).toInteger(3));
    m_data->powerShareKeywords = p.value(QStringLiteral("powerShareKeywords")).toString();
    m_data->powerShareSlotPercent = static_cast<uint32>(p.value(QStringLiteral("powerShareSlotPercent")).toInteger(75));
    m_data->completionCommandEnabled = p.value(QStringLiteral("completionCommandEnabled")).toBool();
    m_data->completionCommand = p.value(QStringLiteral("completionCommand")).toString();
    m_data->completionCommandNetworks = static_cast<uint32>(p.value(QStringLiteral("completionCommandNetworks")).toInteger(CompletedDownload::AllNetworks));

    // USS
    m_data->dynUpEnabled                       = p.value(QStringLiteral("dynUpEnabled")).toBool();
    m_data->dynUpPingTolerance                 = static_cast<int>(p.value(QStringLiteral("dynUpPingTolerance")).toInteger());
    m_data->dynUpPingToleranceMs               = static_cast<int>(p.value(QStringLiteral("dynUpPingToleranceMs")).toInteger());
    m_data->dynUpUseMillisecondPingTolerance   = p.value(QStringLiteral("dynUpUseMillisecondPingTolerance")).toBool();
    m_data->dynUpGoingUpDivider                = static_cast<int>(p.value(QStringLiteral("dynUpGoingUpDivider")).toInteger());
    m_data->dynUpGoingDownDivider              = static_cast<int>(p.value(QStringLiteral("dynUpGoingDownDivider")).toInteger());
    m_data->dynUpNumberOfPings                 = static_cast<int>(p.value(QStringLiteral("dynUpNumberOfPings")).toInteger());
    if (p.contains(QStringLiteral("minUpload")))
        m_data->minUpload = static_cast<uint32>(std::max<qint64>(1, p.value(QStringLiteral("minUpload")).toInteger()));

    m_data->allocFullFile         = p.value(QStringLiteral("allocFullFile")).toBool();
#ifdef Q_OS_WIN
    m_data->sparsePartFiles       = p.value(QStringLiteral("sparsePartFiles")).toBool();
    m_data->resolveShellLinks     = p.value(QStringLiteral("resolveShellLinks")).toBool();
    m_data->multiUserSharing      = static_cast<int>(p.value(QStringLiteral("multiUserSharing")).toInteger());
#endif

    // Directories
    m_data->incomingDir = p.value(QStringLiteral("incomingDir")).toString();
    {
        QStringList temps;
        const QCborArray arr = p.value(QStringLiteral("tempDirs")).toArray();
        temps.reserve(static_cast<int>(arr.size()));
        for (const auto& v : arr)
            temps.append(v.toString());
        m_data->tempDirs = std::move(temps);
    }
    {
        QStringList shared;
        const QCborArray arr = p.value(QStringLiteral("sharedDirs")).toArray();
        shared.reserve(static_cast<int>(arr.size()));
        for (const auto& v : arr)
            shared.append(v.toString());
        m_data->sharedDirs = std::move(shared);
    }
    m_data->sharedDirsRecursive.clear();
    for (const auto& v : p.value(QStringLiteral("sharedDirsRecursive")).toArray())
        m_data->sharedDirsRecursive.append(v.toString());

    // Web Server
    m_data->webServerEnabled              = p.value(QStringLiteral("webServerEnabled")).toBool();
    m_data->webServerPort                 = static_cast<uint16>(p.value(QStringLiteral("webServerPort")).toInteger());
    m_data->webServerApiKey               = p.value(QStringLiteral("webServerApiKey")).toString();
    m_data->webServerListenAddress        = p.value(QStringLiteral("webServerListenAddress")).toString();
    m_data->webServerRestApiEnabled       = p.value(QStringLiteral("webServerRestApiEnabled")).toBool();
    m_data->webServerMcpEnabled = p.value(QStringLiteral("webServerMcpEnabled")).toBool();
    m_data->webServerMcpReadOnly = p.value(QStringLiteral("webServerMcpReadOnly")).toBool();
    m_data->webServerCorsAllowedOrigins = withWebsiteOrigin(
        m_data->webServerCorsAllowedOrigins, p.value(QStringLiteral("webServerWebsitePlayground")).toBool());
    m_data->webServerGzipEnabled          = p.value(QStringLiteral("webServerGzipEnabled")).toBool();
    m_data->webServerUPnP                 = p.value(QStringLiteral("webServerUPnP")).toBool();
    m_data->ipcUPnP                       = p.value(QStringLiteral("ipcUPnP")).toBool();
    m_data->webServerTemplatePath         = p.value(QStringLiteral("webServerTemplatePath")).toString();
    m_data->webServerSessionTimeout       = static_cast<int>(p.value(QStringLiteral("webServerSessionTimeout")).toInteger());
    m_data->webServerHttpsEnabled         = p.value(QStringLiteral("webServerHttpsEnabled")).toBool();
    m_data->webServerCertPath             = p.value(QStringLiteral("webServerCertPath")).toString();
    m_data->webServerKeyPath              = p.value(QStringLiteral("webServerKeyPath")).toString();
    // Absent from toIpcMap() on purpose: keep what is stored
    if (const QCborValue v = p.value(QStringLiteral("webServerAdminPassword")); v.isString())
        m_data->webServerAdminPassword = upgradeWebPasswordHash(v.toString());
    m_data->webServerAdminAllowHiLevFunc  = p.value(QStringLiteral("webServerAdminAllowHiLevFunc")).toBool();
    m_data->webServerGuestEnabled         = p.value(QStringLiteral("webServerGuestEnabled")).toBool();
    if (const QCborValue v = p.value(QStringLiteral("webServerGuestPassword")); v.isString())
        m_data->webServerGuestPassword = upgradeWebPasswordHash(v.toString());

    // Sonarr/Radarr bridge, Gluetun
    m_data->arrApiEnabled = p.value(QStringLiteral("arrApiEnabled")).toBool();
    m_data->arrInstances = arrInstancesFromCbor(p.value(QStringLiteral("arrInstances")).toArray());
    if (const QCborValue v = p.value(QStringLiteral("arrWantedPollMinutes")); v.isInteger())
        m_data->arrWantedPollMinutes = std::clamp(static_cast<int>(v.toInteger()), 0, 1440);
    if (const QCborValue v = p.value(QStringLiteral("arrSearchWaitSeconds")); v.isInteger())
        m_data->arrSearchWaitSeconds = std::clamp(static_cast<int>(v.toInteger()), 5, 90);
    m_data->gluetunEnabled = p.value(QStringLiteral("gluetunEnabled")).toBool();
    if (const QCborValue v = p.value(QStringLiteral("gluetunUrl")); v.isString())
        m_data->gluetunUrl = v.toString();
    m_data->gluetunApiKey = p.value(QStringLiteral("gluetunApiKey")).toString();
    if (const QCborValue v = p.value(QStringLiteral("gluetunPortTarget")); v.isString())
        m_data->gluetunPortTarget = v.toString() == QLatin1StringView("bt") ? QStringLiteral("bt")
                                                                            : QStringLiteral("ed2k");
}

QList<ArrInstance> arrInstancesFromCbor(const QCborArray& list)
{
    QList<ArrInstance> out;
    for (const QCborValue& v : list) {
        const QCborMap m = v.toMap();
        ArrInstance a;
        a.name = m.value(QStringLiteral("name")).toString().trimmed();
        a.kind = m.value(QStringLiteral("kind")).toString() == QLatin1StringView("radarr")
            ? QStringLiteral("radarr") : QStringLiteral("sonarr");
        a.url = m.value(QStringLiteral("url")).toString().trimmed();
        a.apiKey = m.value(QStringLiteral("apiKey")).toString().trimmed();
        a.enabled = m.value(QStringLiteral("enabled")).toBool(true);
        if (a.url.isEmpty())
            continue;
        if (a.name.isEmpty())
            a.name = a.isRadarr() ? QStringLiteral("Radarr") : QStringLiteral("Sonarr");
        out.append(a);
        if (out.size() >= 16)
            break;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

void Preferences::validate()
{
    // nick: restore default if empty, truncate to 50 chars
    if (m_data->nick.isEmpty())
        m_data->nick = defaultNick();
    if (m_data->nick.size() > 50)
        m_data->nick.truncate(50);

    // minUpload: clamp min=1
    if (m_data->minUpload < 1)
        m_data->minUpload = 1;

    // Random port range: above the well-known ports, low end first
    m_data->randomPortMin = std::max(m_data->randomPortMin, kRandomPortFloor);
    m_data->randomPortMax = std::max(m_data->randomPortMax, kRandomPortFloor);
    if (m_data->randomPortMin > m_data->randomPortMax)
        std::swap(m_data->randomPortMin, m_data->randomPortMax);
    m_data->connectionCheckInterval = std::clamp(m_data->connectionCheckInterval,
                                                 kConnectionCheckIntervalMin,
                                                 kConnectionCheckIntervalMax);
    m_data->connectionCheckerUrl = m_data->connectionCheckerUrl.trimmed();

    // A limit above the line's capacity cannot be meant: 4/5 of it for upload, 9/10
    // for download (MFC Preferences.cpp:1931-1937). 0 = unlimited, left alone.
    if (m_data->maxUpload > 0 && m_data->maxGraphUploadRate > 0
        && m_data->maxUpload > m_data->maxGraphUploadRate)
        m_data->maxUpload = std::max<uint32>(1, m_data->maxGraphUploadRate * 4 / 5);
    if (m_data->maxDownload > 0 && m_data->maxGraphDownloadRate > 0
        && m_data->maxDownload > m_data->maxGraphDownloadRate)
        m_data->maxDownload = std::max<uint32>(1, m_data->maxGraphDownloadRate * 9 / 10);

    // maxConnections: clamp 1–65535
    if (m_data->maxConnections < 1)
        m_data->maxConnections = 1;

    // maxHalfConnections: clamp 1–100
    m_data->maxHalfConnections = std::clamp<uint16>(m_data->maxHalfConnections, 1, 100);

    // maxServedBuddies: 0 = auto, else 1–128
    m_data->maxServedBuddies = std::min<uint16>(m_data->maxServedBuddies, kMaxServedBuddiesLimit);

    // cryptTCPPaddingLength: clamp 0–254
    if (m_data->cryptTCPPaddingLength > kMaxCryptTCPPadding)
        m_data->cryptTCPPaddingLength = kMaxCryptTCPPadding;

    // proxyType: clamp 0–5
    if (m_data->proxyType < 0 || m_data->proxyType > 5)
        m_data->proxyType = 0;

    // maxLogFileSize: min 1024
    if (m_data->maxLogFileSize < 1024)
        m_data->maxLogFileSize = 1024;

    // maxSourcesPerFile: clamp 1–5000
    m_data->maxSourcesPerFile = std::clamp<uint16>(m_data->maxSourcesPerFile, 1, 5000);

    // maxConsPerFive: clamp 1–50
    m_data->maxConsPerFive = std::clamp<uint16>(m_data->maxConsPerFive, 1, 50);

    // queueSize: clamp 2000–50000 (the Options slider)
    m_data->queueSize = std::clamp<uint32>(m_data->queueSize, 2000, 50000);

    // uploadSlotTargetRate: 0 = automatic, else kMin..kMaxUploadSlotTargetRate KiB/s
    if (m_data->uploadSlotTargetRate != 0)
        m_data->uploadSlotTargetRate = std::clamp(m_data->uploadSlotTargetRate, kMinUploadSlotTargetRate,
                                                   kMaxUploadSlotTargetRate);

    // PowerShare: as the setters
    if (m_data->powerShareMode > 2)
        m_data->powerShareMode = 0;
    m_data->powerShareOnSources = std::clamp<uint32>(m_data->powerShareOnSources, 1, 500);
    m_data->powerShareOffSources = std::clamp<uint32>(m_data->powerShareOffSources, 2, 1000);
    m_data->powerShareStopCopies = std::min<uint32>(m_data->powerShareStopCopies, 1000);
    m_data->powerShareSlotPercent = std::clamp<uint32>(m_data->powerShareSlotPercent, 10, 100);

    m_data->serverOfferBatchSecs = std::min<uint32>(m_data->serverOfferBatchSecs, 600);
    // deadServerRetries: max 99 (the Options spin box); 0 = never disable, left alone
    m_data->deadServerRetries = std::min<uint32>(m_data->deadServerRetries, 99);

    // staleRecordDays: 0 = off; at least 30 days, at most 10 years
    if (m_data->staleRecordDays != 0)
        m_data->staleRecordDays = std::clamp<uint32>(m_data->staleRecordDays, 30, 3650);

    // deadServerBlockDays: max one year; 0 = removed servers may come back at once
    m_data->deadServerBlockDays = std::min<uint32>(m_data->deadServerBlockDays, 365);

    // globalSearchCatalogueServers: max 99; 0 = never decline catalogue rows
    m_data->globalSearchCatalogueServers = std::min<uint32>(m_data->globalSearchCatalogueServers, 99);

    // globalSearchMaxFiles: 0 = no limit
    m_data->globalSearchMaxFiles = std::min<uint32>(m_data->globalSearchMaxFiles, kGlobalSearchMaxFilesLimit);

    // webServerSessionTimeout: clamp 1–60 min; 0 expires a session at once
    m_data->webServerSessionTimeout = std::clamp(m_data->webServerSessionTimeout, 1, 60);

    // viewSharedFilesAccess: clamp 0–2
    m_data->viewSharedFilesAccess = std::clamp(m_data->viewSharedFilesAccess, 0, 2);

    // USS: clamp minimums
    if (m_data->dynUpPingTolerance < 100)
        m_data->dynUpPingTolerance = 100;
    if (m_data->dynUpPingToleranceMs < 1)
        m_data->dynUpPingToleranceMs = 1;
    if (m_data->dynUpGoingUpDivider < 1)
        m_data->dynUpGoingUpDivider = 1;
    if (m_data->dynUpGoingDownDivider < 1)
        m_data->dynUpGoingDownDivider = 1;
    if (m_data->dynUpNumberOfPings < 1)
        m_data->dynUpNumberOfPings = 1;

    // Upper ends as on the Options pages
    m_data->dynUpPingTolerance = std::min(m_data->dynUpPingTolerance, 5000);
    m_data->dynUpPingToleranceMs = std::min(m_data->dynUpPingToleranceMs, 5000);
    m_data->dynUpGoingUpDivider = std::min(m_data->dynUpGoingUpDivider, 100000);
    m_data->dynUpGoingDownDivider = std::min(m_data->dynUpGoingDownDivider, 100000);
    m_data->dynUpNumberOfPings = std::min(m_data->dynUpNumberOfPings, 100);
    m_data->minUpload = std::min<uint32>(m_data->minUpload, 1000000);

    m_data->ipFilterLevel = std::min<uint32>(m_data->ipFilterLevel, 255);

    // fileBufferSize: 16 KiB–64 MiB per download, all of it RAM
    m_data->fileBufferSize = std::clamp<uint32>(m_data->fileBufferSize, 16 * 1024, 64 * 1024 * 1024);

    // serverKeepAliveTimeout: 0 = off, at most an hour
    m_data->serverKeepAliveTimeout = std::min<uint32>(m_data->serverKeepAliveTimeout, 3600000);

    // Port mapping: PCP | NAT-PMP | UPnP; lease 0 = the default one
    m_data->portMapProtocols &= 7;
    if (m_data->portMapLeaseSecs != 0)
        m_data->portMapLeaseSecs = std::clamp<uint32>(m_data->portMapLeaseSecs, 120, 86400);

    // Choices: what is none of them = the default
    if (m_data->commitFiles < 0 || m_data->commitFiles > 2)
        m_data->commitFiles = 1;
    if (m_data->extractMetaData < 0 || m_data->extractMetaData > 1)
        m_data->extractMetaData = 1;
    if (m_data->notifyEmailSmtpAuth < 0 || m_data->notifyEmailSmtpAuth > 2)
        m_data->notifyEmailSmtpAuth = 0;

    m_data->usenetRetryIntervalSeconds = std::clamp(m_data->usenetRetryIntervalSeconds, 0, 3600);

    // Statistics
    m_data->statsAverageMinutes = std::clamp<uint32>(m_data->statsAverageMinutes, 1, 100);
    m_data->graphsUpdateSec = std::min<uint32>(m_data->graphsUpdateSec, 200);
    m_data->statsUpdateSec = std::min<uint32>(m_data->statsUpdateSec, 200);
    m_data->statsConnectionsMax = std::min<uint32>(m_data->statsConnectionsMax, 65535);
    m_data->statsConnectionsRatio = std::clamp<uint32>(m_data->statsConnectionsRatio, 1, 20);

    // kadUDPKey: generate random if 0
    if (m_data->kadUDPKey == 0) {
        // Secret: straight from the system generator, never the shared engine.
        do {
            m_data->kadUDPKey = QRandomGenerator::system()->generate();
        } while (m_data->kadUDPKey == 0);
    }
}

// ---------------------------------------------------------------------------
// Directory resolution
// ---------------------------------------------------------------------------

void Preferences::resolveDefaultDirectories()
{
    // AppConfig owns the platform layout, so the GUI and the daemon agree on it
    const QString baseDir = AppConfig::baseDir();
    // --config keeps Incoming/ and Temp/ inside its dir, nothing under $HOME (#104)
    const QString dataDir = AppConfig::dataBaseDir();

    if (m_data->incomingDir.isEmpty())
        m_data->incomingDir = dataDir + QStringLiteral("/Incoming");

    if (m_data->configDir.isEmpty()) {
#ifdef Q_OS_WIN
        // All-users mode keeps its historical Config/ subfolder
        if (AppConfig::multiUserSharingMode() == 1)
            m_data->configDir = baseDir + QStringLiteral("/Config");
        else
#endif
        m_data->configDir = AppConfig::defaultConfigDir();
    }

    if (m_data->tempDirs.isEmpty())
        m_data->tempDirs.append(dataDir + QStringLiteral("/Temp"));
}

void Preferences::resolveDefaultVideoPlayer()
{
    if (!m_data->videoPlayerCommand.isEmpty())
        return;

    static constexpr const char* vlcPaths[] = {
#ifdef Q_OS_MACOS
        "/Applications/VLC.app/Contents/MacOS/VLC",
#elif defined(Q_OS_WIN)
        "C:\\Program Files\\VideoLAN\\VLC\\vlc.exe",
        "C:\\Program Files (x86)\\VideoLAN\\VLC\\vlc.exe",
#else
        "/usr/bin/vlc",
#endif
    };

    for (const char* path : vlcPaths) {
        if (QFile::exists(QString::fromLatin1(path))) {
            m_data->videoPlayerCommand = QString::fromLatin1(path);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// YAML persistence — load
// ---------------------------------------------------------------------------

bool Preferences::load(const QString& filePath)
{
    // a saveInBackground() still queued is newer than the file
    if (BackgroundFileWriter::instance().pending(filePath))
        BackgroundFileWriter::instance().flush();
    QWriteLocker lock(&m_lock);
    const SubjectRevisionBump bumpOnExit;

    m_filePath = filePath;
    m_statsBackupState.store(-1, std::memory_order_relaxed);
    m_data = std::make_unique<Data>();

    if (!QFile::exists(filePath)) {
        // First run — user hash from the ed3k node ID, one port for TCP, UDP and ed3k
        newIdentity();
        resolveI2pRouterPort();
        validate();
        resolveDefaultDirectories();
        resolveDefaultVideoPlayer();
        m_data->startVersion = kCurrentPrefsVersion;  // fresh config, nothing to migrate
        m_data->webServerApiKey = generateApiKey();

        // Only the file's own dir: Incoming/Temp are the core's (GUI loads prefs too,
        // #104), and the stored configDir is unused while --config overrides it.
        QDir().mkpath(QFileInfo(filePath).absolutePath());
        saveImpl(filePath);
        return true;
    }

    // The damaged file is kept for the user; the next save() replaces it
    const auto keepBroken = [this, &filePath] {
        const QString broken = filePath + QStringLiteral(".broken");
        if (m_peekOnly)
            return;
        QFile::remove(broken);
        if (QFile::copy(filePath, broken)) {
            keepPrivate(broken);
            logWarning(QStringLiteral("Unreadable preferences kept as %1").arg(broken));
        }
    };
    const auto useDefaults = [this] {
        m_data = std::make_unique<Data>();
        newIdentity();
        resolveI2pRouterPort();
        validate();
        resolveDefaultDirectories();
    };

    // Damaged (a crash before the OS wrote it: AtomicFile does not sync, the rename can
    // land without the data): the last good copy instead, else defaults
    const QString backupPath = prefsBackupPath(filePath);
    QByteArray raw;
    bool fromBackup = false;
    auto parsed = readIntactYaml(filePath, &raw);
    if (!parsed) {
        logWarning(QStringLiteral("Preferences %1 unusable: %2").arg(filePath, parsed.error()));
        keepBroken();
        if (QFileInfo::exists(backupPath)) {
            parsed = readIntactYaml(backupPath, &raw);
            if (parsed)
                logWarning(QStringLiteral("Preferences restored from %1").arg(backupPath));
            else
                logWarning(QStringLiteral("Preferences backup %1 unusable too: %2").arg(backupPath, parsed.error()));
        }
        if (!parsed) {
            logWarning(QStringLiteral("Preferences: using defaults"));
            useDefaults();
            return false;
        }
        fromBackup = true;
    }

    try {
        const YAML::Node& root = *parsed;

        // General
        if (auto g = root["general"]) {
            m_data->nick = QString::fromStdString(g["nick"].as<std::string>(m_data->nick.toStdString()));
            m_data->autoConnect = g["autoConnect"].as<bool>(m_data->autoConnect);
            m_data->reconnect = g["reconnect"].as<bool>(m_data->reconnect);
            m_data->filterLANIPs = g["filterLANIPs"].as<bool>(m_data->filterLANIPs);
            m_data->skipFirewalledChecksInLanMode = g["skipFirewalledChecksInLanMode"].as<bool>(m_data->skipFirewalledChecksInLanMode);
            m_data->promptOnExit = g["promptOnExit"].as<bool>(m_data->promptOnExit);
            m_data->startMinimized = g["startMinimized"].as<bool>(m_data->startMinimized);
            m_data->showSplashScreen = g["showSplashScreen"].as<bool>(m_data->showSplashScreen);
            m_data->language = QString::fromStdString(g["language"].as<std::string>(m_data->language.toStdString()));
            m_data->enableOnlineSignature = g["enableOnlineSignature"].as<bool>(m_data->enableOnlineSignature);
            m_data->enableMiniMule = g["enableMiniMule"].as<bool>(m_data->enableMiniMule);
            m_data->preventStandby = g["preventStandby"].as<bool>(m_data->preventStandby);
            m_data->startWithOS = g["startWithOS"].as<bool>(m_data->startWithOS);
            m_data->startVersion = g["startVersion"].as<uint32>(m_data->startVersion);
            m_data->versionCheckEnabled = g["versionCheckEnabled"].as<bool>(m_data->versionCheckEnabled);
            m_data->versionCheckDays = std::clamp(g["versionCheckDays"].as<int>(m_data->versionCheckDays), 1, 14);
            m_data->newerPeersNotice = g["newerPeersNotice"].as<bool>(m_data->newerPeersNotice);
            m_data->bringToFrontOnLinkClick = g["bringToFrontOnLinkClick"].as<bool>(m_data->bringToFrontOnLinkClick);
            if (g["appToken"])
                m_data->appToken = QString::fromStdString(g["appToken"].as<std::string>());

            // userHash: decode from hex
            if (g["userHash"]) {
                auto hexStr = QString::fromStdString(g["userHash"].as<std::string>(""));
                if (hexStr.size() == 32) {
                    std::array<uint8, 16> hash{};
                    if (decodeBase16(hexStr, hash.data(), 16) == 16)
                        m_data->userHash = hash;
                }
            }
        }

        // Server connection
        if (auto s = root["serverConnection"]) {
            m_data->safeServerConnect = s["safeServerConnect"].as<bool>(m_data->safeServerConnect);
            m_data->natTraversal = s["natTraversal"].as<bool>(m_data->natTraversal);
            m_data->natDialUnlistedServers = s["natDialUnlistedServers"].as<bool>(m_data->natDialUnlistedServers);
            m_data->autoConnectStaticOnly = s["autoConnectStaticOnly"].as<bool>(m_data->autoConnectStaticOnly);
            m_data->useServerPriorities = s["useServerPriorities"].as<bool>(m_data->useServerPriorities);
            m_data->addServersFromServer = s["addServersFromServer"].as<bool>(m_data->addServersFromServer);
            m_data->useUserSortedServerList = s["useUserSortedServerList"].as<bool>(m_data->useUserSortedServerList);
            m_data->serverOfferBatchSecs = s["offerBatchSecs"].as<uint32>(m_data->serverOfferBatchSecs);
            m_data->serverKeepAliveTimeout = s["serverKeepAliveTimeout"].as<uint32>(m_data->serverKeepAliveTimeout);
            m_data->addServersFromClients = s["addServersFromClients"].as<bool>(m_data->addServersFromClients);
            m_data->filterServerByIP = s["filterServerByIP"].as<bool>(m_data->filterServerByIP);
            m_data->deadServerRetries = s["deadServerRetries"].as<uint32>(m_data->deadServerRetries);
            m_data->removeDeadServers = s["removeDeadServers"].as<bool>(m_data->removeDeadServers);
            m_data->deadServerBlockDays = s["deadServerBlockDays"].as<uint32>(m_data->deadServerBlockDays);
            m_data->globalSearchCatalogueServers = s["globalSearchCatalogueServers"].as<uint32>(m_data->globalSearchCatalogueServers);
            m_data->globalSearchMaxFiles = s["globalSearchMaxFiles"].as<uint32>(m_data->globalSearchMaxFiles);
            m_data->autoUpdateServerList = s["autoUpdateServerList"].as<bool>(m_data->autoUpdateServerList);
            if (auto list = s["serverListURLs"]; list && list.IsSequence()) {
                QStringList urls;
                for (const auto& item : list)
                    urls << QString::fromStdString(item.as<std::string>(""));
                m_data->serverListURLs = urlListOrDefault(urls, defaultServerListURLs());
            } else if (s["serverListURL"]) {
                // single URL up to v0.8.19: the old default was saved everywhere, follow the new list
                const QString old = QString::fromStdString(s["serverListURL"].as<std::string>("")).trimmed();
                m_data->serverListURLs = old.isEmpty() || old == kOldDefaultServerListURL
                    ? defaultServerListURLs() : QStringList{old};
            }
            m_data->smartLowIdCheck = s["smartLowIdCheck"].as<bool>(m_data->smartLowIdCheck);
            m_data->reachabilityWatch = s["reachabilityWatch"].as<bool>(m_data->reachabilityWatch);
            m_data->lastHighIdAt = s["lastHighIdAt"].as<int64>(m_data->lastHighIdAt);
            m_data->manualServerHighPriority = s["manualServerHighPriority"].as<bool>(m_data->manualServerHighPriority);
        }

        // Network
        if (auto n = root["network"]) {
            m_data->port = yamlPort(n["port"], m_data->port);
            // a number that is no port is no "disable UDP": picked as if missing
            const int udpPort = n["udpPort"].as<int>(m_data->udpPort);
            const bool udpPortUsable = udpPort >= 0 && udpPort <= 65535;
            m_data->udpPortFromFile = n["udpPort"].IsDefined() && udpPortUsable;
            if (udpPortUsable)
                m_data->udpPort = static_cast<uint16>(udpPort);
            m_data->randomizePortsAtStart = n["randomizePortsAtStart"].as<bool>(m_data->randomizePortsAtStart);
            m_data->randomPortMin = yamlPort(n["randomPortMin"], m_data->randomPortMin);
            m_data->randomPortMax = yamlPort(n["randomPortMax"], m_data->randomPortMax);
            m_data->connectionChecker = n["connectionChecker"].as<bool>(m_data->connectionChecker);
            m_data->connectionCheckerUrl = QString::fromStdString(
                n["connectionCheckerUrl"].as<std::string>(m_data->connectionCheckerUrl.toStdString()));
            m_data->connectionCheckInterval = n["connectionCheckInterval"].as<uint32>(m_data->connectionCheckInterval);
            m_data->serverUDPPort = yamlPort(n["serverUDPPort"], m_data->serverUDPPort);
            m_data->maxConnections = yamlCount(n["maxConnections"], m_data->maxConnections);
            m_data->maxHalfConnections = yamlCount(n["maxHalfConnections"], m_data->maxHalfConnections);
            // clamp before narrowing: -1 would wrap to the maximum
            m_data->maxServedBuddies = static_cast<uint16>(
                std::clamp<int>(n["maxServedBuddies"].as<int>(m_data->maxServedBuddies), 0, kMaxServedBuddiesLimit));
            m_data->buddyPingMinutes = static_cast<uint16>(
                std::clamp<int>(n["buddyPingMinutes"].as<int>(m_data->buddyPingMinutes), 1, kMaxBuddyPingMinutes));
            m_data->bindAddress = QString::fromStdString(n["bindAddress"].as<std::string>(m_data->bindAddress.toStdString()));
            m_data->publicIPv6Override = QString::fromStdString(n["publicIPv6Override"].as<std::string>(m_data->publicIPv6Override.toStdString()));
            m_data->ipv6PublicPeerConfirmThreshold = n["ipv6PublicPeerConfirmThreshold"].as<uint32>(m_data->ipv6PublicPeerConfirmThreshold);
            m_data->ipv6PublicPeerConfirmWindowSecs = n["ipv6PublicPeerConfirmWindowSecs"].as<uint32>(m_data->ipv6PublicPeerConfirmWindowSecs);
            m_data->ipv4PublicServerConfirmThreshold = n["ipv4PublicServerConfirmThreshold"].as<uint32>(m_data->ipv4PublicServerConfirmThreshold);
            m_data->ipv4PublicServerConfirmWindowSecs = n["ipv4PublicServerConfirmWindowSecs"].as<uint32>(m_data->ipv4PublicServerConfirmWindowSecs);
            m_data->separateIPv6Queue = n["separateIPv6Queue"].as<bool>(m_data->separateIPv6Queue);
            m_data->ipv6UsePrivacyAddress = n["ipv6UsePrivacyAddress"].as<bool>(m_data->ipv6UsePrivacyAddress);
            m_data->ipv6AssumeReachable = n["ipv6AssumeReachable"].as<bool>(m_data->ipv6AssumeReachable);
            m_data->serverPreferIPv6 = n["serverPreferIPv6"].as<bool>(m_data->serverPreferIPv6);
            m_data->maxConsPerFive = yamlCount(n["maxConsPerFive"], m_data->maxConsPerFive);
            m_data->showOverhead = n["showOverhead"].as<bool>(m_data->showOverhead);
            m_data->networkED2K = n["networkED2K"].as<bool>(false);   // older default: Kad only
            m_data->disableEd2k = n["disableEd2k"].as<bool>(m_data->disableEd2k);
            // "publicIP" is deliberately not read: it now lives on AppContext as
            // session state. A value left over from an older preferences.yml is
            // ignored rather than resurrecting keys bound to a stale address.
        }

        // Bandwidth
        if (auto b = root["bandwidth"]) {
            m_data->maxUpload = b["maxUpload"].as<uint32>(m_data->maxUpload);
            m_data->maxDownload = b["maxDownload"].as<uint32>(m_data->maxDownload);
            m_data->altSpeed = b["altSpeed"].as<bool>(m_data->altSpeed);
            m_data->altSpeedUp = b["altSpeedUp"].as<uint32>(m_data->altSpeedUp);
            m_data->altSpeedDown = b["altSpeedDown"].as<uint32>(m_data->altSpeedDown);
            m_data->globalLimitUsenet = b["globalLimitUsenet"].as<bool>(m_data->globalLimitUsenet);
            m_data->globalLimitBt = b["globalLimitBt"].as<bool>(m_data->globalLimitBt);
            m_data->globalLimitHoster = b["globalLimitHoster"].as<bool>(m_data->globalLimitHoster);
            m_data->minUpload = b["minUpload"].as<uint32>(m_data->minUpload);
            m_data->maxGraphUploadRate = b["maxGraphUploadRate"].as<uint32>(m_data->maxGraphUploadRate);
            m_data->uploadSlotTargetRate = b["uploadSlotTargetRate"].as<uint32>(m_data->uploadSlotTargetRate);
            m_data->uploadUnderfillSlots = b["uploadUnderfillSlots"].as<bool>(m_data->uploadUnderfillSlots);
            m_data->powerShareMode = b["powerShareMode"].as<uint32>(m_data->powerShareMode);
            m_data->powerShareOnSources = b["powerShareOnSources"].as<uint32>(m_data->powerShareOnSources);
            m_data->powerShareOffSources = b["powerShareOffSources"].as<uint32>(m_data->powerShareOffSources);
            m_data->powerShareStopCopies = b["powerShareStopCopies"].as<uint32>(m_data->powerShareStopCopies);
            m_data->powerShareKeywords = QString::fromStdString(b["powerShareKeywords"].as<std::string>(m_data->powerShareKeywords.toStdString()));
            m_data->powerShareSlotPercent = b["powerShareSlotPercent"].as<uint32>(m_data->powerShareSlotPercent);
            m_data->maxGraphDownloadRate = b["maxGraphDownloadRate"].as<uint32>(m_data->maxGraphDownloadRate);
            m_data->dynUpEnabled = b["dynUpEnabled"].as<bool>(m_data->dynUpEnabled);
            m_data->dynUpPingTolerance = b["dynUpPingTolerance"].as<int>(m_data->dynUpPingTolerance);
            m_data->dynUpPingToleranceMs = b["dynUpPingToleranceMs"].as<int>(m_data->dynUpPingToleranceMs);
            m_data->dynUpUseMillisecondPingTolerance = b["dynUpUseMillisecondPingTolerance"].as<bool>(m_data->dynUpUseMillisecondPingTolerance);
            m_data->dynUpGoingUpDivider = b["dynUpGoingUpDivider"].as<int>(m_data->dynUpGoingUpDivider);
            m_data->dynUpGoingDownDivider = b["dynUpGoingDownDivider"].as<int>(m_data->dynUpGoingDownDivider);
            m_data->dynUpNumberOfPings = b["dynUpNumberOfPings"].as<int>(m_data->dynUpNumberOfPings);
        }

        // Encryption
        if (auto e = root["encryption"]) {
            m_data->cryptLayerSupported = e["cryptLayerSupported"].as<bool>(m_data->cryptLayerSupported);
            m_data->cryptLayerRequested = e["cryptLayerRequested"].as<bool>(m_data->cryptLayerRequested);
            m_data->cryptLayerRequired = e["cryptLayerRequired"].as<bool>(m_data->cryptLayerRequired);
            m_data->cryptLayerRequiredStrict = e["cryptLayerRequiredStrict"].as<bool>(m_data->cryptLayerRequiredStrict);
            m_data->natTraversalStrictObfuscation =
                e["natTraversalStrictObfuscation"].as<bool>(m_data->natTraversalStrictObfuscation);
            m_data->cryptTCPPaddingLength = static_cast<uint8>(
                std::clamp<int>(e["cryptTCPPaddingLength"].as<int>(m_data->cryptTCPPaddingLength), 0, kMaxCryptTCPPadding));
        }

        // Proxy
        if (auto p = root["proxy"]) {
            m_data->proxyType = p["type"].as<int>(m_data->proxyType);
            m_data->proxyHost = QString::fromStdString(p["host"].as<std::string>(m_data->proxyHost.toStdString()));
            m_data->proxyPort = yamlPort(p["port"], m_data->proxyPort);
            m_data->proxyEnablePassword = p["enablePassword"].as<bool>(m_data->proxyEnablePassword);
            m_data->proxyUser = QString::fromStdString(p["user"].as<std::string>(m_data->proxyUser.toStdString()));
            m_data->proxyPassword = QString::fromStdString(p["password"].as<std::string>(m_data->proxyPassword.toStdString()));
            if (const auto doh = p["dohUrl"]; doh && doh.IsScalar()) {
                const QString url = QString::fromStdString(doh.as<std::string>()).trimmed();
                m_data->proxyDohUrl = url.isEmpty() || isValidDohUrl(url) ? url : defaultDohUrl();
            }
            if (const auto list = p["dohUrls"]; list && list.IsSequence()) {
                QStringList urls;
                for (const auto& u : list)
                    urls << QString::fromStdString(u.as<std::string>(""));
                m_data->proxyDohUrls = cleanDohUrls(urls);
            }
        }

        // Directories. A portable copy keeps its paths relative; an older file's
        // absolute ones follow the folder when it moved (#317).
        const QString portable = portableRoot(filePath);
        QString portableOld;
        if (auto d = root["directories"]) {
            const auto path = [&](const QString& stored) {
                return fromPortablePath(stored, portable, portableOld);
            };
            const QString storedConfig = QString::fromStdString(d["configDir"].as<std::string>(""));
            if (!portable.isEmpty()) {
                // config is where this file is; an absolute stored one names the old root
                const QString config = AppConfig::defaultConfigDir();
                const QFileInfo old(QDir::fromNativeSeparators(storedConfig));
                if (old.isAbsolute() && !AppConfig::sameDir(old.filePath(), config)
                    && old.fileName().compare(QFileInfo(config).fileName(), Qt::CaseInsensitive) == 0)
                    portableOld = QDir::cleanPath(old.absolutePath());
                m_data->configDir = config;
            } else if (!storedConfig.isEmpty()) {
                m_data->configDir = storedConfig;
            }
            m_data->incomingDir = path(QString::fromStdString(d["incomingDir"].as<std::string>(m_data->incomingDir.toStdString())));
            m_data->fileCommentsFilePath = path(QString::fromStdString(d["fileCommentsFilePath"].as<std::string>(m_data->fileCommentsFilePath.toStdString())));

            if (d["tempDirs"] && d["tempDirs"].IsSequence()) {
                m_data->tempDirs.clear();
                for (const auto& item : d["tempDirs"])
                    m_data->tempDirs.append(path(QString::fromStdString(item.as<std::string>(""))));
            }

            if (d["sharedDirs"] && d["sharedDirs"].IsSequence()) {
                m_data->sharedDirs.clear();
                for (const auto& item : d["sharedDirs"])
                    m_data->sharedDirs.append(path(QString::fromStdString(item.as<std::string>(""))));
            }
            if (d["sharedDirsRecursive"] && d["sharedDirsRecursive"].IsSequence()) {
                m_data->sharedDirsRecursive.clear();
                for (const auto& item : d["sharedDirsRecursive"])
                    m_data->sharedDirsRecursive.append(path(QString::fromStdString(item.as<std::string>(""))));
            }
            if (d["sharedDirsExcluded"] && d["sharedDirsExcluded"].IsSequence()) {
                m_data->sharedDirsExcluded.clear();
                for (const auto& item : d["sharedDirsExcluded"])
                    m_data->sharedDirsExcluded.append(path(QString::fromStdString(item.as<std::string>(""))));
            }
        }

        // Download categories. After `directories`, because sanitizing a
        // category path judges it against the incoming, temp and config dirs
        // that block just loaded. MFC's LoadCats runs last for the same reason
        // (srchybrid/Preferences.cpp:2401).
        if (auto c = root["categories"]; c && c.IsSequence()) {
            QList<DownloadCategory> list;
            for (const auto& node : c) {
                if (!node.IsMap())
                    continue;

                DownloadCategory entry;
                entry.title = QString::fromStdString(node["title"].as<std::string>(""));
                entry.incomingPath = fromPortablePath(
                    QString::fromStdString(node["incoming"].as<std::string>("")), portable, portableOld);
                entry.comment = QString::fromStdString(node["comment"].as<std::string>(""));
                entry.autocat = QString::fromStdString(node["autocat"].as<std::string>(""));
                entry.regexp = QString::fromStdString(node["regexp"].as<std::string>(""));
                entry.color = node["color"].as<quint32>(kCategoryColorAuto);
                entry.prio = static_cast<quint8>(node["prio"].as<int>(entry.prio));
                entry.filter = node["filter"].as<int>(0);
                entry.filterNeg = node["filterNeg"].as<bool>(false);
                entry.care4all = node["care4all"].as<bool>(false);
                entry.downloadInAlphabeticalOrder = node["alphabetical"].as<bool>(false);
                entry.autocatIsRegexp = node["autocatRegexp"].as<bool>(false);

                list.append(entry);
            }

            m_data->categories = sanitizeCategories(list, resolveConfigDir(m_data->configDir),
                                                    m_data->incomingDir, m_data->tempDirs);
        }

        // UPnP
        if (auto u = root["upnp"]) {
            m_data->enableUPnP = u["enableUPnP"].as<bool>(m_data->enableUPnP);
            m_data->closeUPnPOnExit = u["closeUPnPOnExit"].as<bool>(m_data->closeUPnPOnExit);
            m_data->portMapProtocols = u["portMapProtocols"].as<uint32>(m_data->portMapProtocols);
            m_data->portMapLeaseSecs = u["portMapLeaseSecs"].as<uint32>(m_data->portMapLeaseSecs);
            m_data->portMapIPv6 = u["portMapIPv6"].as<bool>(m_data->portMapIPv6);
            m_data->portMapMethod = u["portMapMethod"].as<int>(m_data->portMapMethod);
            m_data->portMapSecret = QString::fromStdString(
                u["portMapSecret"].as<std::string>(m_data->portMapSecret.toStdString()));
        }

        // Logging
        if (auto l = root["logging"]) {
            m_data->logToDiskCore = l["logToDiskCore"].as<bool>(m_data->logToDiskCore);
            m_data->logToDiskGui = l["logToDiskGui"].as<bool>(m_data->logToDiskGui);
            m_data->maxLogFileSize = l["maxLogFileSize"].as<uint32>(m_data->maxLogFileSize);
            m_data->verbose = l["verbose"].as<bool>(m_data->verbose);
            m_data->logPublicIP = l["logPublicIP"].as<bool>(m_data->logPublicIP);
            m_data->logFakeCheckShared = l["logFakeCheckShared"].as<bool>(m_data->logFakeCheckShared);
            m_data->kadVerboseLog = l["kadVerboseLog"].as<bool>(m_data->kadVerboseLog);
            m_data->serverVerboseLog = l["serverVerboseLog"].as<bool>(m_data->serverVerboseLog);
            m_data->btVerboseLog = l["btVerboseLog"].as<bool>(m_data->btVerboseLog);
            m_data->btPeerConnectLog = l["btPeerConnectLog"].as<bool>(m_data->btPeerConnectLog);
            m_data->usenetVerboseLog = l["usenetVerboseLog"].as<bool>(m_data->usenetVerboseLog);
            m_data->sharedFilesVerboseLog = l["sharedFilesVerboseLog"].as<bool>(m_data->sharedFilesVerboseLog);
            m_data->ussVerboseLog = l["ussVerboseLog"].as<bool>(m_data->ussVerboseLog);
            m_data->hosterVerboseLog = l["hosterVerboseLog"].as<bool>(m_data->hosterVerboseLog);
            m_data->ed3kVerboseLog = l["ed3kVerboseLog"].as<bool>(m_data->ed3kVerboseLog);
            m_data->maxLogLines = l["maxLogLines"].as<uint32>(m_data->maxLogLines);
            m_data->stallSleepGapSecs = l["stallSleepGapSecs"].as<uint32>(m_data->stallSleepGapSecs);
            m_data->logSourceExchange = l["logSourceExchange"].as<bool>(m_data->logSourceExchange);
            m_data->logBannedClients = l["logBannedClients"].as<bool>(m_data->logBannedClients);
            m_data->logRatingDescReceived = l["logRatingDescReceived"].as<bool>(m_data->logRatingDescReceived);
            m_data->logSecureIdent = l["logSecureIdent"].as<bool>(m_data->logSecureIdent);
            m_data->logFilteredIPs = l["logFilteredIPs"].as<bool>(m_data->logFilteredIPs);
            m_data->logFileSaving = l["logFileSaving"].as<bool>(m_data->logFileSaving);
            m_data->logA4AF = l["logA4AF"].as<bool>(m_data->logA4AF);
            m_data->logUlDlEvents = l["logUlDlEvents"].as<bool>(m_data->logUlDlEvents);
            m_data->logRawSocketPackets = l["logRawSocketPackets"].as<bool>(m_data->logRawSocketPackets);
            m_data->logMemoryUsage = l["logMemoryUsage"].as<bool>(m_data->logMemoryUsage);
            m_data->logWebServer = l["logWebServer"].as<bool>(m_data->logWebServer);
        }

        // Files
        if (auto f = root["files"]) {
            m_data->maxSourcesPerFile = yamlCount(f["maxSourcesPerFile"], m_data->maxSourcesPerFile);
            m_data->useICH = f["useICH"].as<bool>(m_data->useICH);
            m_data->checkDiskspace = f["checkDiskspace"].as<bool>(m_data->checkDiskspace);
            m_data->minFreeDiskSpace = f["minFreeDiskSpace"].as<uint64>(m_data->minFreeDiskSpace);
            m_data->autoSharedFilesPriority = f["autoSharedFilesPriority"].as<bool>(m_data->autoSharedFilesPriority);
            m_data->transferFullChunks = f["transferFullChunks"].as<bool>(m_data->transferFullChunks);
            m_data->previewPrio = f["previewPrio"].as<bool>(m_data->previewPrio);
            m_data->downloadSeeking = f["downloadSeeking"].as<bool>(m_data->downloadSeeking);
            m_data->previewSkipsGaps = f["previewSkipsGaps"].as<bool>(m_data->previewSkipsGaps);
            m_data->startNextPausedFile = f["startNextPausedFile"].as<bool>(m_data->startNextPausedFile);
            m_data->startNextPausedFileSameCat = f["startNextPausedFileSameCat"].as<bool>(m_data->startNextPausedFileSameCat);
            m_data->startNextPausedFileOnlySameCat = f["startNextPausedFileOnlySameCat"].as<bool>(m_data->startNextPausedFileOnlySameCat);
            m_data->rememberDownloadedFiles = f["rememberDownloadedFiles"].as<bool>(m_data->rememberDownloadedFiles);
            m_data->rememberCancelledFiles = f["rememberCancelledFiles"].as<bool>(m_data->rememberCancelledFiles);
            m_data->staleRecordDays = f["staleRecordDays"].as<uint32>(m_data->staleRecordDays);
            m_data->upgradeSharedFiles = f["upgradeSharedFiles"].as<bool>(m_data->upgradeSharedFiles);
            if (const auto own = f["ownVolumeFolders"]; own && own.IsSequence()) {
                m_data->ownVolumeFolders.clear();
                for (const auto& item : own) {
                    const QString dir = QString::fromStdString(item.as<std::string>("")).trimmed();
                    if (!dir.isEmpty() && !m_data->ownVolumeFolders.contains(dir))
                        m_data->ownVolumeFolders.append(dir);
                }
            }
            m_data->autoRenameToMajorityName = f["autoRenameToMajorityName"].as<bool>(m_data->autoRenameToMajorityName);
            m_data->watchSharedDirs = f["watchSharedDirs"].as<bool>(m_data->watchSharedDirs);
            m_data->sharedDirsPollMinutes = std::clamp(
                f["sharedDirsPollMinutes"].as<int>(m_data->sharedDirsPollMinutes), 0, kSharedDirsPollMinutesMax);
            m_data->seenFileIndex = f["seenFileIndex"].as<bool>(m_data->seenFileIndex);
            if (const auto pws = f["archivePasswords"]; pws && pws.IsSequence()) {
                m_data->archivePasswords.clear();
                for (const auto& item : pws) {
                    const QString pw = QString::fromStdString(item.as<std::string>(""));
                    if (!pw.isEmpty() && !m_data->archivePasswords.contains(pw))
                        m_data->archivePasswords.append(pw);
                }
            }
            if (const auto exts = f["skippedShareExtensions"]; exts && exts.IsSequence()) {
                QStringList list;
                for (const auto& item : exts)
                    list.append(QString::fromStdString(item.as<std::string>("")));
                // folder entries came later (#335): added once to a list saved before
                const int rev = f["skippedShareDefaultsRev"].as<int>(1);
                if (rev < 2)
                    list += defaultSkippedShareFolders();
                if (rev < 3)   // keys and password stores (#371)
                    list += defaultSkippedSecrets();
                m_data->skippedShareExtensions = normalizedExtensions(list);
            }
            m_data->archiveRecursiveExtract =
                f["archiveRecursiveExtract"].as<bool>(m_data->archiveRecursiveExtract);
        }

        // Transfer
        if (auto t = root["transfer"]) {
            m_data->fileBufferSize = t["fileBufferSize"].as<uint32>(m_data->fileBufferSize);
            m_data->fileBufferTimeLimit = t["fileBufferTimeLimit"].as<uint32>(m_data->fileBufferTimeLimit);
            m_data->autoDownloadPriority = t["autoDownloadPriority"].as<bool>(m_data->autoDownloadPriority);
            m_data->addNewFilesPaused = t["addNewFilesPaused"].as<bool>(m_data->addNewFilesPaused);
            m_data->useSaveLoadSources = t["useSaveLoadSources"].as<bool>(m_data->useSaveLoadSources);
            m_data->rememberUploadQueue = t["rememberUploadQueue"].as<bool>(m_data->rememberUploadQueue);
            m_data->useCreditSystem = t["useCreditSystem"].as<bool>(m_data->useCreditSystem);
            m_data->banRepeatChunkRequests = t["banRepeatChunkRequests"].as<bool>(m_data->banRepeatChunkRequests);
            m_data->a4afSaveCpu = t["a4afSaveCpu"].as<bool>(m_data->a4afSaveCpu);
            m_data->autoArchivePreviewStart = t["autoArchivePreviewStart"].as<bool>(m_data->autoArchivePreviewStart);
            m_data->ed2kHostname = QString::fromStdString(t["ed2kHostname"].as<std::string>(m_data->ed2kHostname.toStdString()));
            m_data->ed2kLinkAdvertiseIPv6 = t["ed2kLinkAdvertiseIPv6"].as<bool>(m_data->ed2kLinkAdvertiseIPv6);
            m_data->showExtControls = t["showExtControls"].as<bool>(m_data->showExtControls);
            m_data->commitFiles = t["commitFiles"].as<int>(m_data->commitFiles);
            m_data->hashingDiskLoad = std::clamp(t["hashingDiskLoad"].as<int>(m_data->hashingDiskLoad), 10, 100);
            m_data->extractMetaData = t["extractMetaData"].as<int>(m_data->extractMetaData);
            m_data->queueSize = t["queueSize"].as<uint32>(m_data->queueSize);
            m_data->allocFullFile = t["allocFullFile"].as<bool>(m_data->allocFullFile);
#ifdef Q_OS_WIN
            m_data->sparsePartFiles = t["sparsePartFiles"].as<bool>(m_data->sparsePartFiles);
            m_data->resolveShellLinks = t["resolveShellLinks"].as<bool>(m_data->resolveShellLinks);
            m_data->multiUserSharing = t["multiUserSharing"].as<int>(m_data->multiUserSharing);
#endif
        }

        // Statistics
        if (auto st = root["statistics"]) {
            m_data->connMaxDownRate = st["connMaxDownRate"].as<float>(m_data->connMaxDownRate);
            m_data->connAvgDownRate = st["connAvgDownRate"].as<float>(m_data->connAvgDownRate);
            m_data->connMaxAvgDownRate = st["connMaxAvgDownRate"].as<float>(m_data->connMaxAvgDownRate);
            m_data->connAvgUpRate = st["connAvgUpRate"].as<float>(m_data->connAvgUpRate);
            m_data->connMaxAvgUpRate = st["connMaxAvgUpRate"].as<float>(m_data->connMaxAvgUpRate);
            m_data->connMaxUpRate = st["connMaxUpRate"].as<float>(m_data->connMaxUpRate);
            m_data->statsAverageMinutes = st["statsAverageMinutes"].as<uint32>(m_data->statsAverageMinutes);
            m_data->graphsUpdateSec = st["graphsUpdateSec"].as<uint32>(m_data->graphsUpdateSec);
            m_data->statsUpdateSec = st["statsUpdateSec"].as<uint32>(m_data->statsUpdateSec);
            m_data->fillGraphs = st["fillGraphs"].as<bool>(m_data->fillGraphs);
            m_data->statsConnectionsMax = st["statsConnectionsMax"].as<uint32>(m_data->statsConnectionsMax);
            m_data->statsConnectionsRatio = st["statsConnectionsRatio"].as<uint32>(m_data->statsConnectionsRatio);
            m_data->statsSaveInterval = st["statsSaveInterval"].as<uint32>(m_data->statsSaveInterval);
            m_data->statsLastReset = st["statsLastReset"].as<uint64>(m_data->statsLastReset);

            // Cumulative transfer totals
            m_data->cumTotalUploaded = st["cumTotalUploaded"].as<uint64>(m_data->cumTotalUploaded);
            m_data->cumTotalDownloaded = st["cumTotalDownloaded"].as<uint64>(m_data->cumTotalDownloaded);
            m_data->cumTotalUploadedToFriend = st["cumTotalUploadedToFriend"].as<uint64>(m_data->cumTotalUploadedToFriend);

            // Cumulative upload sessions
            m_data->cumUpSuccessfulSessions = st["cumUpSuccessfulSessions"].as<uint32>(m_data->cumUpSuccessfulSessions);
            m_data->cumUpFailedSessions = st["cumUpFailedSessions"].as<uint32>(m_data->cumUpFailedSessions);
            m_data->cumUpAvgTime = st["cumUpAvgTime"].as<uint32>(m_data->cumUpAvgTime);

            // Cumulative download sessions
            m_data->cumDownSuccessfulSessions = st["cumDownSuccessfulSessions"].as<uint32>(m_data->cumDownSuccessfulSessions);
            m_data->cumDownFailedSessions = st["cumDownFailedSessions"].as<uint32>(m_data->cumDownFailedSessions);
            m_data->cumDownCompletedFiles = st["cumDownCompletedFiles"].as<uint32>(m_data->cumDownCompletedFiles);
            m_data->cumDownAvgTime = st["cumDownAvgTime"].as<uint32>(m_data->cumDownAvgTime);

            // Cumulative overhead — upload
            m_data->cumUpOverheadTotal = st["cumUpOverheadTotal"].as<uint64>(m_data->cumUpOverheadTotal);
            m_data->cumUpOverheadTotalPackets = st["cumUpOverheadTotalPackets"].as<uint64>(m_data->cumUpOverheadTotalPackets);
            m_data->cumUpOverheadFileReq = st["cumUpOverheadFileReq"].as<uint64>(m_data->cumUpOverheadFileReq);
            m_data->cumUpOverheadFileReqPackets = st["cumUpOverheadFileReqPackets"].as<uint64>(m_data->cumUpOverheadFileReqPackets);
            m_data->cumUpOverheadSrcExch = st["cumUpOverheadSrcExch"].as<uint64>(m_data->cumUpOverheadSrcExch);
            m_data->cumUpOverheadSrcExchPackets = st["cumUpOverheadSrcExchPackets"].as<uint64>(m_data->cumUpOverheadSrcExchPackets);
            m_data->cumUpOverheadServer = st["cumUpOverheadServer"].as<uint64>(m_data->cumUpOverheadServer);
            m_data->cumUpOverheadServerPackets = st["cumUpOverheadServerPackets"].as<uint64>(m_data->cumUpOverheadServerPackets);
            m_data->cumUpOverheadKad = st["cumUpOverheadKad"].as<uint64>(m_data->cumUpOverheadKad);
            m_data->cumUpOverheadKadPackets = st["cumUpOverheadKadPackets"].as<uint64>(m_data->cumUpOverheadKadPackets);

            // Cumulative overhead — download
            m_data->cumDownOverheadTotal = st["cumDownOverheadTotal"].as<uint64>(m_data->cumDownOverheadTotal);
            m_data->cumDownOverheadTotalPackets = st["cumDownOverheadTotalPackets"].as<uint64>(m_data->cumDownOverheadTotalPackets);
            m_data->cumDownOverheadFileReq = st["cumDownOverheadFileReq"].as<uint64>(m_data->cumDownOverheadFileReq);
            m_data->cumDownOverheadFileReqPackets = st["cumDownOverheadFileReqPackets"].as<uint64>(m_data->cumDownOverheadFileReqPackets);
            m_data->cumDownOverheadSrcExch = st["cumDownOverheadSrcExch"].as<uint64>(m_data->cumDownOverheadSrcExch);
            m_data->cumDownOverheadSrcExchPackets = st["cumDownOverheadSrcExchPackets"].as<uint64>(m_data->cumDownOverheadSrcExchPackets);
            m_data->cumDownOverheadServer = st["cumDownOverheadServer"].as<uint64>(m_data->cumDownOverheadServer);
            m_data->cumDownOverheadServerPackets = st["cumDownOverheadServerPackets"].as<uint64>(m_data->cumDownOverheadServerPackets);
            m_data->cumDownOverheadKad = st["cumDownOverheadKad"].as<uint64>(m_data->cumDownOverheadKad);
            m_data->cumDownOverheadKadPackets = st["cumDownOverheadKadPackets"].as<uint64>(m_data->cumDownOverheadKadPackets);

            // Cumulative connection stats
            m_data->cumConnPeak = st["cumConnPeak"].as<uint32>(m_data->cumConnPeak);
            m_data->cumConnMaxLimitReached = st["cumConnMaxLimitReached"].as<uint32>(m_data->cumConnMaxLimitReached);
            m_data->cumConnReconnects = st["cumConnReconnects"].as<uint32>(m_data->cumConnReconnects);
            m_data->cumConnAvgConnections = st["cumConnAvgConnections"].as<uint32>(m_data->cumConnAvgConnections);

            // Cumulative times
            m_data->cumRunTime = st["cumRunTime"].as<uint64>(m_data->cumRunTime);
            m_data->cumTransferTime = st["cumTransferTime"].as<uint64>(m_data->cumTransferTime);
            m_data->cumUploadTime = st["cumUploadTime"].as<uint64>(m_data->cumUploadTime);
            m_data->cumDownloadTime = st["cumDownloadTime"].as<uint64>(m_data->cumDownloadTime);
            m_data->cumServerDuration = st["cumServerDuration"].as<uint64>(m_data->cumServerDuration);

            // Cumulative quality stats
            m_data->cumCompressionGain = st["cumCompressionGain"].as<uint64>(m_data->cumCompressionGain);
            m_data->cumCorruptionLoss = st["cumCorruptionLoss"].as<uint64>(m_data->cumCorruptionLoss);
            m_data->cumIchPartsSaved = st["cumIchPartsSaved"].as<uint32>(m_data->cumIchPartsSaved);

            // Per-client cumulative upload
            m_data->cumUpEmule = st["cumUpEmule"].as<uint64>(m_data->cumUpEmule);
            m_data->cumUpEDHybrid = st["cumUpEDHybrid"].as<uint64>(m_data->cumUpEDHybrid);
            m_data->cumUpEDonkey = st["cumUpEDonkey"].as<uint64>(m_data->cumUpEDonkey);
            m_data->cumUpAMule = st["cumUpAMule"].as<uint64>(m_data->cumUpAMule);
            m_data->cumUpMLdonkey = st["cumUpMLdonkey"].as<uint64>(m_data->cumUpMLdonkey);
            m_data->cumUpShareaza = st["cumUpShareaza"].as<uint64>(m_data->cumUpShareaza);
            m_data->cumUpEMCompat = st["cumUpEMCompat"].as<uint64>(m_data->cumUpEMCompat);
            m_data->cumUpEmuleQt = st["cumUpEmuleQt"].as<uint64>(m_data->cumUpEmuleQt);

            // Per-client cumulative download
            m_data->cumDownEmule = st["cumDownEmule"].as<uint64>(m_data->cumDownEmule);
            m_data->cumDownEDHybrid = st["cumDownEDHybrid"].as<uint64>(m_data->cumDownEDHybrid);
            m_data->cumDownEDonkey = st["cumDownEDonkey"].as<uint64>(m_data->cumDownEDonkey);
            m_data->cumDownAMule = st["cumDownAMule"].as<uint64>(m_data->cumDownAMule);
            m_data->cumDownMLdonkey = st["cumDownMLdonkey"].as<uint64>(m_data->cumDownMLdonkey);
            m_data->cumDownShareaza = st["cumDownShareaza"].as<uint64>(m_data->cumDownShareaza);
            m_data->cumDownEMCompat = st["cumDownEMCompat"].as<uint64>(m_data->cumDownEMCompat);
            m_data->cumDownEmuleQt = st["cumDownEmuleQt"].as<uint64>(m_data->cumDownEmuleQt);
            m_data->cumDownURL = st["cumDownURL"].as<uint64>(m_data->cumDownURL);

            // Per-port cumulative
            m_data->cumUpPort4662 = st["cumUpPort4662"].as<uint64>(m_data->cumUpPort4662);
            m_data->cumUpPortOther = st["cumUpPortOther"].as<uint64>(m_data->cumUpPortOther);
            m_data->cumDownPort4662 = st["cumDownPort4662"].as<uint64>(m_data->cumDownPort4662);
            m_data->cumDownPortOther = st["cumDownPortOther"].as<uint64>(m_data->cumDownPortOther);

            // Per-source cumulative
            m_data->cumUpFromFile = st["cumUpFromFile"].as<uint64>(m_data->cumUpFromFile);
            m_data->cumUpFromPartfile = st["cumUpFromPartfile"].as<uint64>(m_data->cumUpFromPartfile);

            // HTTP Cache / Usenet / indexer cumulative blocks
            m_data->cumHttpCache = readStatValue(st["cumHttpCache"], m_data->cumHttpCache);
            m_data->cumUsenet = readStatValue(st["cumUsenet"], m_data->cumUsenet);
            m_data->cumIndexer = readStatValue(st["cumIndexer"], m_data->cumIndexer);
            m_data->cumKad = readStatValue(st["cumKad"], m_data->cumKad);
            m_data->cumNatt = readStatValue(st["cumNatt"], m_data->cumNatt);
            m_data->cumEd2kRoute = readStatValue(st["cumEd2kRoute"], m_data->cumEd2kRoute);
            m_data->cumBt = readStatValue(st["cumBt"], m_data->cumBt);
            m_data->cumHoster = readStatValue(st["cumHoster"], m_data->cumHoster);
            m_data->cumEd3k = readStatValue(st["cumEd3k"], m_data->cumEd3k);

            // Records
            m_data->recMaxWorkingServers = st["recMaxWorkingServers"].as<uint32>(m_data->recMaxWorkingServers);
            m_data->recMaxUsersOnline = st["recMaxUsersOnline"].as<uint32>(m_data->recMaxUsersOnline);
            m_data->recMaxFilesAvail = st["recMaxFilesAvail"].as<uint32>(m_data->recMaxFilesAvail);
            m_data->recMaxSharedFiles = st["recMaxSharedFiles"].as<uint64>(m_data->recMaxSharedFiles);
            m_data->recMaxSharedSize = st["recMaxSharedSize"].as<uint64>(m_data->recMaxSharedSize);
            m_data->recMaxAvgFileSize = st["recMaxAvgFileSize"].as<uint64>(m_data->recMaxAvgFileSize);
            m_data->recMaxLargestFile = st["recMaxLargestFile"].as<uint64>(m_data->recMaxLargestFile);
        }

        // Security
        if (auto sec = root["security"]) {
            m_data->ipFilterLevel = sec["ipFilterLevel"].as<uint32>(m_data->ipFilterLevel);
            m_data->ipFilterEnabled = sec["ipFilterEnabled"].as<bool>(m_data->ipFilterEnabled);
            m_data->useSecureIdent = sec["useSecureIdent"].as<bool>(m_data->useSecureIdent);
            m_data->antiLeecher = sec["antiLeecher"].as<bool>(m_data->antiLeecher);
            m_data->antiLeecherLevel = std::clamp(sec["antiLeecherLevel"].as<int>(m_data->antiLeecherLevel), 0, 2);
            m_data->clientAnalyzer = sec["clientAnalyzer"].as<bool>(m_data->clientAnalyzer);
            m_data->viewSharedFilesAccess = sec["viewSharedFilesAccess"].as<int>(m_data->viewSharedFilesAccess);
            m_data->useSafeKad = sec["useSafeKad"].as<bool>(m_data->useSafeKad);
            m_data->useFastKad = sec["useFastKad"].as<bool>(m_data->useFastKad);
            if (sec["ipFilterUpdateUrl"])
                m_data->ipFilterUpdateUrl = urlOrDefault(
                    QString::fromStdString(sec["ipFilterUpdateUrl"].as<std::string>("")),
                    kDefaultIpFilterUpdateUrl);
            m_data->ipFilterAutoUpdate = sec["ipFilterAutoUpdate"].as<bool>(m_data->ipFilterAutoUpdate);
            m_data->ipFilterUpdateDays = std::clamp(
                sec["ipFilterUpdateDays"].as<int>(m_data->ipFilterUpdateDays), 1, 365);
            m_data->ipFilterLastUpdate = sec["ipFilterLastUpdate"].as<qint64>(m_data->ipFilterLastUpdate);
            if (sec["bugReportApiKey"])
                m_data->bugReportApiKey = QString::fromStdString(sec["bugReportApiKey"].as<std::string>());
            if (sec["bugReportDomain"])
                m_data->bugReportDomain = QString::fromStdString(sec["bugReportDomain"].as<std::string>());
        }

        // IP2Country
        if (auto geo = root["geoip"]) {
            m_data->geoIpSource = std::clamp(geo["source"].as<int>(m_data->geoIpSource), 0, 1);
            m_data->geoIpAccountId = QString::fromStdString(geo["accountId"].as<std::string>(m_data->geoIpAccountId.toStdString()));
            m_data->geoIpLicenseKey = QString::fromStdString(geo["licenseKey"].as<std::string>(m_data->geoIpLicenseKey.toStdString()));
            m_data->geoIpAutoUpdate = geo["autoUpdate"].as<bool>(m_data->geoIpAutoUpdate);
            m_data->geoIpLastCheck = geo["lastCheck"].as<qint64>(m_data->geoIpLastCheck);
        }

        // Validators of automatic downloads
        if (auto dv = root["downloadValidators"]; dv && dv.IsMap()) {
            for (const auto& entry : dv) {
                const YAML::Node v = entry.second;
                if (!v.IsMap())
                    continue;
                Data::StoredValidators stored;
                stored.url = QString::fromStdString(v["url"].as<std::string>(""));
                stored.validators.etag = QByteArray::fromStdString(v["etag"].as<std::string>(""));
                stored.validators.lastModified =
                    QByteArray::fromStdString(v["lastModified"].as<std::string>(""));
                if (!stored.url.isEmpty() && !stored.validators.isEmpty())
                    m_data->downloadValidators.insert(
                        QString::fromStdString(entry.first.as<std::string>()), stored);
            }
        }

        // IRC
        if (auto irc = root["irc"]) {
            m_data->ircServer = QString::fromStdString(irc["server"].as<std::string>(m_data->ircServer.toStdString()));
            m_data->ircNick = QString::fromStdString(irc["nick"].as<std::string>(m_data->ircNick.toStdString()));
            m_data->ircEnableUTF8 = irc["enableUTF8"].as<bool>(m_data->ircEnableUTF8);
            m_data->ircIgnorePingPong = irc["ignorePingPong"].as<bool>(m_data->ircIgnorePingPong);
            m_data->ircShowSmileys = irc["showSmileys"].as<bool>(m_data->ircShowSmileys);
            m_data->ircPlaySoundEvents = irc["playSoundEvents"].as<bool>(m_data->ircPlaySoundEvents);
            m_data->ircUsePerform = irc["usePerform"].as<bool>(m_data->ircUsePerform);
            m_data->ircPerformString = QString::fromStdString(irc["performString"].as<std::string>(m_data->ircPerformString.toStdString()));
            m_data->ircConnectHelpChannel = irc["connectHelpChannel"].as<bool>(m_data->ircConnectHelpChannel);
            m_data->ircLoadChannelList = irc["loadChannelList"].as<bool>(m_data->ircLoadChannelList);
            m_data->ircAddTimestamp = irc["addTimestamp"].as<bool>(m_data->ircAddTimestamp);
            m_data->ircIgnoreMiscInfoMessages = irc["ignoreMiscInfoMessages"].as<bool>(m_data->ircIgnoreMiscInfoMessages);
            m_data->ircIgnoreJoinMessages = irc["ignoreJoinMessages"].as<bool>(m_data->ircIgnoreJoinMessages);
            m_data->ircIgnorePartMessages = irc["ignorePartMessages"].as<bool>(m_data->ircIgnorePartMessages);
            m_data->ircIgnoreQuitMessages = irc["ignoreQuitMessages"].as<bool>(m_data->ircIgnoreQuitMessages);
            m_data->ircAcceptLinks = irc["acceptLinks"].as<bool>(m_data->ircAcceptLinks);
            m_data->ircAcceptLinksFriendsOnly = irc["acceptLinksFriendsOnly"].as<bool>(m_data->ircAcceptLinksFriendsOnly);
            m_data->ircAllowEmuleAddFriend = irc["allowEmuleAddFriend"].as<bool>(m_data->ircAllowEmuleAddFriend);
            m_data->ircIgnoreEmuleAddFriendMsgs = irc["ignoreEmuleAddFriendMsgs"].as<bool>(m_data->ircIgnoreEmuleAddFriendMsgs);
            m_data->ircIgnoreEmuleSendLinkMsgs = irc["ignoreEmuleSendLinkMsgs"].as<bool>(m_data->ircIgnoreEmuleSendLinkMsgs);
            m_data->ircUseChannelFilter = irc["useChannelFilter"].as<bool>(m_data->ircUseChannelFilter);
            m_data->ircChannelFilter = QString::fromStdString(irc["channelFilter"].as<std::string>(m_data->ircChannelFilter.toStdString()));
        }

        // Chat / Messages
        if (auto ch = root["chat"]) {
            m_data->msgOnlyFriends = ch["msgOnlyFriends"].as<bool>(m_data->msgOnlyFriends);
            m_data->msgSecure = ch["msgSecure"].as<bool>(m_data->msgSecure);
            m_data->useChatCaptchas = ch["useChatCaptchas"].as<bool>(m_data->useChatCaptchas);
            m_data->enableSpamFilter = ch["enableSpamFilter"].as<bool>(m_data->enableSpamFilter);
            if (ch["messageFilter"])
                m_data->messageFilter = QString::fromStdString(ch["messageFilter"].as<std::string>());
            if (ch["commentFilter"])
                m_data->commentFilter = QString::fromStdString(ch["commentFilter"].as<std::string>());
            m_data->showSmileys = ch["showSmileys"].as<bool>(m_data->showSmileys);
            m_data->indicateRatings = ch["indicateRatings"].as<bool>(m_data->indicateRatings);
            m_data->chatSound = ch["chatSound"].as<bool>(m_data->chatSound);
            m_data->chatAlert = std::clamp(ch["chatAlert"].as<int>(m_data->chatAlert), 0, 2);
            m_data->chatUnreadBadge = ch["chatUnreadBadge"].as<bool>(m_data->chatUnreadBadge);
            m_data->chatWebLinks = ch["chatWebLinks"].as<bool>(m_data->chatWebLinks);
            m_data->chatModStar = ch["chatModStar"].as<bool>(m_data->chatModStar);
            m_data->chatRoomPrivateMessages = ch["chatRoomPrivateMessages"].as<bool>(m_data->chatRoomPrivateMessages);
            m_data->chatRoomMedia = ch["chatRoomMedia"].as<bool>(m_data->chatRoomMedia);
            m_data->chatRoomVideos = ch["chatRoomVideos"].as<bool>(m_data->chatRoomVideos);
        }

        // Search
        if (auto sr = root["search"]) {
            m_data->enableSearchResultFilter = sr["enableSearchResultFilter"].as<bool>(m_data->enableSearchResultFilter);
        }

        // IPC Daemon
        if (auto ipc = root["ipc"]) {
            m_data->ipcEnabled = ipc["enabled"].as<bool>(m_data->ipcEnabled);
            m_data->ipcPort = yamlPort(ipc["port"], m_data->ipcPort);
            m_data->ipcListenAddress = QString::fromStdString(ipc["listenAddress"].as<std::string>(m_data->ipcListenAddress.toStdString()));
            m_data->ipcDaemonPath = QString::fromStdString(ipc["daemonPath"].as<std::string>(m_data->ipcDaemonPath.toStdString()));
            m_data->ipcRemotePollingMs = std::clamp(ipc["remotePollingMs"].as<int>(m_data->ipcRemotePollingMs), 200, 10000);
            m_data->ipcListenRecheckMinutes = std::clamp(ipc["listenRecheckMinutes"].as<int>(m_data->ipcListenRecheckMinutes), 0, 10080);
            m_data->ipcListenTemporaryIpv6 = ipc["listenTemporaryIpv6"].as<bool>(m_data->ipcListenTemporaryIpv6);
            if (auto tok = ipc["tokens"]) {
                m_data->ipcTokens.clear();
                for (std::size_t i = 0; i < tok.size(); ++i)
                    m_data->ipcTokens.append(QString::fromStdString(tok[i].as<std::string>()));
            }
            m_data->ipcTunnel = ipc["tunnel"].as<bool>(m_data->ipcTunnel);
            m_data->ipcUPnP = ipc["upnp"].as<bool>(m_data->ipcUPnP);
            if (auto peers = ipc["tunnelPeers"]) {
                m_data->ipcTunnelPeers.clear();
                for (std::size_t i = 0; i < peers.size(); ++i)
                    m_data->ipcTunnelPeers.append(QString::fromStdString(peers[i].as<std::string>()));
            }
        }

        // Web Server
        if (auto ws = root["webserver"]) {
            m_data->webServerEnabled = ws["enabled"].as<bool>(m_data->webServerEnabled);
            m_data->webServerPort = yamlPort(ws["port"], m_data->webServerPort);
            m_data->webServerApiKey = QString::fromStdString(ws["apiKey"].as<std::string>(m_data->webServerApiKey.toStdString()));
            m_data->webServerListenAddress = QString::fromStdString(ws["listenAddress"].as<std::string>(m_data->webServerListenAddress.toStdString()));
            m_data->webServerRestApiEnabled = ws["restApiEnabled"].as<bool>(m_data->webServerRestApiEnabled);
            m_data->webServerMcpEnabled = ws["mcpEnabled"].as<bool>(m_data->webServerMcpEnabled);
            m_data->webServerMcpReadOnly = ws["mcpReadOnly"].as<bool>(m_data->webServerMcpReadOnly);
            m_data->webServerGzipEnabled = ws["gzipEnabled"].as<bool>(m_data->webServerGzipEnabled);
            if (auto cors = ws["corsAllowedOrigins"]; cors && cors.IsSequence()) {
                m_data->webServerCorsAllowedOrigins.clear();
                for (std::size_t i = 0; i < cors.size(); ++i)
                    m_data->webServerCorsAllowedOrigins.append(QString::fromStdString(cors[i].as<std::string>()));
            }
            m_data->webServerUPnP = ws["upnp"].as<bool>(m_data->webServerUPnP);
            m_data->webServerTemplatePath = QString::fromStdString(ws["templatePath"].as<std::string>(m_data->webServerTemplatePath.toStdString()));
            m_data->webServerSessionTimeout = ws["sessionTimeout"].as<int>(m_data->webServerSessionTimeout);
            m_data->webServerHttpsEnabled = ws["httpsEnabled"].as<bool>(m_data->webServerHttpsEnabled);
            m_data->webServerCertPath = QString::fromStdString(ws["certPath"].as<std::string>(m_data->webServerCertPath.toStdString()));
            m_data->webServerKeyPath = QString::fromStdString(ws["keyPath"].as<std::string>(m_data->webServerKeyPath.toStdString()));
            // A legacy SHA-256 hex is wrapped here; the next save writes pbkdf2$…
            m_data->webServerAdminPassword = upgradeWebPasswordHash(QString::fromStdString(ws["adminPassword"].as<std::string>(m_data->webServerAdminPassword.toStdString())));
            m_data->webServerAdminAllowHiLevFunc = ws["adminAllowHiLevFunc"].as<bool>(m_data->webServerAdminAllowHiLevFunc);
            m_data->webServerGuestEnabled = ws["guestEnabled"].as<bool>(m_data->webServerGuestEnabled);
            m_data->webServerGuestPassword = upgradeWebPasswordHash(QString::fromStdString(ws["guestPassword"].as<std::string>(m_data->webServerGuestPassword.toStdString())));
        }

        // Kademlia
        if (auto k = root["kademlia"]) {
            m_data->kadEnabled = k["enabled"].as<bool>(m_data->kadEnabled);
            m_data->kadUDPKey = k["udpKey"].as<uint32>(m_data->kadUDPKey);
            if (k["nodesDatURL"])
                m_data->nodesDatURL = urlOrDefault(
                    QString::fromStdString(k["nodesDatURL"].as<std::string>("")),
                    kDefaultNodesDatURL);
            m_data->kadFileNameExpiryDays = k["fileNameExpiryDays"].as<int>(m_data->kadFileNameExpiryDays);
            m_data->kadFileNameMaxCount = k["fileNameMaxCount"].as<int>(m_data->kadFileNameMaxCount);
        }

        // Scheduler
        if (auto s = root["scheduler"]) {
            m_data->schedulerEnabled = s["enabled"].as<bool>(m_data->schedulerEnabled);
        }

        // Automation
        if (auto a = root["automation"]) {
            m_data->completionCommandEnabled = a["completionCommandEnabled"].as<bool>(m_data->completionCommandEnabled);
            m_data->completionCommand = QString::fromStdString(a["completionCommand"].as<std::string>(m_data->completionCommand.toStdString()));
            m_data->completionCommandNetworks =
                a["completionCommandNetworks"].as<uint32>(m_data->completionCommandNetworks) & CompletedDownload::AllNetworks;
        }

        // Display
        if (auto d = root["display"]) {
            m_data->depth3D = d["depth3D"].as<int>(m_data->depth3D);
            m_data->tooltipDelay = d["tooltipDelay"].as<int>(m_data->tooltipDelay);
            m_data->minimizeToTray = d["minimizeToTray"].as<bool>(m_data->minimizeToTray);
            m_data->showTrayIcon = d["showTrayIcon"].as<bool>(m_data->showTrayIcon);
            m_data->closeToTray = d["closeToTray"].as<bool>(m_data->closeToTray);
            m_data->xmasIcons = d["xmasIcons"].as<bool>(m_data->xmasIcons);
            m_data->transferDoubleClick = d["transferDoubleClick"].as<bool>(m_data->transferDoubleClick);
            m_data->showDwlPercentage = d["showDwlPercentage"].as<bool>(m_data->showDwlPercentage);
            if (auto mode = d["downloadBarMode"])
                m_data->downloadBarMode = std::clamp(mode.as<int>(m_data->downloadBarMode), 0, 2);
            else if (d["showPartProgressDetail"].as<bool>(false)) // was: bool before the 3-way mode
                m_data->downloadBarMode = 1;
            m_data->simpleUploadBar = d["simpleUploadBar"].as<bool>(m_data->simpleUploadBar);
            m_data->showNetworkNames = d["showNetworkNames"].as<bool>(m_data->showNetworkNames);
            m_data->dateFormat = std::clamp(d["dateFormat"].as<int>(m_data->dateFormat), 0, 2);
            m_data->showActiveDownloadsBold = d["showActiveDownloadsBold"].as<bool>(m_data->showActiveDownloadsBold);
            m_data->showRatesInTitle = d["showRatesInTitle"].as<bool>(m_data->showRatesInTitle);
            m_data->showStatusBarFreeSpace = d["showStatusBarFreeSpace"].as<bool>(m_data->showStatusBarFreeSpace);
            m_data->showStatusBarSessionTotals = d["showStatusBarSessionTotals"].as<bool>(m_data->showStatusBarSessionTotals);
            m_data->statusMessageSecs = std::clamp(d["statusMessageSecs"].as<int>(m_data->statusMessageSecs), 0, 86400);
            m_data->showCatTabInfos = d["showCatTabInfos"].as<bool>(m_data->showCatTabInfos);
            m_data->categoryTabLimit = std::clamp(d["categoryTabLimit"].as<int>(m_data->categoryTabLimit), 0, kMaxCategories);
            m_data->categoryListGroups = d["categoryListGroups"].as<bool>(m_data->categoryListGroups);
            if (const auto seps = d["categoryGroupSeparators"]; seps && seps.IsSequence()) {
                m_data->categoryGroupSeparators.clear();   // not trimmed: blanks count
                for (const auto& v : seps)
                    if (const QString s = QString::fromStdString(v.as<std::string>("")); !s.trimmed().isEmpty())
                        m_data->categoryGroupSeparators.append(s);
            }
            m_data->autoRemoveFinishedDownloads = d["autoRemoveFinishedDownloads"].as<bool>(m_data->autoRemoveFinishedDownloads);
            m_data->showTransToolbar = d["showTransToolbar"].as<bool>(m_data->showTransToolbar);
            m_data->showSpeedGraph = d["showSpeedGraph"].as<bool>(m_data->showSpeedGraph);
            m_data->speedGraphTimeRangeMin = d["speedGraphTimeRangeMin"].as<uint32_t>(m_data->speedGraphTimeRangeMin);
            m_data->storeSearches = d["storeSearches"].as<bool>(m_data->storeSearches);
            m_data->disableKnownClientList = d["disableKnownClientList"].as<bool>(m_data->disableKnownClientList);
            m_data->disableQueueList = d["disableQueueList"].as<bool>(m_data->disableQueueList);
            m_data->useAutoCompletion = d["useAutoCompletion"].as<bool>(m_data->useAutoCompletion);
            m_data->useOriginalIcons = d["useOriginalIcons"].as<bool>(m_data->useOriginalIcons);
            m_data->enableIpcLog = d["enableIpcLog"].as<bool>(m_data->enableIpcLog);
            m_data->showUsenetLog = d["showUsenetLog"].as<bool>(m_data->showUsenetLog);
            m_data->startCoreWithConsole = d["startCoreWithConsole"].as<bool>(m_data->startCoreWithConsole);
            m_data->logFont = QString::fromStdString(d["logFont"].as<std::string>(m_data->logFont.toStdString()));
            m_data->watchClipboard4ED2KLinks = d["watchClipboard4ED2KLinks"].as<bool>(m_data->watchClipboard4ED2KLinks);
            m_data->useAdvancedCalcRemainingTime = d["useAdvancedCalcRemainingTime"].as<bool>(m_data->useAdvancedCalcRemainingTime);
            m_data->videoPlayerCommand = QString::fromStdString(d["videoPlayerCommand"].as<std::string>(m_data->videoPlayerCommand.toStdString()));
            m_data->videoPlayerArgs = QString::fromStdString(d["videoPlayerArgs"].as<std::string>(m_data->videoPlayerArgs.toStdString()));
            m_data->autoCleanupFilenames = d["autoCleanupFilenames"].as<bool>(m_data->autoCleanupFilenames);
            m_data->filenameCleanups = QString::fromStdString(d["filenameCleanups"].as<std::string>(m_data->filenameCleanups.toStdString()));
            if (auto sc = d["simpleCleanup"]) {
                const auto list = [](const YAML::Node& n, const QStringList& fallback) {
                    if (!n || !n.IsSequence())
                        return fallback;
                    QStringList out;
                    for (const auto& item : n)
                        out << QString::fromStdString(item.as<std::string>(""));
                    return out;
                };
                m_data->simpleCleanupOptions = sc["options"].as<int>(m_data->simpleCleanupOptions);
                m_data->simpleCleanupSearch = QString::fromStdString(sc["search"].as<std::string>(m_data->simpleCleanupSearch.toStdString()));
                m_data->simpleCleanupReplace = QString::fromStdString(sc["replace"].as<std::string>(m_data->simpleCleanupReplace.toStdString()));
                m_data->simpleCleanupSearchChars = list(sc["searchChars"], m_data->simpleCleanupSearchChars);
                m_data->simpleCleanupReplaceChars = list(sc["replaceChars"], m_data->simpleCleanupReplaceChars);
            }
        }

        // Notifications
        if (auto n = root["notifications"]) {
            m_data->notifySoundType = n["soundType"].as<int>(m_data->notifySoundType);
            m_data->notifySoundFile = QString::fromStdString(n["soundFile"].as<std::string>(m_data->notifySoundFile.toStdString()));
            m_data->notifyOnLog = n["onLog"].as<bool>(m_data->notifyOnLog);
            m_data->notifyOnChat = n["onChat"].as<bool>(m_data->notifyOnChat);
            m_data->notifyOnChatMsg = n["onChatMsg"].as<bool>(m_data->notifyOnChatMsg);
            m_data->notifyOnDownloadAdded = n["onDownloadAdded"].as<bool>(m_data->notifyOnDownloadAdded);
            m_data->notifyOnDownloadFinished = n["onDownloadFinished"].as<bool>(m_data->notifyOnDownloadFinished);
            m_data->notifyOpenFinishedOnClick = n["openFinishedOnClick"].as<bool>(m_data->notifyOpenFinishedOnClick);
            m_data->notifyOnNewVersion = n["onNewVersion"].as<bool>(m_data->notifyOnNewVersion);
            m_data->notifyOnUrgent = n["onUrgent"].as<bool>(m_data->notifyOnUrgent);
            m_data->notifyEmailEnabled = n["emailEnabled"].as<bool>(m_data->notifyEmailEnabled);
            m_data->notifyEmailSmtpServer = QString::fromStdString(n["emailSmtpServer"].as<std::string>(m_data->notifyEmailSmtpServer.toStdString()));
            m_data->notifyEmailSmtpPort = yamlPort(n["emailSmtpPort"], m_data->notifyEmailSmtpPort);
            m_data->notifyEmailSmtpAuth = n["emailSmtpAuth"].as<int>(m_data->notifyEmailSmtpAuth);
            if (n["emailSmtpSecurity"]) {
                m_data->notifyEmailSmtpSecurity =
                    std::clamp(n["emailSmtpSecurity"].as<int>(m_data->notifyEmailSmtpSecurity), 0, 2);
            } else if (n["emailSmtpTls"]) {
                // Until 2026-10 a single switch: implicit SSL on 465, STARTTLS elsewhere.
                m_data->notifyEmailSmtpSecurity = static_cast<int>(SmtpClient::securityFromLegacyTls(
                    n["emailSmtpTls"].as<bool>(false), m_data->notifyEmailSmtpPort));
            }
            m_data->notifyEmailSmtpUser = QString::fromStdString(n["emailSmtpUser"].as<std::string>(m_data->notifyEmailSmtpUser.toStdString()));
            m_data->notifyEmailRecipient = QString::fromStdString(n["emailRecipient"].as<std::string>(m_data->notifyEmailRecipient.toStdString()));
            m_data->notifyEmailSender = QString::fromStdString(n["emailSender"].as<std::string>(m_data->notifyEmailSender.toStdString()));

            // AES encryption key for SMTP password
            if (n["emailEncryptionKey"]) {
                m_data->notifyEmailEncKey = QByteArray::fromHex(
                    QByteArray::fromStdString(n["emailEncryptionKey"].as<std::string>("")));
            }
            // Decrypt SMTP password
            if (n["emailSmtpPasswordEnc"] && !m_data->notifyEmailEncKey.isEmpty()) {
                auto enc = QString::fromStdString(n["emailSmtpPasswordEnc"].as<std::string>(""));
                m_data->notifyEmailSmtpPassword =
                    aesDecryptFromBase64(enc, m_data->notifyEmailEncKey);
            }
        }

        // HTTP Cache — encrypted chunk offload. No Options page yet, so this
        // section is hand-edited: every field falls back to its compiled-in
        // default and a partial block is valid.
        //
        // Must come after `notifications`, which is where notifyEmailEncKey — the
        // key the API key is encrypted under — gets loaded.
        if (auto hc = root["httpCache"]) {
            m_data->httpCacheEnabled = hc["enabled"].as<bool>(m_data->httpCacheEnabled);
            m_data->httpCacheAllowDownload =
                hc["allowDownload"].as<bool>(m_data->httpCacheAllowDownload);
            m_data->httpCacheAllowUpload =
                hc["allowUpload"].as<bool>(m_data->httpCacheAllowUpload);
            m_data->httpCacheAllowRelay =
                hc["allowRelay"].as<bool>(m_data->httpCacheAllowRelay);
            m_data->httpCachePublishToKad =
                hc["publishToKad"].as<bool>(m_data->httpCachePublishToKad);
            m_data->httpCacheFetchFromKad =
                hc["fetchFromKad"].as<bool>(m_data->httpCacheFetchFromKad);

            // The servers we may publish to, in rotation order. Each credential is
            // stored like the SMTP password: AES-encrypted under the notification
            // key, so preferences.yml never holds a usable upload credential in the
            // clear.
            if (const auto servers = hc["servers"]; servers && servers.IsSequence()) {
                QList<HttpCacheServerConfig> list;

                for (const auto& node : servers) {
                    if (!node.IsMap())
                        continue;

                    HttpCacheServerConfig entry;
                    entry.baseUrl = normalizeHttpCacheBaseUrl(
                        QString::fromStdString(node["baseUrl"].as<std::string>("")));
                    if (entry.baseUrl.isEmpty())
                        continue;

                    entry.name = QString::fromStdString(node["name"].as<std::string>("")).trimmed();
                    entry.keyId =
                        QString::fromStdString(node["keyId"].as<std::string>("")).trimmed();
                    entry.enabled = node["enabled"].as<bool>(true);

                    if (node["apiKeyEnc"] && !m_data->notifyEmailEncKey.isEmpty()) {
                        const auto enc =
                            QString::fromStdString(node["apiKeyEnc"].as<std::string>(""));
                        entry.apiKey = aesDecryptFromBase64(enc, m_data->notifyEmailEncKey);
                    } else if (node["apiKey"]) {
                        // Plaintext escape hatch for first setup and hand-editing;
                        // rewritten as apiKeyEnc on the next save.
                        entry.apiKey =
                            QString::fromStdString(node["apiKey"].as<std::string>("")).trimmed();
                    }

                    list.append(entry);
                }

                m_data->httpCacheServers = sanitizeHttpCacheServers(list);
            }

            m_data->httpCacheMinClients =
                std::max(1u, hc["minClients"].as<uint32>(m_data->httpCacheMinClients));
            m_data->httpCacheChunkTtlSeconds =
                hc["chunkTtlSeconds"].as<uint32>(m_data->httpCacheChunkTtlSeconds);
            m_data->httpCacheMaxPublishBytesPerDay =
                hc["maxPublishBytesPerDay"].as<uint64>(m_data->httpCacheMaxPublishBytesPerDay);
            m_data->httpCachePublishRateKBs =
                hc["publishRateKBs"].as<uint32>(m_data->httpCachePublishRateKBs);
            m_data->httpCacheMaxConcurrentPublishes =
                std::max(1u, hc["maxConcurrentPublishes"].as<uint32>(m_data->httpCacheMaxConcurrentPublishes));
            m_data->httpCacheMaxConcurrentFetches =
                std::max(1u, hc["maxConcurrentFetches"].as<uint32>(m_data->httpCacheMaxConcurrentFetches));
        }

        // Usenet. Like `httpCache`, this must come *after* `notifications`:
        // that is where notifyEmailEncKey is read, and it is the key every
        // provider password is encrypted under. Load this block earlier and
        // every password silently comes back empty.
        // older default off: only a fresh install starts with it on
        m_data->usenetEnabled = false;
        if (auto un = root["usenet"]) {
            m_data->usenetEnabled = un["enabled"].as<bool>(false);
            m_data->usenetSingleTransfer = un["singleTransfer"].as<bool>(m_data->usenetSingleTransfer);
            m_data->usenetRetryIntervalSeconds =
                un["retryIntervalSeconds"].as<int>(m_data->usenetRetryIntervalSeconds);
            m_data->usenetPar2Repair =
                un["par2Repair"].as<bool>(m_data->usenetPar2Repair);
            m_data->usenetPar2RenameFiles =
                un["par2RenameFiles"].as<bool>(m_data->usenetPar2RenameFiles);
            m_data->usenetUnpack =
                un["unpack"].as<bool>(m_data->usenetUnpack);
            m_data->usenetCleanupAfterUnpack =
                un["cleanupAfterUnpack"].as<bool>(m_data->usenetCleanupAfterUnpack);
            m_data->usenetDirectUnpack =
                un["directUnpack"].as<bool>(m_data->usenetDirectUnpack);
            m_data->usenetEncryptedPreview =
                un["encryptedPreview"].as<bool>(m_data->usenetEncryptedPreview);
            m_data->usenetExternalUnpacker = QString::fromStdString(
                un["externalUnpacker"].as<std::string>(
                    m_data->usenetExternalUnpacker.toStdString()));
            m_data->usenetDownloadSharePercent = std::clamp(
                un["downloadSharePercent"].as<int>(m_data->usenetDownloadSharePercent),
                1, 99);
            m_data->usenetMaxDownloadKb = static_cast<uint32>(std::clamp<long long>(
                un["maxDownloadKb"].as<long long>(m_data->usenetMaxDownloadKb), 0,
                std::numeric_limits<uint32>::max()));
            m_data->usenetHealthCheck = std::clamp(
                un["healthCheck"].as<int>(m_data->usenetHealthCheck), 0, 2);
            m_data->usenetHealthMinPercent = std::clamp(
                un["healthMinPercent"].as<int>(m_data->usenetHealthMinPercent), 0, 100);
            m_data->usenetAutoAddPaused =
                un["autoAddPaused"].as<bool>(m_data->usenetAutoAddPaused);
            m_data->usenetMetaSelectedFileOnly =
                un["selectedFileOnly"].as<bool>(m_data->usenetMetaSelectedFileOnly);
            m_data->usenetPaused = un["paused"].as<bool>(m_data->usenetPaused);
            m_data->usenetUseProxy = un["useProxy"].as<bool>(m_data->usenetUseProxy);
            m_data->usenetSfvCheck = un["sfvCheck"].as<bool>(m_data->usenetSfvCheck);
            m_data->usenetDirect = un["direct"].as<bool>(m_data->usenetDirect);
            m_data->usenetShareFiles = un["shareFiles"].as<bool>(m_data->usenetShareFiles);
            m_data->usenetUnrepairableAction = std::clamp(
                un["unrepairableAction"].as<int>(m_data->usenetUnrepairableAction), 0, 2);
            m_data->usenetDeobfuscateNames =
                un["deobfuscateNames"].as<bool>(m_data->usenetDeobfuscateNames);
            m_data->usenetPropagationDelayMinutes = std::clamp(
                un["propagationDelayMinutes"].as<int>(m_data->usenetPropagationDelayMinutes), 0,
                kMaxUsenetPropagationDelayMinutes);
            m_data->usenetRetryOtherNzb = un["retryOtherNzb"].as<bool>(m_data->usenetRetryOtherNzb);
            m_data->usenetEpisodeDupes = std::clamp(
                un["episodeDupes"].as<int>(m_data->usenetEpisodeDupes), 0, 2);
            m_data->usenetUnwantedAction = std::clamp(
                un["unwantedAction"].as<int>(m_data->usenetUnwantedAction), 0, 2);
            m_data->usenetUnwantedExtensions = QString::fromStdString(
                un["unwantedExtensions"].as<std::string>(
                    m_data->usenetUnwantedExtensions.toStdString())).trimmed();
            if (const auto pats = un["subjectPatterns"]; pats && pats.IsSequence()) {
                QList<UsenetSubjectPattern> list;
                for (const auto& node : pats) {
                    if (!node.IsMap())
                        continue;

                    UsenetSubjectPattern p;
                    p.name = QString::fromStdString(node["name"].as<std::string>(""));
                    p.pattern = QString::fromStdString(node["pattern"].as<std::string>(""));

                    // A rule with no usable role is dropped rather than
                    // defaulted: guessing would quietly fill the wrong field.
                    // A bad *regex*, by contrast, is kept — see
                    // sanitizeSubjectPatterns().
                    if (!usenetSubjectRoleFromName(
                            QString::fromStdString(node["role"].as<std::string>("")), p.role)) {
                        continue;
                    }

                    p.pick = usenetSubjectPickFromName(
                        QString::fromStdString(node["pick"].as<std::string>("first")));
                    p.caseInsensitive = node["caseInsensitive"].as<bool>(false);
                    p.enabled = node["enabled"].as<bool>(true);
                    list.append(std::move(p));
                }
                m_data->usenetSubjectPatterns = sanitizeSubjectPatterns(list);
            }

            if (un["watchDir"]) {
                // Sanitised here as well as in the setter: a hand-edited file is
                // exactly as capable of naming the temp tree as an IPC client is.
                m_data->usenetWatchDir = sanitizeWatchDir(
                    QString::fromStdString(un["watchDir"].as<std::string>("")),
                    resolveConfigDir(m_data->configDir), m_data->incomingDir,
                    m_data->tempDirs);
            }
            if (un["downloadDir"]) {
                m_data->usenetDownloadDir = sanitizeWatchDir(
                    QString::fromStdString(un["downloadDir"].as<std::string>("")),
                    resolveConfigDir(m_data->configDir), {}, m_data->tempDirs);
            }

            if (const auto servers = un["servers"]; servers && servers.IsSequence()) {
                QList<NewsServer> list;

                for (const auto& node : servers) {
                    if (!node.IsMap())
                        continue;

                    NewsServer entry;
                    entry.host = QString::fromStdString(node["host"].as<std::string>("")).trimmed();
                    if (entry.host.isEmpty())
                        continue;

                    entry.name = QString::fromStdString(node["name"].as<std::string>("")).trimmed();
                    entry.port = yamlPort(node["port"], kDefaultNntpTlsPort);
                    if (entry.port == 0)   // kept, with its password: only the port is wrong
                        entry.port = kDefaultNntpTlsPort;
                    // held to 8 bits: 257 must not wrap to a valid mode
                    const auto choice = [&node](const char* key, int def) {
                        return static_cast<quint8>(std::clamp(node[key].as<int>(def), 0, 255));
                    };
                    entry.tlsMode = static_cast<NntpTlsMode>(
                        choice("tls", static_cast<int>(NntpTlsMode::Implicit)));
                    entry.user = QString::fromStdString(node["user"].as<std::string>(""));
                    entry.level = node["level"].as<int>(0);
                    entry.group = node["group"].as<int>(0);
                    entry.optional = node["optional"].as<bool>(false);
                    entry.retention = node["retention"].as<int>(0);
                    entry.joinGroup = node["joinGroup"].as<bool>(false);
                    entry.accountId =
                        QString::fromStdString(node["accountId"].as<std::string>("")).trimmed();
                    entry.quotaKind = static_cast<NntpQuotaKind>(
                        choice("quotaKind", static_cast<int>(NntpQuotaKind::None)));
                    entry.quotaBytes = node["quotaBytes"].as<long long>(0);
                    entry.quotaResetDay = std::clamp(node["quotaResetDay"].as<int>(1), 1, 31);
                    entry.quotaFallThrough = node["quotaFallThrough"].as<bool>(false);

                    entry.maxConnections = node["maxConnections"].as<int>(kDefaultMaxConnections);
                    entry.certVerification = static_cast<NntpCertVerification>(
                        choice("certVerification", static_cast<int>(NntpCertVerification::Strict)));
                    entry.enabled = node["enabled"].as<bool>(true);

                    if (node["passEnc"]) {
                        const auto enc =
                            QString::fromStdString(node["passEnc"].as<std::string>(""));
                        if (m_data->notifyEmailEncKey.isEmpty()) {
                            // The blob is here but the key is not. Say so: the
                            // user would otherwise only see their provider
                            // answer "authentication failed" and have no reason
                            // to suspect the config file.
                            logWarning(QStringLiteral(
                                "Usenet: %1 has a stored password but no encryption key "
                                "in preferences.yml — re-enter the password")
                                           .arg(entry.displayName()));
                        } else {
                            entry.pass = aesDecryptFromBase64(enc, m_data->notifyEmailEncKey);
                            if (entry.pass.isEmpty() && !enc.isEmpty()) {
                                logWarning(QStringLiteral(
                                    "Usenet: could not decrypt the stored password for %1 "
                                    "— re-enter it")
                                               .arg(entry.displayName()));
                            }
                        }
                    } else if (node["pass"]) {
                        // Plaintext escape hatch for first setup and hand-editing;
                        // rewritten as passEnc on the next save.
                        entry.pass = QString::fromStdString(node["pass"].as<std::string>(""));
                    }

                    list.append(entry);
                    if (list.size() >= kMaxUsenetServers)
                        break;
                }

                m_data->usenetServers = sanitizeUsenetServers(list);
            }
        }

        // Indexers. After `notifications` for the same reason `usenet` is: the
        // API keys are encrypted under notifyEmailEncKey, which is only read
        // there. A top-level block rather than a key under `usenet`, because the
        // client is shared with BitTorrent.
        if (auto bt = root["bittorrent"]) {
            m_data->btEnabled = bt["enabled"].as<bool>(m_data->btEnabled);
            m_data->btSingleTransfer = bt["singleTransfer"].as<bool>(m_data->btSingleTransfer);
            m_data->btPeersInTransfers = bt["peersInTransfers"].as<bool>(m_data->btPeersInTransfers);
            if (auto list = bt["singleTransferPaused"]; list && list.IsSequence()) {
                QStringList ids;
                for (const auto& item : list)
                    if (const QString id = QString::fromStdString(item.as<std::string>("")); !id.isEmpty())
                        ids << id;
                m_data->singleTransferPaused = ids;
            }
            const int port = bt["listenPort"].as<int>(m_data->btListenPort);
            m_data->btListenPort = (port >= 1 && port <= 65535)
                                       ? static_cast<uint16>(port) : kDefaultBtListenPort;
            m_data->btDownloadDir = QString::fromStdString(
                bt["downloadDir"].as<std::string>(m_data->btDownloadDir.toStdString())).trimmed();
            m_data->btMaxDownloadKb = static_cast<uint32>(std::max<long long>(
                0, bt["maxDownloadKb"].as<long long>(m_data->btMaxDownloadKb)));
            m_data->btMaxUploadKb = static_cast<uint32>(std::max<long long>(
                0, bt["maxUploadKb"].as<long long>(m_data->btMaxUploadKb)));
            m_data->btStopAfterMetadata = bt["stopAfterMetadata"].as<bool>(m_data->btStopAfterMetadata);
            m_data->btShareMode = std::clamp(bt["shareMode"].as<int>(m_data->btShareMode), 0, 2);
            m_data->btRemoveEmptiedTorrent =
                bt["removeEmptiedTorrent"].as<bool>(m_data->btRemoveEmptiedTorrent);
            m_data->btMetaSelectedFileOnly =
                bt["selectedFileOnly"].as<bool>(m_data->btMetaSelectedFileOnly);
            m_data->btDht = bt["dht"].as<bool>(m_data->btDht);
            m_data->btDhtNodesMaxAgeDays = std::clamp(
                bt["dhtNodesMaxAgeDays"].as<int>(m_data->btDhtNodesMaxAgeDays), 0, 3650);
            m_data->btLsd = bt["lsd"].as<bool>(m_data->btLsd);
            m_data->btLsdWhenBound = bt["lsdWhenBound"].as<bool>(m_data->btLsdWhenBound);
            m_data->btPex = bt["pex"].as<bool>(m_data->btPex);
            m_data->btAnnounceToAll = bt["announceToAll"].as<bool>(m_data->btAnnounceToAll);
            m_data->btEncryption = std::clamp(
                bt["encryption"].as<int>(m_data->btEncryption), 0, 2);
            m_data->btMaxActiveDownloads = std::clamp(
                bt["maxActiveDownloads"].as<int>(m_data->btMaxActiveDownloads), 1, 100);
            m_data->btMaxActiveSeeds = std::clamp(
                bt["maxActiveSeeds"].as<int>(m_data->btMaxActiveSeeds), 0, 100);
            m_data->btSeedRatioPercent = std::clamp(
                bt["seedRatioPercent"].as<int>(m_data->btSeedRatioPercent),
                0, kMaxBtSeedRatioPercent);
            m_data->btSeedTimeLimitMinutes = std::clamp(
                bt["seedTimeLimitMinutes"].as<int>(m_data->btSeedTimeLimitMinutes),
                0, kMaxBtSeedTimeLimitMinutes);
            m_data->btSeedMinSeeds = std::clamp(
                bt["seedMinSeeds"].as<int>(m_data->btSeedMinSeeds), 0, kMaxBtSeedMinSeeds);
            m_data->btDownloadSharePercent = std::clamp(
                bt["downloadSharePercent"].as<int>(m_data->btDownloadSharePercent), 1, 99);
            m_data->btUploadSharePercent = std::clamp(
                bt["uploadSharePercent"].as<int>(m_data->btUploadSharePercent), 1, 99);
            m_data->btMaxConnections = std::clamp(
                bt["maxConnections"].as<int>(m_data->btMaxConnections), 2, kMaxBtConnections);
            m_data->btMaxConnectionsPerTorrent = std::clamp(
                bt["maxConnectionsPerTorrent"].as<int>(m_data->btMaxConnectionsPerTorrent),
                2, kMaxBtConnections);
            m_data->btMaxUploads = std::clamp(
                bt["maxUploads"].as<int>(m_data->btMaxUploads), 0, kMaxBtConnections);
            m_data->btMaxUploadsPerTorrent = std::clamp(
                bt["maxUploadsPerTorrent"].as<int>(m_data->btMaxUploadsPerTorrent), 0, kMaxBtConnections);
            m_data->btSeedChokingAlgorithm = std::clamp(
                bt["seedChokingAlgorithm"].as<int>(m_data->btSeedChokingAlgorithm), 0, 2);
            m_data->btMixedModeAlgorithm = std::clamp(
                bt["mixedModeAlgorithm"].as<int>(m_data->btMixedModeAlgorithm), 0, 1);
            m_data->btStopTrackerTimeoutSecs = std::clamp(
                bt["stopTrackerTimeoutSecs"].as<int>(m_data->btStopTrackerTimeoutSecs), 0, 30);
            m_data->btPortMapping = bt["portMapping"].as<bool>(m_data->btPortMapping);
            m_data->btAntiLeech = bt["antiLeech"].as<bool>(m_data->btAntiLeech);
            m_data->btBanLeecherClients = bt["banLeecherClients"].as<bool>(m_data->btBanLeecherClients);
            m_data->btAntiLeechSkipPrivate = bt["antiLeechSkipPrivate"].as<bool>(m_data->btAntiLeechSkipPrivate);
            if (auto list = bt["ipFilter"]; list && list.IsMap()) {
                m_data->btIpFilter = list["enabled"].as<bool>(m_data->btIpFilter);
                m_data->btIpFilterUrl = urlOrDefault(QString::fromStdString(list["url"].as<std::string>("")),
                                                     kDefaultBtIpFilterUrl);
                m_data->btIpFilterAutoUpdate = list["autoUpdate"].as<bool>(m_data->btIpFilterAutoUpdate);
                m_data->btIpFilterUpdateDays = std::clamp(list["updateDays"].as<int>(m_data->btIpFilterUpdateDays),
                                                          1, kMaxBtIpFilterUpdateDays);
                m_data->btIpFilterLastUpdate = list["lastUpdate"].as<qint64>(m_data->btIpFilterLastUpdate);
            }
            if (auto list = bt["publicTrackers"]; list && list.IsSequence()) {
                QStringList urls;
                for (const auto& item : list)
                    if (const QString u = QString::fromStdString(item.as<std::string>("")).trimmed(); !u.isEmpty())
                        urls << u;
                m_data->btPublicTrackers = urls;
            }
            if (auto list = bt["defaultTrackers"]; list && list.IsSequence()) {
                QStringList urls;
                for (const auto& item : list)
                    if (const QString u = QString::fromStdString(item.as<std::string>("")).trimmed();
                        !u.isEmpty() && !urls.contains(u))
                        urls << u;
                m_data->btDefaultTrackers = urls;
            }
            if (bt["watchDir"])   // sanitised as in the setter: a hand-edited file may name the temp tree
                m_data->btWatchDir = sanitizeWatchDir(QString::fromStdString(bt["watchDir"].as<std::string>("")),
                                                      resolveConfigDir(m_data->configDir), m_data->incomingDir,
                                                      m_data->tempDirs);
            if (auto i2p = bt["i2p"]) {
                m_data->btI2pMode = std::clamp(i2p["mode"].as<int>(m_data->btI2pMode), kBtI2pOff, kBtI2pExternal);
                if (const QString host = QString::fromStdString(i2p["host"].as<std::string>("")).trimmed(); !host.isEmpty())
                    m_data->btI2pHost = host;
                const int samPort = i2p["port"].as<int>(m_data->btI2pPort);
                m_data->btI2pPort = (samPort >= 1 && samPort <= 65535) ? static_cast<uint16>(samPort) : kDefaultBtI2pSamPort;
                m_data->btI2pMixed = i2p["mixed"].as<bool>(m_data->btI2pMixed);
                m_data->btI2pOnlyNew = i2p["onlyNew"].as<bool>(m_data->btI2pOnlyNew);
                m_data->btI2pEd3kJoin = i2p["ed3kJoin"].as<bool>(m_data->btI2pEd3kJoin);
                m_data->btI2pTunnelLength = std::clamp(i2p["tunnelLength"].as<int>(m_data->btI2pTunnelLength), 1, 7);
                m_data->btI2pTunnelQuantity = std::clamp(i2p["tunnelQuantity"].as<int>(m_data->btI2pTunnelQuantity), 1, 16);
                if (auto list = i2p["trackers"]; list && list.IsSequence()) {
                    QStringList urls;
                    for (const auto& item : list)
                        if (const QString u = QString::fromStdString(item.as<std::string>("")).trimmed(); !u.isEmpty())
                            urls << u;
                    m_data->btI2pTrackers = isSavedOldI2pDefault(urls) ? defaultBtI2pTrackers() : urls;
                } else {
                    // not saved = follows the defaults of this version
                    m_data->btI2pTrackers = defaultBtI2pTrackers();
                }
                const int routerPort = i2p["routerPort"].as<int>(m_data->btI2pRouterPort);
                m_data->btI2pRouterPort = (routerPort >= 0 && routerPort <= 65535) ? static_cast<uint16>(routerPort) : 0;
                m_data->btI2pShare = std::clamp(i2p["share"].as<int>(m_data->btI2pShare), 0, 100);
                m_data->btI2pBrowserProxy = i2p["browserProxy"].as<bool>(m_data->btI2pBrowserProxy);
                {
                    const QString bind = QString::fromStdString(i2p["browserProxyAddress"].as<std::string>(
                                                                    m_data->btI2pBrowserProxyAddress.toStdString()))
                                             .trimmed();
                    m_data->btI2pBrowserProxyAddress = QHostAddress(bind).isNull() ? QStringLiteral("127.0.0.1") : bind;
                }
                const int proxyPort = i2p["browserProxyPort"].as<int>(m_data->btI2pBrowserProxyPort);
                m_data->btI2pBrowserProxyPort = (proxyPort >= 1 && proxyPort <= 65535) ? static_cast<uint16>(proxyPort)
                                                                                     : kDefaultBtI2pBrowserProxyPort;
                m_data->btI2pStatusPage = i2p["statusPage"].as<bool>(m_data->btI2pStatusPage);
                const int pagePort = i2p["statusPagePort"].as<int>(m_data->btI2pStatusPagePort);
                m_data->btI2pStatusPagePort = (pagePort >= 1 && pagePort <= 65535) ? static_cast<uint16>(pagePort)
                                                                                   : kDefaultBtI2pStatusPagePort;
                m_data->btI2pStatusPageUser = QString::fromStdString(
                    i2p["statusPageUser"].as<std::string>(m_data->btI2pStatusPageUser.toStdString())).trimmed();
                m_data->btI2pStatusPagePassword = QString::fromStdString(
                    i2p["statusPagePassword"].as<std::string>(m_data->btI2pStatusPagePassword.toStdString()));
            }
        }

        if (auto e3 = root["ed3k"]) {
            m_data->ed3kEnabled = e3["enabled"].as<bool>(m_data->ed3kEnabled);
            const int port = e3["udpPort"].as<int>(m_data->ed3kUdpPort);
            m_data->ed3kUdpPort = (port >= 0 && port <= 65535) ? static_cast<uint16>(port) : 0;
            m_data->ed3kShareFiles = e3["shareFiles"].as<bool>(m_data->ed3kShareFiles);
            m_data->ed3kHashCacheLowRamPercent =
                std::clamp(e3["hashCacheLowRamPercent"].as<int>(m_data->ed3kHashCacheLowRamPercent), 0, 100);
            m_data->ed3kHashRamMiB = std::clamp(e3["hashRamMiB"].as<int>(m_data->ed3kHashRamMiB), 0, kMaxEd3kHashRamMiB);
            m_data->ed3kKadStoreMiB = std::clamp(e3["kadStoreMiB"].as<int>(m_data->ed3kKadStoreMiB), 0, kMaxEd3kKadStoreMiB);
            m_data->ed3kKadFarEvict = e3["kadFarEvict"].as<bool>(m_data->ed3kKadFarEvict);
            if (e3["deletedFileDays"])
                m_data->ed3kDeletedFileDays = std::clamp(e3["deletedFileDays"].as<int>(m_data->ed3kDeletedFileDays), -1, kMaxEd3kDeletedFileDays);
            m_data->ed3kRoomHistoryStore = e3["roomHistoryStore"].as<bool>(m_data->ed3kRoomHistoryStore);
            m_data->ed3kRoomHistoryMax = std::clamp(e3["roomHistoryMax"].as<int>(m_data->ed3kRoomHistoryMax),
                                                    kMinEd3kRoomHistoryMax, kMaxEd3kRoomHistoryMax);
            m_data->ed3kRoomMediaCacheMiB = std::clamp(e3["roomMediaCacheMiB"].as<int>(m_data->ed3kRoomMediaCacheMiB),
                                                       kMinEd3kRoomMediaCacheMiB, kMaxEd3kRoomMediaCacheMiB);
            m_data->ed3kRoomMediaPerHour = std::clamp(e3["roomMediaPerHour"].as<int>(m_data->ed3kRoomMediaPerHour), 0, 100000);
            m_data->ed3kJointDownloads = e3["jointDownloads"].as<bool>(m_data->ed3kJointDownloads);
            m_data->ed3kCandidates = e3["candidates"].as<bool>(m_data->ed3kCandidates);
            m_data->ed3kCandidateSources = std::clamp(e3["candidateSources"].as<int>(m_data->ed3kCandidateSources), 1, kMaxEd3kCandidateSources);
            m_data->ed3kCandidateAliasPercent = std::clamp(e3["candidateAliasPercent"].as<int>(m_data->ed3kCandidateAliasPercent), 0, 100);
            m_data->ed3kShareUsenetPosts = e3["shareUsenetPosts"].as<bool>(m_data->ed3kShareUsenetPosts);
            m_data->ed3kArchiveContents = e3["archiveContents"].as<bool>(m_data->ed3kArchiveContents);
            m_data->ed3kLanUnlimited = e3["lanUnlimited"].as<bool>(m_data->ed3kLanUnlimited);
            m_data->ed3kRoomGateway = e3["roomGateway"].as<bool>(m_data->ed3kRoomGateway);
            m_data->ed3kRoomGatewayPuzzleBits = std::clamp(e3["roomGatewayPuzzleBits"].as<int>(m_data->ed3kRoomGatewayPuzzleBits),
                                                           0, kMaxEd3kGatewayPuzzleBits);
            m_data->ed3kOwnSetsWatch = e3["ownSetsWatch"].as<bool>(m_data->ed3kOwnSetsWatch);
            m_data->ed3kAnonEd2k = e3["anonEd2k"].as<bool>(m_data->ed3kAnonEd2k);
            m_data->ed3kAnonTorrent = e3["anonTorrent"].as<bool>(m_data->ed3kAnonTorrent);
            m_data->ed3kAnonUsenet = e3["anonUsenet"].as<bool>(m_data->ed3kAnonUsenet);
            m_data->ed3kAnonHoster = e3["anonHoster"].as<bool>(m_data->ed3kAnonHoster);
            m_data->ed3kJoinAskFiles = e3["joinAskFiles"].as<bool>(m_data->ed3kJoinAskFiles);
            m_data->ed3kJoinPremiumHostersOnly = e3["joinPremiumHostersOnly"].as<bool>(m_data->ed3kJoinPremiumHostersOnly);
            const auto urls = [](const YAML::Node& n) {
                QStringList out;
                if (n && n.IsSequence())
                    for (const auto& item : n)
                        if (const QString u = QString::fromStdString(item.as<std::string>("")).trimmed(); !u.isEmpty())
                            out << u;
                return out;
            };
            if (e3["creditRpc"])
                m_data->ed3kCreditRpc = urls(e3["creditRpc"]);
            m_data->ed3kChaintubeRpc = urls(e3["chaintubeRpc"]);
            m_data->ed3kExtOff = urls(e3["extOff"]);
            m_data->ed3kDeclineUrls = urls(e3["declineUrls"]);
            m_data->ed3kLan = e3["lan"].as<bool>(m_data->ed3kLan);
            m_data->ed3kForceOpen = e3["forceOpen"].as<bool>(m_data->ed3kForceOpen);
            m_data->ed3kKadOpenProof = e3["kadOpenProof"].as<bool>(m_data->ed3kKadOpenProof);
            m_data->ed3kPlayFewRanges = e3["playFewRanges"].as<bool>(m_data->ed3kPlayFewRanges);
            m_data->ed3kAutoIndexNode = e3["autoIndexNode"].as<bool>(m_data->ed3kAutoIndexNode);
            m_data->ed3kHide = e3["hide"].as<bool>(m_data->ed3kHide);
            m_data->ed3kHideFallbackDays = std::clamp(e3["hideFallbackDays"].as<int>(m_data->ed3kHideFallbackDays), 0, 3650);
            m_data->ed3kAnonHttp = e3["anonHttp"].as<bool>(m_data->ed3kAnonHttp);
            m_data->ed3kBrowseAccess = std::clamp(e3["browseAccess"].as<int>(m_data->ed3kBrowseAccess), 0, 2);
            m_data->ed3kBrowseAnon = e3["browseAnon"].as<bool>(m_data->ed3kBrowseAnon);
            m_data->ed3kHops = std::clamp(e3["hops"].as<int>(m_data->ed3kHops), 0, 3);
            m_data->ed3kHopShare = std::clamp(e3["hopShare"].as<int>(m_data->ed3kHopShare), 1, 100);
            m_data->ed3kForward = e3["forward"].as<bool>(m_data->ed3kForward);
            if (auto rp = e3["reportProxy"]) {
                m_data->ed3kReportProxyType = reportProxyType(rp["type"].as<int>(m_data->ed3kReportProxyType));
                m_data->ed3kReportProxyHost = QString::fromStdString(rp["host"].as<std::string>(m_data->ed3kReportProxyHost.toStdString())).trimmed();
                m_data->ed3kReportProxyPort = std::clamp(rp["port"].as<int>(m_data->ed3kReportProxyPort), 0, 65535);
                m_data->ed3kReportProxyUser = QString::fromStdString(rp["user"].as<std::string>(m_data->ed3kReportProxyUser.toStdString()));
                m_data->ed3kReportProxyPassword = QString::fromStdString(rp["password"].as<std::string>(m_data->ed3kReportProxyPassword.toStdString()));
            }
            m_data->ed3kNodeLists = urls(e3["nodeLists"]);
            m_data->ed3kNodeListAuto = e3["nodeListAuto"].as<bool>(m_data->ed3kNodeListAuto);
            m_data->ed3kNodeListMaxAgeDays = std::clamp(e3["nodeListMaxAgeDays"].as<int>(m_data->ed3kNodeListMaxAgeDays), 0, 3650);
            m_data->ed3kMaxConnections = std::clamp(e3["maxConnections"].as<int>(m_data->ed3kMaxConnections), 0, 65535);
            m_data->ed3kMaxSourcesPerFile = std::clamp(e3["maxSourcesPerFile"].as<int>(m_data->ed3kMaxSourcesPerFile), 0, 65535);
            m_data->ed3kSeedFromEd2k = e3["seedFromEd2k"].as<bool>(m_data->ed3kSeedFromEd2k);
            // ed3k:cache links hold an upload key: stored encrypted (no key: dropped)
            m_data->ed3kCacheServers.clear();
            if (auto cs = e3["cacheServersEnc"]; cs && cs.IsSequence() && !m_data->notifyEmailEncKey.isEmpty())
                for (const auto& item : cs)
                    if (const QString l = aesDecryptFromBase64(QString::fromStdString(item.as<std::string>("")), m_data->notifyEmailEncKey).trimmed();
                        !l.isEmpty())
                        m_data->ed3kCacheServers << l;
            const int sitePort = e3["sitePort"].as<int>(m_data->ed3kSitePort);
            m_data->ed3kSitePort = (sitePort >= 0 && sitePort <= 65535) ? static_cast<uint16>(sitePort) : 0;
            if (auto cr = e3["credit"]) {
                Ed3kCreditPrefs& c = m_data->ed3kCredit;
                c.useCredits = cr["useCredits"].as<bool>(c.useCredits);
                c.visibleReadS = std::clamp<uint32>(cr["visibleReadS"].as<uint32>(c.visibleReadS), Ed3kCreditPrefs::kVisibleReadMin,
                                                    Ed3kCreditPrefs::kVisibleReadMax);
                c.chainId = cr["chainId"].as<uint64>(c.chainId);
                c.contract = QString::fromStdString(cr["contract"].as<std::string>(c.contract.toStdString())).trimmed();
                c.quorum = std::clamp<uint32>(cr["quorum"].as<uint32>(c.quorum), 1, 16);
                c.bidMaxPrice = cr["bidMaxPrice"].as<uint64>(c.bidMaxPrice);
                c.sellFloor = std::max(cr["sellFloor"].as<uint64>(c.sellFloor), Ed3kCreditPrefs::kSellFloorMin);
                c.sellSlots = std::min<uint32>(cr["sellSlots"].as<uint32>(c.sellSlots), 1000);
                c.autoBid = cr["autoBid"].as<bool>(c.autoBid);
                c.autoFactor = Ed3kCreditPrefs::autoFactorOf(cr["autoFactor"].as<double>(c.autoFactor / 10.0));
                c.autoThreshold = std::max(cr["autoThreshold"].as<uint64>(c.autoThreshold), Ed3kCreditPrefs::kAutoThresholdMin);
            }
            if (auto ch = e3["chain"]) {
                Ed3kChainPrefs& c = m_data->ed3kChain;
                c.chainId = ch["chainId"].as<uint64>(c.chainId);
                const auto text = [&ch](const char* k, const QString& old) {
                    return QString::fromStdString(ch[k].as<std::string>(old.toStdString())).trimmed();
                };
                c.content = text("content", c.content);
                c.comment = text("comment", c.comment);
                c.vote = text("vote", c.vote);
                c.forwarder = text("forwarder", c.forwarder);
            }
            if (auto me = e3["media"]) {
                Ed3kMediaPrefs& m = m_data->ed3kMedia;
                const auto list = [](const YAML::Node& n, const QStringList& old) {
                    if (!n || !n.IsSequence())
                        return old;
                    QStringList out;
                    for (const auto& item : n)
                        if (const QString t = QString::fromStdString(item.as<std::string>("")).trimmed(); !t.isEmpty() && !out.contains(t))
                            out << t;
                    return out;
                };
                m.enabled = me["enabled"].as<bool>(m.enabled);
                const int mediaPort = me["port"].as<int>(m.port);
                m.port = (mediaPort >= 0 && mediaPort <= 65535) ? static_cast<uint16>(mediaPort) : 0;
                m.bind = list(me["bind"], m.bind);
                m.origins = list(me["origins"], m.origins);
                m.hostNames = list(me["hostNames"], m.hostNames);
                m.fetch = std::clamp(me["fetch"].as<int>(m.fetch), Ed3kMediaPrefs::kFetchNone, Ed3kMediaPrefs::kFetchAny);
                m.cacheMB = std::clamp(me["cacheMB"].as<int>(m.cacheMB), 64, 16 * 1024 * 1024);
                m.token = QString::fromStdString(me["token"].as<std::string>(m.token.toStdString())).trimmed();
                m.followsPerMinute = std::clamp(me["followsPerMinute"].as<int>(m.followsPerMinute), 1, 1000);
                m.fetchMaxMB = std::clamp(me["fetchMaxMB"].as<int>(m.fetchMaxMB), 1, 16 * 1024);
                m.fetchRetries = std::clamp(me["fetchRetries"].as<int>(m.fetchRetries), 0, 1000);
                m.seed = me["seed"].as<bool>(m.seed);
                m.seedUrl = QString::fromStdString(me["seedUrl"].as<std::string>(m.seedUrl.toStdString())).trimmed();
            }
            if (auto ho = e3["hoster"]) {
                Ed3kHosterPrefs& h = m_data->ed3kHoster;
                h.enabled = ho["enabled"].as<bool>(h.enabled);
                h.singleTransfer = ho["singleTransfer"].as<bool>(h.singleTransfer);
                h.java = QString::fromStdString(ho["java"].as<std::string>(h.java.toStdString())).trimmed();
                h.autoJava = ho["autoJava"].as<bool>(h.autoJava);
                h.maxStreams = std::clamp<uint32>(ho["maxStreams"].as<uint32>(h.maxStreams), 1, 16);
                h.maxPerHoster = std::min<uint32>(ho["maxPerHoster"].as<uint32>(h.maxPerHoster), 16);
                h.downMaxRate = std::clamp(ho["downloadMaxRate"].as<int>(h.downMaxRate), 0, 1 << 22);
                h.downRateShare = std::clamp(ho["downloadRateShare"].as<int>(h.downRateShare), 1, 99);
                h.askPuzzles = ho["puzzles"].as<bool>(h.askPuzzles);
                h.genericHttp = ho["genericHttp"].as<bool>(h.genericHttp);
                h.direct = ho["direct"].as<bool>(h.direct);
                h.publishLinks = ho["publishLinks"].as<bool>(h.publishLinks);
                h.fromPeers = ho["fromPeers"].as<bool>(h.fromPeers);
                h.findOnEd3k = ho["findOnEd3k"].as<bool>(h.findOnEd3k);
                h.checkSearchLinks = ho["checkSearchLinks"].as<bool>(h.checkSearchLinks);
                h.extract = ho["extract"].as<bool>(h.extract);
                h.shareFiles = ho["shareFiles"].as<bool>(h.shareFiles);
                h.deleteArchives = ho["deleteArchives"].as<bool>(h.deleteArchives);
                h.keepWritesAtStop = ho["keepWritesAtStop"].as<bool>(h.keepWritesAtStop);
                h.clipboard = ho["clipboard"].as<bool>(h.clipboard);
                h.linkGrabber = ho["linkGrabber"].as<bool>(h.linkGrabber);
                h.grabAll = ho["grabAll"].as<bool>(h.grabAll);
                h.addDir = QString::fromStdString(ho["addDir"].as<std::string>(h.addDir.toStdString())).trimmed();
                h.grabberAddDir = QString::fromStdString(ho["grabberAddDir"].as<std::string>(h.grabberAddDir.toStdString())).trimmed();
                h.checkMaxParallel = std::clamp(ho["checkMaxParallel"].as<int>(h.checkMaxParallel), 1, 256);
                h.checkMaxPerHost = std::clamp(ho["checkMaxPerHost"].as<int>(h.checkMaxPerHost), 1, 64);
                h.recheckHours = std::clamp(ho["recheckHours"].as<int>(h.recheckHours), 0, 8760);
                h.reportRecheckHours = std::clamp(ho["reportRecheckHours"].as<int>(h.reportRecheckHours), 0, 8760);
                h.accountCheckHours = std::clamp(ho["accountCheckHours"].as<int>(h.accountCheckHours), 0, 8760);
                h.maxItems = std::clamp(ho["maxItems"].as<int>(h.maxItems), 1000, 1000000);
                h.maxSharedLinkFiles = std::clamp(ho["maxSharedLinkFiles"].as<int>(h.maxSharedLinkFiles), 1000, 1000000);
                h.writeBacklogMB = std::clamp(ho["writeBacklogMB"].as<int>(h.writeBacklogMB), 0, 4096);
                h.hashSaveDelay = std::clamp(ho["hashSaveDelay"].as<int>(h.hashSaveDelay), 0, 86400);
                h.sharedPluginDir = QString::fromStdString(ho["sharedPluginDir"].as<std::string>(h.sharedPluginDir.toStdString())).trimmed();
                h.autoUpdate = ho["autoUpdate"].as<bool>(h.autoUpdate);
                h.autoUpdateHours = std::clamp(ho["autoUpdateHours"].as<int>(h.autoUpdateHours), 1, 8760);
                const auto readAccounts = [&](const char* name, bool needUser) {
                    QList<Ed3kHosterAccount> list;
                    if (auto acc = ho[name]; acc && acc.IsSequence()) {
                        for (const auto& a : acc) {
                            Ed3kHosterAccount entry{QString::fromStdString(a["host"].as<std::string>("")).trimmed().toLower(),
                                                    QString::fromStdString(a["user"].as<std::string>("")), {}};
                            if (a["passwordEncrypted"] && !m_data->notifyEmailEncKey.isEmpty())
                                entry.password = aesDecryptFromBase64(
                                    QString::fromStdString(a["passwordEncrypted"].as<std::string>("")), m_data->notifyEmailEncKey);
                            if (a["sessionEncrypted"] && !m_data->notifyEmailEncKey.isEmpty())
                                entry.session = aesDecryptFromBase64(
                                    QString::fromStdString(a["sessionEncrypted"].as<std::string>("")), m_data->notifyEmailEncKey)
                                                    .toUtf8();
                            if (a["uploadKeyEncrypted"] && !m_data->notifyEmailEncKey.isEmpty())
                                entry.uploadKey = aesDecryptFromBase64(
                                    QString::fromStdString(a["uploadKeyEncrypted"].as<std::string>("")), m_data->notifyEmailEncKey);
                            entry.hasUploadKey = !entry.uploadKey.isEmpty();
                            entry.chunkedUpload = a["chunkedUpload"].as<bool>(false);
                            if (auto px = a["proxy"]; px && px.IsMap()) {
                                entry.proxy = px["on"].as<bool>(entry.proxy);
                                entry.proxyShare = std::clamp(px["share"].as<int>(entry.proxyShare), 0, 100);
                                entry.proxyReserve = px["reserve"].as<quint64>(entry.proxyReserve);
                                entry.proxyFallbackCap = px["fallbackCap"].as<quint64>(entry.proxyFallbackCap);
                            }
                            if (!entry.host.isEmpty() && (!needUser || !entry.user.isEmpty()))
                                list.append(entry);
                        }
                    }
                    return list;
                };
                h.accounts = readAccounts("accounts", true);
                h.solversEnabled = ho["solversEnabled"].as<bool>(h.solversEnabled);
                h.localOcr = ho["localOcr"].as<bool>(h.localOcr);
                h.solvers = readAccounts("solvers", false);
                h.debridEnabled = ho["debridEnabled"].as<bool>(h.debridEnabled);
                h.debrid = readAccounts("debrid", false);
                if (auto px = ho["proxy"]; px && px.IsMap()) {
                    h.proxyCache = px["cache"].as<quint64>(h.proxyCache);
                    h.proxyCacheSeed = px["seed"].as<bool>(h.proxyCacheSeed);
                    h.proxyFloor = std::max(px["floor"].as<quint64>(h.proxyFloor), Ed3kHosterPrefs::kProxyPriceMin);
                    h.proxyMaxSize = px["maxSize"].as<quint64>(h.proxyMaxSize);
                    h.proxyPartialDays = std::clamp(px["partialDays"].as<int>(h.proxyPartialDays), 0, 3650);
                    h.proxyCacheDir = QString::fromStdString(px["cacheDir"].as<std::string>(h.proxyCacheDir.toStdString())).trimmed();
                    h.proxyDeny = QString::fromStdString(px["deny"].as<std::string>(h.proxyDeny.toStdString())).trimmed();
                }
                if (auto pb = ho["proxyBuy"]; pb && pb.IsMap()) {
                    h.proxyBuy = std::clamp(pb["mode"].as<int>(h.proxyBuy), 0, 2);
                    h.proxyBuyMaxPrice = std::max(pb["maxPrice"].as<quint64>(h.proxyBuyMaxPrice), Ed3kHosterPrefs::kProxyPriceMin);
                    h.proxyBuyRootlessCap = pb["rootlessCap"].as<quint64>(h.proxyBuyRootlessCap);
                    h.proxyBuyDayCap = pb["dayCap"].as<quint64>(h.proxyBuyDayCap);
                    h.proxyBuySamples = pb["samples"].as<bool>(h.proxyBuySamples);
                }
                if (auto up = ho["upload"]; up && up.IsMap())
                    readHosterUpload(up, h.upload);
            }
        }

        // Sonarr/Radarr bridge
        if (auto arr = root["arr"]) {
            m_data->arrApiEnabled = arr["apiEnabled"].as<bool>(m_data->arrApiEnabled);
            m_data->arrWantedPollMinutes = std::clamp(
                arr["wantedPollMinutes"].as<int>(m_data->arrWantedPollMinutes), 0, 1440);
            m_data->arrSearchWaitSeconds = std::clamp(
                arr["searchWaitSeconds"].as<int>(m_data->arrSearchWaitSeconds), 5, 90);
            if (const auto list = arr["instances"]; list && list.IsSequence()) {
                QCborArray entries;
                for (const auto& node : list) {
                    if (!node.IsMap())
                        continue;
                    QString key;
                    if (node["apiKeyEnc"] && !m_data->notifyEmailEncKey.isEmpty())
                        key = aesDecryptFromBase64(QString::fromStdString(node["apiKeyEnc"].as<std::string>("")),
                                                   m_data->notifyEmailEncKey);
                    else if (node["apiKey"])   // hand-edited; encrypted on the next save
                        key = QString::fromStdString(node["apiKey"].as<std::string>(""));
                    entries.append(QCborMap{
                        {QStringLiteral("name"), QString::fromStdString(node["name"].as<std::string>(""))},
                        {QStringLiteral("kind"), QString::fromStdString(node["kind"].as<std::string>("sonarr"))},
                        {QStringLiteral("url"), QString::fromStdString(node["url"].as<std::string>(""))},
                        {QStringLiteral("apiKey"), key},
                        {QStringLiteral("enabled"), node["enabled"].as<bool>(true)}});
                }
                m_data->arrInstances = arrInstancesFromCbor(entries);
            }
        }
        if (auto gt = root["gluetun"]) {
            m_data->gluetunEnabled = gt["enabled"].as<bool>(m_data->gluetunEnabled);
            m_data->gluetunUrl = QString::fromStdString(gt["url"].as<std::string>(m_data->gluetunUrl.toStdString())).trimmed();
            if (gt["apiKeyEnc"] && !m_data->notifyEmailEncKey.isEmpty())
                m_data->gluetunApiKey = aesDecryptFromBase64(
                    QString::fromStdString(gt["apiKeyEnc"].as<std::string>("")), m_data->notifyEmailEncKey);
            else if (gt["apiKey"])
                m_data->gluetunApiKey = QString::fromStdString(gt["apiKey"].as<std::string>(""));
            m_data->gluetunPortTarget =
                QString::fromStdString(gt["portTarget"].as<std::string>("ed2k")) == QLatin1StringView("bt")
                    ? QStringLiteral("bt") : QStringLiteral("ed2k");
        }

        if (auto ix = root["indexers"]) {
            m_data->indexerResultLimit = std::clamp(
                ix["resultLimit"].as<int>(m_data->indexerResultLimit), 10, 1000);
            m_data->indexerMaxPages = std::clamp(
                ix["maxPages"].as<int>(m_data->indexerMaxPages), 1, 20);
            m_data->indexerTimeoutSeconds = std::clamp(
                ix["timeoutSeconds"].as<int>(m_data->indexerTimeoutSeconds), 5, 300);
            m_data->indexerCapsRefreshDays = std::clamp(
                ix["capsRefreshDays"].as<int>(m_data->indexerCapsRefreshDays), 1, 365);
            m_data->indexerEnhanceFeed = ix["enhanceFeed"].as<bool>(m_data->indexerEnhanceFeed);
            m_data->indexerFeedFileLinks = ix["feedFileLinks"].as<bool>(m_data->indexerFeedFileLinks);

            if (const auto accounts = ix["accounts"]; accounts && accounts.IsSequence()) {
                QList<IndexerConfig> list;

                for (const auto& node : accounts) {
                    if (!node.IsMap())
                        continue;

                    IndexerConfig entry;
                    entry.name = QString::fromStdString(node["name"].as<std::string>("")).trimmed();
                    entry.url = QString::fromStdString(node["url"].as<std::string>("")).trimmed();
                    if (entry.name.isEmpty() || entry.url.isEmpty())
                        continue;

                    entry.kind = indexerKindFromString(
                        QString::fromStdString(node["kind"].as<std::string>("newznab")));
                    entry.enabled = node["enabled"].as<bool>(true);
                    entry.timeoutMs = node["timeoutMs"].as<int>(
                        m_data->indexerTimeoutSeconds * 1000);
                    if (entry.timeoutMs <= 0 || entry.timeoutMs > 300 * 1000)
                        entry.timeoutMs = m_data->indexerTimeoutSeconds * 1000;

                    if (node["apiKeyEnc"]) {
                        const auto enc =
                            QString::fromStdString(node["apiKeyEnc"].as<std::string>(""));
                        if (m_data->notifyEmailEncKey.isEmpty()) {
                            // The blob is here and the key is not. Say so: the
                            // indexer would otherwise just answer "Incorrect
                            // user credentials" and nothing would point at the
                            // config file.
                            logWarning(QStringLiteral(
                                "Indexers: %1 has a stored API key but no encryption key "
                                "in preferences.yml — re-enter the key")
                                           .arg(entry.displayName()));
                        } else {
                            entry.apiKey = aesDecryptFromBase64(enc, m_data->notifyEmailEncKey);
                            if (entry.apiKey.isEmpty() && !enc.isEmpty()) {
                                logWarning(QStringLiteral(
                                    "Indexers: could not decrypt the stored API key for %1 "
                                    "— re-enter it")
                                               .arg(entry.displayName()));
                            }
                        }
                    } else if (node["apiKey"]) {
                        // Plaintext escape hatch for first setup and hand-editing;
                        // rewritten as apiKeyEnc on the next save.
                        entry.apiKey =
                            QString::fromStdString(node["apiKey"].as<std::string>(""));
                    }

                    list.append(entry);
                    if (list.size() >= kMaxIndexers)
                        break;
                }

                m_data->indexers = sanitizeIndexers(list);
            }

            if (const auto feeds = ix["feeds"]; feeds && feeds.IsSequence()) {
                QList<IndexerFeed> list;

                for (const auto& node : feeds) {
                    if (!node.IsMap())
                        continue;

                    IndexerFeed entry;
                    entry.name = QString::fromStdString(node["name"].as<std::string>("")).trimmed();
                    if (entry.name.isEmpty())
                        continue;

                    entry.kind = indexerFeedKindFromString(
                        QString::fromStdString(node["kind"].as<std::string>("search")));
                    entry.enabled = node["enabled"].as<bool>(true);
                    entry.query = QString::fromStdString(node["query"].as<std::string>(""));
                    entry.accept = QString::fromStdString(node["accept"].as<std::string>(""));
                    entry.reject = QString::fromStdString(node["reject"].as<std::string>(""));
                    entry.minSize = node["minSize"].as<qint64>(0);
                    entry.maxSize = node["maxSize"].as<qint64>(0);
                    entry.maxAgeDays = node["maxAgeDays"].as<int>(0);
                    entry.intervalMinutes = node["intervalMinutes"].as<int>(30);
                    entry.grabExisting = node["grabExisting"].as<bool>(false);
                    entry.listOnly = node["listOnly"].as<bool>(false);
                    entry.historyLimit = node["historyLimit"].as<int>(IndexerFeed::kDefaultHistory);
                    entry.network = indexerFeedNetworkFromString(
                        QString::fromStdString(node["network"].as<std::string>("auto")));
                    // Not clamped against categoryCount() here: that would make
                    // a feed's destination depend on the order this function
                    // reads its blocks in. SetCategories is what keeps it right.
                    entry.downloadCategory = node["downloadCategory"].as<int>(0);

                    if (const auto cats = node["categories"]; cats && cats.IsSequence()) {
                        for (const auto& cat : cats)
                            entry.categories.append(cat.as<int>(0));
                    }
                    if (const auto names = node["indexers"]; names && names.IsSequence()) {
                        for (const auto& name : names) {
                            entry.indexers.append(
                                QString::fromStdString(name.as<std::string>("")));
                        }
                    }

                    if (node["urlEnc"]) {
                        // A feed URL is a credential: newznab's RSS endpoint
                        // takes the key as a query parameter, so the whole
                        // string is as sensitive as an apiKey and is stored the
                        // same way.
                        const auto enc = QString::fromStdString(node["urlEnc"].as<std::string>(""));
                        if (m_data->notifyEmailEncKey.isEmpty()) {
                            logWarning(QStringLiteral(
                                "Feeds: %1 has a stored URL but no encryption key in "
                                "preferences.yml — re-enter it")
                                           .arg(entry.name));
                        } else {
                            entry.url = aesDecryptFromBase64(enc, m_data->notifyEmailEncKey);
                            if (entry.url.isEmpty() && !enc.isEmpty()) {
                                logWarning(QStringLiteral(
                                    "Feeds: could not decrypt the stored URL for %1 "
                                    "— re-enter it")
                                               .arg(entry.name));
                            }
                        }
                    } else if (node["url"]) {
                        // Plaintext escape hatch, rewritten as urlEnc on save.
                        entry.url = QString::fromStdString(node["url"].as<std::string>(""));
                    }

                    list.append(entry);
                    if (list.size() >= kMaxFeeds)
                        break;
                }

                m_data->indexerFeeds = sanitizeFeeds(list);
            }
        }

        // UI State is now in its own uistate.yml (managed by UiState class)

    } catch (const YAML::Exception& ex) {
        logWarning(QStringLiteral("Failed to parse preferences YAML: %1 — using defaults")
                       .arg(QString::fromStdString(ex.what())));
        if (!fromBackup)
            keepBroken();
        useDefaults();
        return false;
    }

    // Generate user hash if missing/invalid
    const bool hashGenerated = isnulmd4(m_data->userHash.data());
    if (hashGenerated)
        m_data->userHash = newUserHash();

    // Resolve port=0 → random. A stored UDP port of 0 is the user's "disable UDP"
    // and stays; only a missing key gets a port (MFC Preferences.cpp:1957-1959).
    if (m_data->port == 0) {
        m_data->port = randomTCPPort();
        m_autoPicked << QStringLiteral("port");
    }
    if (m_data->udpPort == 0 && !m_data->udpPortFromFile) {
        m_data->udpPort = randomUDPPort();
        m_autoPicked << QStringLiteral("udpPort");
    }
    // ed3k: 0 = not picked yet, picked once and saved. The eD2K TCP port number (§14.1),
    // sharing the eD2K UDP socket when that has the same number; else random, never the
    // eD2K UDP or BT port
    const bool ed3kPortPicked = m_data->ed3kUdpPort == 0;
    if (ed3kPortPicked) {
        const uint16 tcp = m_data->port;
        const uint16 ed2kUdp = m_data->udpPort;
        const uint16 btPort = m_data->btListenPort;
        if (tcp != btPort && (ed2kUdp == tcp || udpPortFree(tcp)))
            m_data->ed3kUdpPort = tcp;
        else
            m_data->ed3kUdpPort = randomPort([ed2kUdp, btPort](uint16 p) {
                return p != ed2kUdp && p != btPort && udpPortFree(p);
            });
    }
    // the website server's port is part of every site's origin: picked once, kept (name.md §6.2)
    const bool ed3kSitePortPicked = m_data->ed3kSitePort == 0;
    if (ed3kSitePortPicked) {
        const uint16 tcp = m_data->port;
        const uint16 web = m_data->webServerPort;
        m_data->ed3kSitePort = randomPort([tcp, web](uint16 p) { return p != tcp && p != web && tcpPortFree(p); });
    }
    // the media server's port: a web player's setting names it, so picked once and kept too
    const bool ed3kMediaPortPicked = m_data->ed3kMedia.port == 0;
    if (ed3kMediaPortPicked) {
        const uint16 tcp = m_data->port;
        const uint16 web = m_data->webServerPort;
        const uint16 site = m_data->ed3kSitePort;
        m_data->ed3kMedia.port = randomPort([tcp, web, site](uint16 p) { return p != tcp && p != web && p != site && tcpPortFree(p); });
    }

    validate();
    resolveDefaultDirectories();

    const bool i2pRouterPortPicked = resolveI2pRouterPort();
    if (ed3kPortPicked)
        m_autoPicked << QStringLiteral("ed3kUdpPort");
    if (ed3kSitePortPicked)
        m_autoPicked << QStringLiteral("ed3kSitePort");
    if (ed3kMediaPortPicked)
        m_autoPicked << QStringLiteral("ed3kMediaPort");
    if (i2pRouterPortPicked)
        m_autoPicked << QStringLiteral("btI2pRouterPort");

    if ((ed3kPortPicked || ed3kSitePortPicked || ed3kMediaPortPicked || i2pRouterPortPicked) && !hashGenerated && !saveImpl(m_filePath))
        logWarning(QStringLiteral("ed3k UDP port could not be saved to %1").arg(m_filePath));

    // Persist now: otherwise the file keeps the empty hash until some later save
    if (hashGenerated && !saveImpl(m_filePath))
        logWarning(QStringLiteral("New user hash could not be saved to %1").arg(m_filePath));

    // Generate REST API key if missing (existing installs with empty key)
    if (m_data->webServerApiKey.isEmpty()) {
        m_data->webServerApiKey = generateApiKey();
        m_autoPicked << QStringLiteral("webServerApiKey");
        saveImpl(m_filePath);
    }

    // One-time migrations keyed by startVersion.  Persist immediately: without the save
    // the counter never reaches disk and every migration re-runs on the next start.
    if (m_data->startVersion < kCurrentPrefsVersion) {
        if (m_data->startVersion < 1)
            resolveDefaultVideoPlayer();

        // v2: the shipped default used to be 100, which is also the level given to a list
        // entry with no level column.  Since the test is `level < filterLevel`, that made
        // the filter a no-op for most lists.  Only the old default is rewritten, so a
        // level deliberately set to anything else is left alone; a user who genuinely
        // chose 100 is bumped once, which nothing in the config lets us distinguish.
        if (m_data->startVersion < 2 && m_data->ipFilterLevel == 100)
            m_data->ipFilterLevel = 127;

        // v3: BT is on by default now; nobody could have chosen off before
        if (m_data->startVersion < 3)
            m_data->btEnabled = true;

        // v4: incoming subfolders shared — no longer a setting, always on (#163)

        // v5: MFC default nick (copied over from an MFC install) becomes ours
        if (m_data->startVersion < 5 && isMfcDefaultNick(m_data->nick))
            m_data->nick = defaultNick();

        // v6: an NZB search file row downloads that file only; the old default was off
        if (m_data->startVersion < 6)
            m_data->usenetMetaSelectedFileOnly = true;

        // v7: hoster streams default 2 -> 8; only the old default is rewritten
        if (m_data->startVersion < 7 && m_data->ed3kHoster.maxStreams == 2)
            m_data->ed3kHoster.maxStreams = 8;

        // v8: ed3k LAN peers unlimited by default; the old default was off
        if (m_data->startVersion < 8)
            m_data->ed3kLanUnlimited = true;

        // v9: the public ledger; a ledger or endpoint of the user's stays
        if (m_data->startVersion < 9) {
            Ed3kCreditPrefs& c = m_data->ed3kCredit;
            if (c.chainId == 0 && c.contract.isEmpty()) {
                c.chainId = Ed3kCreditPrefs::kPublicChainId;
                c.contract = Ed3kCreditPrefs::kPublicContract;
            }
            if (c.isPublicLedger() && m_data->ed3kCreditRpc.isEmpty())
                m_data->ed3kCreditRpc = {Ed3kCreditPrefs::kPublicRpc};
        }

        m_data->startVersion = kCurrentPrefsVersion;
        saveImpl(m_filePath);
    }

    if (m_peekOnly)
        return true;
    if (fromBackup) {
        // the damaged file goes, the backup stays as it is
        if (!saveImpl(m_filePath))
            logWarning(QStringLiteral("Restored preferences could not be saved to %1").arg(m_filePath));
    } else {
        // this file loaded: the next damaged one falls back to it. Synced, off the main
        // thread (QSaveFile on the writer); only when it changed
        const bool same = [&] {
            QFile bak(backupPath);   // closed before the writer replaces it (Windows)
            return bak.open(QIODevice::ReadOnly) && bak.readAll() == raw;
        }();
        if (!same)
            BackgroundFileWriter::instance().write(backupPath, std::move(raw), savePrivate);
    }
    // files from before (0644 / inherited ACL) or copied in
    keepPrivate(m_filePath);
    keepPrivate(backupPath);
    return true;
}

// ---------------------------------------------------------------------------
// YAML persistence — save
// ---------------------------------------------------------------------------

QString Preferences::filePath() const
{
    QReadLocker lock(&m_lock);
    return m_filePath;
}

bool Preferences::peek(const QString& filePath)
{
    m_peekOnly = true;
    m_autoPicked.clear();
    return load(filePath);
}

bool Preferences::save() const
{
    QReadLocker lock(&m_lock);
    if (m_filePath.isEmpty())
        return false;
    return saveImpl(m_filePath);
}

void Preferences::saveInBackground() const
{
    QReadLocker lock(&m_lock);
    if (m_filePath.isEmpty() || m_peekOnly)
        return;
    // Encoded here, synced + renamed on the writer: fdatasync on a busy ext4 held the
    // main thread for seconds (#169). Newest queued copy wins.
    BackgroundFileWriter::instance().write(m_filePath, encode(m_filePath), savePrivate);
}

bool Preferences::saveTo(const QString& filePath) const
{
    QReadLocker lock(&m_lock);
    return saveImpl(filePath);
}

// ---------------------------------------------------------------------------
// Factory methods
// ---------------------------------------------------------------------------

ObfuscationConfig Preferences::obfuscationConfig() const
{
    QReadLocker lock(&m_lock);
    ObfuscationConfig cfg;
    cfg.cryptLayerEnabled = m_data->cryptLayerSupported;
    cfg.cryptLayerRequired = m_data->cryptLayerRequired;
    cfg.cryptLayerRequiredStrict = m_data->cryptLayerRequiredStrict;
    cfg.userHash = m_data->userHash;
    cfg.cryptTCPPaddingLength = m_data->cryptTCPPaddingLength;
    return cfg;
}

ProxySettings Preferences::proxySettings() const
{
    QReadLocker lock(&m_lock);
    ProxySettings ps;
    ps.useProxy = (m_data->proxyType != 0);
    ps.type = m_data->proxyType;
    ps.host = m_data->proxyHost;
    ps.port = m_data->proxyPort;
    ps.enablePassword = m_data->proxyEnablePassword;
    ps.user = m_data->proxyUser;
    ps.password = m_data->proxyPassword;
    return ps;
}

ProxySettings Preferences::usenetProxySettings() const
{
    ProxySettings ps = proxySettings();
    if (!usenetUseProxy())
        ps.useProxy = false;
    return ps;
}

// ---------------------------------------------------------------------------
// Static utilities
// ---------------------------------------------------------------------------

uint16 Preferences::randomPort(const std::function<bool(uint16)>& isFree, uint16 lo, uint16 hi)
{
    // MFC Preferences.cpp:2756-2797 retries until nothing listens on the port.
    if (lo > hi)
        std::swap(lo, hi);
    std::uniform_int_distribution<int> dist(lo, hi);
    uint16 port = 0;
    for (int tries = 0; tries < 50; ++tries) {
        port = static_cast<uint16>(dist(randomEngine()));
        if (!isFree || isFree(port))
            break;
    }
    return port;
}

uint16 Preferences::randomTCPPort()
{
    return randomPort(&Preferences::tcpPortFree);
}

uint16 Preferences::randomUDPPort()
{
    return randomPort(&Preferences::udpPortFree);
}

bool Preferences::tcpPortFree(uint16 port)
{
    QTcpServer probe;
    return !ipv4WildcardHeld(port, QAbstractSocket::TcpSocket)
        && probe.listen(QHostAddress::Any, port);
}

bool Preferences::udpPortFree(uint16 port)
{
    QUdpSocket probe;
    return !ipv4WildcardHeld(port, QAbstractSocket::UdpSocket)
        && probe.bind(QHostAddress::Any, port);
}

namespace {
Preferences::UserHashSource& userHashSource()
{
    static Preferences::UserHashSource source;
    return source;
}
} // namespace

void Preferences::setUserHashSource(UserHashSource source)
{
    userHashSource() = std::move(source);
}

std::optional<std::array<uint8, 16>> Preferences::derivedUserHash()
{
    const auto& source = userHashSource();
    return source ? source() : std::nullopt;
}

namespace {
bool s_deferUserHash = false;
} // namespace

void Preferences::setDeferUserHash(bool defer)
{
    s_deferUserHash = defer;
}

uint16 Preferences::randomSharedPort()
{
    return randomPort([](uint16 p) { return p != kDefaultBtListenPort && tcpPortFree(p) && udpPortFree(p); });
}

std::array<uint8, 16> Preferences::newUserHash()
{
    if (const auto& source = userHashSource()) {
        if (const auto hash = source()) {
            logInfo(QStringLiteral("User hash %1 derived from the ed3k node ID")
                        .arg(encodeBase16(std::span<const uint8>(hash->data(), hash->size()))));
            return *hash;
        }
    }
    return generateUserHash();
}

void Preferences::newIdentity()
{
    // null: the core's load mints it (hashGenerated)
    if (!s_deferUserHash)
        m_data->userHash = newUserHash();
    if (m_data->port == 0)
        m_data->port = randomSharedPort();
    if (m_data->udpPort == 0)
        m_data->udpPort = m_data->port;
    if (m_data->ed3kUdpPort == 0)
        m_data->ed3kUdpPort = m_data->port;
}

std::array<uint8, 16> Preferences::generateUserHash()
{
    // The hash is public; drawn from the system generator so it says nothing about
    // any other value generated here.
    std::array<uint8, 16> hash{};
    std::array<quint32, 4> words{};
    QRandomGenerator::system()->fillRange(words.data(), words.size());
    std::memcpy(hash.data(), words.data(), hash.size());

    // eMule markers — MFC Preferences.cpp:CreateUserHash()
    // Byte[5]:  14 (0x0E) — eMule client marker
    // Byte[14]: 111 (0x6F) — eMule magic value
    // Servers check these exact values to verify the client is eMule.
    // Using any other value (e.g. 0x8E) triggers anti-leecher bans.
    hash[5] = 14;
    hash[14] = 111;
    logInfo(QStringLiteral("Generated new user hash %1")
                .arg(encodeBase16(std::span<const uint8>(hash.data(), 16))));
    return hash;
}

QString Preferences::generateApiKey()
{
    std::array<quint32, 4> words{};
    QRandomGenerator::system()->fillRange(words.data(), words.size());
    const QByteArray bytes(reinterpret_cast<const char*>(words.data()), 16);
    return QString::fromLatin1(bytes.toHex());
}

// ---------------------------------------------------------------------------
// Private: YAML emitter
// ---------------------------------------------------------------------------

bool Preferences::saveImpl(const QString& filePath) const
{
    if (m_peekOnly)
        return true;   // peek(): the file stays as the user left it
    // older background copy queued: must not land after this one
    BackgroundFileWriter::instance().discard(filePath);

    const QByteArray bytes = encode(filePath);
    AtomicFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        logError(QStringLiteral("Failed to open preferences file for writing: %1").arg(filePath));
        return false;
    }

    file.write(bytes);

    if (!file.commit()) {
        logError(QStringLiteral("Failed to commit preferences file: %1").arg(filePath));
        return false;
    }
    keepPrivate(filePath);
    return true;
}

QByteArray Preferences::encode(const QString& filePath) const
{
    const QString portable = portableRoot(filePath);
    YAML::Emitter out;
    out << YAML::Comment("eMule Qt Preferences");
    out << YAML::Newline;
    out << YAML::BeginMap;

    // General
    out << YAML::Key << "general" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "nick" << YAML::Value << m_data->nick.toStdString();
    out << YAML::Key << "userHash" << YAML::Value
        << encodeBase16(std::span<const uint8>(m_data->userHash.data(), 16)).toStdString();
    out << YAML::Key << "autoConnect" << YAML::Value << m_data->autoConnect;
    out << YAML::Key << "reconnect" << YAML::Value << m_data->reconnect;
    out << YAML::Key << "filterLANIPs" << YAML::Value << m_data->filterLANIPs;
    out << YAML::Key << "skipFirewalledChecksInLanMode" << YAML::Value << m_data->skipFirewalledChecksInLanMode;
    out << YAML::Key << "promptOnExit" << YAML::Value << m_data->promptOnExit;
    out << YAML::Key << "startMinimized" << YAML::Value << m_data->startMinimized;
    out << YAML::Key << "showSplashScreen" << YAML::Value << m_data->showSplashScreen;
    if (!m_data->language.isEmpty())
        out << YAML::Key << "language" << YAML::Value << m_data->language.toStdString();
    out << YAML::Key << "enableOnlineSignature" << YAML::Value << m_data->enableOnlineSignature;
    out << YAML::Key << "enableMiniMule" << YAML::Value << m_data->enableMiniMule;
    out << YAML::Key << "preventStandby" << YAML::Value << m_data->preventStandby;
    out << YAML::Key << "startWithOS" << YAML::Value << m_data->startWithOS;
    out << YAML::Key << "startVersion" << YAML::Value << m_data->startVersion;
    out << YAML::Key << "versionCheckEnabled" << YAML::Value << m_data->versionCheckEnabled;
    out << YAML::Key << "versionCheckDays" << YAML::Value << m_data->versionCheckDays;
    out << YAML::Key << "newerPeersNotice" << YAML::Value << m_data->newerPeersNotice;
    out << YAML::Key << "bringToFrontOnLinkClick" << YAML::Value << m_data->bringToFrontOnLinkClick;
    if (!m_data->appToken.isEmpty())
        out << YAML::Key << "appToken" << YAML::Value << m_data->appToken.toStdString();
    out << YAML::EndMap;

    // Server connection
    out << YAML::Key << "serverConnection" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "safeServerConnect" << YAML::Value << m_data->safeServerConnect;
    out << YAML::Key << "natTraversal" << YAML::Value << m_data->natTraversal;
    out << YAML::Key << "natDialUnlistedServers" << YAML::Value << m_data->natDialUnlistedServers;
    out << YAML::Key << "autoConnectStaticOnly" << YAML::Value << m_data->autoConnectStaticOnly;
    out << YAML::Key << "useServerPriorities" << YAML::Value << m_data->useServerPriorities;
    out << YAML::Key << "addServersFromServer" << YAML::Value << m_data->addServersFromServer;
    out << YAML::Key << "useUserSortedServerList" << YAML::Value << m_data->useUserSortedServerList;
    out << YAML::Key << "offerBatchSecs" << YAML::Value << m_data->serverOfferBatchSecs;
    out << YAML::Key << "serverKeepAliveTimeout" << YAML::Value << m_data->serverKeepAliveTimeout;
    out << YAML::Key << "addServersFromClients" << YAML::Value << m_data->addServersFromClients;
    out << YAML::Key << "filterServerByIP" << YAML::Value << m_data->filterServerByIP;
    out << YAML::Key << "deadServerRetries" << YAML::Value << m_data->deadServerRetries;
    out << YAML::Key << "removeDeadServers" << YAML::Value << m_data->removeDeadServers;
    out << YAML::Key << "deadServerBlockDays" << YAML::Value << m_data->deadServerBlockDays;
    out << YAML::Key << "globalSearchCatalogueServers" << YAML::Value << m_data->globalSearchCatalogueServers;
    out << YAML::Key << "globalSearchMaxFiles" << YAML::Value << m_data->globalSearchMaxFiles;
    out << YAML::Key << "autoUpdateServerList" << YAML::Value << m_data->autoUpdateServerList;
    // defaults stay unsaved so unedited profiles get the next version's list
    if (m_data->serverListURLs != defaultServerListURLs()) {
        out << YAML::Key << "serverListURLs" << YAML::Value << YAML::BeginSeq;
        for (const QString& u : m_data->serverListURLs)
            out << u.toStdString();
        out << YAML::EndSeq;
    }
    out << YAML::Key << "smartLowIdCheck" << YAML::Value << m_data->smartLowIdCheck;
    out << YAML::Key << "reachabilityWatch" << YAML::Value << m_data->reachabilityWatch;
    out << YAML::Key << "lastHighIdAt" << YAML::Value << m_data->lastHighIdAt;
    out << YAML::Key << "manualServerHighPriority" << YAML::Value << m_data->manualServerHighPriority;
    out << YAML::EndMap;

    // Network
    out << YAML::Key << "network" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "port" << YAML::Value << static_cast<int>(m_data->port);
    out << YAML::Key << "udpPort" << YAML::Value << static_cast<int>(m_data->udpPort);
    out << YAML::Key << "randomizePortsAtStart" << YAML::Value << m_data->randomizePortsAtStart;
    out << YAML::Key << "randomPortMin" << YAML::Value << static_cast<int>(m_data->randomPortMin);
    out << YAML::Key << "randomPortMax" << YAML::Value << static_cast<int>(m_data->randomPortMax);
    out << YAML::Key << "connectionChecker" << YAML::Value << m_data->connectionChecker;
    out << YAML::Key << "connectionCheckerUrl" << YAML::Value << m_data->connectionCheckerUrl.toStdString();
    out << YAML::Key << "connectionCheckInterval" << YAML::Value << m_data->connectionCheckInterval;
    out << YAML::Key << "serverUDPPort" << YAML::Value << static_cast<int>(m_data->serverUDPPort);
    out << YAML::Key << "maxConnections" << YAML::Value << static_cast<int>(m_data->maxConnections);
    out << YAML::Key << "maxHalfConnections" << YAML::Value << static_cast<int>(m_data->maxHalfConnections);
    out << YAML::Key << "maxServedBuddies" << YAML::Value << static_cast<int>(m_data->maxServedBuddies);
    out << YAML::Key << "buddyPingMinutes" << YAML::Value << static_cast<int>(m_data->buddyPingMinutes);
    out << YAML::Key << "bindAddress" << YAML::Value << m_data->bindAddress.toStdString();
    out << YAML::Key << "publicIPv6Override" << YAML::Value << m_data->publicIPv6Override.toStdString();
    out << YAML::Key << "ipv6PublicPeerConfirmThreshold" << YAML::Value << static_cast<int>(m_data->ipv6PublicPeerConfirmThreshold);
    out << YAML::Key << "ipv6PublicPeerConfirmWindowSecs" << YAML::Value << static_cast<int>(m_data->ipv6PublicPeerConfirmWindowSecs);
    out << YAML::Key << "ipv4PublicServerConfirmThreshold" << YAML::Value << static_cast<int>(m_data->ipv4PublicServerConfirmThreshold);
    out << YAML::Key << "ipv4PublicServerConfirmWindowSecs" << YAML::Value << static_cast<int>(m_data->ipv4PublicServerConfirmWindowSecs);
    out << YAML::Key << "separateIPv6Queue" << YAML::Value << m_data->separateIPv6Queue;
    out << YAML::Key << "ipv6UsePrivacyAddress" << YAML::Value << m_data->ipv6UsePrivacyAddress;
    out << YAML::Key << "ipv6AssumeReachable" << YAML::Value << m_data->ipv6AssumeReachable;
    out << YAML::Key << "serverPreferIPv6" << YAML::Value << m_data->serverPreferIPv6;
    out << YAML::Key << "maxConsPerFive" << YAML::Value << static_cast<int>(m_data->maxConsPerFive);
    out << YAML::Key << "showOverhead" << YAML::Value << m_data->showOverhead;
    out << YAML::Key << "networkED2K" << YAML::Value << m_data->networkED2K;
    out << YAML::Key << "disableEd2k" << YAML::Value << m_data->disableEd2k;
    out << YAML::EndMap;

    // Bandwidth
    out << YAML::Key << "bandwidth" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "maxUpload" << YAML::Value << m_data->maxUpload;
    out << YAML::Key << "maxDownload" << YAML::Value << m_data->maxDownload;
    out << YAML::Key << "altSpeed" << YAML::Value << m_data->altSpeed;
    out << YAML::Key << "altSpeedUp" << YAML::Value << m_data->altSpeedUp;
    out << YAML::Key << "altSpeedDown" << YAML::Value << m_data->altSpeedDown;
    out << YAML::Key << "globalLimitUsenet" << YAML::Value << m_data->globalLimitUsenet;
    out << YAML::Key << "globalLimitBt" << YAML::Value << m_data->globalLimitBt;
    out << YAML::Key << "globalLimitHoster" << YAML::Value << m_data->globalLimitHoster;
    out << YAML::Key << "minUpload" << YAML::Value << m_data->minUpload;
    out << YAML::Key << "maxGraphUploadRate" << YAML::Value << m_data->maxGraphUploadRate;
    out << YAML::Key << "uploadSlotTargetRate" << YAML::Value << m_data->uploadSlotTargetRate;
    out << YAML::Key << "uploadUnderfillSlots" << YAML::Value << m_data->uploadUnderfillSlots;
    out << YAML::Key << "powerShareMode" << YAML::Value << m_data->powerShareMode;
    out << YAML::Key << "powerShareOnSources" << YAML::Value << m_data->powerShareOnSources;
    out << YAML::Key << "powerShareOffSources" << YAML::Value << m_data->powerShareOffSources;
    out << YAML::Key << "powerShareStopCopies" << YAML::Value << m_data->powerShareStopCopies;
    out << YAML::Key << "powerShareKeywords" << YAML::Value << m_data->powerShareKeywords.toStdString();
    out << YAML::Key << "powerShareSlotPercent" << YAML::Value << m_data->powerShareSlotPercent;
    out << YAML::Key << "maxGraphDownloadRate" << YAML::Value << m_data->maxGraphDownloadRate;
    out << YAML::Key << "dynUpEnabled" << YAML::Value << m_data->dynUpEnabled;
    out << YAML::Key << "dynUpPingTolerance" << YAML::Value << m_data->dynUpPingTolerance;
    out << YAML::Key << "dynUpPingToleranceMs" << YAML::Value << m_data->dynUpPingToleranceMs;
    out << YAML::Key << "dynUpUseMillisecondPingTolerance" << YAML::Value << m_data->dynUpUseMillisecondPingTolerance;
    out << YAML::Key << "dynUpGoingUpDivider" << YAML::Value << m_data->dynUpGoingUpDivider;
    out << YAML::Key << "dynUpGoingDownDivider" << YAML::Value << m_data->dynUpGoingDownDivider;
    out << YAML::Key << "dynUpNumberOfPings" << YAML::Value << m_data->dynUpNumberOfPings;
    out << YAML::EndMap;

    // Encryption
    out << YAML::Key << "encryption" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "cryptLayerSupported" << YAML::Value << m_data->cryptLayerSupported;
    out << YAML::Key << "cryptLayerRequested" << YAML::Value << m_data->cryptLayerRequested;
    out << YAML::Key << "cryptLayerRequired" << YAML::Value << m_data->cryptLayerRequired;
    out << YAML::Key << "cryptLayerRequiredStrict" << YAML::Value << m_data->cryptLayerRequiredStrict;
    out << YAML::Key << "natTraversalStrictObfuscation" << YAML::Value << m_data->natTraversalStrictObfuscation;
    out << YAML::Key << "cryptTCPPaddingLength" << YAML::Value << static_cast<int>(m_data->cryptTCPPaddingLength);
    out << YAML::EndMap;

    // Proxy
    out << YAML::Key << "proxy" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "type" << YAML::Value << m_data->proxyType;
    out << YAML::Key << "host" << YAML::Value << m_data->proxyHost.toStdString();
    out << YAML::Key << "port" << YAML::Value << static_cast<int>(m_data->proxyPort);
    out << YAML::Key << "enablePassword" << YAML::Value << m_data->proxyEnablePassword;
    out << YAML::Key << "user" << YAML::Value << m_data->proxyUser.toStdString();
    out << YAML::Key << "password" << YAML::Value << m_data->proxyPassword.toStdString();
    out << YAML::Key << "dohUrl" << YAML::Value << m_data->proxyDohUrl.toStdString();
    out << YAML::Key << "dohUrls" << YAML::Value << YAML::BeginSeq;
    for (const QString& url : m_data->proxyDohUrls)
        out << url.toStdString();
    out << YAML::EndSeq;
    out << YAML::EndMap;

    // Directories
    out << YAML::Key << "directories" << YAML::Value << YAML::BeginMap;
    // portable copy: paths inside its folder relative (#317)
    out << YAML::Key << "incomingDir" << YAML::Value << toPortablePath(m_data->incomingDir, portable).toStdString();
    out << YAML::Key << "tempDirs" << YAML::Value << YAML::BeginSeq;
    for (const auto& dir : m_data->tempDirs)
        out << toPortablePath(dir, portable).toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "configDir" << YAML::Value << toPortablePath(m_data->configDir, portable).toStdString();
    out << YAML::Key << "fileCommentsFilePath" << YAML::Value
        << toPortablePath(m_data->fileCommentsFilePath, portable).toStdString();
    out << YAML::Key << "sharedDirs" << YAML::Value << YAML::BeginSeq;
    for (const auto& dir : m_data->sharedDirs)
        out << toPortablePath(dir, portable).toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "sharedDirsRecursive" << YAML::Value << YAML::BeginSeq;
    for (const auto& dir : m_data->sharedDirsRecursive)
        out << toPortablePath(dir, portable).toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "sharedDirsExcluded" << YAML::Value << YAML::BeginSeq;
    for (const auto& dir : m_data->sharedDirsExcluded)
        out << toPortablePath(dir, portable).toStdString();
    out << YAML::EndSeq;
    out << YAML::EndMap;

    // Download categories. A sequence, not a map: the index *is* the identity —
    // part.met stores it (FT_CATEGORY) — so the order has to survive the round
    // trip. Index 0 is written like any other so the file reads the way the tab
    // bar looks; it is the loader that keeps its path empty.
    out << YAML::Key << "categories" << YAML::Value << YAML::BeginSeq;
    for (const auto& cat : m_data->categories) {
        out << YAML::BeginMap;
        out << YAML::Key << "title" << YAML::Value << cat.title.toStdString();
        if (!cat.incomingPath.isEmpty())
            out << YAML::Key << "incoming" << YAML::Value << toPortablePath(cat.incomingPath, portable).toStdString();
        if (!cat.comment.isEmpty())
            out << YAML::Key << "comment" << YAML::Value << cat.comment.toStdString();
        if (!cat.autocat.isEmpty())
            out << YAML::Key << "autocat" << YAML::Value << cat.autocat.toStdString();
        if (cat.autocatIsRegexp)
            out << YAML::Key << "autocatRegexp" << YAML::Value << cat.autocatIsRegexp;
        if (!cat.regexp.isEmpty())
            out << YAML::Key << "regexp" << YAML::Value << cat.regexp.toStdString();
        out << YAML::Key << "color" << YAML::Value << cat.color;
        out << YAML::Key << "prio" << YAML::Value << static_cast<int>(cat.prio);
        // The view-filter trio is written only when set. Nothing reads it back
        // yet; it is here so those modes can land without a file migration.
        if (cat.filter != 0)
            out << YAML::Key << "filter" << YAML::Value << cat.filter;
        if (cat.filterNeg)
            out << YAML::Key << "filterNeg" << YAML::Value << cat.filterNeg;
        if (cat.care4all)
            out << YAML::Key << "care4all" << YAML::Value << cat.care4all;
        if (cat.downloadInAlphabeticalOrder)
            out << YAML::Key << "alphabetical" << YAML::Value << cat.downloadInAlphabeticalOrder;
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;

    // UPnP
    out << YAML::Key << "upnp" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enableUPnP" << YAML::Value << m_data->enableUPnP;
    out << YAML::Key << "closeUPnPOnExit" << YAML::Value << m_data->closeUPnPOnExit;
    out << YAML::Key << "portMapProtocols" << YAML::Value << m_data->portMapProtocols;
    out << YAML::Key << "portMapLeaseSecs" << YAML::Value << m_data->portMapLeaseSecs;
    out << YAML::Key << "portMapIPv6" << YAML::Value << m_data->portMapIPv6;
    out << YAML::Key << "portMapMethod" << YAML::Value << m_data->portMapMethod;
    out << YAML::Key << "portMapSecret" << YAML::Value << m_data->portMapSecret.toStdString();
    out << YAML::EndMap;

    // Logging
    out << YAML::Key << "logging" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "logToDiskCore" << YAML::Value << m_data->logToDiskCore;
    out << YAML::Key << "logToDiskGui" << YAML::Value << m_data->logToDiskGui;
    out << YAML::Key << "maxLogFileSize" << YAML::Value << m_data->maxLogFileSize;
    out << YAML::Key << "verbose" << YAML::Value << m_data->verbose;
    out << YAML::Key << "logPublicIP" << YAML::Value << m_data->logPublicIP;
    out << YAML::Key << "logFakeCheckShared" << YAML::Value << m_data->logFakeCheckShared;
    out << YAML::Key << "kadVerboseLog" << YAML::Value << m_data->kadVerboseLog;
    out << YAML::Key << "serverVerboseLog" << YAML::Value << m_data->serverVerboseLog;
    out << YAML::Key << "btVerboseLog" << YAML::Value << m_data->btVerboseLog;
    out << YAML::Key << "btPeerConnectLog" << YAML::Value << m_data->btPeerConnectLog;
    out << YAML::Key << "usenetVerboseLog" << YAML::Value << m_data->usenetVerboseLog;
    out << YAML::Key << "sharedFilesVerboseLog" << YAML::Value << m_data->sharedFilesVerboseLog;
    out << YAML::Key << "ussVerboseLog" << YAML::Value << m_data->ussVerboseLog;
    out << YAML::Key << "hosterVerboseLog" << YAML::Value << m_data->hosterVerboseLog;
    out << YAML::Key << "ed3kVerboseLog" << YAML::Value << m_data->ed3kVerboseLog;
    out << YAML::Key << "maxLogLines" << YAML::Value << m_data->maxLogLines;
    out << YAML::Key << "stallSleepGapSecs" << YAML::Value << m_data->stallSleepGapSecs;
    out << YAML::Key << "logSourceExchange" << YAML::Value << m_data->logSourceExchange;
    out << YAML::Key << "logBannedClients" << YAML::Value << m_data->logBannedClients;
    out << YAML::Key << "logRatingDescReceived" << YAML::Value << m_data->logRatingDescReceived;
    out << YAML::Key << "logSecureIdent" << YAML::Value << m_data->logSecureIdent;
    out << YAML::Key << "logFilteredIPs" << YAML::Value << m_data->logFilteredIPs;
    out << YAML::Key << "logFileSaving" << YAML::Value << m_data->logFileSaving;
    out << YAML::Key << "logA4AF" << YAML::Value << m_data->logA4AF;
    out << YAML::Key << "logUlDlEvents" << YAML::Value << m_data->logUlDlEvents;
    out << YAML::Key << "logRawSocketPackets" << YAML::Value << m_data->logRawSocketPackets;
    out << YAML::Key << "logMemoryUsage" << YAML::Value << m_data->logMemoryUsage;
    out << YAML::Key << "logWebServer" << YAML::Value << m_data->logWebServer;
    out << YAML::EndMap;

    // Files
    out << YAML::Key << "files" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "maxSourcesPerFile" << YAML::Value << static_cast<int>(m_data->maxSourcesPerFile);
    out << YAML::Key << "useICH" << YAML::Value << m_data->useICH;
    out << YAML::Key << "checkDiskspace" << YAML::Value << m_data->checkDiskspace;
    out << YAML::Key << "minFreeDiskSpace" << YAML::Value << m_data->minFreeDiskSpace;
    out << YAML::Key << "autoSharedFilesPriority" << YAML::Value << m_data->autoSharedFilesPriority;
    out << YAML::Key << "transferFullChunks" << YAML::Value << m_data->transferFullChunks;
    out << YAML::Key << "previewPrio" << YAML::Value << m_data->previewPrio;
    out << YAML::Key << "downloadSeeking" << YAML::Value << m_data->downloadSeeking;
    out << YAML::Key << "previewSkipsGaps" << YAML::Value << m_data->previewSkipsGaps;
    out << YAML::Key << "startNextPausedFile" << YAML::Value << m_data->startNextPausedFile;
    out << YAML::Key << "startNextPausedFileSameCat" << YAML::Value << m_data->startNextPausedFileSameCat;
    out << YAML::Key << "startNextPausedFileOnlySameCat" << YAML::Value << m_data->startNextPausedFileOnlySameCat;
    out << YAML::Key << "rememberDownloadedFiles" << YAML::Value << m_data->rememberDownloadedFiles;
    out << YAML::Key << "rememberCancelledFiles" << YAML::Value << m_data->rememberCancelledFiles;
    out << YAML::Key << "staleRecordDays" << YAML::Value << m_data->staleRecordDays;
    out << YAML::Key << "upgradeSharedFiles" << YAML::Value << m_data->upgradeSharedFiles;
    out << YAML::Key << "ownVolumeFolders" << YAML::Value << YAML::BeginSeq;
    for (const auto& dir : m_data->ownVolumeFolders)
        out << dir.toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "autoRenameToMajorityName" << YAML::Value << m_data->autoRenameToMajorityName;
    out << YAML::Key << "watchSharedDirs" << YAML::Value << m_data->watchSharedDirs;
    out << YAML::Key << "sharedDirsPollMinutes" << YAML::Value << m_data->sharedDirsPollMinutes;
    out << YAML::Key << "seenFileIndex" << YAML::Value << m_data->seenFileIndex;
    out << YAML::Key << "archivePasswords" << YAML::Value << YAML::BeginSeq;
    for (const auto& pw : m_data->archivePasswords)
        out << pw.toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "skippedShareExtensions" << YAML::Value << YAML::Flow << YAML::BeginSeq;
    for (const auto& ext : m_data->skippedShareExtensions)
        out << ext.toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "skippedShareDefaultsRev" << YAML::Value << 3;
    out << YAML::Key << "archiveRecursiveExtract" << YAML::Value << m_data->archiveRecursiveExtract;
    out << YAML::EndMap;

    // Transfer
    out << YAML::Key << "transfer" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "fileBufferSize" << YAML::Value << m_data->fileBufferSize;
    out << YAML::Key << "fileBufferTimeLimit" << YAML::Value << m_data->fileBufferTimeLimit;
    out << YAML::Key << "autoDownloadPriority" << YAML::Value << m_data->autoDownloadPriority;
    out << YAML::Key << "addNewFilesPaused" << YAML::Value << m_data->addNewFilesPaused;
    out << YAML::Key << "useSaveLoadSources" << YAML::Value << m_data->useSaveLoadSources;
    out << YAML::Key << "rememberUploadQueue" << YAML::Value << m_data->rememberUploadQueue;
    out << YAML::Key << "useCreditSystem" << YAML::Value << m_data->useCreditSystem;
    out << YAML::Key << "banRepeatChunkRequests" << YAML::Value << m_data->banRepeatChunkRequests;
    out << YAML::Key << "a4afSaveCpu" << YAML::Value << m_data->a4afSaveCpu;
    out << YAML::Key << "autoArchivePreviewStart" << YAML::Value << m_data->autoArchivePreviewStart;
    out << YAML::Key << "ed2kHostname" << YAML::Value << m_data->ed2kHostname.toStdString();
    out << YAML::Key << "ed2kLinkAdvertiseIPv6" << YAML::Value << m_data->ed2kLinkAdvertiseIPv6;
    out << YAML::Key << "showExtControls" << YAML::Value << m_data->showExtControls;
    out << YAML::Key << "commitFiles" << YAML::Value << m_data->commitFiles;
    out << YAML::Key << "hashingDiskLoad" << YAML::Value << m_data->hashingDiskLoad;
    out << YAML::Key << "extractMetaData" << YAML::Value << m_data->extractMetaData;
    out << YAML::Key << "queueSize" << YAML::Value << m_data->queueSize;
    out << YAML::Key << "allocFullFile" << YAML::Value << m_data->allocFullFile;
#ifdef Q_OS_WIN
    out << YAML::Key << "sparsePartFiles" << YAML::Value << m_data->sparsePartFiles;
    out << YAML::Key << "resolveShellLinks" << YAML::Value << m_data->resolveShellLinks;
    out << YAML::Key << "multiUserSharing" << YAML::Value << m_data->multiUserSharing;
#endif
    out << YAML::EndMap;

    // Statistics
    out << YAML::Key << "statistics" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "connMaxDownRate" << YAML::Value << m_data->connMaxDownRate;
    out << YAML::Key << "connAvgDownRate" << YAML::Value << m_data->connAvgDownRate;
    out << YAML::Key << "connMaxAvgDownRate" << YAML::Value << m_data->connMaxAvgDownRate;
    out << YAML::Key << "connAvgUpRate" << YAML::Value << m_data->connAvgUpRate;
    out << YAML::Key << "connMaxAvgUpRate" << YAML::Value << m_data->connMaxAvgUpRate;
    out << YAML::Key << "connMaxUpRate" << YAML::Value << m_data->connMaxUpRate;
    out << YAML::Key << "statsAverageMinutes" << YAML::Value << m_data->statsAverageMinutes;
    out << YAML::Key << "graphsUpdateSec" << YAML::Value << m_data->graphsUpdateSec;
    out << YAML::Key << "statsUpdateSec" << YAML::Value << m_data->statsUpdateSec;
    out << YAML::Key << "fillGraphs" << YAML::Value << m_data->fillGraphs;
    out << YAML::Key << "statsConnectionsMax" << YAML::Value << m_data->statsConnectionsMax;
    out << YAML::Key << "statsConnectionsRatio" << YAML::Value << m_data->statsConnectionsRatio;
    out << YAML::Key << "statsSaveInterval" << YAML::Value << m_data->statsSaveInterval;
    out << YAML::Key << "statsLastReset" << YAML::Value << m_data->statsLastReset;

    // Cumulative transfer totals
    out << YAML::Key << "cumTotalUploaded" << YAML::Value << m_data->cumTotalUploaded;
    out << YAML::Key << "cumTotalDownloaded" << YAML::Value << m_data->cumTotalDownloaded;
    out << YAML::Key << "cumTotalUploadedToFriend" << YAML::Value << m_data->cumTotalUploadedToFriend;

    // Cumulative upload sessions
    out << YAML::Key << "cumUpSuccessfulSessions" << YAML::Value << m_data->cumUpSuccessfulSessions;
    out << YAML::Key << "cumUpFailedSessions" << YAML::Value << m_data->cumUpFailedSessions;
    out << YAML::Key << "cumUpAvgTime" << YAML::Value << m_data->cumUpAvgTime;

    // Cumulative download sessions
    out << YAML::Key << "cumDownSuccessfulSessions" << YAML::Value << m_data->cumDownSuccessfulSessions;
    out << YAML::Key << "cumDownFailedSessions" << YAML::Value << m_data->cumDownFailedSessions;
    out << YAML::Key << "cumDownCompletedFiles" << YAML::Value << m_data->cumDownCompletedFiles;
    out << YAML::Key << "cumDownAvgTime" << YAML::Value << m_data->cumDownAvgTime;

    // Cumulative overhead — upload
    out << YAML::Key << "cumUpOverheadTotal" << YAML::Value << m_data->cumUpOverheadTotal;
    out << YAML::Key << "cumUpOverheadTotalPackets" << YAML::Value << m_data->cumUpOverheadTotalPackets;
    out << YAML::Key << "cumUpOverheadFileReq" << YAML::Value << m_data->cumUpOverheadFileReq;
    out << YAML::Key << "cumUpOverheadFileReqPackets" << YAML::Value << m_data->cumUpOverheadFileReqPackets;
    out << YAML::Key << "cumUpOverheadSrcExch" << YAML::Value << m_data->cumUpOverheadSrcExch;
    out << YAML::Key << "cumUpOverheadSrcExchPackets" << YAML::Value << m_data->cumUpOverheadSrcExchPackets;
    out << YAML::Key << "cumUpOverheadServer" << YAML::Value << m_data->cumUpOverheadServer;
    out << YAML::Key << "cumUpOverheadServerPackets" << YAML::Value << m_data->cumUpOverheadServerPackets;
    out << YAML::Key << "cumUpOverheadKad" << YAML::Value << m_data->cumUpOverheadKad;
    out << YAML::Key << "cumUpOverheadKadPackets" << YAML::Value << m_data->cumUpOverheadKadPackets;

    // Cumulative overhead — download
    out << YAML::Key << "cumDownOverheadTotal" << YAML::Value << m_data->cumDownOverheadTotal;
    out << YAML::Key << "cumDownOverheadTotalPackets" << YAML::Value << m_data->cumDownOverheadTotalPackets;
    out << YAML::Key << "cumDownOverheadFileReq" << YAML::Value << m_data->cumDownOverheadFileReq;
    out << YAML::Key << "cumDownOverheadFileReqPackets" << YAML::Value << m_data->cumDownOverheadFileReqPackets;
    out << YAML::Key << "cumDownOverheadSrcExch" << YAML::Value << m_data->cumDownOverheadSrcExch;
    out << YAML::Key << "cumDownOverheadSrcExchPackets" << YAML::Value << m_data->cumDownOverheadSrcExchPackets;
    out << YAML::Key << "cumDownOverheadServer" << YAML::Value << m_data->cumDownOverheadServer;
    out << YAML::Key << "cumDownOverheadServerPackets" << YAML::Value << m_data->cumDownOverheadServerPackets;
    out << YAML::Key << "cumDownOverheadKad" << YAML::Value << m_data->cumDownOverheadKad;
    out << YAML::Key << "cumDownOverheadKadPackets" << YAML::Value << m_data->cumDownOverheadKadPackets;

    // Cumulative connection stats
    out << YAML::Key << "cumConnPeak" << YAML::Value << m_data->cumConnPeak;
    out << YAML::Key << "cumConnMaxLimitReached" << YAML::Value << m_data->cumConnMaxLimitReached;
    out << YAML::Key << "cumConnReconnects" << YAML::Value << m_data->cumConnReconnects;
    out << YAML::Key << "cumConnAvgConnections" << YAML::Value << m_data->cumConnAvgConnections;

    // Cumulative times
    out << YAML::Key << "cumRunTime" << YAML::Value << m_data->cumRunTime;
    out << YAML::Key << "cumTransferTime" << YAML::Value << m_data->cumTransferTime;
    out << YAML::Key << "cumUploadTime" << YAML::Value << m_data->cumUploadTime;
    out << YAML::Key << "cumDownloadTime" << YAML::Value << m_data->cumDownloadTime;
    out << YAML::Key << "cumServerDuration" << YAML::Value << m_data->cumServerDuration;

    // Cumulative quality stats
    out << YAML::Key << "cumCompressionGain" << YAML::Value << m_data->cumCompressionGain;
    out << YAML::Key << "cumCorruptionLoss" << YAML::Value << m_data->cumCorruptionLoss;
    out << YAML::Key << "cumIchPartsSaved" << YAML::Value << m_data->cumIchPartsSaved;

    // Per-client cumulative upload
    out << YAML::Key << "cumUpEmule" << YAML::Value << m_data->cumUpEmule;
    out << YAML::Key << "cumUpEDHybrid" << YAML::Value << m_data->cumUpEDHybrid;
    out << YAML::Key << "cumUpEDonkey" << YAML::Value << m_data->cumUpEDonkey;
    out << YAML::Key << "cumUpAMule" << YAML::Value << m_data->cumUpAMule;
    out << YAML::Key << "cumUpMLdonkey" << YAML::Value << m_data->cumUpMLdonkey;
    out << YAML::Key << "cumUpShareaza" << YAML::Value << m_data->cumUpShareaza;
    out << YAML::Key << "cumUpEMCompat" << YAML::Value << m_data->cumUpEMCompat;
    out << YAML::Key << "cumUpEmuleQt" << YAML::Value << m_data->cumUpEmuleQt;

    // Per-client cumulative download
    out << YAML::Key << "cumDownEmule" << YAML::Value << m_data->cumDownEmule;
    out << YAML::Key << "cumDownEDHybrid" << YAML::Value << m_data->cumDownEDHybrid;
    out << YAML::Key << "cumDownEDonkey" << YAML::Value << m_data->cumDownEDonkey;
    out << YAML::Key << "cumDownAMule" << YAML::Value << m_data->cumDownAMule;
    out << YAML::Key << "cumDownMLdonkey" << YAML::Value << m_data->cumDownMLdonkey;
    out << YAML::Key << "cumDownShareaza" << YAML::Value << m_data->cumDownShareaza;
    out << YAML::Key << "cumDownEMCompat" << YAML::Value << m_data->cumDownEMCompat;
    out << YAML::Key << "cumDownEmuleQt" << YAML::Value << m_data->cumDownEmuleQt;
    out << YAML::Key << "cumDownURL" << YAML::Value << m_data->cumDownURL;

    // Per-port cumulative
    out << YAML::Key << "cumUpPort4662" << YAML::Value << m_data->cumUpPort4662;
    out << YAML::Key << "cumUpPortOther" << YAML::Value << m_data->cumUpPortOther;
    out << YAML::Key << "cumDownPort4662" << YAML::Value << m_data->cumDownPort4662;
    out << YAML::Key << "cumDownPortOther" << YAML::Value << m_data->cumDownPortOther;

    // Per-source cumulative
    out << YAML::Key << "cumUpFromFile" << YAML::Value << m_data->cumUpFromFile;
    out << YAML::Key << "cumUpFromPartfile" << YAML::Value << m_data->cumUpFromPartfile;

    // HTTP Cache / Usenet / indexer cumulative blocks
    out << YAML::Key << "cumHttpCache" << YAML::Value;
    emitStatValue(out, m_data->cumHttpCache);
    out << YAML::Key << "cumUsenet" << YAML::Value;
    emitStatValue(out, m_data->cumUsenet);
    out << YAML::Key << "cumIndexer" << YAML::Value;
    emitStatValue(out, m_data->cumIndexer);
    out << YAML::Key << "cumKad" << YAML::Value;
    emitStatValue(out, m_data->cumKad);
    out << YAML::Key << "cumNatt" << YAML::Value;
    emitStatValue(out, m_data->cumNatt);
    out << YAML::Key << "cumEd2kRoute" << YAML::Value;
    emitStatValue(out, m_data->cumEd2kRoute);
    out << YAML::Key << "cumBt" << YAML::Value;
    emitStatValue(out, m_data->cumBt);
    out << YAML::Key << "cumHoster" << YAML::Value;
    emitStatValue(out, m_data->cumHoster);
    out << YAML::Key << "cumEd3k" << YAML::Value;
    emitStatValue(out, m_data->cumEd3k);

    // Records
    out << YAML::Key << "recMaxWorkingServers" << YAML::Value << m_data->recMaxWorkingServers;
    out << YAML::Key << "recMaxUsersOnline" << YAML::Value << m_data->recMaxUsersOnline;
    out << YAML::Key << "recMaxFilesAvail" << YAML::Value << m_data->recMaxFilesAvail;
    out << YAML::Key << "recMaxSharedFiles" << YAML::Value << m_data->recMaxSharedFiles;
    out << YAML::Key << "recMaxSharedSize" << YAML::Value << m_data->recMaxSharedSize;
    out << YAML::Key << "recMaxAvgFileSize" << YAML::Value << m_data->recMaxAvgFileSize;
    out << YAML::Key << "recMaxLargestFile" << YAML::Value << m_data->recMaxLargestFile;
    out << YAML::EndMap;

    // Security
    out << YAML::Key << "security" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "ipFilterLevel" << YAML::Value << m_data->ipFilterLevel;
    out << YAML::Key << "ipFilterEnabled" << YAML::Value << m_data->ipFilterEnabled;
    out << YAML::Key << "useSecureIdent" << YAML::Value << m_data->useSecureIdent;
    out << YAML::Key << "antiLeecher" << YAML::Value << m_data->antiLeecher;
    out << YAML::Key << "antiLeecherLevel" << YAML::Value << m_data->antiLeecherLevel;
    out << YAML::Key << "clientAnalyzer" << YAML::Value << m_data->clientAnalyzer;
    out << YAML::Key << "viewSharedFilesAccess" << YAML::Value << m_data->viewSharedFilesAccess;
    out << YAML::Key << "useSafeKad" << YAML::Value << m_data->useSafeKad;
    out << YAML::Key << "useFastKad" << YAML::Value << m_data->useFastKad;
    out << YAML::Key << "ipFilterUpdateUrl" << YAML::Value << m_data->ipFilterUpdateUrl.toStdString();
    out << YAML::Key << "ipFilterAutoUpdate" << YAML::Value << m_data->ipFilterAutoUpdate;
    out << YAML::Key << "ipFilterUpdateDays" << YAML::Value << m_data->ipFilterUpdateDays;
    out << YAML::Key << "ipFilterLastUpdate" << YAML::Value << m_data->ipFilterLastUpdate;
    if (!m_data->bugReportApiKey.isEmpty())
        out << YAML::Key << "bugReportApiKey" << YAML::Value << m_data->bugReportApiKey.toStdString();
    if (!m_data->bugReportDomain.isEmpty())
        out << YAML::Key << "bugReportDomain" << YAML::Value << m_data->bugReportDomain.toStdString();
    out << YAML::EndMap;

    // IP2Country
    out << YAML::Key << "geoip" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "source" << YAML::Value << m_data->geoIpSource;
    out << YAML::Key << "accountId" << YAML::Value << m_data->geoIpAccountId.toStdString();
    out << YAML::Key << "licenseKey" << YAML::Value << m_data->geoIpLicenseKey.toStdString();
    out << YAML::Key << "autoUpdate" << YAML::Value << m_data->geoIpAutoUpdate;
    out << YAML::Key << "lastCheck" << YAML::Value << m_data->geoIpLastCheck;
    out << YAML::EndMap;

    // Validators of automatic downloads
    if (!m_data->downloadValidators.isEmpty()) {
        out << YAML::Key << "downloadValidators" << YAML::Value << YAML::BeginMap;
        for (auto it = m_data->downloadValidators.cbegin(); it != m_data->downloadValidators.cend(); ++it) {
            out << YAML::Key << it.key().toStdString() << YAML::Value << YAML::BeginMap;
            out << YAML::Key << "url" << YAML::Value << it->url.toStdString();
            out << YAML::Key << "etag" << YAML::Value << it->validators.etag.toStdString();
            out << YAML::Key << "lastModified" << YAML::Value
                << it->validators.lastModified.toStdString();
            out << YAML::EndMap;
        }
        out << YAML::EndMap;
    }

    // IRC
    out << YAML::Key << "irc" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "server" << YAML::Value << m_data->ircServer.toStdString();
    out << YAML::Key << "nick" << YAML::Value << m_data->ircNick.toStdString();
    out << YAML::Key << "enableUTF8" << YAML::Value << m_data->ircEnableUTF8;
    out << YAML::Key << "ignorePingPong" << YAML::Value << m_data->ircIgnorePingPong;
    out << YAML::Key << "showSmileys" << YAML::Value << m_data->ircShowSmileys;
    out << YAML::Key << "playSoundEvents" << YAML::Value << m_data->ircPlaySoundEvents;
    out << YAML::Key << "usePerform" << YAML::Value << m_data->ircUsePerform;
    out << YAML::Key << "performString" << YAML::Value << m_data->ircPerformString.toStdString();
    out << YAML::Key << "connectHelpChannel" << YAML::Value << m_data->ircConnectHelpChannel;
    out << YAML::Key << "loadChannelList" << YAML::Value << m_data->ircLoadChannelList;
    out << YAML::Key << "addTimestamp" << YAML::Value << m_data->ircAddTimestamp;
    out << YAML::Key << "ignoreMiscInfoMessages" << YAML::Value << m_data->ircIgnoreMiscInfoMessages;
    out << YAML::Key << "ignoreJoinMessages" << YAML::Value << m_data->ircIgnoreJoinMessages;
    out << YAML::Key << "ignorePartMessages" << YAML::Value << m_data->ircIgnorePartMessages;
    out << YAML::Key << "ignoreQuitMessages" << YAML::Value << m_data->ircIgnoreQuitMessages;
    out << YAML::Key << "acceptLinks" << YAML::Value << m_data->ircAcceptLinks;
    out << YAML::Key << "acceptLinksFriendsOnly" << YAML::Value << m_data->ircAcceptLinksFriendsOnly;
    out << YAML::Key << "allowEmuleAddFriend" << YAML::Value << m_data->ircAllowEmuleAddFriend;
    out << YAML::Key << "ignoreEmuleAddFriendMsgs" << YAML::Value << m_data->ircIgnoreEmuleAddFriendMsgs;
    out << YAML::Key << "ignoreEmuleSendLinkMsgs" << YAML::Value << m_data->ircIgnoreEmuleSendLinkMsgs;
    out << YAML::Key << "useChannelFilter" << YAML::Value << m_data->ircUseChannelFilter;
    out << YAML::Key << "channelFilter" << YAML::Value << m_data->ircChannelFilter.toStdString();
    out << YAML::EndMap;

    // Chat / Messages
    out << YAML::Key << "chat" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "msgOnlyFriends" << YAML::Value << m_data->msgOnlyFriends;
    out << YAML::Key << "msgSecure" << YAML::Value << m_data->msgSecure;
    out << YAML::Key << "useChatCaptchas" << YAML::Value << m_data->useChatCaptchas;
    out << YAML::Key << "enableSpamFilter" << YAML::Value << m_data->enableSpamFilter;
    out << YAML::Key << "messageFilter" << YAML::Value << m_data->messageFilter.toStdString();
    out << YAML::Key << "commentFilter" << YAML::Value << m_data->commentFilter.toStdString();
    out << YAML::Key << "showSmileys" << YAML::Value << m_data->showSmileys;
    out << YAML::Key << "indicateRatings" << YAML::Value << m_data->indicateRatings;
    out << YAML::Key << "chatSound" << YAML::Value << m_data->chatSound;
    out << YAML::Key << "chatAlert" << YAML::Value << m_data->chatAlert;
    out << YAML::Key << "chatUnreadBadge" << YAML::Value << m_data->chatUnreadBadge;
    out << YAML::Key << "chatWebLinks" << YAML::Value << m_data->chatWebLinks;
    out << YAML::Key << "chatModStar" << YAML::Value << m_data->chatModStar;
    out << YAML::Key << "chatRoomPrivateMessages" << YAML::Value << m_data->chatRoomPrivateMessages;
    out << YAML::Key << "chatRoomMedia" << YAML::Value << m_data->chatRoomMedia;
    out << YAML::Key << "chatRoomVideos" << YAML::Value << m_data->chatRoomVideos;
    out << YAML::EndMap;

    // Search
    out << YAML::Key << "search" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enableSearchResultFilter" << YAML::Value << m_data->enableSearchResultFilter;
    out << YAML::EndMap;

    // IPC Daemon
    out << YAML::Key << "ipc" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->ipcEnabled;
    out << YAML::Key << "port" << YAML::Value << static_cast<int>(m_data->ipcPort);
    out << YAML::Key << "listenAddress" << YAML::Value << m_data->ipcListenAddress.toStdString();
    out << YAML::Key << "daemonPath" << YAML::Value << m_data->ipcDaemonPath.toStdString();
    out << YAML::Key << "remotePollingMs" << YAML::Value << m_data->ipcRemotePollingMs;
    out << YAML::Key << "listenRecheckMinutes" << YAML::Value << m_data->ipcListenRecheckMinutes;
    out << YAML::Key << "listenTemporaryIpv6" << YAML::Value << m_data->ipcListenTemporaryIpv6;
    out << YAML::Key << "tokens" << YAML::Value << YAML::BeginSeq;
    for (const auto& t : m_data->ipcTokens)
        out << t.toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "tunnel" << YAML::Value << m_data->ipcTunnel;
    out << YAML::Key << "upnp" << YAML::Value << m_data->ipcUPnP;
    out << YAML::Key << "tunnelPeers" << YAML::Value << YAML::BeginSeq;
    for (const auto& p : m_data->ipcTunnelPeers)
        out << p.toStdString();
    out << YAML::EndSeq;
    out << YAML::EndMap;

    // Web Server
    out << YAML::Key << "webserver" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->webServerEnabled;
    out << YAML::Key << "port" << YAML::Value << static_cast<int>(m_data->webServerPort);
    out << YAML::Key << "apiKey" << YAML::Value << m_data->webServerApiKey.toStdString();
    out << YAML::Key << "listenAddress" << YAML::Value << m_data->webServerListenAddress.toStdString();
    out << YAML::Key << "restApiEnabled" << YAML::Value << m_data->webServerRestApiEnabled;
    out << YAML::Key << "mcpEnabled" << YAML::Value << m_data->webServerMcpEnabled;
    out << YAML::Key << "mcpReadOnly" << YAML::Value << m_data->webServerMcpReadOnly;
    out << YAML::Key << "gzipEnabled" << YAML::Value << m_data->webServerGzipEnabled;
    out << YAML::Key << "corsAllowedOrigins" << YAML::Value << YAML::BeginSeq;
    for (const auto& o : m_data->webServerCorsAllowedOrigins)
        out << o.toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "upnp" << YAML::Value << m_data->webServerUPnP;
    out << YAML::Key << "templatePath" << YAML::Value << m_data->webServerTemplatePath.toStdString();
    out << YAML::Key << "sessionTimeout" << YAML::Value << m_data->webServerSessionTimeout;
    out << YAML::Key << "httpsEnabled" << YAML::Value << m_data->webServerHttpsEnabled;
    out << YAML::Key << "certPath" << YAML::Value << m_data->webServerCertPath.toStdString();
    out << YAML::Key << "keyPath" << YAML::Value << m_data->webServerKeyPath.toStdString();
    out << YAML::Key << "adminPassword" << YAML::Value << m_data->webServerAdminPassword.toStdString();
    out << YAML::Key << "adminAllowHiLevFunc" << YAML::Value << m_data->webServerAdminAllowHiLevFunc;
    out << YAML::Key << "guestEnabled" << YAML::Value << m_data->webServerGuestEnabled;
    out << YAML::Key << "guestPassword" << YAML::Value << m_data->webServerGuestPassword.toStdString();
    out << YAML::EndMap;

    // Kademlia
    out << YAML::Key << "kademlia" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->kadEnabled;
    out << YAML::Key << "udpKey" << YAML::Value << m_data->kadUDPKey;
    out << YAML::Key << "nodesDatURL" << YAML::Value << m_data->nodesDatURL.toStdString();
    out << YAML::Key << "fileNameExpiryDays" << YAML::Value << m_data->kadFileNameExpiryDays;
    out << YAML::Key << "fileNameMaxCount" << YAML::Value << m_data->kadFileNameMaxCount;
    out << YAML::EndMap;

    // Scheduler
    out << YAML::Key << "scheduler" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->schedulerEnabled;
    out << YAML::EndMap;

    // Automation
    out << YAML::Key << "automation" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "completionCommandEnabled" << YAML::Value << m_data->completionCommandEnabled;
    out << YAML::Key << "completionCommand" << YAML::Value << m_data->completionCommand.toStdString();
    out << YAML::Key << "completionCommandNetworks" << YAML::Value << m_data->completionCommandNetworks;
    out << YAML::EndMap;

    // Display
    out << YAML::Key << "display" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "depth3D" << YAML::Value << m_data->depth3D;
    out << YAML::Key << "tooltipDelay" << YAML::Value << m_data->tooltipDelay;
    out << YAML::Key << "minimizeToTray" << YAML::Value << m_data->minimizeToTray;
    out << YAML::Key << "showTrayIcon" << YAML::Value << m_data->showTrayIcon;
    out << YAML::Key << "closeToTray" << YAML::Value << m_data->closeToTray;
    out << YAML::Key << "xmasIcons" << YAML::Value << m_data->xmasIcons;
    out << YAML::Key << "transferDoubleClick" << YAML::Value << m_data->transferDoubleClick;
    out << YAML::Key << "showDwlPercentage" << YAML::Value << m_data->showDwlPercentage;
    out << YAML::Key << "downloadBarMode" << YAML::Value << m_data->downloadBarMode;
    out << YAML::Key << "simpleUploadBar" << YAML::Value << m_data->simpleUploadBar;
    out << YAML::Key << "showNetworkNames" << YAML::Value << m_data->showNetworkNames;
    out << YAML::Key << "dateFormat" << YAML::Value << m_data->dateFormat;
    out << YAML::Key << "showActiveDownloadsBold" << YAML::Value << m_data->showActiveDownloadsBold;
    out << YAML::Key << "showRatesInTitle" << YAML::Value << m_data->showRatesInTitle;
    out << YAML::Key << "showStatusBarFreeSpace" << YAML::Value << m_data->showStatusBarFreeSpace;
    out << YAML::Key << "showStatusBarSessionTotals" << YAML::Value << m_data->showStatusBarSessionTotals;
    out << YAML::Key << "statusMessageSecs" << YAML::Value << m_data->statusMessageSecs;
    out << YAML::Key << "showCatTabInfos" << YAML::Value << m_data->showCatTabInfos;
    out << YAML::Key << "categoryTabLimit" << YAML::Value << m_data->categoryTabLimit;
    out << YAML::Key << "categoryListGroups" << YAML::Value << m_data->categoryListGroups;
    out << YAML::Key << "categoryGroupSeparators" << YAML::Value << YAML::Flow << YAML::BeginSeq;
    for (const auto& s : m_data->categoryGroupSeparators)
        out << YAML::DoubleQuoted << s.toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "autoRemoveFinishedDownloads" << YAML::Value << m_data->autoRemoveFinishedDownloads;
    out << YAML::Key << "showTransToolbar" << YAML::Value << m_data->showTransToolbar;
    out << YAML::Key << "showSpeedGraph" << YAML::Value << m_data->showSpeedGraph;
    out << YAML::Key << "speedGraphTimeRangeMin" << YAML::Value << m_data->speedGraphTimeRangeMin;
    out << YAML::Key << "storeSearches" << YAML::Value << m_data->storeSearches;
    out << YAML::Key << "disableKnownClientList" << YAML::Value << m_data->disableKnownClientList;
    out << YAML::Key << "disableQueueList" << YAML::Value << m_data->disableQueueList;
    out << YAML::Key << "useAutoCompletion" << YAML::Value << m_data->useAutoCompletion;
    out << YAML::Key << "useOriginalIcons" << YAML::Value << m_data->useOriginalIcons;
    out << YAML::Key << "enableIpcLog" << YAML::Value << m_data->enableIpcLog;
    out << YAML::Key << "showUsenetLog" << YAML::Value << m_data->showUsenetLog;
    out << YAML::Key << "startCoreWithConsole" << YAML::Value << m_data->startCoreWithConsole;
    if (!m_data->logFont.isEmpty())
        out << YAML::Key << "logFont" << YAML::Value << m_data->logFont.toStdString();
    out << YAML::Key << "watchClipboard4ED2KLinks" << YAML::Value << m_data->watchClipboard4ED2KLinks;
    out << YAML::Key << "useAdvancedCalcRemainingTime" << YAML::Value << m_data->useAdvancedCalcRemainingTime;
    out << YAML::Key << "videoPlayerCommand" << YAML::Value << m_data->videoPlayerCommand.toStdString();
    out << YAML::Key << "videoPlayerArgs" << YAML::Value << m_data->videoPlayerArgs.toStdString();
    out << YAML::Key << "autoCleanupFilenames" << YAML::Value << m_data->autoCleanupFilenames;
    out << YAML::Key << "filenameCleanups" << YAML::Value << m_data->filenameCleanups.toStdString();
    out << YAML::Key << "simpleCleanup" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "options" << YAML::Value << m_data->simpleCleanupOptions;
    out << YAML::Key << "search" << YAML::Value << m_data->simpleCleanupSearch.toStdString();
    out << YAML::Key << "replace" << YAML::Value << m_data->simpleCleanupReplace.toStdString();
    for (const auto& [key, list] : {std::pair{"searchChars", &m_data->simpleCleanupSearchChars},
                                    std::pair{"replaceChars", &m_data->simpleCleanupReplaceChars}}) {
        out << YAML::Key << key << YAML::Value << YAML::BeginSeq;
        for (const QString& c : *list)
            out << c.toStdString();
        out << YAML::EndSeq;
    }
    out << YAML::EndMap;
    out << YAML::EndMap;

    // Notifications
    out << YAML::Key << "notifications" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "soundType" << YAML::Value << m_data->notifySoundType;
    out << YAML::Key << "soundFile" << YAML::Value << m_data->notifySoundFile.toStdString();
    out << YAML::Key << "onLog" << YAML::Value << m_data->notifyOnLog;
    out << YAML::Key << "onChat" << YAML::Value << m_data->notifyOnChat;
    out << YAML::Key << "onChatMsg" << YAML::Value << m_data->notifyOnChatMsg;
    out << YAML::Key << "onDownloadAdded" << YAML::Value << m_data->notifyOnDownloadAdded;
    out << YAML::Key << "onDownloadFinished" << YAML::Value << m_data->notifyOnDownloadFinished;
    out << YAML::Key << "openFinishedOnClick" << YAML::Value << m_data->notifyOpenFinishedOnClick;
    out << YAML::Key << "onNewVersion" << YAML::Value << m_data->notifyOnNewVersion;
    out << YAML::Key << "onUrgent" << YAML::Value << m_data->notifyOnUrgent;
    out << YAML::Key << "emailEnabled" << YAML::Value << m_data->notifyEmailEnabled;
    out << YAML::Key << "emailSmtpServer" << YAML::Value << m_data->notifyEmailSmtpServer.toStdString();
    out << YAML::Key << "emailSmtpPort" << YAML::Value << static_cast<int>(m_data->notifyEmailSmtpPort);
    out << YAML::Key << "emailSmtpAuth" << YAML::Value << m_data->notifyEmailSmtpAuth;
    out << YAML::Key << "emailSmtpSecurity" << YAML::Value << m_data->notifyEmailSmtpSecurity;
    out << YAML::Key << "emailSmtpUser" << YAML::Value << m_data->notifyEmailSmtpUser.toStdString();
    out << YAML::Key << "emailRecipient" << YAML::Value << m_data->notifyEmailRecipient.toStdString();
    out << YAML::Key << "emailSender" << YAML::Value << m_data->notifyEmailSender.toStdString();
    // Generate the at-rest key on first save if needed. It protects every secret
    // in this file, not just the SMTP password — the HTTP Cache API key rides on
    // it too — so any of them being set is reason enough to mint one.
    QByteArray encKey = m_data->notifyEmailEncKey;
    const bool haveCacheKey = std::ranges::any_of(m_data->httpCacheServers,
                                                  [](const HttpCacheServerConfig& server) {
                                                      return !server.apiKey.isEmpty();
                                                  });
    // A user who configures only Usenet has neither an SMTP password nor a
    // cache key, so without this term no key is ever minted and every provider
    // password is dropped on the first save.
    const bool haveUsenetPassword = std::ranges::any_of(m_data->usenetServers,
                                                        [](const NewsServer& server) {
                                                            return !server.pass.isEmpty();
                                                        });
    // Same again for indexer API keys: a user who configures only a search
    // indexer has none of the three secrets above.
    const bool haveIndexerKey = std::ranges::any_of(m_data->indexers,
                                                    [](const IndexerConfig& indexer) {
                                                        return !indexer.apiKey.isEmpty();
                                                    });
    // And once more for a pasted feed URL. It looks like a URL and is stored like
    // a password, because newznab's RSS endpoint takes the API key as a query
    // parameter — so a user whose only secret is a feed still needs a key, or
    // the feed is silently dropped on the first save.
    const bool haveFeedUrl = std::ranges::any_of(m_data->indexerFeeds,
                                                 [](const IndexerFeed& feed) {
                                                     return !feed.url.isEmpty();
                                                 });
    const auto hasPassword = [](const Ed3kHosterAccount& a) { return !a.password.isEmpty() || !a.uploadKey.isEmpty(); };
    const bool haveHosterPassword = std::ranges::any_of(m_data->ed3kHoster.accounts, hasPassword)
                                    || std::ranges::any_of(m_data->ed3kHoster.solvers, hasPassword)
                                    || std::ranges::any_of(m_data->ed3kHoster.debrid, hasPassword);
    // ed3k:cache links carry an upload key (http-source.md §4.1)
    const bool haveEd3kCacheLink = !m_data->ed3kCacheServers.isEmpty();
    const bool haveArrKey = !m_data->gluetunApiKey.isEmpty()
        || std::ranges::any_of(m_data->arrInstances, [](const ArrInstance& a) { return !a.apiKey.isEmpty(); });
    if (encKey.isEmpty() && (!m_data->notifyEmailSmtpPassword.isEmpty() || haveCacheKey
                             || haveUsenetPassword || haveIndexerKey || haveFeedUrl
                             || haveHosterPassword || haveEd3kCacheLink || haveArrKey)) {
        encKey = aesRandomKey();
        m_data->notifyEmailEncKey = encKey;
    }
    if (!encKey.isEmpty()) {
        out << YAML::Key << "emailEncryptionKey" << YAML::Value << encKey.toHex().toStdString();
        out << YAML::Key << "emailSmtpPasswordEnc" << YAML::Value
            << aesEncryptToBase64(m_data->notifyEmailSmtpPassword, encKey).toStdString();
    }
    out << YAML::EndMap;

    // HTTP Cache. Written after `notifications` so encKey above is already
    // settled; each API key is stored encrypted under it and the plaintext
    // `apiKey` form the loader accepts is never written back.
    out << YAML::Key << "httpCache" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->httpCacheEnabled;
    out << YAML::Key << "allowDownload" << YAML::Value << m_data->httpCacheAllowDownload;
    out << YAML::Key << "allowUpload" << YAML::Value << m_data->httpCacheAllowUpload;
    out << YAML::Key << "allowRelay" << YAML::Value << m_data->httpCacheAllowRelay;
    out << YAML::Key << "publishToKad" << YAML::Value << m_data->httpCachePublishToKad;
    out << YAML::Key << "fetchFromKad" << YAML::Value << m_data->httpCacheFetchFromKad;
    out << YAML::Key << "servers" << YAML::Value << YAML::BeginSeq;
    for (const auto& server : m_data->httpCacheServers) {
        out << YAML::BeginMap;
        if (!server.name.isEmpty())
            out << YAML::Key << "name" << YAML::Value << server.name.toStdString();
        out << YAML::Key << "baseUrl" << YAML::Value << server.baseUrl.toStdString();
        if (!server.apiKey.isEmpty() && !encKey.isEmpty()) {
            out << YAML::Key << "apiKeyEnc" << YAML::Value
                << aesEncryptToBase64(server.apiKey, encKey).toStdString();
        }
        if (!server.keyId.isEmpty())
            out << YAML::Key << "keyId" << YAML::Value << server.keyId.toStdString();
        out << YAML::Key << "enabled" << YAML::Value << server.enabled;
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;
    out << YAML::Key << "minClients" << YAML::Value << m_data->httpCacheMinClients;
    out << YAML::Key << "chunkTtlSeconds" << YAML::Value << m_data->httpCacheChunkTtlSeconds;
    out << YAML::Key << "maxPublishBytesPerDay" << YAML::Value
        << m_data->httpCacheMaxPublishBytesPerDay;
    out << YAML::Key << "publishRateKBs" << YAML::Value << m_data->httpCachePublishRateKBs;
    out << YAML::Key << "maxConcurrentPublishes" << YAML::Value
        << m_data->httpCacheMaxConcurrentPublishes;
    out << YAML::Key << "maxConcurrentFetches" << YAML::Value
        << m_data->httpCacheMaxConcurrentFetches;
    out << YAML::EndMap;

    // Usenet. Written after `notifications` for the same reason it is loaded
    // after it: encKey above is only settled by then. Each provider password is
    // stored encrypted under it, and the plaintext `pass` form the loader
    // accepts is never written back.
    out << YAML::Key << "usenet" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->usenetEnabled;
    out << YAML::Key << "singleTransfer" << YAML::Value << m_data->usenetSingleTransfer;
    out << YAML::Key << "retryIntervalSeconds" << YAML::Value
        << m_data->usenetRetryIntervalSeconds;
    out << YAML::Key << "downloadSharePercent" << YAML::Value
        << m_data->usenetDownloadSharePercent;
    out << YAML::Key << "maxDownloadKb" << YAML::Value << m_data->usenetMaxDownloadKb;
    out << YAML::Key << "par2Repair" << YAML::Value << m_data->usenetPar2Repair;
    out << YAML::Key << "par2RenameFiles" << YAML::Value << m_data->usenetPar2RenameFiles;
    out << YAML::Key << "unpack" << YAML::Value << m_data->usenetUnpack;
    out << YAML::Key << "cleanupAfterUnpack" << YAML::Value
        << m_data->usenetCleanupAfterUnpack;
    out << YAML::Key << "directUnpack" << YAML::Value << m_data->usenetDirectUnpack;
    out << YAML::Key << "encryptedPreview" << YAML::Value << m_data->usenetEncryptedPreview;
    if (!m_data->usenetExternalUnpacker.isEmpty()) {
        out << YAML::Key << "externalUnpacker" << YAML::Value
            << m_data->usenetExternalUnpacker.toStdString();
    }
    out << YAML::Key << "healthCheck" << YAML::Value << m_data->usenetHealthCheck;
    out << YAML::Key << "healthMinPercent" << YAML::Value << m_data->usenetHealthMinPercent;
    out << YAML::Key << "autoAddPaused" << YAML::Value << m_data->usenetAutoAddPaused;
    out << YAML::Key << "selectedFileOnly" << YAML::Value << m_data->usenetMetaSelectedFileOnly;
    out << YAML::Key << "paused" << YAML::Value << m_data->usenetPaused;
    out << YAML::Key << "useProxy" << YAML::Value << m_data->usenetUseProxy;
    out << YAML::Key << "sfvCheck" << YAML::Value << m_data->usenetSfvCheck;
    out << YAML::Key << "direct" << YAML::Value << m_data->usenetDirect;
    out << YAML::Key << "shareFiles" << YAML::Value << m_data->usenetShareFiles;
    out << YAML::Key << "unrepairableAction" << YAML::Value << m_data->usenetUnrepairableAction;
    out << YAML::Key << "deobfuscateNames" << YAML::Value << m_data->usenetDeobfuscateNames;
    out << YAML::Key << "propagationDelayMinutes" << YAML::Value
        << m_data->usenetPropagationDelayMinutes;
    out << YAML::Key << "retryOtherNzb" << YAML::Value << m_data->usenetRetryOtherNzb;
    out << YAML::Key << "episodeDupes" << YAML::Value << m_data->usenetEpisodeDupes;
    out << YAML::Key << "unwantedAction" << YAML::Value << m_data->usenetUnwantedAction;
    out << YAML::Key << "unwantedExtensions" << YAML::Value
        << m_data->usenetUnwantedExtensions.toStdString();
    if (!m_data->usenetWatchDir.isEmpty())
        out << YAML::Key << "watchDir" << YAML::Value << m_data->usenetWatchDir.toStdString();
    if (!m_data->usenetDownloadDir.isEmpty())
        out << YAML::Key << "downloadDir" << YAML::Value << m_data->usenetDownloadDir.toStdString();

    // Only when the user has actually set some. Writing the built-ins out would
    // change every existing preferences.yml for nothing, and would freeze this
    // release's defaults into installations that should keep following ours.
    if (!m_data->usenetSubjectPatterns.isEmpty()) {
        out << YAML::Key << "subjectPatterns" << YAML::Value << YAML::BeginSeq;
        for (const UsenetSubjectPattern& p : m_data->usenetSubjectPatterns) {
            out << YAML::BeginMap;
            out << YAML::Key << "name" << YAML::Value << p.name.toStdString();
            out << YAML::Key << "role" << YAML::Value
                << usenetSubjectRoleName(p.role).toStdString();
            out << YAML::Key << "pattern" << YAML::Value << p.pattern.toStdString();
            if (p.pick != UsenetSubjectPick::First)
                out << YAML::Key << "pick" << YAML::Value << usenetSubjectPickName(p.pick).toStdString();
            if (p.caseInsensitive)
                out << YAML::Key << "caseInsensitive" << YAML::Value << true;
            if (!p.enabled)
                out << YAML::Key << "enabled" << YAML::Value << false;
            out << YAML::EndMap;
        }
        out << YAML::EndSeq;
    }

    out << YAML::Key << "servers" << YAML::Value << YAML::BeginSeq;
    for (const auto& server : m_data->usenetServers) {
        out << YAML::BeginMap;
        if (!server.name.isEmpty())
            out << YAML::Key << "name" << YAML::Value << server.name.toStdString();
        out << YAML::Key << "host" << YAML::Value << server.host.toStdString();
        out << YAML::Key << "port" << YAML::Value << static_cast<int>(server.port);
        out << YAML::Key << "tls" << YAML::Value << static_cast<int>(server.tlsMode);
        if (!server.user.isEmpty())
            out << YAML::Key << "user" << YAML::Value << server.user.toStdString();
        if (!server.pass.isEmpty() && !encKey.isEmpty()) {
            out << YAML::Key << "passEnc" << YAML::Value
                << aesEncryptToBase64(server.pass, encKey).toStdString();
        }
        out << YAML::Key << "level" << YAML::Value << server.level;
        if (server.group != 0)
            out << YAML::Key << "group" << YAML::Value << server.group;
        if (server.optional)
            out << YAML::Key << "optional" << YAML::Value << server.optional;
        if (server.retention != 0)
            out << YAML::Key << "retention" << YAML::Value << server.retention;
        if (server.joinGroup)
            out << YAML::Key << "joinGroup" << YAML::Value << server.joinGroup;
        if (!server.accountId.isEmpty())
            out << YAML::Key << "accountId" << YAML::Value << server.accountId.toStdString();
        // Written only when set, like group/optional/retention above, so an
        // unmetered account's block stays byte-identical to what it was.
        if (server.quotaKind != NntpQuotaKind::None) {
            out << YAML::Key << "quotaKind" << YAML::Value
                << static_cast<int>(server.quotaKind);
            out << YAML::Key << "quotaBytes" << YAML::Value
                << static_cast<long long>(server.quotaBytes);
            if (server.quotaKind == NntpQuotaKind::Monthly)
                out << YAML::Key << "quotaResetDay" << YAML::Value << server.quotaResetDay;
            if (server.quotaFallThrough)
                out << YAML::Key << "quotaFallThrough" << YAML::Value << server.quotaFallThrough;
        }
        out << YAML::Key << "maxConnections" << YAML::Value << server.maxConnections;
        out << YAML::Key << "certVerification" << YAML::Value
            << static_cast<int>(server.certVerification);
        out << YAML::Key << "enabled" << YAML::Value << server.enabled;
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;
    out << YAML::EndMap;

    out << YAML::Key << "bittorrent" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->btEnabled;
    out << YAML::Key << "singleTransfer" << YAML::Value << m_data->btSingleTransfer;
    out << YAML::Key << "peersInTransfers" << YAML::Value << m_data->btPeersInTransfers;
    if (!m_data->singleTransferPaused.isEmpty()) {
        out << YAML::Key << "singleTransferPaused" << YAML::Value << YAML::BeginSeq;
        for (const QString& id : m_data->singleTransferPaused)
            out << id.toStdString();
        out << YAML::EndSeq;
    }
    out << YAML::Key << "listenPort" << YAML::Value << static_cast<int>(m_data->btListenPort);
    if (!m_data->btDownloadDir.isEmpty())
        out << YAML::Key << "downloadDir" << YAML::Value << m_data->btDownloadDir.toStdString();
    out << YAML::Key << "maxDownloadKb" << YAML::Value << m_data->btMaxDownloadKb;
    out << YAML::Key << "maxUploadKb" << YAML::Value << m_data->btMaxUploadKb;
    out << YAML::Key << "stopAfterMetadata" << YAML::Value << m_data->btStopAfterMetadata;
    out << YAML::Key << "shareMode" << YAML::Value << m_data->btShareMode;
    out << YAML::Key << "removeEmptiedTorrent" << YAML::Value << m_data->btRemoveEmptiedTorrent;
    out << YAML::Key << "selectedFileOnly" << YAML::Value << m_data->btMetaSelectedFileOnly;
    out << YAML::Key << "dht" << YAML::Value << m_data->btDht;
    out << YAML::Key << "dhtNodesMaxAgeDays" << YAML::Value << m_data->btDhtNodesMaxAgeDays;
    out << YAML::Key << "lsd" << YAML::Value << m_data->btLsd;
    out << YAML::Key << "lsdWhenBound" << YAML::Value << m_data->btLsdWhenBound;
    out << YAML::Key << "pex" << YAML::Value << m_data->btPex;
    out << YAML::Key << "announceToAll" << YAML::Value << m_data->btAnnounceToAll;
    out << YAML::Key << "encryption" << YAML::Value << m_data->btEncryption;
    out << YAML::Key << "maxActiveDownloads" << YAML::Value << m_data->btMaxActiveDownloads;
    out << YAML::Key << "maxActiveSeeds" << YAML::Value << m_data->btMaxActiveSeeds;
    out << YAML::Key << "seedRatioPercent" << YAML::Value << m_data->btSeedRatioPercent;
    out << YAML::Key << "seedTimeLimitMinutes" << YAML::Value << m_data->btSeedTimeLimitMinutes;
    out << YAML::Key << "seedMinSeeds" << YAML::Value << m_data->btSeedMinSeeds;
    out << YAML::Key << "downloadSharePercent" << YAML::Value << m_data->btDownloadSharePercent;
    out << YAML::Key << "uploadSharePercent" << YAML::Value << m_data->btUploadSharePercent;
    out << YAML::Key << "maxConnections" << YAML::Value << m_data->btMaxConnections;
    out << YAML::Key << "maxConnectionsPerTorrent" << YAML::Value << m_data->btMaxConnectionsPerTorrent;
    out << YAML::Key << "maxUploads" << YAML::Value << m_data->btMaxUploads;
    out << YAML::Key << "maxUploadsPerTorrent" << YAML::Value << m_data->btMaxUploadsPerTorrent;
    out << YAML::Key << "seedChokingAlgorithm" << YAML::Value << m_data->btSeedChokingAlgorithm;
    out << YAML::Key << "mixedModeAlgorithm" << YAML::Value << m_data->btMixedModeAlgorithm;
    out << YAML::Key << "stopTrackerTimeoutSecs" << YAML::Value << m_data->btStopTrackerTimeoutSecs;
    out << YAML::Key << "portMapping" << YAML::Value << m_data->btPortMapping;
    out << YAML::Key << "antiLeech" << YAML::Value << m_data->btAntiLeech;
    out << YAML::Key << "banLeecherClients" << YAML::Value << m_data->btBanLeecherClients;
    out << YAML::Key << "antiLeechSkipPrivate" << YAML::Value << m_data->btAntiLeechSkipPrivate;
    out << YAML::Key << "ipFilter" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->btIpFilter;
    out << YAML::Key << "url" << YAML::Value << m_data->btIpFilterUrl.toStdString();
    out << YAML::Key << "autoUpdate" << YAML::Value << m_data->btIpFilterAutoUpdate;
    out << YAML::Key << "updateDays" << YAML::Value << m_data->btIpFilterUpdateDays;
    out << YAML::Key << "lastUpdate" << YAML::Value << m_data->btIpFilterLastUpdate;
    out << YAML::EndMap;
    out << YAML::Key << "publicTrackers" << YAML::Value << YAML::BeginSeq;
    for (const QString& u : m_data->btPublicTrackers)
        out << u.toStdString();
    out << YAML::EndSeq;
    out << YAML::Key << "defaultTrackers" << YAML::Value << YAML::BeginSeq;
    for (const QString& u : m_data->btDefaultTrackers)
        out << u.toStdString();
    out << YAML::EndSeq;
    if (!m_data->btWatchDir.isEmpty())
        out << YAML::Key << "watchDir" << YAML::Value << m_data->btWatchDir.toStdString();
    out << YAML::Key << "i2p" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "mode" << YAML::Value << m_data->btI2pMode;
    out << YAML::Key << "host" << YAML::Value << m_data->btI2pHost.toStdString();
    out << YAML::Key << "port" << YAML::Value << static_cast<int>(m_data->btI2pPort);
    out << YAML::Key << "mixed" << YAML::Value << m_data->btI2pMixed;
    out << YAML::Key << "onlyNew" << YAML::Value << m_data->btI2pOnlyNew;
    out << YAML::Key << "ed3kJoin" << YAML::Value << m_data->btI2pEd3kJoin;
    out << YAML::Key << "tunnelLength" << YAML::Value << m_data->btI2pTunnelLength;
    out << YAML::Key << "tunnelQuantity" << YAML::Value << m_data->btI2pTunnelQuantity;
    // defaults stay unsaved so unedited profiles get the next version's list; empty is saved
    if (m_data->btI2pTrackers != defaultBtI2pTrackers()) {
        out << YAML::Key << "trackers" << YAML::Value << YAML::BeginSeq;
        for (const QString& u : m_data->btI2pTrackers)
            out << u.toStdString();
        out << YAML::EndSeq;
    }
    out << YAML::Key << "routerPort" << YAML::Value << static_cast<int>(m_data->btI2pRouterPort);
    out << YAML::Key << "share" << YAML::Value << m_data->btI2pShare;
    out << YAML::Key << "browserProxy" << YAML::Value << m_data->btI2pBrowserProxy;
    out << YAML::Key << "browserProxyAddress" << YAML::Value << m_data->btI2pBrowserProxyAddress.toStdString();
    out << YAML::Key << "browserProxyPort" << YAML::Value << static_cast<int>(m_data->btI2pBrowserProxyPort);
    out << YAML::Key << "statusPage" << YAML::Value << m_data->btI2pStatusPage;
    out << YAML::Key << "statusPagePort" << YAML::Value << static_cast<int>(m_data->btI2pStatusPagePort);
    out << YAML::Key << "statusPageUser" << YAML::Value << m_data->btI2pStatusPageUser.toStdString();
    out << YAML::Key << "statusPagePassword" << YAML::Value << m_data->btI2pStatusPagePassword.toStdString();
    out << YAML::EndMap;
    out << YAML::EndMap;

    out << YAML::Key << "ed3k" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->ed3kEnabled;
    out << YAML::Key << "shareFiles" << YAML::Value << m_data->ed3kShareFiles;
    out << YAML::Key << "hashCacheLowRamPercent" << YAML::Value << m_data->ed3kHashCacheLowRamPercent;
    out << YAML::Key << "hashRamMiB" << YAML::Value << m_data->ed3kHashRamMiB;
    out << YAML::Key << "kadStoreMiB" << YAML::Value << m_data->ed3kKadStoreMiB;
    out << YAML::Key << "kadFarEvict" << YAML::Value << m_data->ed3kKadFarEvict;
    out << YAML::Key << "deletedFileDays" << YAML::Value << m_data->ed3kDeletedFileDays;
    out << YAML::Key << "roomHistoryStore" << YAML::Value << m_data->ed3kRoomHistoryStore;
    out << YAML::Key << "roomHistoryMax" << YAML::Value << m_data->ed3kRoomHistoryMax;
    out << YAML::Key << "roomMediaCacheMiB" << YAML::Value << m_data->ed3kRoomMediaCacheMiB;
    out << YAML::Key << "roomMediaPerHour" << YAML::Value << m_data->ed3kRoomMediaPerHour;
    out << YAML::Key << "jointDownloads" << YAML::Value << m_data->ed3kJointDownloads;
    out << YAML::Key << "candidates" << YAML::Value << m_data->ed3kCandidates;
    out << YAML::Key << "candidateSources" << YAML::Value << m_data->ed3kCandidateSources;
    out << YAML::Key << "candidateAliasPercent" << YAML::Value << m_data->ed3kCandidateAliasPercent;
    out << YAML::Key << "shareUsenetPosts" << YAML::Value << m_data->ed3kShareUsenetPosts;
    out << YAML::Key << "archiveContents" << YAML::Value << m_data->ed3kArchiveContents;
    out << YAML::Key << "lanUnlimited" << YAML::Value << m_data->ed3kLanUnlimited;
    out << YAML::Key << "roomGateway" << YAML::Value << m_data->ed3kRoomGateway;
    out << YAML::Key << "roomGatewayPuzzleBits" << YAML::Value << m_data->ed3kRoomGatewayPuzzleBits;
    out << YAML::Key << "ownSetsWatch" << YAML::Value << m_data->ed3kOwnSetsWatch;
    out << YAML::Key << "anonEd2k" << YAML::Value << m_data->ed3kAnonEd2k;
    out << YAML::Key << "anonTorrent" << YAML::Value << m_data->ed3kAnonTorrent;
    out << YAML::Key << "anonUsenet" << YAML::Value << m_data->ed3kAnonUsenet;
    out << YAML::Key << "anonHoster" << YAML::Value << m_data->ed3kAnonHoster;
    out << YAML::Key << "joinAskFiles" << YAML::Value << m_data->ed3kJoinAskFiles;
    out << YAML::Key << "joinPremiumHostersOnly" << YAML::Value << m_data->ed3kJoinPremiumHostersOnly;
    out << YAML::Key << "udpPort" << YAML::Value << static_cast<int>(m_data->ed3kUdpPort);
    out << YAML::Key << "lan" << YAML::Value << m_data->ed3kLan;
    out << YAML::Key << "forceOpen" << YAML::Value << m_data->ed3kForceOpen;
    out << YAML::Key << "kadOpenProof" << YAML::Value << m_data->ed3kKadOpenProof;
    out << YAML::Key << "playFewRanges" << YAML::Value << m_data->ed3kPlayFewRanges;
    out << YAML::Key << "autoIndexNode" << YAML::Value << m_data->ed3kAutoIndexNode;
    out << YAML::Key << "hide" << YAML::Value << m_data->ed3kHide;
    out << YAML::Key << "hideFallbackDays" << YAML::Value << m_data->ed3kHideFallbackDays;
    out << YAML::Key << "anonHttp" << YAML::Value << m_data->ed3kAnonHttp;
    out << YAML::Key << "browseAccess" << YAML::Value << m_data->ed3kBrowseAccess;
    out << YAML::Key << "browseAnon" << YAML::Value << m_data->ed3kBrowseAnon;
    out << YAML::Key << "hops" << YAML::Value << m_data->ed3kHops;
    out << YAML::Key << "hopShare" << YAML::Value << m_data->ed3kHopShare;
    out << YAML::Key << "forward" << YAML::Value << m_data->ed3kForward;
    out << YAML::Key << "reportProxy" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "type" << YAML::Value << m_data->ed3kReportProxyType;
    out << YAML::Key << "host" << YAML::Value << m_data->ed3kReportProxyHost.toStdString();
    out << YAML::Key << "port" << YAML::Value << m_data->ed3kReportProxyPort;
    out << YAML::Key << "user" << YAML::Value << m_data->ed3kReportProxyUser.toStdString();
    out << YAML::Key << "password" << YAML::Value << m_data->ed3kReportProxyPassword.toStdString();
    out << YAML::EndMap;
    out << YAML::Key << "nodeListAuto" << YAML::Value << m_data->ed3kNodeListAuto;
    out << YAML::Key << "nodeListMaxAgeDays" << YAML::Value << m_data->ed3kNodeListMaxAgeDays;
    out << YAML::Key << "maxConnections" << YAML::Value << m_data->ed3kMaxConnections;
    out << YAML::Key << "maxSourcesPerFile" << YAML::Value << m_data->ed3kMaxSourcesPerFile;
    out << YAML::Key << "seedFromEd2k" << YAML::Value << m_data->ed3kSeedFromEd2k;
    out << YAML::Key << "sitePort" << YAML::Value << static_cast<int>(m_data->ed3kSitePort);
    for (const auto& [key, list] : {std::pair{"creditRpc", &m_data->ed3kCreditRpc},
                                    std::pair{"chaintubeRpc", &m_data->ed3kChaintubeRpc},
                                    std::pair{"extOff", &m_data->ed3kExtOff},
                                    std::pair{"declineUrls", &m_data->ed3kDeclineUrls},
                                    std::pair{"nodeLists", &m_data->ed3kNodeLists}}) {
        out << YAML::Key << key << YAML::Value << YAML::BeginSeq;
        for (const QString& u : *list)
            out << u.toStdString();
        out << YAML::EndSeq;
    }
    // credentials: encrypted, never in clear (no key: dropped)
    if (!encKey.isEmpty() && !m_data->ed3kCacheServers.isEmpty()) {
        out << YAML::Key << "cacheServersEnc" << YAML::Value << YAML::BeginSeq;
        for (const QString& l : m_data->ed3kCacheServers)
            out << aesEncryptToBase64(l, encKey).toStdString();
        out << YAML::EndSeq;
    }
    {
        const Ed3kCreditPrefs& c = m_data->ed3kCredit;
        out << YAML::Key << "credit" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "useCredits" << YAML::Value << c.useCredits;
        out << YAML::Key << "visibleReadS" << YAML::Value << c.visibleReadS;
        out << YAML::Key << "chainId" << YAML::Value << c.chainId;
        out << YAML::Key << "contract" << YAML::Value << c.contract.toStdString();
        out << YAML::Key << "quorum" << YAML::Value << c.quorum;
        out << YAML::Key << "bidMaxPrice" << YAML::Value << c.bidMaxPrice;
        out << YAML::Key << "sellFloor" << YAML::Value << c.sellFloor;
        out << YAML::Key << "sellSlots" << YAML::Value << c.sellSlots;
        out << YAML::Key << "autoBid" << YAML::Value << c.autoBid;
        out << YAML::Key << "autoFactor" << YAML::Value << c.autoFactor / 10.0;
        out << YAML::Key << "autoThreshold" << YAML::Value << c.autoThreshold;
        out << YAML::EndMap;
    }
    {
        const Ed3kChainPrefs& c = m_data->ed3kChain;
        out << YAML::Key << "chain" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "chainId" << YAML::Value << c.chainId;
        out << YAML::Key << "content" << YAML::Value << c.content.toStdString();
        out << YAML::Key << "comment" << YAML::Value << c.comment.toStdString();
        out << YAML::Key << "vote" << YAML::Value << c.vote.toStdString();
        out << YAML::Key << "forwarder" << YAML::Value << c.forwarder.toStdString();
        out << YAML::EndMap;
    }
    {
        const Ed3kMediaPrefs& m = m_data->ed3kMedia;
        out << YAML::Key << "media" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "enabled" << YAML::Value << m.enabled;
        out << YAML::Key << "port" << YAML::Value << static_cast<int>(m.port);
        for (const auto& [key, list] : {std::pair{"bind", &m.bind}, std::pair{"origins", &m.origins}, std::pair{"hostNames", &m.hostNames}}) {
            out << YAML::Key << key << YAML::Value << YAML::BeginSeq;
            for (const QString& v : *list)
                out << v.toStdString();
            out << YAML::EndSeq;
        }
        out << YAML::Key << "fetch" << YAML::Value << m.fetch;
        out << YAML::Key << "cacheMB" << YAML::Value << m.cacheMB;
        out << YAML::Key << "token" << YAML::Value << m.token.toStdString();
        out << YAML::Key << "followsPerMinute" << YAML::Value << m.followsPerMinute;
        out << YAML::Key << "fetchMaxMB" << YAML::Value << m.fetchMaxMB;
        out << YAML::Key << "fetchRetries" << YAML::Value << m.fetchRetries;
        out << YAML::Key << "seed" << YAML::Value << m.seed;
        out << YAML::Key << "seedUrl" << YAML::Value << m.seedUrl.toStdString();
        out << YAML::EndMap;
    }
    {
        const Ed3kHosterPrefs& h = m_data->ed3kHoster;
        out << YAML::Key << "hoster" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "enabled" << YAML::Value << h.enabled;
        out << YAML::Key << "singleTransfer" << YAML::Value << h.singleTransfer;
        out << YAML::Key << "java" << YAML::Value << h.java.toStdString();
        out << YAML::Key << "autoJava" << YAML::Value << h.autoJava;
        out << YAML::Key << "maxStreams" << YAML::Value << h.maxStreams;
        out << YAML::Key << "maxPerHoster" << YAML::Value << h.maxPerHoster;
        out << YAML::Key << "downloadMaxRate" << YAML::Value << h.downMaxRate;
        out << YAML::Key << "downloadRateShare" << YAML::Value << h.downRateShare;
        out << YAML::Key << "puzzles" << YAML::Value << h.askPuzzles;
        out << YAML::Key << "genericHttp" << YAML::Value << h.genericHttp;
        out << YAML::Key << "direct" << YAML::Value << h.direct;
        out << YAML::Key << "publishLinks" << YAML::Value << h.publishLinks;
        out << YAML::Key << "fromPeers" << YAML::Value << h.fromPeers;
        out << YAML::Key << "findOnEd3k" << YAML::Value << h.findOnEd3k;
        out << YAML::Key << "checkSearchLinks" << YAML::Value << h.checkSearchLinks;
        out << YAML::Key << "extract" << YAML::Value << h.extract;
        out << YAML::Key << "shareFiles" << YAML::Value << h.shareFiles;
        out << YAML::Key << "deleteArchives" << YAML::Value << h.deleteArchives;
        out << YAML::Key << "keepWritesAtStop" << YAML::Value << h.keepWritesAtStop;
        out << YAML::Key << "clipboard" << YAML::Value << h.clipboard;
        out << YAML::Key << "linkGrabber" << YAML::Value << h.linkGrabber;
        out << YAML::Key << "grabAll" << YAML::Value << h.grabAll;
        out << YAML::Key << "addDir" << YAML::Value << h.addDir.toStdString();
        out << YAML::Key << "grabberAddDir" << YAML::Value << h.grabberAddDir.toStdString();
        out << YAML::Key << "checkMaxParallel" << YAML::Value << h.checkMaxParallel;
        out << YAML::Key << "checkMaxPerHost" << YAML::Value << h.checkMaxPerHost;
        out << YAML::Key << "recheckHours" << YAML::Value << h.recheckHours;
        out << YAML::Key << "reportRecheckHours" << YAML::Value << h.reportRecheckHours;
        out << YAML::Key << "accountCheckHours" << YAML::Value << h.accountCheckHours;
        out << YAML::Key << "maxItems" << YAML::Value << h.maxItems;
        out << YAML::Key << "maxSharedLinkFiles" << YAML::Value << h.maxSharedLinkFiles;
        out << YAML::Key << "writeBacklogMB" << YAML::Value << h.writeBacklogMB;
        out << YAML::Key << "hashSaveDelay" << YAML::Value << h.hashSaveDelay;
        out << YAML::Key << "sharedPluginDir" << YAML::Value << h.sharedPluginDir.toStdString();
        out << YAML::Key << "autoUpdate" << YAML::Value << h.autoUpdate;
        out << YAML::Key << "autoUpdateHours" << YAML::Value << h.autoUpdateHours;
        const auto writeAccounts = [&](const char* name, const QList<Ed3kHosterAccount>& list) {
            out << YAML::Key << name << YAML::Value << YAML::BeginSeq;
            for (const Ed3kHosterAccount& a : list) {
                out << YAML::BeginMap;
                out << YAML::Key << "host" << YAML::Value << a.host.toStdString();
                out << YAML::Key << "user" << YAML::Value << a.user.toStdString();
                // no key: the password is dropped rather than written in clear
                if (!a.password.isEmpty() && !encKey.isEmpty())
                    out << YAML::Key << "passwordEncrypted" << YAML::Value
                        << aesEncryptToBase64(a.password, encKey).toStdString();
                if (!a.session.isEmpty() && !a.password.isEmpty() && !encKey.isEmpty())
                    out << YAML::Key << "sessionEncrypted" << YAML::Value
                        << aesEncryptToBase64(QString::fromUtf8(a.session), encKey).toStdString();
                if (!a.uploadKey.isEmpty() && !encKey.isEmpty())
                    out << YAML::Key << "uploadKeyEncrypted" << YAML::Value
                        << aesEncryptToBase64(a.uploadKey, encKey).toStdString();
                if (a.chunkedUpload)
                    out << YAML::Key << "chunkedUpload" << YAML::Value << true;
                if (std::strcmp(name, "accounts") == 0) {
                    out << YAML::Key << "proxy" << YAML::Value << YAML::BeginMap;
                    out << YAML::Key << "on" << YAML::Value << a.proxy;
                    out << YAML::Key << "share" << YAML::Value << a.proxyShare;
                    out << YAML::Key << "reserve" << YAML::Value << a.proxyReserve;
                    out << YAML::Key << "fallbackCap" << YAML::Value << a.proxyFallbackCap;
                    out << YAML::EndMap;
                }
                out << YAML::EndMap;
            }
            out << YAML::EndSeq;
        };
        writeAccounts("accounts", h.accounts);
        out << YAML::Key << "solversEnabled" << YAML::Value << h.solversEnabled;
        out << YAML::Key << "localOcr" << YAML::Value << h.localOcr;
        writeAccounts("solvers", h.solvers);
        out << YAML::Key << "debridEnabled" << YAML::Value << h.debridEnabled;
        writeAccounts("debrid", h.debrid);
        out << YAML::Key << "proxy" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "cache" << YAML::Value << h.proxyCache;
        out << YAML::Key << "seed" << YAML::Value << h.proxyCacheSeed;
        out << YAML::Key << "floor" << YAML::Value << h.proxyFloor;
        out << YAML::Key << "maxSize" << YAML::Value << h.proxyMaxSize;
        out << YAML::Key << "partialDays" << YAML::Value << h.proxyPartialDays;
        out << YAML::Key << "cacheDir" << YAML::Value << h.proxyCacheDir.toStdString();
        out << YAML::Key << "deny" << YAML::Value << h.proxyDeny.toStdString();
        out << YAML::EndMap;
        out << YAML::Key << "proxyBuy" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "mode" << YAML::Value << h.proxyBuy;
        out << YAML::Key << "maxPrice" << YAML::Value << h.proxyBuyMaxPrice;
        out << YAML::Key << "rootlessCap" << YAML::Value << h.proxyBuyRootlessCap;
        out << YAML::Key << "dayCap" << YAML::Value << h.proxyBuyDayCap;
        out << YAML::Key << "samples" << YAML::Value << h.proxyBuySamples;
        out << YAML::EndMap;
        writeHosterUpload(out, h.upload);
        out << YAML::EndMap;
    }
    out << YAML::EndMap;

    // Indexers. After `notifications` for the same reason as the two blocks
    // above: encKey is only settled there. `url` is written back exactly as the
    // user typed it — the /api completion is a request-time decision, and
    // normalising on save would take away their ability to correct it.
    out << YAML::Key << "indexers" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "resultLimit" << YAML::Value << m_data->indexerResultLimit;
    out << YAML::Key << "maxPages" << YAML::Value << m_data->indexerMaxPages;
    out << YAML::Key << "timeoutSeconds" << YAML::Value << m_data->indexerTimeoutSeconds;
    out << YAML::Key << "capsRefreshDays" << YAML::Value << m_data->indexerCapsRefreshDays;
    out << YAML::Key << "enhanceFeed" << YAML::Value << m_data->indexerEnhanceFeed;
    out << YAML::Key << "feedFileLinks" << YAML::Value << m_data->indexerFeedFileLinks;
    out << YAML::Key << "accounts" << YAML::Value << YAML::BeginSeq;
    for (const auto& indexer : m_data->indexers) {
        out << YAML::BeginMap;
        out << YAML::Key << "name" << YAML::Value << indexer.name.toStdString();
        out << YAML::Key << "url" << YAML::Value << indexer.url.toStdString();
        out << YAML::Key << "kind" << YAML::Value
            << indexerKindToString(indexer.kind).toStdString();
        if (!indexer.apiKey.isEmpty() && !encKey.isEmpty()) {
            out << YAML::Key << "apiKeyEnc" << YAML::Value
                << aesEncryptToBase64(indexer.apiKey, encKey).toStdString();
        }
        if (indexer.timeoutMs != m_data->indexerTimeoutSeconds * 1000)
            out << YAML::Key << "timeoutMs" << YAML::Value << indexer.timeoutMs;
        out << YAML::Key << "enabled" << YAML::Value << indexer.enabled;
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;

    // Feeds. Optional fields written only when set, so a plain keyword feed's
    // block stays two lines and stays readable.
    if (!m_data->indexerFeeds.isEmpty()) {
        out << YAML::Key << "feeds" << YAML::Value << YAML::BeginSeq;
        for (const auto& feed : m_data->indexerFeeds) {
            out << YAML::BeginMap;
            out << YAML::Key << "name" << YAML::Value << feed.name.toStdString();
            out << YAML::Key << "kind" << YAML::Value
                << indexerFeedKindToString(feed.kind).toStdString();

            if (feed.kind == IndexerFeedKind::Url) {
                if (!feed.url.isEmpty() && !encKey.isEmpty()) {
                    // Encrypted, not written verbatim: the URL carries the API
                    // key as a query parameter.
                    out << YAML::Key << "urlEnc" << YAML::Value
                        << aesEncryptToBase64(feed.url, encKey).toStdString();
                }
                if (feed.network != IndexerFeedNetwork::Auto) {
                    out << YAML::Key << "network" << YAML::Value
                        << indexerFeedNetworkToString(feed.network).toStdString();
                }
            } else {
                if (!feed.query.isEmpty())
                    out << YAML::Key << "query" << YAML::Value << feed.query.toStdString();
                if (!feed.categories.isEmpty()) {
                    out << YAML::Key << "categories" << YAML::Value << YAML::Flow
                        << YAML::BeginSeq;
                    for (const int cat : feed.categories)
                        out << cat;
                    out << YAML::EndSeq;
                }
                if (!feed.indexers.isEmpty()) {
                    out << YAML::Key << "indexers" << YAML::Value << YAML::BeginSeq;
                    for (const auto& name : feed.indexers)
                        out << name.toStdString();
                    out << YAML::EndSeq;
                }
            }

            if (!feed.accept.isEmpty())
                out << YAML::Key << "accept" << YAML::Value << feed.accept.toStdString();
            if (!feed.reject.isEmpty())
                out << YAML::Key << "reject" << YAML::Value << feed.reject.toStdString();
            if (feed.minSize > 0)
                out << YAML::Key << "minSize" << YAML::Value << static_cast<long long>(feed.minSize);
            if (feed.maxSize > 0)
                out << YAML::Key << "maxSize" << YAML::Value << static_cast<long long>(feed.maxSize);
            if (feed.maxAgeDays > 0)
                out << YAML::Key << "maxAgeDays" << YAML::Value << feed.maxAgeDays;
            out << YAML::Key << "intervalMinutes" << YAML::Value << feed.intervalMinutes;
            if (feed.grabExisting)
                out << YAML::Key << "grabExisting" << YAML::Value << feed.grabExisting;
            if (feed.listOnly)
                out << YAML::Key << "listOnly" << YAML::Value << feed.listOnly;
            if (feed.historyLimit != IndexerFeed::kDefaultHistory)
                out << YAML::Key << "historyLimit" << YAML::Value << feed.historyLimit;
            if (feed.downloadCategory > 0)
                out << YAML::Key << "downloadCategory" << YAML::Value << feed.downloadCategory;
            out << YAML::Key << "enabled" << YAML::Value << feed.enabled;
            out << YAML::EndMap;
        }
        out << YAML::EndSeq;
    }

    out << YAML::EndMap;

    // Sonarr/Radarr bridge; API keys encrypted like the indexer keys (no key: dropped)
    out << YAML::Key << "arr" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "apiEnabled" << YAML::Value << m_data->arrApiEnabled;
    out << YAML::Key << "wantedPollMinutes" << YAML::Value << m_data->arrWantedPollMinutes;
    out << YAML::Key << "searchWaitSeconds" << YAML::Value << m_data->arrSearchWaitSeconds;
    out << YAML::Key << "instances" << YAML::Value << YAML::BeginSeq;
    for (const ArrInstance& a : m_data->arrInstances) {
        out << YAML::BeginMap;
        out << YAML::Key << "name" << YAML::Value << a.name.toStdString();
        out << YAML::Key << "kind" << YAML::Value << a.kind.toStdString();
        out << YAML::Key << "url" << YAML::Value << a.url.toStdString();
        if (!a.apiKey.isEmpty() && !encKey.isEmpty())
            out << YAML::Key << "apiKeyEnc" << YAML::Value << aesEncryptToBase64(a.apiKey, encKey).toStdString();
        out << YAML::Key << "enabled" << YAML::Value << a.enabled;
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;
    out << YAML::EndMap;

    // Gluetun control server
    out << YAML::Key << "gluetun" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "enabled" << YAML::Value << m_data->gluetunEnabled;
    out << YAML::Key << "url" << YAML::Value << m_data->gluetunUrl.toStdString();
    if (!m_data->gluetunApiKey.isEmpty() && !encKey.isEmpty())
        out << YAML::Key << "apiKeyEnc" << YAML::Value
            << aesEncryptToBase64(m_data->gluetunApiKey, encKey).toStdString();
    out << YAML::Key << "portTarget" << YAML::Value << m_data->gluetunPortTarget.toStdString();
    out << YAML::EndMap;

    // UI State is now in its own uistate.yml (managed by UiState class)

    out << YAML::EndMap;

    QByteArray bytes(out.c_str(), static_cast<qsizetype>(out.size()));
    bytes.append('\n');
    return bytes;
}

bool Preferences::writeStatsBackup(const Data& d, const QString& filePath)
{
    YAML::Emitter out;
    out << YAML::BeginMap;

    forEachCumulativeStat(d, [&out](const char* key, const auto& value) {
        out << YAML::Key << key << YAML::Value;
        emitStatValue(out, value);
    });
    forEachStatRecord(d, [&out](const char* key, const auto& value) {
        out << YAML::Key << key << YAML::Value << value;
    });
    out << YAML::Key << "statsLastReset" << YAML::Value << d.statsLastReset;

    out << YAML::EndMap;

    AtomicFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        logError(QStringLiteral("Failed to open statistics backup for writing: %1").arg(filePath));
        return false;
    }

    file.write(out.c_str(), static_cast<qint64>(out.size()));
    file.write("\n", 1);

    if (!file.commit()) {
        logError(QStringLiteral("Failed to commit statistics backup: %1").arg(filePath));
        return false;
    }

    return true;
}

bool Preferences::isShareableDirectory(const QString& dir, const QString& configDir,
                                       const QString& incomingDir,
                                       const QStringList& tempDirs)
{
    if (dir.isEmpty())
        return false;

    if (sameDirText(dir, configDir))
        return false;
    if (sameDirText(dir, incomingDir))
        return false;
    for (const QString& tmp : tempDirs)
        if (sameDirText(dir, tmp))
            return false;

    // Deliberately *not* rejecting the category incoming dirs, though they are
    // shared unconditionally too. This same predicate validates a category's
    // own path (MFC: srchybrid/CatDialog.cpp:163), so rejecting them here would
    // make every category fail to keep the folder it already has. A category
    // folder listed again under shared dirs is harmless: shouldBeShared()
    // matches it on the category rule first.
    return true;
}

QString Preferences::sanitizeWatchDir(const QString& dir, const QString& configDir,
                                      const QString& incomingDir,
                                      const QStringList& tempDirs)
{
    const QString trimmed = dir.trimmed();
    if (trimmed.isEmpty())
        return {};

    // Containment, not equality — unlike isShareableDirectory(). A shared folder
    // that merely sits beside the temp tree is fine; a *watched* one below it is
    // not, because the scanner would be reading .nzb files the daemon is itself
    // still writing, and would then move them out from under it.
    const auto isInside = [&trimmed](const QString& root) {
        if (root.isEmpty())
            return false;
        const QString cleanRoot = QDir::cleanPath(QDir(root).absolutePath());
        const QString cleanDir = QDir::cleanPath(QFileInfo(trimmed).absoluteFilePath());
        if (cleanDir.compare(cleanRoot, Qt::CaseInsensitive) == 0)
            return true;
        // The separator matters: a sibling "Temp Archive" must not match "Temp".
        return cleanDir.startsWith(cleanRoot + QLatin1Char('/'), Qt::CaseInsensitive);
    };

    if (isInside(configDir) || isInside(incomingDir))
        return {};
    for (const QString& tmp : tempDirs)
        if (isInside(tmp))
            return {};

    return trimmed;
}

QList<NewsServer> Preferences::sanitizeUsenetServers(const QList<NewsServer>& servers)
{
    QList<NewsServer> clean;
    clean.reserve(std::min<qsizetype>(servers.size(), kMaxUsenetServers));
    for (const auto& server : servers) {
        if (!server.isValid())
            continue;
        if (clean.size() >= kMaxUsenetServers)
            break;
        NewsServer entry = server;
        // what is none of the choices: the default, so a typo never weakens TLS
        if (entry.tlsMode > NntpTlsMode::StartTls)
            entry.tlsMode = NntpTlsMode::Implicit;
        if (entry.certVerification > NntpCertVerification::Strict)
            entry.certVerification = NntpCertVerification::Strict;
        if (entry.quotaKind > NntpQuotaKind::Block)
            entry.quotaKind = NntpQuotaKind::None;
        // 0 connections stays: the queue says so
        entry.maxConnections = std::clamp(entry.maxConnections, 0, kMaxUsenetConnections);
        entry.level = std::max(entry.level, 0);
        entry.group = std::max(entry.group, 0);
        entry.retention = std::max(entry.retention, 0);
        entry.quotaBytes = std::max<qint64>(entry.quotaBytes, 0);
        entry.quotaResetDay = std::clamp(entry.quotaResetDay, 1, 31);

        // Every account gets a stable id here, on the one path every writer and the
        // loader go through. The usage meter is keyed by it, and an id minted lazily
        // would be a fresh meter every restart until something saved the file.
        if (entry.accountId.isEmpty())
            entry.accountId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        clean.append(std::move(entry));
    }
    return clean;
}

QList<IndexerConfig> Preferences::sanitizeIndexers(const QList<IndexerConfig>& indexers)
{
    // Name is the identity here: it keys the caps cache on disk and the
    // GetIndexerCaps request, so two accounts sharing one would silently share a
    // cache file.
    QList<IndexerConfig> clean;
    QSet<QString> seen;
    for (const auto& entry : indexers) {
        if (!entry.isValid())
            continue;
        if (seen.contains(entry.key()))
            continue;
        seen.insert(entry.key());
        clean.append(entry);
        if (clean.size() >= kMaxIndexers)
            break;
    }
    return clean;
}

QList<DownloadCategory>
Preferences::sanitizeCategories(const QList<DownloadCategory>& cats, const QString& configDir,
                                const QString& incomingDir, const QStringList& tempDirs)
{
    QList<DownloadCategory> clean;
    clean.reserve(cats.size());

    for (const auto& cat : cats) {
        DownloadCategory entry = cat;
        entry.title = entry.title.trimmed();
        entry.incomingPath = entry.incomingPath.trimmed();

        if (clean.isEmpty()) {
            // Index 0 is the implicit "All" category. It carries no path of its
            // own — that is what makes incomingDirForCategory(0) resolve to the
            // global incoming dir, and it is why MFC's ShouldBeShared loop stops
            // at index 1 (srchybrid/SharedFileList.cpp:1394). MFC leaves it empty
            // at load and only fills it in from the GUI
            // (srchybrid/Preferences.cpp:2484, TransferWnd.cpp:156); keeping it
            // empty everywhere means there is no window where it is wrong.
            entry.incomingPath.clear();
            if (entry.title.isEmpty())
                entry.title = QStringLiteral("All");
            clean.append(entry);
            continue;
        }

        if (!entry.incomingPath.isEmpty()) {
            entry.incomingPath = QDir::cleanPath(QDir(entry.incomingPath).absolutePath());

            // A path eMule uses for its own storage, or one we cannot create,
            // degrades to the global incoming dir rather than losing the whole
            // category — MFC's exact fallback (srchybrid/Preferences.cpp:2478).
            // Stored as empty, not as a copy of incomingDir(): that way the
            // category follows the global dir if the user later moves it.
            if (!isShareableDirectory(entry.incomingPath, configDir, incomingDir, tempDirs)) {
                entry.incomingPath.clear();
            } else if (!QDir(entry.incomingPath).exists()
                       && !volumeMissing(entry.incomingPath)   // unplugged: kept, not made
                       && !QDir().mkpath(entry.incomingPath)) {
                logWarning(QStringLiteral(
                               "Category \"%1\": cannot use incoming directory %2 — "
                               "falling back to the global incoming directory")
                               .arg(entry.displayName(), entry.incomingPath));
                entry.incomingPath.clear();
            }
        }

        // A title is the only thing that makes a tab identifiable, so an entry
        // without one gets MFC's placeholder rather than being dropped: losing
        // a category silently renumbers every download behind it.
        if (entry.title.isEmpty())
            entry.title = entry.displayName();

        clean.append(entry);
        if (clean.size() >= kMaxCategories)
            break;
    }

    if (clean.isEmpty())
        clean.append(DownloadCategory{.title = QStringLiteral("All")});

    return clean;
}

bool Preferences::resolveI2pRouterPort()
{
    // bundled I2P router: picked once and kept, so its router identity stays reachable
    if (m_data->btI2pRouterPort != 0)
        return false;
    const uint16 btPort = m_data->btListenPort;
    m_data->btI2pRouterPort = randomPort([btPort](uint16 p) { return p != btPort && tcpPortFree(p) && udpPortFree(p); },
                                         kBtI2pRouterPortMin, kBtI2pRouterPortMax);
    return true;
}

QString Preferences::portableRoot(const QString& prefsFile)
{
    // only the copy's own file: a GUI attached to another profile's core reads that one
    if (prefsFile.isEmpty() || !AppConfig::isPortableProfile()
        || !AppConfig::sameDir(QFileInfo(prefsFile).absolutePath(), AppConfig::defaultConfigDir()))
        return {};
    return QDir::cleanPath(AppConfig::baseDir());
}

namespace {

constexpr Qt::CaseSensitivity kPathCase =
#ifdef Q_OS_WIN
    Qt::CaseInsensitive;
#else
    Qt::CaseSensitive;
#endif

/// Rest of @p path below @p dir ("" when equal), or nullopt when outside it.
std::optional<QString> pathBelow(const QString& path, const QString& dir)
{
    if (path.compare(dir, kPathCase) == 0)
        return QString();
    const QString prefix = dir.endsWith(u'/') ? dir : dir + u'/';
    if (!path.startsWith(prefix, kPathCase))
        return std::nullopt;
    return path.mid(prefix.size());
}

} // namespace

QString Preferences::fromPortablePath(const QString& path, const QString& root,
                                      const QString& oldRoot)
{
    if (path.isEmpty() || root.isEmpty())
        return path;
    const QString clean = QDir::cleanPath(QDir::fromNativeSeparators(path));
    if (QDir::isRelativePath(clean))
        return QDir::cleanPath(root + u'/' + clean);
    if (!oldRoot.isEmpty()) {
        if (const auto rest = pathBelow(clean, oldRoot))
            return rest->isEmpty() ? root : QDir::cleanPath(root + u'/' + *rest);
    }
    return path;
}

QString Preferences::toPortablePath(const QString& path, const QString& root)
{
    if (path.isEmpty() || root.isEmpty())
        return path;
    const QString clean = QDir::cleanPath(QDir::fromNativeSeparators(path));
    if (QDir::isRelativePath(clean))
        return path;
    const auto rest = pathBelow(clean, root);
    return !rest ? path : rest->isEmpty() ? QStringLiteral(".") : *rest;
}

} // namespace eMule
