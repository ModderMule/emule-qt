#pragma once

/// @file DaemonApp.h
/// @brief Orchestrator for the headless core daemon.
///
/// Owns CoreSession + IpcServer + CoreNotifierBridge.
/// Manages startup and shutdown sequence.

#include "BtShareGuard.h"
#include "BtUploadFilter.h"
#include "LandedFiles.h"
#include "MemoryLog.h"
#include "LogRelay.h"
#include "SharedFileOrigins.h"
#include "net/BindAddress.h"

#include <QList>
#include <QObject>
#include <QString>
#include <QSet>
#include <QTimer>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace eMule {
class ArchiveFill;
class PinnedRelay;
class KnownFile;

class BandwidthCoordinator;
class ScheduleNetworkBridge;
class CompletionRunner;
class DriveWatch;
class UsenetRetryGrabber;
class CoreSession;
class IpcListenWatch;
class ApiEventFeeder;
class ApiEventHub;
class DaemonApiBackend;
class ArrSearchBridge;
class ArrWanted;
class GluetunPortSync;
class DaemonEd3kWebBackend;
class DaemonIndexerWebBackend;
class DaemonHosterWebBackend;
class DaemonMetaGrabWebBackend;
class DaemonTorrentWebBackend;
class DaemonUsenetWebBackend;
class TranslationRouter;
class WebServer;

class IpcServer;
class CoreNotifierBridge;
class PowerManager;
class AutoUpdater;
class I2pRouter;

namespace usenet { class UsenetSession; }
namespace bt { class BtSession; class BtWatchFolder; struct BtSavedTorrent; struct BtSettings; }
namespace ed3k { class Ed3kSession; class Ed3kUsenetJoin; class UsenetJoinQueue; class Ed3kTorrentJoin; class Ed3kEd2kJoin; class Ed3kCandidates; class Ed3kAliasHelpers; class Ed3kShared; class Ed3kPowerShare; class SharedFileSource; class Ed3kFriends; class Ed3kBrowse; class Ed3kRooms; class Ed3kRoomDirectory; class Ed3kBootstrap; class Ed3kNames; class Ed3kSiteServer; class Ed3kMediaServer; class Ed3kCredit; class Ed3kUploads; class Ed3kFilters; class Ed3kChain; class Ed3kHosterJoin; class Ed3kProxy; class Ed3kProxyBuyer; class Ed3kLinkGrabber; class Ed3kFolderLinks; class Ed3kFolderLookup; class Ed3kHosterCatalog; class Ed3kJdResolver; class Ed3kJavaRuntime; class Ed3kFfmpegTool; class Ed3kResolverUpdater; class Ed3kDownloads; class Ed3kSearch; class Ed3kSets; class Ed3kLive; class Ed3kLiveBroadcast; class Ed3kPaid; class Ed3kPaidSeller; class Ed3kOwnSets; class Ed3kArchiveContents; class Ed3kHosterUpload; }
namespace indexer { class IndexerFeedList; class IndexerSearchList; }

class DaemonApp : public QObject {
    Q_OBJECT

public:
    explicit DaemonApp(QObject* parent = nullptr);
    ~DaemonApp() override;

    /// Start the core session and IPC server. Returns true on success.
    bool start();
    /// Why start() failed; empty after success.
    [[nodiscard]] QString startError() const { return m_startError; }
    /// Start without auto-connecting (--hold-connect). Before start().
    void setConnectHold(bool hold) { m_connectHold = hold; }
    /// IPC port from --port, not saved to prefs; 0 = prefs. Before start().
    void setIpcPortOverride(quint16 port) { m_ipcPortOverride = port; }
    /// --autoupdate[=hours]; @p hours 0 = version-check interval. Before start().
    void setAutoUpdate(bool on, int hours) { m_autoUpdateOn = on; m_autoUpdateHours = hours; }
    /// --autoupdate given and not in a container (the updater starts once loaded).
    [[nodiscard]] static bool autoUpdateEnabled();

    /// Quit, then have main() start the daemon again (new ports, same arguments).
    static void requestRestart();
    [[nodiscard]] static bool restartRequested() { return s_restartRequested; }

    /// Stop the IPC server and core session.
    void stop();
    /// stop() left libtorrent threads behind in reads on a slow disk, all data is written:
    /// the process must end with _Exit, not by returning from main()
    [[nodiscard]] bool leftThreads() const { return m_leftThreads; }
    /// Called with true before stop() waits for BitTorrent's last writes, false after: a
    /// wait that is expected and logged, no stall. Before stop().
    void setDiskWaitHook(std::function<void(bool waiting)> hook) { m_diskWaitHook = std::move(hook); }

    /// Returns true if both core session and IPC server are running.
    [[nodiscard]] bool isRunning() const;

    /// Access the web server (may be nullptr if not running).
    [[nodiscard]] WebServer* webServer() const { return m_webServer.get(); }
    /// "Log memory usage" was switched.
    void applyMemoryLog() { m_memoryLog.applyPreferences(); }
    /// The lists of landed files (estimate).
    [[nodiscard]] std::size_t landedListBytes() const
    {
        std::size_t bytes = m_usenetLanded.memoryBytes();
#ifdef EMULE_HAVE_ED3K
        bytes += m_hosterLanded.memoryBytes() + m_hosterHeld.memoryBytes();
#endif
        return bytes;
    }
    /// IPC listener (may be nullptr before start)
    [[nodiscard]] IpcServer* ipcServer() const { return m_ipcServer.get(); }

    /// The installed translator the web UI's languages go through. Not owned;
    /// set before start(). Without it the web UI is English.
    void setTranslationRouter(TranslationRouter* router) { m_translations = router; }

    /// Access the singleton instance (set during start, cleared on stop).
    [[nodiscard]] static DaemonApp* instance() { return s_instance; }
    /// Null until the core is loaded
    [[nodiscard]] const DriveWatch* driveWatch() const { return m_driveWatch.get(); }

    /// Access the core session (nullptr if not started).
    [[nodiscard]] CoreSession* coreSession() const { return m_coreSession.get(); }

    /// Access the Usenet engine (nullptr before start()).
    ///
    /// Owned here rather than by AppContext or CoreSession: both live in
    /// eMule::Core, and core must never depend on eMule::Usenet. The daemon is
    /// the first place that legitimately knows about both.
    [[nodiscard]] usenet::UsenetSession* usenetSession() const { return m_usenetSession.get(); }

    /// Access the shared indexer search session (nullptr before start()).
    ///
    /// Owned here for the same reason UsenetSession is: eMule::Indexer is a peer
    /// of core, not a part of it, and AppContext may not reach across.
    [[nodiscard]] indexer::IndexerSearchList* indexerSearches() const
    {
        return m_indexerSearches.get();
    }

    /// Return all buffered log entries with id > @p lastLogId.
    [[nodiscard]] static std::vector<Ipc::LogEntry> logsSince(int64_t lastLogId,
                                                              int channels = Ipc::kAllLogChannels);
    /// Id of the newest line per Ipc::LogChannel.
    [[nodiscard]] static std::array<int64_t, Ipc::kLogChannelCount> newestLogIds();

    /// Random token generated once per daemon process. GUI uses this to detect
    /// daemon restarts and reset its log checkpoints accordingly.
    [[nodiscard]] static QString sessionToken();

    /// Stage of the start-up load ("part-files", …), empty once it is over.
    [[nodiscard]] static QString loadStage();

    /// (Re)compose the Qt logging filter rules from the current logging prefs
    /// (verbose / kadVerboseLog / serverVerboseLog / bt-, hoster-, ed3k-, usenet-, sharedFilesVerboseLog) and apply them. Each debug
    /// subsystem is enabled independently so a single toggle can surface its
    /// channel without turning on the global verbose firehose. Also refreshes
    /// the per-subsystem emit-site gates (setServerVerboseLogging). Safe to call
    /// at startup and whenever a logging pref changes at runtime.
    static void applyLogFilterRules();

    /// Open or close the daemon's own log files (emulecored.log,
    /// emulecored_Verbose.log, _Kad, _Usenet, _Ed3k, _Ed3kKad, _Leecher in the config directory) to
    /// match the logToDiskCore pref. The GUI runs the same call for its own set —
    /// one switch per process, so a line's origin is never in doubt. Safe to call
    /// at startup and whenever the pref changes at runtime.
    static void applyLogFileSettings();

private:
    /// CoreSession::loaded: start what had to wait for the file lists.
    void onCoreLoaded();
    /// temp dirs gone at load (disk unplugged): looked for each minute, their downloads
    /// (eD2K, ed3k, hoster) taken up once back
    void watchTempDirs();
    /// One notice per drive that goes away with folders of ours on it
    void watchDrives();
    /// The first start wizard is done: start ed3k, BT, Usenet and hosters as it chose.
    void releaseEngines();
    /// --autoupdate: create and start the AutoUpdater.
    void startAutoUpdater();
    /// Tell every GUI whether the core is still reading its files, and which.
    void broadcastCoreLoading(bool loading);
    void startWebServer();
    void stopWebServer();
    void restartWebServer();
    void onWebServerConfigChanged();
    /// Sonarr/Radarr feed poller and Gluetun port sync follow the preferences.
    void applyArrAndGluetun();
    void onGluetunPort(quint16 port);

    /// Re-apply the news-server list after an Options save. Reached from any
    /// IPC client through IpcServer::usenetConfigChanged.
    void applyUsenetServers();
    /// Files never shared on eD2K/Kad and ed3k: ed3k plain copies, hoster and Usenet
    /// downloads while their share switch is off (#177)
    [[nodiscard]] bool neverShared(const QString& path) const;
    /// What the torrents and landed lists say of @p path.
    [[nodiscard]] SharedFileOrigins::Origins originsOfPath(const QString& path) const;
    /// Remembers the origins of a shared file by its hash.
    void noteSharedOrigin(KnownFile* file);
    /// The category of the torrent or landed download behind @p path, 0 = none. A landed
    /// one is handed out once.
    [[nodiscard]] int takeCategoryOfPath(const QString& path) const;
    /// A download put @p paths into place: the shared files there, now or once hashed, get
    /// its category unless they had one.
    void noteLandedCategory(const QStringList& paths, int category);
    /// The same for the shared files under @p pathKeys; refreshes their rows.
    void noteSharedOriginsOf(const QSet<QString>& pathKeys);
    /// Landed files kept out of eD2K (hoster/Usenet share switch off) to Ed3kShared for their
    /// `ed2k` ALIAS alone, and whether new eD2K hashes may be made (eD2K not disabled).
    void syncEd3kAliasOnly();

    /// Re-apply the BitTorrent settings after an Options save, starting or stopping
    /// the engine. Reached through IpcServer::btConfigChanged.
    void applyBtConfig();
    /// Starts or stops the bundled I2P router for @p settings' network state.
    void applyI2pRouter(const bt::BtSettings& settings);
    /// *.i2p HTTP requests (indexers, feeds, .torrent links): the router's HTTP proxy
    void applyI2pHttpRoute();
    /// BitTorrent off: the share guard learns the torrents from their resume data, so
    /// btShareMode and unfinished files still keep them out of the eD2K / ed3k share.
    /// Resume files read on a worker; dropped when BitTorrent started meanwhile.
    void guardSavedTorrents();
#ifdef EMULE_HAVE_BITTORRENT
    /// guardSavedTorrents()' read back: the guard learns @p saved, the share follows
    void guardTorrents(const QList<bt::BtSavedTorrent>& saved);
#endif

    /// Start, stop or restart the ed3k node after an ed3k* preference moved.
    /// Reached through IpcServer::ed3kConfigChanged.
    void applyEd3kConfig();

    /// Re-read the indexer account list after an Options save. Reached from any
    /// IPC client through IpcServer::indexerConfigChanged.
    void applyIndexerConfig();

    /// Turn the queue's signals into IPC push events.
    ///
    /// It lives here rather than in CoreNotifierBridge because the bridge is
    /// built on core signals and the queue is not a core object — routing it
    /// through the bridge would mean linking eMule::Usenet into a class whose
    /// whole job is core.
    void connectUsenetPushes();

    /// Turn the BitTorrent session's signals into IPC push events. Same reasoning
    /// as connectUsenetPushes.
    void connectBtPushes();

    /// Turn the search list's signals into IPC push events. Same reasoning as
    /// connectUsenetPushes: the bridge is built on core signals and these are
    /// not core objects.
    void connectIndexerPushes();

    /// Hand the feed poller somewhere to put an .nzb, and forward its status
    /// reports. The only place eMule::Indexer and eMule::Usenet meet.
    void connectIndexerFeedSink();

    void installLogForwarder();
    void removeLogForwarder();
    /// The last step of stop(): every queued file write lands; says what it waits for.
    void waitForFileWrites();
    static void logMessageHandler(QtMsgType type, const QMessageLogContext& context,
                                  const QString& msg);

    std::unique_ptr<CoreSession> m_coreSession;
    bool m_connectHold = false;
    /// --hold-connect: ed3k, BT, Usenet and hosters not started until the wizard is done
    bool m_enginesHeld = false;
    quint16 m_ipcPortOverride = 0;
    std::unique_ptr<IpcServer> m_ipcServer;
    std::unique_ptr<IpcListenWatch> m_ipcListenWatch;   ///< only for a host name listen value
    std::unique_ptr<CoreNotifierBridge> m_notifierBridge;
    QTimer* m_tempDirWatch = nullptr;
    QSet<QString> m_tempDirsGone;   ///< temp dirs missing at the last look
    bool m_tempDirLooking = false;
    std::unique_ptr<DriveWatch> m_driveWatch;
    /// Declared before m_webServer so the server that points at it dies first.
    std::unique_ptr<DaemonUsenetWebBackend> m_usenetWebBackend;
#ifdef EMULE_HAVE_BITTORRENT
    std::unique_ptr<DaemonTorrentWebBackend> m_torrentWebBackend;
#endif
    std::unique_ptr<DaemonHosterWebBackend> m_hosterWebBackend;
    std::unique_ptr<DaemonMetaGrabWebBackend> m_metaGrabWebBackend;
    std::unique_ptr<DaemonEd3kWebBackend> m_ed3kWebBackend;
    std::unique_ptr<DaemonIndexerWebBackend> m_indexerWebBackend;
    std::unique_ptr<DaemonApiBackend> m_apiBackend;
    /// Sonarr/Radarr Torznab searches + synthetic feed, and its Wanted poller
    std::unique_ptr<ArrSearchBridge> m_arrBridge;
    std::unique_ptr<ArrWanted> m_arrWanted;
    std::unique_ptr<GluetunPortSync> m_gluetun;
    /// Events for GET /api/v1/events; outlive a web-server restart.
    ApiEventHub* m_eventHub = nullptr;
    ApiEventFeeder* m_eventFeeder = nullptr;
    std::unique_ptr<WebServer> m_webServer;
    std::unique_ptr<usenet::UsenetSession> m_usenetSession;
    /// finished Usenet downloads in incoming: kept out of the share while usenetShareFiles is off
    LandedFiles m_usenetLanded;
    /// origins of shared files by hash, for the Shared Files network filter
    SharedFileOrigins m_sharedOrigins;
    QTimer m_sharedOriginsSave;
    MemoryLog m_memoryLog;
#ifdef EMULE_HAVE_BITTORRENT
    std::unique_ptr<bt::BtSession> m_btSession;
    /// .torrent files dropped into btWatchDir; before the session goes
    std::unique_ptr<bt::BtWatchFolder> m_btWatchFolder;
    /// files of unfinished torrents stay out of the share (#124)
    BtShareGuard m_btShareGuard;
    /// the torrents-only IP list (btIpFilter); before the session goes
    std::unique_ptr<BtUploadFilter> m_btUploadFilter;
    /// the bundled i2pd (btI2pMode 1); stopped after the session
    std::unique_ptr<I2pRouter> m_i2pRouter;
#endif
#ifdef EMULE_HAVE_ED3K
    /// hoster downloads in incoming: kept out of the share while ed3kHosterShareFiles is off
    LandedFiles m_hosterLanded;
    LandedFiles m_hosterHeld;   ///< downloaded through proxies, not proven (proxy.md §6.3): never shared
    /// The ed3k node (packmule); started after Usenet, stopped before it
    std::unique_ptr<ed3k::Ed3kSession> m_ed3kSession;
    /// the interface selection the node's own socket was pinned under (an adapter switch restarts it)
    BindAddress::Resolution m_ed3kBind;
    /// the usenet join (usenet-join-host.md): needs both sessions; dies before them
    std::unique_ptr<ed3k::UsenetJoinQueue> m_usenetJoinQueue;
    std::unique_ptr<ed3k::Ed3kUsenetJoin> m_usenetJoin;
    /// eMule's shared files over ed3k (pref ed3kShareFiles); dies before the session
    std::unique_ptr<ed3k::SharedFileSource> m_ed3kSharedSource;
    std::unique_ptr<ed3k::Ed3kShared> m_ed3kShared;
    /// ed3k friends and chat (Ed3kFriendsBridge); dies before the session
    std::unique_ptr<ed3k::Ed3kFriends> m_ed3kFriends;
    /// browsing shared files over ed3k, both ways; dies before the friends and the shared files
    std::unique_ptr<ed3k::Ed3kBrowse> m_ed3kBrowse;
    /// ed3k rooms (Ed3kRoomsBridge); dies before the session
    std::unique_ptr<ed3k::Ed3kRooms> m_ed3kRooms;
    /// rooms found, own listings; dies before the rooms
    std::unique_ptr<ed3k::Ed3kRoomDirectory> m_ed3kRoomDirectory;
    /// node list sources (pref ed3kNodeLists) and the asks of ed3k:nodes links; dies before the session
    std::unique_ptr<ed3k::Ed3kBootstrap> m_ed3kBootstrap;
    /// readable names and the local website server (Ed3kNamesBridge, pref ed3kSitePort); die before the session
    std::unique_ptr<ed3k::Ed3kNames> m_ed3kNames;
    std::unique_ptr<ed3k::Ed3kSiteServer> m_ed3kSites;
    /// sets by path over HTTP for chaintube web players (chaintube.md §5.6, pref ed3kMedia); opt-in
    std::unique_ptr<ed3k::Ed3kMediaServer> m_ed3kMedia;
    /// credits (Ed3kCreditBridge, prefs ed3kCredit*); dies before the session
    std::unique_ptr<ed3k::Ed3kCredit> m_ed3kCredit;
    /// the upload queue view (GetUploads), filter lists (Ed3kFiltersBridge), the chaintube
    /// chain (prefs ed3kChain*); die before the session
    std::unique_ptr<ed3k::Ed3kUploads> m_ed3kUploads;
    std::unique_ptr<ed3k::Ed3kPowerShare> m_ed3kPowerShare;
    std::unique_ptr<ed3k::Ed3kFilters> m_ed3kFilters;
    std::unique_ptr<ed3k::Ed3kChain> m_ed3kChain;
    /// plain ed3k downloads (Ed3kDownloadsBridge) and ed3k keyword search (SearchType::Ed3k
    /// through MetaSearchService); die before the session
    std::unique_ptr<ed3k::Ed3kDownloads> m_ed3kDownloads;
    std::unique_ptr<ed3k::Ed3kSearch> m_ed3kSearch;
    /// eD2K downloads fed from ed3k too (§14.4); dies before the session
    std::unique_ptr<ed3k::Ed3kEd2kJoin> m_ed2kJoin;
    /// candidate files (pref ed3kCandidates); dies before the join, the downloads and both sessions
    std::unique_ptr<ed3k::Ed3kCandidates> m_ed3kCandidates;
    /// an ed3k download's torrent, Usenet post and hoster links (its sets)
    std::unique_ptr<ed3k::Ed3kAliasHelpers> m_aliasHelpers;
    /// followed sets (their members through m_ed3kDownloads) and live streams (on the website
    /// server's port, Ed3kSetsBridge); die before the downloads and the website server
    /// paid subscriptions (Ed3kPaidBridge); the sets follow paid sets there: dies after them
    std::unique_ptr<ed3k::Ed3kPaid> m_ed3kPaid;
    std::unique_ptr<ed3k::Ed3kSets> m_ed3kSets;
    std::unique_ptr<ed3k::Ed3kLive> m_ed3kLive;
    /// selling paid scopes (Ed3kPaidSellerBridge); the broadcast asks it for offers: dies after it
    std::unique_ptr<ed3k::Ed3kPaidSeller> m_ed3kSeller;
    /// My ed3k Sets (Ed3kOwnSetsBridge, batch 15): sells through m_ed3kSeller; dies before it
    std::unique_ptr<ed3k::Ed3kOwnSets> m_ed3kOwnSets;
    /// live broadcasting from an HLS folder (Ed3kSetsBridge)
    std::unique_ptr<ed3k::Ed3kLiveBroadcast> m_ed3kLiveBroadcast;
    /// downloads from hoster links (hoster.md, Ed3kHosterBridge, prefs ed3kHoster*); dies before the session
    std::unique_ptr<ed3k::Ed3kHosterJoin> m_hosterJoin;
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    /// uploads to hosters (docs/hoster-upload.local.md §6) and the relay that pins lockerup to a bound interface
    std::unique_ptr<ed3k::Ed3kHosterUpload> m_hosterUpload;
    std::unique_ptr<PinnedRelay> m_uploadRelay;
#endif
    std::unique_ptr<ed3k::Ed3kProxyBuyer> m_proxyBuyer;   ///< downloads hoster files through others' proxies
    std::unique_ptr<ed3k::Ed3kProxy> m_hosterProxy;   ///< hoster proxy for ed3k downloaders (proxy.md)
    /// archive contents records (hoster.md §6.1, ArchiveContentsBridge); readers of the
    /// unpack hook stop on m_archiveCancel
    std::unique_ptr<ed3k::Ed3kArchiveContents> m_archiveContents;
    /// #224: Usenet volumes filled from archive entries on disk here
    std::unique_ptr<ArchiveFill> m_archiveFill;
    std::shared_ptr<std::atomic<bool>> m_archiveCancel = std::make_shared<std::atomic<bool>>(false);
    /// SET records of the folder links the grabber expanded (hoster.md §4); dies after it, before the join
    std::unique_ptr<ed3k::Ed3kFolderLinks> m_folderLinks;
    /// SET records of others for the folder links the grabber expands; the join asks it, dies as m_folderLinks
    std::unique_ptr<ed3k::Ed3kFolderLookup> m_folderLookup;
    /// the Link Grabber (hoster.md "Link Grabber"): links checked and edited before they become
    /// hoster downloads; dies before the join and the resolver
    std::unique_ptr<ed3k::Ed3kLinkGrabber> m_linkGrabber;
    std::unique_ptr<ed3k::Ed3kHosterCatalog> m_hosterCatalog;   ///< Add account dialogs' lists
    /// clipboard, linkGrabber, grabAll and findOnEd3k as last pushed (bits): a change pushes the status
    int m_hosterUiFlags = -1;
    /// once a second: the node's totals into the ed3k statistics (Ed3kBridge::sampleCounters)
    QTimer* m_ed3kStatsTimer = nullptr;
#ifdef EMULE_HAVE_HOSTER_JD
    /// the JDownloader sidecar and the Java runtime it runs on
    std::unique_ptr<ed3k::Ed3kJdResolver> m_jdResolver;
    std::unique_ptr<ed3k::Ed3kJavaRuntime> m_javaRuntime;
    /// ffmpeg + ffprobe for HLS/DASH hoster links: found or fetched when the resolver asks
    std::unique_ptr<ed3k::Ed3kFfmpegTool> m_ffmpegTool;
    /// newer resolver.zip from the update manifest (ed3kHosterAutoUpdate)
    std::unique_ptr<ed3k::Ed3kResolverUpdater> m_resolverUpdater;
    QString m_hosterSharedWarned;   ///< read-only sharedPluginDir already logged
    /// the java pref the last lookup was for
    QString m_javaLookedFor{QStringLiteral("\x01")};
#endif
    /// The ed3k chat options from the eD2K "Messages and Comments" prefs
    void applyEd3kChatOptions();
    /// ed3kBrowseAccess, ed3kBrowseAnon
    void applyEd3kBrowseOptions();
#ifdef EMULE_HAVE_BITTORRENT
    /// the torrent join (torrent-join.md Part C): needs both sessions; dies before them
    std::unique_ptr<ed3k::Ed3kTorrentJoin> m_torrentJoin;
#endif
#endif
    // Outside the ed3k guard: callers sit under EMULE_HAVE_HOSTER_JD too; no-ops without ed3k
    /// incomingDir and tempDirs into the ed3k downloads and sets: no restart
    void applyEd3kDirs();
    /// The hoster prefs into the join, the resolver and the Java lookup
    void applyHosterConfig();
    /// hoster uploads: prefs, accounts, network (proxy or pinned relay), rate
    void applyHosterUpload();
    /// where hoster traffic leaves (JD sidecar, lockerup): the bound interface, or none when
    /// @p direct (ed3kHosterDirect / ed3kHosterUploadDirect) skips the pin
    [[nodiscard]] static BindAddress::Resolution hosterBind(bool direct);
    /// Stops the ed3k node and its joins (restart: applyEd3kConfig()).
    void stopEd3kNode();
    /// A finished torrent's archive sets: read on a worker, contents records published
    /// (hoster.md §6.1). Not for private torrents.
    /// The torrent join's archive sets: contents published from its verify read, or not.
    void applyTorrentArchiveContents();
    /// Ed3kCandidates with its searches and hidden downloads
    void startEd3kCandidates();
    /// m_aliasHelpers, after the candidates (they leave its downloads alone)
    void startEd3kAliasHelpers();
    /// ed3kAnonEd2k/Torrent/Usenet/Hoster into the joins (hops.md §1): a change restarts the join
    void applyJoinKeys();
    /// eD2K/Usenet/BitTorrent share of the global limits; after both sessions
    std::unique_ptr<BandwidthCoordinator> m_bandwidth;
    std::unique_ptr<ScheduleNetworkBridge> m_scheduleNetwork;
    std::unique_ptr<CompletionRunner> m_completionRunner;   ///< Options > Automation
    std::unique_ptr<indexer::IndexerSearchList> m_indexerSearches;
    std::unique_ptr<indexer::IndexerFeedList> m_indexerFeeds;
    /// Replacement NZB for a failed indexer job (usenetRetryOtherNzb)
    std::unique_ptr<UsenetRetryGrabber> m_usenetRetry;
    std::unique_ptr<PowerManager> m_powerManager;
    bool m_autoUpdateOn = false;
    int m_autoUpdateHours = 0;
    std::unique_ptr<AutoUpdater> m_autoUpdater;
    TranslationRouter* m_translations = nullptr;
    bool m_running = false;
    bool m_leftThreads = false;
    std::function<void(bool)> m_diskWaitHook;
    QString m_startError;

    static DaemonApp* s_instance;
    static inline bool s_restartRequested = false;
    static QtMessageHandler s_previousHandler;
    static QString s_sessionToken;  ///< Random UUID for this daemon process lifetime.
    static QString s_loadStage;     ///< See loadStage().
};

} // namespace eMule
