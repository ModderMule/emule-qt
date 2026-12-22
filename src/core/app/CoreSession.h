#pragma once

/// @file CoreSession.h
/// @brief Lightweight timer driver that calls process() on core managers.
///
/// Drives DownloadQueue, UploadQueue, ListenSocket, KnownFileList,
/// SharedFileList, and Statistics at the correct intervals.
/// Creates and owns core upload pipeline components.

#include "net/BindAddress.h"
#include "net/ReachabilityWatch.h"
#include "portmap/PortMapTypes.h"
#include "utils/Types.h"

#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>

#include <memory>
#include <vector>

namespace eMule {

class Address;
class AddressWatch;
class ClientAnalyzer;
class ClientCreditsList;
class ConnectionChecker;
class ClientList;
class ClientUDPSocket;
class CollectionKeys;
class DownloadQueue;
class Endpoint;
class FriendList;
class IPFilter;
class IP2Country;
class GeoIpUpdater;
class IpFilterUpdater;
class LastCommonRouteFinder;
class KnownFileList;
class ListenSocket;
class GlobalSearchScheduler;
class SearchList;
class SeenFileIndex;
class ClientCensus;
class RouteCensus;
class DlpLoader;
namespace kad { class KadNodeCensus; }
namespace natt { class NatRendezvous; }
class ServerConnect;
class ServerList;
class SharedFileList;
struct PartMetPreload;
class Scheduler;
class Statistics;
class StatsHistory;
class UDPSocket;
class PortMapper;
struct PortMapRequest;
class UploadBandwidthThrottler;
class UploadDiskIOThread;
class PartFileWriteThread;
class PartFileSizeLookup;
class PowerShare;
class AICHSyncThread;
class HttpCacheManager;
class UploadQueue;

namespace kad { class Kademlia; }

class CoreSession : public QObject {
    Q_OBJECT

public:
    explicit CoreSession(QObject* parent = nullptr);
    ~CoreSession() override;

    /// Build the core, then load it in event-loop steps. Returns with every object
    /// in place and server.met read, but before the IP filter, clients.met, known.met,
    /// the shares and the part files are loaded and before any P2P socket is open — so the caller can open
    /// its control port at once. loaded() follows.
    void start();
    void stop();

    [[nodiscard]] kad::Kademlia* kademlia() const { return m_kademlia.get(); }
    /// nullptr without an upload queue of its own.
    [[nodiscard]] PowerShare* powerShare() const { return m_powerShare.get(); }
    [[nodiscard]] CollectionKeys* collectionKeys() const { return m_collectionKeys.get(); }

    /// Re-declare the desired port mappings. Call after anything that changes
    /// which ports need forwarding — notably the web server starting or
    /// stopping, which is what finally gives the webServerUPnP pref an effect.
    void updatePortMappings();

    /// Port the web server is bound to, 0 while it is down; the UPnP web mapping uses it
    void setWebServerPort(uint16 port) { m_webServerPort = port; }

    /// Follow the enableUPnP pref on a running session: start or drop the mapper,
    /// else re-declare the mappings. Call after a preference save.
    void applyPortMapPreferences();

    /// Move the listen sockets to the configured ports — only while no server, Kad
    /// or peer is connected. Call after a preference save.
    PortApplyResult applyListenPorts();
    /// Follow the disableEd2k pref: on = drop server, Kad and every peer connection;
    /// off = auto-connect as at start. Sockets stay bound (ed3k may share UDP).
    void applyEd2kDisabled();
    /// Ports the sockets are bound to (0 = closed).
    [[nodiscard]] uint16 boundTcpPort() const;
    [[nodiscard]] uint16 boundUdpPort() const;

    /// Skip the auto-connect at start(): the GUI's first start wizard is about to
    /// ask for the ports. Set before start().
    void setConnectHold(bool hold) { m_connectHold = hold; }
    [[nodiscard]] bool isConnectHeld() const { return m_connectHold; }
    /// #156 website eD2K port test for the reachability watch. May be set before start().
    void setReachabilityPortTest(std::function<void(ReachabilityWatch::PortTestDone)> portTest)
    {
        m_reachPortTest = std::move(portTest);
        if (m_reachWatch)
            m_reachWatch->setPortTest(m_reachPortTest);
    }
    /// End the hold and do the auto-connect that start() skipped.
    void releaseConnectHold();

    /// The bound-interface selection changed (preference edit) or may have (watchdog):
    /// re-resolve it, and when it differs close every socket and reopen on the new one.
    /// While it does not resolve the networks stay down; the daemon keeps running.
    /// Reopening binds the configured ports, so a port change rides along: the result
    /// says what became of it (Unchanged when the ports stayed the same).
    BindApplyReport applyBindSelection();
    [[nodiscard]] bool isNetworkSuspended() const { return m_netSuspended; }

    /// Internet down per the connection checker (#115); nullptr before finishStart().
    [[nodiscard]] const ConnectionChecker* connectionChecker() const { return m_connChecker.get(); }

    /// Listen ports that did not open at start(): portBindFailed fires before anyone
    /// can be connected to it.
    [[nodiscard]] const QList<int>& failedBindPorts() const { return m_failedBindPorts; }

    // -- Protocol handlers installed on the shared sockets ---------------------
    // Static and state-free, so the wiring below stays a one-liner and the
    // behaviour is reachable without standing up a whole session.

    /// OP_DIRECTCALLBACKREQ receive handler: a firewalled peer asks us to open the
    /// TCP connection. Guards on Kad running + us firewalled, the 19-byte minimum
    /// and the sender passing isGoodIP / ban / IP-filter, then creates or refreshes
    /// the client and dials it. Also drops a hash known at another IP and caps dials
    /// globally (kDirectCallbackGlobalMax per window). Wired to ClientUDPSocket::directCallbackReceived.
    static void handleDirectCallbackRequest(const Endpoint& senderEP,
                                            const uint8* data, uint32 size);
    /// Direct-callback dials across all senders: at most this many per window.
    static constexpr size_t kDirectCallbackGlobalMax = 10;
    static constexpr uint64 kDirectCallbackWindowMs = 60'000;
    /// Forget the global direct-callback window (tests fire many requests).
    static void resetDirectCallbackBudget();

    /// Our effective public IPv6 changed: queue an OP_CHANGE_CLIENT_IP for every
    /// connected peer that can use it. Marks only — the packet goes out when the
    /// upload queue or a source list next walks the client, so an address rotation
    /// never fans a write out to every socket at once. Also tells the server
    /// (OP_IPV6_UPDATE) when it takes that. Installed as AppContext::onPublicIPv6Changed.
    static void markPeersForIPChange(const Address& effective);

    /// mkpath Incoming + Temp dirs. The core's job, never the GUI's (#104). False if one failed.
    static bool ensureDataDirectories(const QString& incomingDir, const QStringList& tempDirs);

signals:
    /// Port-mapping status, whichever mapper instance is alive. Disabled when the
    /// pref switches it off.
    void portMapStatusChanged(eMule::PortMapStatus status);

    /// A listen port could not be opened (MFC IDS_MAIN_SOCKETERROR).
    void portBindFailed(int port);

    /// The file lists are complete and the networks are up (theApp.loading is off).
    void loaded();

    /// The start-up load moved on: "credits", "known-files", "shared-files",
    /// "part-files" or "network". Emitted before the stage runs.
    void loadStageChanged(const QString& stage);

    /// The first start wizard is done: the daemon starts the engines it held back.
    void connectHoldReleased();

private slots:
    void onTimer();
    /// One slice of the deferred load; re-posts itself until the last.
    void loadStep();
    /// One of m_startReads is back: loadStep() goes on when it waited.
    void startReadDone();

private:
    /// clientanalyzer.met in the config folder, apart from clients.met.
    [[nodiscard]] static QString clientAnalyzerPath();
    /// `<ConfigDir>/uploadqueue.met` — the Upload Queue Storage file.
    [[nodiscard]] static QString uploadQueuePath();

    /// Force-write the upload queue. Must run before any shutdownXxx(): shutdownClientInfra()
    /// destroys the ClientCredits objects the waiting clients read their wait times from.
    static void saveUploadQueueStore();

    void initUploadPipeline();
    void shutdownUploadPipeline();

    QTimer m_timer;
    uint32 m_tickCounter = 0;
    uint32 m_lastStatsFlushTick = 0;

    void initClientInfra();
    void initListenSocket();
    void shutdownClientInfra();
    void initDownloadQueue();
    void shutdownDownloadQueue();
    void initClientUDP();
    void shutdownClientUDP();
    void initKademlia();
    void wireKadListener();
    void shutdownKademlia();
    void initUSS();
    void shutdownUSS();
    void updateUSSParams();
    void initScheduler();
    void shutdownScheduler();
    void initStatistics();
    void shutdownStatistics();
    void initSearch();
    /// The seen-files store; needed by the share scan and by searches, whichever
    /// comes first.
    void ensureSeenFileIndex();
    /// Once per start, at a random time after the first full share scan: known.met and
    /// sharedfiles.dat records not seen for files.staleRecordDays go.
    void schedulePurgeStaleRecords();
    void purgeStaleRecords();
    void shutdownSearch();
    void initServerConnect();
    void shutdownServerConnect();
    /// Select our public IPv6 and emit the privacy-address advisory. The advisory is
    /// emitted here and nowhere else, which is what makes it once-per-run — the later
    /// refresh in ServerConnect::initLocalIP() runs on every reconnect and stays silent.
    void initLocalIPv6();
    /// "Randomize ports at startup": new TCP, UDP and BitTorrent ports from the range.
    void randomizeListenPorts();
    void autoUpdateServerList();
    /// One server.met URL; true = merged or unchanged (HTTP 304).
    bool autoUpdateServerListFrom(const QString& url);
    void initPortMapper();
    void shutdownPortMapper();
    void initReachabilityWatch();
    /// Collect the mappings that should currently exist. Reads the ports the
    /// sockets are actually bound to, not the preference values — with a random
    /// or zero configured port those differ, and mapping the pref would forward
    /// a port nothing is listening on.
    [[nodiscard]] std::vector<PortMapRequest> buildPortMapRequests() const;
    void stopWorkerThreads();
    /// What start() left for after the load: sockets, auto-connect, the tick.
    void finishStart();
    /// One pool job per temp dir; the start waits kSlowTempDirMs at most for them
    void listPartMetDirs();
    /// A temp dir's .part.met files read: loaded with the start's, or taken up when late
    void partMetDirListed(const QString& dir, std::vector<PartMetPreload> mets, qint64 tookMs);
    void suspendNetworking();
    void resumeNetworking();
    /// Server login after a resume, once the port had a moment to open (#156).
    void startResumeConnect();
    void onResumeConnectTimer();
    /// Prefs and Kad state into the connection checker; every second and on Kad events.
    void syncConnectionChecker();
    /// Internet down: hold eD2K (and, via theApp, BitTorrent + Usenet). Kad untouched.
    void onConnectionOfflineChanged(bool offline);
    /// No server, no Kad, no peer socket.
    [[nodiscard]] bool isNetworkIdle() const;
    void rememberAppliedPorts();
    /// A whole interface's addresses changed or one is still pending: each listening
    /// socket follows, without a reopen (#190).
    void syncListenAddresses();
    void reportBindFailure(int port);
    void publishListenPorts();
    void syncEd2kPorts();
    [[nodiscard]] static bool ed2kUdpWanted();

    BindAddress::Resolution m_appliedBind;   ///< what the open sockets were bound on
    QList<QHostAddress> m_appliedListen;     ///< listen addresses the sockets follow
    std::unique_ptr<AddressWatch> m_addressWatch;   ///< OS address events → applyBindSelection()
    bool m_netSuspended = false;
    bool m_resumeEd2k = false;   ///< reconnect to a server on resume
    bool m_resumeKad = false;    ///< restart Kad on resume
    bool m_connectHold = false;  ///< auto-connect deferred until releaseConnectHold()
    bool m_offlineResumeEd2k = false;   ///< reconnect eD2K when the internet is back
    static constexpr int kResumeConnectMinMs = 3'000;    ///< server login after a resume, at the earliest
    static constexpr int kResumeConnectMaxMs = 15'000;   ///< longest wait for a probing port mapper
    QTimer m_resumeConnectTimer;
    QElapsedTimer m_resumeConnectWait;
    bool m_ed2kOffApplied = false;      ///< disableEd2k as last applied

    enum class LoadStage { IpFilter, Credits, KnownFiles, SharedFiles, PartFiles, Network, Done };
    LoadStage m_loadStage = LoadStage::Done;
    std::vector<PartMetPreload> m_pendingPartMets;   ///< read on the pool, loadStep() parses
    std::size_t m_nextPartMet = 0;    ///< next of m_pendingPartMets to load
    bool m_partMetsListed = false;    ///< m_pendingPartMets came back from the pool
    bool m_partMetsAwaited = false;   ///< loadStep() stopped to wait for that
    QStringList m_partMetDirsPending; ///< temp dirs still being listed on the pool
    static constexpr int kSlowTempDirMs = 2'000;   ///< start goes on without a slower temp dir
    bool m_knownFilesLoaded = false;  ///< known.met was read: saving it is safe
    bool m_knownFilesAwaited = false; ///< loadStep() stopped to wait for known.met
    bool m_sharedFilesScanned = false;  ///< the share is listed: a shared-only save is safe
    bool m_creditsLoaded = false;     ///< same for clients.met
    int m_startReads = 0;             ///< start-up reads on workers (IP filter, credits) not back yet
    bool m_startReadsAwaited = false; ///< loadStep() stopped to wait for them
    // Preference values the sockets were last bound with (not the socket ports:
    // a configured 0 gets an OS-assigned one).
    QList<int> m_failedBindPorts;
    uint16 m_appliedTcpPort = 0;
    uint16 m_appliedUdpPort = 0;
    uint16 m_appliedServerUdpPort = 0;
    uint16 m_webServerPort = 0;       ///< bound web port, not the pref (may be taken by another instance)

    // Owned components
    std::unique_ptr<DownloadQueue> m_downloadQueue;
    std::unique_ptr<IPFilter> m_ipFilter;
    std::unique_ptr<IP2Country> m_ip2Country;
    std::unique_ptr<GeoIpUpdater> m_geoIpUpdater;
    std::unique_ptr<IpFilterUpdater> m_ipFilterUpdater;
    std::unique_ptr<KnownFileList> m_knownFileList;
    std::unique_ptr<SharedFileList> m_sharedFileList;
    std::unique_ptr<UploadQueue> m_uploadQueue;
    std::unique_ptr<PowerShare> m_powerShare;
    std::unique_ptr<HttpCacheManager> m_httpCache;
    std::unique_ptr<UploadBandwidthThrottler> m_uploadThrottler;
    std::unique_ptr<UploadDiskIOThread> m_uploadDiskIO;
    std::unique_ptr<PartFileWriteThread> m_partFileWriter;
    std::unique_ptr<PartFileSizeLookup> m_partFileSizeLookup;
    std::unique_ptr<AICHSyncThread> m_aichSync;
    std::unique_ptr<kad::Kademlia> m_kademlia;
    std::unique_ptr<ClientUDPSocket> m_clientUDP;
    std::unique_ptr<ClientCreditsList> m_clientCredits;
    std::unique_ptr<ClientAnalyzer> m_clientAnalyzer;
    std::unique_ptr<ClientList> m_clientList;
    std::unique_ptr<FriendList> m_friendList;
    std::unique_ptr<ListenSocket> m_listenSocket;
    std::unique_ptr<SearchList> m_searchList;
    std::unique_ptr<SeenFileIndex> m_seenFileIndex;
    std::unique_ptr<kad::KadNodeCensus> m_kadNodeCensus;
    std::unique_ptr<ClientCensus> m_clientCensus;
    std::unique_ptr<RouteCensus> m_routeCensus;
    std::unique_ptr<DlpLoader> m_dlp;
    std::unique_ptr<GlobalSearchScheduler> m_globalSearch;
    std::unique_ptr<ServerList> m_serverList;
    std::unique_ptr<ServerConnect> m_serverConnect;
    std::unique_ptr<natt::NatRendezvous> m_natRendezvous;
    std::unique_ptr<UDPSocket> m_serverUDP;
    std::unique_ptr<LastCommonRouteFinder> m_lastCommonRouteFinder;
    uint32 m_lastUSSMaxUpload = UINT32_MAX;   ///< last limit handed to it; a rise restarts its ramp
    std::unique_ptr<Scheduler> m_scheduler;
    std::unique_ptr<Statistics> m_statistics;
    std::unique_ptr<StatsHistory> m_statsHistory;
    std::unique_ptr<PortMapper> m_portMapper;
    std::unique_ptr<ConnectionChecker> m_connChecker;
    std::unique_ptr<ReachabilityWatch> m_reachWatch;
    std::function<void(ReachabilityWatch::PortTestDone)> m_reachPortTest;
    std::unique_ptr<CollectionKeys> m_collectionKeys;
};

} // namespace eMule
