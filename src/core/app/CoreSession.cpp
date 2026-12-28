#include "pch.h"
/// @file CoreSession.cpp
/// @brief Lightweight timer driver — calls process() on core managers.
///
/// Creates and wires the upload pipeline components on start().

#include "app/CoreSession.h"

#include <QCoreApplication>
#include <QPointer>
#include <QRandomGenerator>
#include <QThreadPool>
#include "crypto/AICHData.h"
#include "crypto/AICHHashSet.h"
#include "crypto/AICHSyncThread.h"
#include "net/AddressWatch.h"
#include "net/BindAddress.h"
#include "app/AppContext.h"
#include "ipfilter/IPFilter.h"
#include "geo/GeoIpUpdater.h"
#include "ipfilter/IpFilterUpdater.h"
#include "geo/IP2Country.h"
#include "client/ClientCensus.h"
#include "client/DlpLoader.h"
#include "client/ClientAnalyzer.h"
#include "client/ClientCredits.h"
#include "client/BuddyRelayBudget.h"
#include "client/ClientList.h"
#include "files/CollectionKeys.h"
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/PartFile.h"
#include "friends/FriendList.h"
#include "files/SharedFileList.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadLog.h"
#include "kademlia/KadFirewallTester.h"
#include "search/FakeFileDetector.h"
#include "search/GlobalSearchScheduler.h"
#include "search/SearchList.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadUDPKey.h"
#include "kademlia/KadUDPListener.h"
#include "net/Address.h"
#include "net/ClientUDPSocket.h"
#include "net/ConnectionChecker.h"
#include "net/ReachabilityWatch.h"
#include "net/HttpFileDownload.h"
#include "net/ListenSocket.h"
#include "net/LocalIPv6.h"
#include "net/UDPSocket.h"
#include "net/natt/AppNatEnv.h"
#include "net/natt/NatRendezvous.h"
#include "net/Packet.h"
#include "prefs/Preferences.h"
#include "stats/RouteCensus.h"
#include "stats/StatsHistory.h"
#include "utils/DiskPool.h"
#include "utils/HashReads.h"
#include "utils/ShutdownFlag.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "utils/PathUtils.h"
#include "utils/FolderMounts.h"
#include "utils/SafeFile.h"
#include "utils/TimeUtils.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "stats/Statistics.h"
#include "stats/StatsSnapshot.h"
#include "transfer/DownloadQueue.h"
#include "transfer/PowerShare.h"
#include "transfer/Scheduler.h"
#include "net/LastCommonRouteFinder.h"
#include "transfer/UploadBandwidthThrottler.h"
#include "transfer/UploadDiskIOThread.h"
#include "files/PartFileSizeLookup.h"
#include "files/PartFileWriteThread.h"
#include "httpcache/HttpCacheManager.h"
#include "transfer/UploadQueue.h"
#include "search/SeenFileIndex.h"
#include "kademlia/KadNodeCensus.h"
#include "transfer/UploadQueueStore.h"
#include "portmap/PortMapper.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QHostAddress>

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSet>
#include <QTimer>

#include <deque>
#include <functional>

namespace eMule {

namespace {

/// Key of the startup server.met download in Preferences::downloadValidators().
constexpr auto kServerMetValidatorKey = "servermet";

/// Ticks of the last direct-callback dials, all senders (sliding window). Main thread only.
std::deque<uint64> g_directCallbackDials;

/// Room for one more direct-callback dial in the global window? Takes it if so.
bool takeDirectCallbackBudget()
{
    const uint64 now = getTickCount();
    while (!g_directCallbackDials.empty()
           && now - g_directCallbackDials.front() >= CoreSession::kDirectCallbackWindowMs)
        g_directCallbackDials.pop_front();
    if (g_directCallbackDials.size() >= CoreSession::kDirectCallbackGlobalMax)
        return false;
    g_directCallbackDials.push_back(now);
    return true;
}

/// Some known client has @p hash but none of its addresses is @p sender.
/// v4 and v6 both count, so a dual-stack peer asking over its other family is fine.
bool hashKnownElsewhere(const uint8* hash, const Address& sender)
{
    if (isnulmd4(hash))
        return false;
    bool elsewhere = false;
    bool here = false;
    theApp.clientList->forEachClient([&](UpDownClient* c) {
        if (here || !c->hasValidHash() || !md4equ(c->userHash(), hash))
            return;
        if (c->userAddress() == sender || c->connectAddress() == sender || c->userIPv6() == sender)
            here = true;
        else
            elsewhere = true;
    });
    return elsewhere && !here;
}

} // namespace

CoreSession::CoreSession(QObject* parent)
    : QObject(parent)
{
    theApp.closing = false;
    m_timer.setInterval(100);
    connect(&m_timer, &QTimer::timeout, this, &CoreSession::onTimer);
    m_resumeConnectTimer.setSingleShot(true);
    connect(&m_resumeConnectTimer, &QTimer::timeout, this, &CoreSession::onResumeConnectTimer);
}

CoreSession::~CoreSession()
{
    theApp.onBindSelectionChanged = nullptr;
    theApp.applyListenPorts = nullptr;
    theApp.applyEd2kDisabled = nullptr;
    theApp.releaseConnectHold = nullptr;
    theApp.clearListeningPorts();
    theApp.closing = true;   // the saves below are the last ones: commit them
    stop();
    // Before every shutdownXxx(): shutdownClientInfra() destroys ClientCredits, and the
    // waiting clients point straight at those objects to compute their wait times. Saving
    // any later than this reads freed memory.
    saveUploadQueueStore();
    m_powerShare.reset();   // its lookups use Kad and the search list
    stopWorkerThreads();
    shutdownScheduler();
    if (theApp.reachabilityWatch == m_reachWatch.get())
        theApp.reachabilityWatch = nullptr;
    m_reachWatch.reset();
    shutdownPortMapper();
    shutdownKademlia();
    shutdownClientUDP();
    shutdownServerConnect();
    shutdownDownloadQueue();
    shutdownClientInfra();
    shutdownUSS();
    shutdownUploadPipeline();
    shutdownSearch();
    shutdownStatistics();
}

void CoreSession::start()
{
    if (thePrefs.randomizePortsAtStart())
        randomizeListenPorts();
    logInfo(QStringLiteral("Starting core — TCP port %1, UDP port %2")
                .arg(thePrefs.port()).arg(thePrefs.udpPort()));
    // Before initClientUDP (obfuscation key material), initServerConnect (CT_MOD_IP_V6
    // in the login packet) and initKademlia — all three read theApp.publicIPv6().
    initLocalIPv6();
    initStatistics();
    initUploadPipeline();
    initUSS();
    initClientInfra();
    initDownloadQueue();
    initSearch();
    initServerConnect();
    initKademlia();

    // The rest waits for the event loop, so the daemon's IPC port opens now and a
    // GUI gets the server list while the files are still being read. No P2P socket
    // before that is done: a peer asking for a file not loaded yet would be told
    // we do not have it.
    theApp.loading = true;
    // set now: a wizard may finish while the files load (finishStart then connects)
    theApp.releaseConnectHold = [this] { releaseConnectHold(); };
    m_loadStage = LoadStage::IpFilter;
    QTimer::singleShot(0, this, &CoreSession::loadStep);
}

void CoreSession::stop()
{
    m_timer.stop();
    // Mid-load: the pending step does nothing more
    m_loadStage = LoadStage::Done;
    theApp.loading = false;
}

BindApplyReport CoreSession::applyBindSelection()
{
    // Compared with what the sockets were opened on, not with the resolver's cache:
    // any socket asking in between has already refreshed that.
    BindAddress::refresh();
    const BindAddress::Resolution now = BindAddress::current();
    const bool allowed = now.state != BindAddress::State::Blocked;
    if (BindAddress::sameBinding(now, m_appliedBind) && m_netSuspended != allowed) {   // nothing new: still fine, or still waiting
        if (allowed)
            syncListenAddresses();   // an IPv6 address came or went: no reopen
        return {allowed ? BindApplyResult::Unchanged : BindApplyResult::Waiting};
    }
    m_appliedBind = now;
    const uint16 tcpBefore = m_appliedTcpPort;
    const uint16 udpBefore = m_appliedUdpPort;
    // Sockets pinned to the previous interface are dead or on the wrong one.
    if (!m_netSuspended)
        suspendNetworking();
    if (!allowed)   // applyListenPorts() records the ports for the resume
        return {BindApplyResult::Waiting};
    resumeNetworking();

    // resumeNetworking() opened the configured ports
    if (m_appliedTcpPort == tcpBefore && m_appliedUdpPort == udpBefore)
        return {BindApplyResult::Reopened};
    const bool tcpOk = boundTcpPort() == m_appliedTcpPort;
    const bool udpOk = boundUdpPort() == m_appliedUdpPort;   // 0 = off and closed
    if (tcpOk && udpOk)
        return {BindApplyResult::Reopened, PortApplyResult::Applied};

    // UDP switched on without a socket object: only a start creates one
    const bool udpToggled = (m_appliedUdpPort == 0) != (udpBefore == 0);
    // New port taken: that socket back to its old one, a socket that moved stays
    if (!tcpOk && m_listenSocket && !m_listenSocket->rebind(tcpBefore))
        logError(QStringLiteral("TCP listen socket is closed: port %1 could not be reopened")
                     .arg(tcpBefore));
    if (!udpOk && !udpToggled && m_clientUDP && !m_clientUDP->rebind(udpBefore))
        logError(QStringLiteral("Client UDP socket is closed: port %1 could not be reopened")
                     .arg(udpBefore));
    if (!tcpOk)
        m_appliedTcpPort = tcpBefore;
    if (!udpOk)
        m_appliedUdpPort = udpBefore;
    publishListenPorts();
    if (theApp.serverConnect) {
        ServerConnectConfig cfg = theApp.serverConnect->config();
        cfg.listenPort = boundTcpPort();
        theApp.serverConnect->setConfig(cfg);
    }
    updatePortMappings();
    if (tcpOk && udpToggled)
        return {BindApplyResult::Reopened, PortApplyResult::RestartRequired};
    logError(QStringLiteral("Port change failed (TCP %1, UDP %2) — port in use? Listening on "
                            "TCP %3, UDP %4.")
                 .arg(thePrefs.port()).arg(thePrefs.udpPort())
                 .arg(boundTcpPort()).arg(boundUdpPort()));
    return {BindApplyResult::Reopened, PortApplyResult::BindFailed};
}

void CoreSession::stopWorkerThreads()
{
    // Stop all worker threads BEFORE destroying any objects they reference.
    // The throttler thread calls sendFileAndControlData()/sendControlData() on
    // sockets; if those sockets are destroyed first we get use-after-free.
    if (m_uploadThrottler) {
        m_uploadThrottler->endThread();
        m_uploadThrottler->wait();
    }
    if (m_uploadDiskIO) {
        m_uploadDiskIO->endThread();
        m_uploadDiskIO->wait();
    }
    // Holds the shared list; gone before shutdownUploadPipeline() frees it.
    if (m_aichSync) {
        m_aichSync->requestStop();
        if (!HashReads::leave(m_aichSync.get()))
            (void)m_aichSync.release();   // still in a read on a slow drive
    }
    m_aichSync.reset();
    if (m_lastCommonRouteFinder) {
        m_lastCommonRouteFinder->endThread();
        m_lastCommonRouteFinder->wait();
    }
}

// ---------------------------------------------------------------------------
// initStatistics — create Statistics so global rates are tracked
// ---------------------------------------------------------------------------

void CoreSession::initStatistics()
{
    if (theApp.statistics)
        return;
    m_statistics = std::make_unique<Statistics>(this);
    m_statistics->init(thePrefs);
    theApp.statistics = m_statistics.get();

    // Graph history belongs to the daemon, not to whichever GUI happens to be
    // attached: it has to outlive a GUI restart and read the same for two GUIs.
    m_statsHistory = std::make_unique<StatsHistory>(this);
    theApp.statsHistory = m_statsHistory.get();
}

// ---------------------------------------------------------------------------
// shutdownStatistics — release Statistics
// ---------------------------------------------------------------------------

void CoreSession::shutdownStatistics()
{
    if (m_statsHistory && theApp.statsHistory == m_statsHistory.get())
        theApp.statsHistory = nullptr;
    m_statsHistory.reset();

    if (m_statistics && theApp.statistics == m_statistics.get())
        theApp.statistics = nullptr;
    m_statistics.reset();
}

// ---------------------------------------------------------------------------
// initUploadPipeline — create and wire upload components
// ---------------------------------------------------------------------------

QString CoreSession::uploadQueuePath()
{
    return QDir(thePrefs.configDir()).filePath(QString::fromLatin1(kUploadQueueFileName));
}

void CoreSession::saveUploadQueueStore()
{
    if (theApp.uploadQueue)
        static_cast<void>(theApp.uploadQueue->saveStoreNow(uploadQueuePath()));
}

void CoreSession::initUploadPipeline()
{
    // Create KnownFileList if not already set
    if (!theApp.knownFileList) {
        // Empty until loadStep() reads known.met
        m_knownFileList = std::make_unique<KnownFileList>();
        theApp.knownFileList = m_knownFileList.get();
    }

    // Create SharedFileList if not already set
    if (!theApp.sharedFileList) {
        m_sharedFileList = std::make_unique<SharedFileList>(theApp.knownFileList);
        theApp.sharedFileList = m_sharedFileList.get();
        m_sharedFileList->setHashFailureStorePath(
            QDir(thePrefs.configDir()).filePath(QString::fromLatin1(kHashFailureFileName)));
        m_sharedFileList->setDuplicateStorePath(
            QDir(thePrefs.configDir()).filePath(QString::fromLatin1(kDuplicateFileName)));
        m_sharedFileList->setKadPublishStorePath(
            QDir(thePrefs.configDir()).filePath(QString::fromLatin1(kKadPublishFileName)));

        // Wire server connect if available
        if (theApp.serverConnect)
            m_sharedFileList->setServerConnect(theApp.serverConnect);
    }

    // Create UploadDiskIOThread
    if (!m_uploadDiskIO) {
        m_uploadDiskIO = std::make_unique<UploadDiskIOThread>();
        m_uploadDiskIO->start();
    }

    // Create UploadBandwidthThrottler
    if (!m_uploadThrottler && !theApp.uploadBandwidthThrottler) {
        m_uploadThrottler = std::make_unique<UploadBandwidthThrottler>();
        theApp.uploadBandwidthThrottler = m_uploadThrottler.get();
        m_uploadThrottler->start();
    }

    // Create UploadQueue if not already set
    if (!theApp.uploadQueue) {
        m_uploadQueue = std::make_unique<UploadQueue>();
        theApp.uploadQueue = m_uploadQueue.get();

        // Wire components
        m_uploadQueue->setDiskIOThread(m_uploadDiskIO.get());
        m_uploadQueue->setThrottler(theApp.uploadBandwidthThrottler);
        m_uploadQueue->setSharedFileList(theApp.sharedFileList);
        m_powerShare = std::make_unique<PowerShare>(m_uploadQueue.get(), theApp.sharedFileList);
    }

    // HTTP Cache needs the upload queue to scan and the download queue to write
    // into, so it comes up last. It is always constructed — the preferences gate
    // what it does, not whether it exists, so a peer that flips the switch at
    // runtime does not need a restart.
    if (!theApp.httpCache) {
        m_httpCache = std::make_unique<HttpCacheManager>();
        theApp.httpCache = m_httpCache.get();
    }

    // Before the scan: a file hashed by it stores its AICH recovery set in known2.
    AICHRecoveryHashSet::setKnown2MetPath(
        thePrefs.configDir() + QChar(u'/') + QString::fromUtf16(kKnown2MetFilename));
}

// ---------------------------------------------------------------------------
// shutdownUploadPipeline — stop threads and release components
// ---------------------------------------------------------------------------

void CoreSession::shutdownUploadPipeline()
{
    // Stop HTTP Cache first: it holds fetch clients that point into the download
    // queue and reads the upload queue on a timer, so nothing below may go away
    // while its tick can still fire.
    if (m_httpCache)
        m_httpCache->stop();
    if (m_httpCache && theApp.httpCache == m_httpCache.get())
        theApp.httpCache = nullptr;
    m_httpCache.reset();

    // Stop disk IO thread
    if (m_uploadDiskIO) {
        m_uploadDiskIO->endThread();
        m_uploadDiskIO->wait();
    }

    // Stop bandwidth throttler
    if (m_uploadThrottler) {
        m_uploadThrottler->endThread();
        m_uploadThrottler->wait();
    }

    // While the shared list is still there: with "Remember downloaded files" off,
    // save() keeps only what is shared, and asked after the list was gone it kept
    // nothing -- every clean shutdown emptied known.met and the next start rehashed
    // the whole share. Stopped mid-load: the list is empty and would replace the
    // real known.met -- as would a shared-only save before the share was scanned.
    if (m_knownFileList && m_knownFilesLoaded
        && (m_sharedFilesScanned || thePrefs.rememberDownloadedFiles()))
        m_knownFileList->save();

    // Clear theApp pointers before destroying owned objects
    if (m_uploadQueue && theApp.uploadQueue == m_uploadQueue.get())
        theApp.uploadQueue = nullptr;
    if (m_sharedFileList && theApp.sharedFileList == m_sharedFileList.get())
        theApp.sharedFileList = nullptr;
    if (m_knownFileList && theApp.knownFileList == m_knownFileList.get())
        theApp.knownFileList = nullptr;
    if (m_uploadThrottler && theApp.uploadBandwidthThrottler == m_uploadThrottler.get())
        theApp.uploadBandwidthThrottler = nullptr;

    m_uploadQueue.reset();
    if (UploadDiskIOThread::leftReads())
        (void)m_uploadDiskIO.release();   // a read on a slow drive still uses it
    m_uploadDiskIO.reset();
    m_uploadThrottler.reset();
    m_sharedFileList.reset();
    m_knownFileList.reset();
}

// ---------------------------------------------------------------------------
// onTimer — called every 100ms
// ---------------------------------------------------------------------------

void CoreSession::onTimer()
{
    ++m_tickCounter;

    // Fast path — every 100ms tick
    if (theApp.downloadQueue)
        theApp.downloadQueue->process();
    if (theApp.uploadQueue)
        theApp.uploadQueue->process();
    // Self-gated: an OFFERFILES v1 server may take a packet every 500 ms.
    if (theApp.sharedFileList)
        theApp.sharedFileList->processServerPublish();

    // Slow path — every 10th tick (~1s)
    if (m_tickCounter % 10 == 0) {
        updateUSSParams();
        // Self-gated to once a minute. MFC calls its equivalent from
        // CDownloadQueue::Process (srchybrid/DownloadQueue.cpp:412).
        if (theApp.downloadQueue)
            theApp.downloadQueue->checkDiskspaceTimed();
        if (theApp.clientCredits) {
            const QString creditsPath = QDir(thePrefs.configDir()).filePath(
                QStringLiteral("clients.met"));
            theApp.clientCredits->process(creditsPath);  // auto-save every 13 min
        }
        if (theApp.clientAnalyzer && m_creditsLoaded)
            theApp.clientAnalyzer->process(clientAnalyzerPath(), getTickCount());  // every 18 min
        if (theApp.friendList)
            theApp.friendList->process(thePrefs.configDir());  // auto-save every 19 min
        if (theApp.listenSocket) {
            theApp.listenSocket->process();
            theApp.listenSocket->updateConnectionsStatus();
        }
        // not before the share is scanned with "Remember downloaded files" off: as in stop()
        if (theApp.knownFileList && (m_sharedFilesScanned || thePrefs.rememberDownloadedFiles()))
            theApp.knownFileList->process();
        if (theApp.sharedFileList)
            theApp.sharedFileList->process();
        // Waiting searches: sent once their network is up, given up on after a while.
        if (theApp.searchList)
            theApp.searchList->queue().tick();
        if (theApp.uploadQueue) {
            // One-shot load once ED2K or Kad is up, then a 10-minute autosave. Placed after
            // sharedFileList->process() because a restored waiter is dropped unless the file
            // it queued for is currently shared.
            theApp.uploadQueue->processStore(uploadQueuePath());
            if (m_powerShare)
                m_powerShare->process(getTickCount(), QDateTime::currentSecsSinceEpoch());
        }
        if (theApp.serverList) {
            const QString serverMetPath = QDir(thePrefs.configDir()).filePath(
                QStringLiteral("server.met"));
            theApp.serverList->process(serverMetPath);  // auto-save every 17 min (#28)
        }
        if (theApp.statistics) {
            float downRate = (theApp.downloadQueue && theApp.downloadQueue->hasActiveTransfers())
                ? static_cast<float>(theApp.downloadQueue->datarate()) / 1024.0f : 0.0f;
            // the rate holds ed3k's bytes too: its holders count (was: eD2K slots alone, ed3k-only showed 0)
            float upRate = (theApp.uploadQueue && (theApp.uploadQueue->hasActiveUploads() || theApp.uploadQueue->foreignSlots() > 0))
                ? static_cast<float>(theApp.uploadQueue->datarate()) / 1024.0f : 0.0f;
            theApp.statistics->updateConnectionStats(upRate, downRate);
            // Once a second, as MFC (srchybrid/UploadQueue.cpp:962) — the history
            // the "Average (x min)" series and the time averages are computed from.
            theApp.statistics->recordRate();
            theApp.statistics->compUpDatarateOverhead();
            theApp.statistics->compDownDatarateOverhead();

            // After the rates are recomputed, so a sample never carries last
            // second's figures. MFC drives its graphs from the same ladder
            // (srchybrid/UploadQueue.cpp:939-951).
            if (theApp.statsHistory)
                theApp.statsHistory->sample(
                    static_cast<uint32>(QDateTime::currentSecsSinceEpoch()));
        }
        if (theApp.clientList)
            theApp.clientList->process();
        if (theApp.natRendezvous)
            theApp.natRendezvous->process();
        if (theApp.serverConnect) {
            theApp.serverConnect->checkForTimeout();
            theApp.serverConnect->keepConnectionAlive();
        }
        if (theApp.scheduler) {
            if (thePrefs.schedulerEnabled())
                theApp.scheduler->check();
            else
                theApp.scheduler->stop();
        }

        // Server stat ping — one server per UDPSERVERSTATTIME (5s); each server
        // is re-asked at most every UDPSERVSTATREASKTIME (4.5h). This is what
        // populates serverKeyUDP / obfuscation ports for non-connected servers.
        if (theApp.serverList && theApp.serverConnect
            && theApp.serverConnect->isUDPSocketAvailable()
            && m_tickCounter % (UDPSERVERSTATTIME / 100) == 0) {
            theApp.serverList->serverStats();
        }

        // No port-mapping work on the tick ladder. Renewal is driven by one
        // timer per mapping, sized from the lifetime the router actually
        // granted. The old 30 s checkAndRefresh() ran synchronous SOAP right
        // here, so an unreachable router stalled the whole event loop.

        // Re-scan local IPv6 every ~5 min (3000 ticks). Without this the only triggers are
        // startup and a server connect, so a prefix renumber or a privacy-address rotation
        // goes unnoticed for as long as the session stays connected — and we keep
        // advertising an address we no longer hold. updatePublicIPv6() funnels into
        // noteEffectiveIPv6Change(), which is a no-op when the effective address is
        // unchanged, so the common case costs one interface scan.
        if (m_tickCounter % 3000 == 0)
            updatePublicIPv6(scanBoundIPv6());

        // Bound-interface watchdog. The pin already stops packets; this notices the
        // loss (or the return under a new index) and closes / reopens the sockets.
        if (m_tickCounter % 50 == 0 && (BindAddress::isConfigured() || m_netSuspended))
            applyBindSelection();

        // prefs may change over IPC, REST or MCP: picked up here, a no-op when unchanged
        syncConnectionChecker();

        // Bank the cumulative statistics periodically, so an unclean exit costs at
        // most one interval instead of the whole session. MFC does the same from
        // its upload timer (srchybrid/UploadQueue.cpp:1021). The flush is absolute
        // rather than additive, so repeating it changes nothing.
        if (const uint32 interval = thePrefs.statsSaveInterval();
            interval > 0 && theApp.statistics
            && m_tickCounter - m_lastStatsFlushTick >= interval * 10) {
            m_lastStatsFlushTick = m_tickCounter;
            flushCumulativeStats(thePrefs);
            thePrefs.saveInBackground();   // fsync off the main thread (#169)
        }
    }
}

// ---------------------------------------------------------------------------
// initUSS — create and start LastCommonRouteFinder (Upload SpeedSense)
// ---------------------------------------------------------------------------

void CoreSession::initUSS()
{
    if (m_lastCommonRouteFinder)
        return;

    m_lastCommonRouteFinder = std::make_unique<LastCommonRouteFinder>();
    theApp.lastCommonRouteFinder = m_lastCommonRouteFinder.get();

    connect(m_lastCommonRouteFinder.get(), &LastCommonRouteFinder::needMoreHosts,
            this, [this] {
        std::vector<uint32> ips;
        if (theApp.serverList) {
            for (const auto& srv : theApp.serverList->servers()) {
                if (!srv->ipAddress().isNull())
                    ips.push_back(srv->ipAddress().toNetworkUint32());
            }
        }
        if (theApp.clientList) {
            theApp.clientList->forEachClient([&ips](UpDownClient* c) {
                uint32 ip = c->connectAddress().toNetworkUint32();
                if (ip != 0)
                    ips.push_back(ip);
            });
        }
        logUssVerbose([&]() -> QString {
            return QStringLiteral("USS: Server and client lists offer %1 IPv4 hosts").arg(ips.size());
        });
        if (!ips.empty())
            m_lastCommonRouteFinder->addHostsToCheck(ips);
    });

    // MFC switches the option off when the route cannot be traced
    // (LastCommonRouteFinder.cpp:497). The finder is on its own thread: queued.
    connect(m_lastCommonRouteFinder.get(), &LastCommonRouteFinder::tracerouteGaveUp,
            this, [] { thePrefs.setDynUpEnabled(false); }, Qt::QueuedConnection);

    m_lastCommonRouteFinder->start();
    logDebug(QStringLiteral("Upload SpeedSense (USS) thread started"));
}

// ---------------------------------------------------------------------------
// shutdownUSS — stop and release LastCommonRouteFinder
// ---------------------------------------------------------------------------

void CoreSession::shutdownUSS()
{
    if (!m_lastCommonRouteFinder)
        return;

    m_lastCommonRouteFinder->endThread();
    m_lastCommonRouteFinder->wait();

    if (theApp.lastCommonRouteFinder == m_lastCommonRouteFinder.get())
        theApp.lastCommonRouteFinder = nullptr;
    m_lastCommonRouteFinder.reset();
}

// ---------------------------------------------------------------------------
// updateUSSParams — feed current prefs to the USS thread each second
// ---------------------------------------------------------------------------

void CoreSession::updateUSSParams()
{
    if (!m_lastCommonRouteFinder)
        return;

    USSParams p;
    p.enabled = thePrefs.isDynUpEnabled();
    // The pref is "percent of the lowest ping"; the controller wants the rise over it.
    const int tolerance = thePrefs.dynUpPingTolerance();
    p.pingTolerance = tolerance > 100 ? (tolerance - 100) / 100.0 : 0.0;
    p.pingToleranceMilliseconds = static_cast<uint32>(thePrefs.dynUpPingToleranceMs());
    p.useMillisecondPingTolerance = thePrefs.dynUpUseMillisecondPingTolerance();
    p.goingUpDivider = static_cast<uint32>(thePrefs.dynUpGoingUpDivider());
    p.goingDownDivider = static_cast<uint32>(thePrefs.dynUpGoingDownDivider());
    p.numberOfPingsForAverage = static_cast<uint32>(thePrefs.dynUpNumberOfPings());
    p.minUpload = thePrefs.minUpload();  // KB/s — setPrefs() converts to bytes/s
    // the limit, else the capacity, else the UNLIMITED sentinel USSParams uses
    p.maxUpload = thePrefs.uploadLineKB();
    p.curUpload = theApp.uploadQueue ? theApp.uploadQueue->datarate() : 0;

    // A raised limit is reached faster. MFC PPgConnection.cpp:244-246.
    if (p.enabled && p.maxUpload > m_lastUSSMaxUpload)
        m_lastCommonRouteFinder->initiateFastReactionPeriod();
    m_lastUSSMaxUpload = p.maxUpload;

    m_lastCommonRouteFinder->setPrefs(p);
}

// ---------------------------------------------------------------------------
// initServerConnect — create ServerList + ServerConnect, load server.met
// ---------------------------------------------------------------------------

void CoreSession::initServerConnect()
{
    if (m_serverList || m_serverConnect)
        return;

    // 1. Create ServerList and load server.met
    m_serverList = std::make_unique<ServerList>();
    theApp.serverList = m_serverList.get();

    m_serverList->init(thePrefs.configDir());

    // 1a. A newly loaded filter file re-checks the list (IPC reload, any loadFromFile).
    // MFC: CPPgSecurity::OnReloadIPFilter() → RemoveAllFilteredServers().
    if (theApp.ipFilter)
        connect(theApp.ipFilter, &IPFilter::filterLoaded, m_serverList.get(),
                [list = m_serverList.get()](int) { list->removeFilteredServers(); });
    // 1a'. Any filter change cuts connected peers it blocks now (#177): accept and
    // connect check the filter, an open connection never did again. Queued: a reload
    // clears first, and the IPC handler that edits the list is still running.
    if (theApp.ipFilter)
        connect(theApp.ipFilter, &IPFilter::filterChanged, m_serverList.get(), [] {
            if (theApp.clientList)
                theApp.clientList->disconnectFilteredClients();
        }, Qt::QueuedConnection);

    // 1b. Auto-update server list from URL if configured
    if (thePrefs.autoUpdateServerList())
        autoUpdateServerList();

    // 2. Create ServerConnect
    m_serverConnect = std::make_unique<ServerConnect>(*m_serverList);
    theApp.serverConnect = m_serverConnect.get();

    // 3. Build config from preferences
    ServerConnectConfig cfg;
    cfg.safeServerConnect     = thePrefs.safeServerConnect();
    cfg.autoConnectStaticOnly = thePrefs.autoConnectStaticOnly();
    cfg.useServerPriorities   = thePrefs.useServerPriorities();
    cfg.reconnectOnDisconnect = thePrefs.reconnect();
    cfg.addServersFromServer  = thePrefs.addServersFromServer();
    cfg.cryptLayerPreferred   = thePrefs.cryptLayerRequested();
    cfg.cryptLayerRequired    = thePrefs.cryptLayerRequired();
    cfg.cryptLayerEnabled     = thePrefs.cryptLayerSupported();
    cfg.serverKeepAliveTimeout = thePrefs.serverKeepAliveTimeout();
    cfg.userHash              = thePrefs.userHash();
    cfg.userNick              = thePrefs.nick();
    cfg.listenPort            = thePrefs.port();
    cfg.smartLowIdCheck       = thePrefs.smartLowIdCheck();
    cfg.preferIPv6OnLowID     = thePrefs.serverPreferIPv6();
    cfg.natTraversal          = thePrefs.natTraversal();
    cfg.bindAddress           = BindAddress::ipv4Literal();
    cfg.emuleVersionTag       = (static_cast<uint32>(SEND_EMULE_VERSION_MJR) << 17)
                              | (static_cast<uint32>(SEND_EMULE_VERSION_MIN) << 10)
                              | (static_cast<uint32>(SEND_EMULE_VERSION_UPD) <<  7);
    m_serverConnect->setConfig(cfg);

    // 3a. LowID<->LowID rendezvous; server notices reach it through ServerConnect.
    m_natRendezvous = std::make_unique<natt::NatRendezvous>(std::make_unique<natt::AppNatEnv>());
    theApp.natRendezvous = m_natRendezvous.get();
    connect(m_serverConnect.get(), &ServerConnect::natServerPacket, m_natRendezvous.get(),
            [hub = m_natRendezvous.get()](uint8 opcode, const QByteArray& payload) {
                hub->handleServerTcp(opcode, payload);
            });

    // 4. Wire SharedFileList and DownloadQueue to ServerConnect
    if (theApp.sharedFileList)
        theApp.sharedFileList->setServerConnect(theApp.serverConnect);
    if (theApp.downloadQueue)
        theApp.downloadQueue->setServerConnect(theApp.serverConnect);

    // 5. Create and bind server UDP socket — skip when serverUDPPort==0 (disabled).
    //    Matches MFC CServerConnect (srchybrid/ServerConnect.cpp:466).
    if (thePrefs.serverUDPPort() != 0) {
        m_serverUDP = std::make_unique<UDPSocket>(this);
        if (!thePrefs.disableEd2k() && !m_serverUDP->create() && BindAddress::outboundAllowed())
            logWarning(QStringLiteral("Failed to bind server UDP socket"));
        m_serverConnect->setUDPSocket(m_serverUDP.get());
    }

    // 6. Wire TCP search results → SearchList
    connect(m_serverConnect.get(), &ServerConnect::searchResultReceived,
            this, [](const uint8* data, uint32 size, bool /*moreResults*/) {
                if (!theApp.searchList)
                    return;
                auto* srv = theApp.serverConnect ? theApp.serverConnect->currentServer() : nullptr;
                const auto answer = theApp.searchList->processSearchAnswer(data, size, true,
                    srv ? Endpoint(theApp.serverConnect->sessionAddress(), srv->port()) : Endpoint());
                if (answer.stale)
                    return;   // a stopped search's: the running one still waits for its own

                // The local server has answered — a global search may now start
                // walking the rest of the list. MFC: CSearchResultsWnd::LocalEd2kSearchEnd
                // (srchybrid/SearchResultsWnd.cpp:455-470).
                if (theApp.globalSearch)
                    theApp.globalSearch->onLocalAnswerReceived();
                // ... and a plain server search is done: the next one may go.
                theApp.searchList->queue().onServerAnswer(answer.moreResults, answer.results,
                                                          answer.newFiles);
            });

    // A search asked for before the server was there goes out now.
    connect(m_serverConnect.get(), &ServerConnect::connectedToServer, this, [](Server*) {
        if (theApp.searchList) {
            theApp.searchList->resetTcpAnswerTracking();
            theApp.searchList->queue().onServerConnected();
        }
        // A new server knows other sources: every download asks it, whatever the
        // old one was asked and when (MFC srchybrid/ServerSocket.cpp:353).
        if (theApp.downloadQueue)
            theApp.downloadQueue->resetLocalServerRequests();
    });

    // Losing the server connection ends a running global search, as in MFC
    // CServerConnect::ConnectionFailed (srchybrid/ServerConnect.cpp:346).
    connect(m_serverConnect.get(), &ServerConnect::disconnectedFromServer,
            this, [] {
                if (theApp.globalSearch)
                    theApp.globalSearch->cancel();
                // A server search still waiting for its answer asks the next server.
                if (theApp.searchList) {
                    theApp.searchList->resetTcpAnswerTracking();
                    theApp.searchList->queue().onServerDisconnected();
                }
            });

    // A server search sent on the IPv4 session is answered by nobody after the IPv6
    // handover: ask again on the new session.
    connect(m_serverConnect.get(), &ServerConnect::sessionHandedOver, this, [] {
        if (theApp.searchList) {
            theApp.searchList->resetTcpAnswerTracking();
            theApp.searchList->queue().onServerDisconnected();
        }
    });

    // 7. Wire UDP global search results → SearchList
    connect(m_serverUDP.get(), &UDPSocket::globalSearchResult,
            this, [](const uint8* data, uint32 size, const Endpoint& server) {
                if (theApp.searchList) {
                    // The answer arrives from the server's UDP port (TCP+4); the
                    // SearchFile must record the real TCP port so it keys against
                    // the server-list entry. MFC: CUDPSocket::ProcessPacket() —
                    // UDPSocket.cpp:237 (passes nUDPPort - 4).
                    const auto port = static_cast<uint16>(server.port() - 4);
                    theApp.searchList->processUDPSearchAnswer(data, size, true,
                                                              Endpoint(server.address(), port));
                }
            });

    // 8. Wire UDP server status replies → ServerList
    // Carries the server's UDP obfuscation key and ports, which we need before
    // global UDP search can be obfuscated against that server.
    connect(m_serverUDP.get(), &UDPSocket::serverStatusResult,
            this, [](const uint8* data, uint32 size, const Endpoint& server) {
                if (theApp.serverList)
                    theApp.serverList->processStatusResponse(data, size, server);
            });

    // 8b. Wire UDP global-source replies (OP_GLOBFOUNDSOURCES) → DownloadQueue.
    // Sources are attributed to the answering server (the `from` endpoint), not
    // the currently-connected one, since any queried server may reply.
    connect(m_serverUDP.get(), &UDPSocket::globalFoundSources,
            this, [](const uint8* data, uint32 size, const Endpoint& from) {
                if (theApp.downloadQueue)
                    theApp.downloadQueue->addUDPGlobalSources(data, size, from);
            });

    // 8c. Wire UDP server-description replies (OP_SERVER_DESC_RES) → ServerList,
    // refreshing name/description/version learned over UDP.
    connect(m_serverUDP.get(), &UDPSocket::serverDescResult,
            this, [](const uint8* data, uint32 size, const Endpoint& from) {
                if (theApp.serverList)
                    theApp.serverList->processDescResponse(data, size, from);
            });

    // The auto-connect is finishStart()'s: nothing dials before the files are loaded.
}

// ---------------------------------------------------------------------------
// autoUpdateServerList — download server.met from the configured URLs and merge
// ---------------------------------------------------------------------------

void CoreSession::autoUpdateServerList()
{
    // MFC CServerList::AutoUpdate: the addresses.dat URLs in order, until one works
    for (const QString& url : thePrefs.serverListURLs())
        if (autoUpdateServerListFrom(url))
            return;
    logWarning(QStringLiteral("No server list URL could be downloaded"));
}

bool CoreSession::autoUpdateServerListFrom(const QString& url)
{
    // Deliberately blocking, same as MFC's modal download: our caller connects to a
    // server immediately afterwards, so the merge below has to have happened first.
    // Compressed mirrors are unwrapped transparently.
    HttpFileDownload::Options opts;
    opts.preferredNames = {QStringLiteral("server.met")};
    opts.timeoutMs = 10000;
    // Unlike MFC, an unchanged list (HTTP 304) is not merged again. Only while the
    // list it was merged into still holds servers: a wiped server.met fetches in full.
    if (m_serverList->serverCount() > 0)
        opts.validators = thePrefs.downloadValidators(QString::fromLatin1(kServerMetValidatorKey), url);
    if (opts.validators.isEmpty())
        logInfo(QStringLiteral("Auto-updating server list from %1").arg(url));
    else
        logDebug(QStringLiteral("Checking server list %1 for changes").arg(url));

    const HttpFileDownload::Result r = HttpFileDownload::fetchBlocking(QUrl(url), opts);
    if (!r.ok) {
        logWarning(QStringLiteral("Failed to download server list %1: %2").arg(url, r.error));
        return false;
    }
    if (r.notModified) {
        logDebug(QStringLiteral("Server list is up to date"));
        return true;
    }
    const QByteArray& data = r.data;
    if (data.isEmpty()) {
        logWarning(QStringLiteral("Downloaded server list %1 is empty").arg(url));
        return false;
    }

    // Save to temp file and merge
    const QString downloadPath = QDir(thePrefs.configDir()).filePath(
        QStringLiteral("server_met.download"));
    QFile file(downloadPath);
    if (!file.open(QIODevice::WriteOnly)) {
        logWarning(QStringLiteral("Failed to save downloaded server list"));
        return false;
    }
    file.write(data);
    file.close();

    const size_t before = m_serverList->serverCount();
    const bool merged = m_serverList->addServerMetToList(downloadPath, true);
    const size_t added = m_serverList->serverCount() - before;
    if (merged)
        logInfo(QStringLiteral("Server list updated: %1 new servers added").arg(added));
    else
        logWarning(QStringLiteral("Server list %1 is no server.met").arg(url));
    // A list that did not parse must be fetched in full next time
    thePrefs.setDownloadValidators(QString::fromLatin1(kServerMetValidatorKey), url,
                                   merged ? r.validators : HttpValidators{});

    QFile::remove(downloadPath);
    return merged;
}

// ---------------------------------------------------------------------------
// shutdownServerConnect — disconnect, save, and release
// ---------------------------------------------------------------------------

void CoreSession::shutdownServerConnect()
{
    if (m_serverConnect) {
        if (m_serverConnect->isConnected() || m_serverConnect->isConnecting())
            m_serverConnect->disconnect();
        m_serverConnect->setUDPSocket(nullptr);
    }
    m_serverUDP.reset();

    // Save server.met
    if (m_serverList) {
        const QString serverMetPath = QDir(thePrefs.configDir()).filePath(
            QStringLiteral("server.met"));
        m_serverList->saveServerMet(serverMetPath);
    }

    // Unwire SharedFileList
    if (theApp.sharedFileList && theApp.serverConnect == m_serverConnect.get())
        theApp.sharedFileList->setServerConnect(nullptr);

    // Clear theApp pointers before destroying
    if (theApp.natRendezvous == m_natRendezvous.get())
        theApp.natRendezvous = nullptr;
    m_natRendezvous.reset();
    if (m_serverConnect && theApp.serverConnect == m_serverConnect.get())
        theApp.serverConnect = nullptr;
    if (m_serverList && theApp.serverList == m_serverList.get())
        theApp.serverList = nullptr;

    m_serverConnect.reset();
    m_serverList.reset();
}

// ---------------------------------------------------------------------------
// initClientInfra — create ClientList, credits, friends (the listen socket is
// initListenSocket(), after the load)
// ---------------------------------------------------------------------------

void CoreSession::initClientInfra()
{
    // IP filter; loadStep() reads the file
    if (!theApp.ipFilter) {
        m_ipFilter = std::make_unique<IPFilter>();
        m_ipFilter->setFollowsEnableSwitch(true);
        theApp.ipFilter = m_ipFilter.get();
    }
    // Scheduled "Update from URL"; loadStep() reads the file first
    if (!theApp.ipFilterUpdater) {
        m_ipFilterUpdater = std::make_unique<IpFilterUpdater>(theApp.ipFilter, thePrefs.configDir());
        theApp.ipFilterUpdater = m_ipFilterUpdater.get();
        m_ipFilterUpdater->start();
    }

    // Country flags: open the GeoLite2 db and keep it fresh
    if (!theApp.ip2Country) {
        m_ip2Country = std::make_unique<IP2Country>();
        theApp.ip2Country = m_ip2Country.get();
        m_geoIpUpdater = std::make_unique<GeoIpUpdater>(m_ip2Country.get(), thePrefs.configDir());
        theApp.geoIpUpdater = m_geoIpUpdater.get();
        m_geoIpUpdater->start();
    }

    // Node and client census: next to the statistics backup it is reset and restored with
    if (!theApp.kadNodeCensus) {
        m_kadNodeCensus = std::make_unique<kad::KadNodeCensus>(
            QFileInfo(thePrefs.cumulativeStatsBackupPath()).absolutePath());
        theApp.kadNodeCensus = m_kadNodeCensus.get();
    }
    if (!theApp.clientCensus) {
        m_clientCensus = std::make_unique<ClientCensus>(
            QFileInfo(thePrefs.cumulativeStatsBackupPath()).absolutePath());
        theApp.clientCensus = m_clientCensus.get();
    }
    if (!theApp.routeCensus) {
        m_routeCensus = std::make_unique<RouteCensus>(
            QFileInfo(thePrefs.cumulativeStatsBackupPath()).absolutePath());
        theApp.routeCensus = m_routeCensus.get();
    }

    // Anti-leecher rules (eMule Xtreme DLP); loaded even when off so the switch needs no restart
    if (!theApp.dlp) {
        m_dlp = std::make_unique<DlpLoader>();
        m_dlp->load();
        theApp.dlp = m_dlp.get();
    }

    if (!theApp.clientList) {
        m_clientList = std::make_unique<ClientList>(this);
        theApp.clientList = m_clientList.get();
    }

    if (!theApp.clientCredits) {
        // loadStep() reads clients.met
        m_clientCredits = std::make_unique<ClientCreditsList>();
        theApp.clientCredits = m_clientCredits.get();
    }

    if (!theApp.clientAnalyzer) {
        // loadStep() reads clientanalyzer.met next to clients.met
        m_clientAnalyzer = std::make_unique<ClientAnalyzer>();
        theApp.clientAnalyzer = m_clientAnalyzer.get();
    }

    if (!theApp.friendList) {
        m_friendList = std::make_unique<FriendList>(this);
        m_friendList->load(thePrefs.configDir());
        theApp.friendList = m_friendList.get();
    }

    // Initialize collection signing keys
    if (!m_collectionKeys) {
        m_collectionKeys = std::make_unique<CollectionKeys>(thePrefs.configDir());
        m_collectionKeys->initialize();
    }
}

// ---------------------------------------------------------------------------
// initListenSocket — open the TCP listen port and hand connections to ClientList
// ---------------------------------------------------------------------------

void CoreSession::initListenSocket()
{
    if (!theApp.listenSocket) {
        m_listenSocket = std::make_unique<ListenSocket>(this);
        if (thePrefs.disableEd2k()) {
            // eD2K hard off: kept closed, applyEd2kDisabled() opens it
            theApp.listenSocket = m_listenSocket.get();
        } else if (m_listenSocket->startListening(thePrefs.port())) {
            theApp.listenSocket = m_listenSocket.get();
            logDebug(QStringLiteral("TCP listen socket bound on port %1")
                        .arg(m_listenSocket->connectedPort()));
        } else if (!BindAddress::outboundAllowed()) {
            // Kept closed; resumeNetworking() opens it when the interface is there.
            theApp.listenSocket = m_listenSocket.get();
        } else {
            logWarning(QStringLiteral("Failed to bind TCP listen socket on port %1")
                           .arg(thePrefs.port()));
            m_listenSocket.reset();
            reportBindFailure(thePrefs.port());
        }
    }

    if (theApp.listenSocket && theApp.clientList) {
        connect(theApp.listenSocket, &ListenSocket::newClientConnection,
                theApp.clientList, &ClientList::handleIncomingConnection);
    }
}

// ---------------------------------------------------------------------------
// shutdownClientInfra — release ClientList and ListenSocket
// ---------------------------------------------------------------------------

void CoreSession::shutdownClientInfra()
{
    if (m_clientCredits) {
        const QString creditsPath = QDir(thePrefs.configDir()).filePath(
            QStringLiteral("clients.met"));
        // Stopped mid-load: the list is empty and would replace the real clients.met
        if (m_creditsLoaded)
            m_clientCredits->saveList(creditsPath);
        if (theApp.clientCredits == m_clientCredits.get())
            theApp.clientCredits = nullptr;
        // freed below the client list: a slot cut by the closing sockets still stamps its credits
    }

    if (m_clientAnalyzer) {
        if (m_creditsLoaded)
            m_clientAnalyzer->save(clientAnalyzerPath());
        if (theApp.clientAnalyzer == m_clientAnalyzer.get())
            theApp.clientAnalyzer = nullptr;
        m_clientAnalyzer.reset();
    }

    if (m_friendList) {
        m_friendList->save(thePrefs.configDir());
        if (theApp.friendList == m_friendList.get())
            theApp.friendList = nullptr;
        m_friendList.reset();
    }

    if (m_listenSocket && theApp.listenSocket == m_listenSocket.get())
        theApp.listenSocket = nullptr;
    m_listenSocket.reset();

    if (m_clientList && theApp.clientList == m_clientList.get())
        theApp.clientList = nullptr;
    m_clientList.reset();
    m_clientCredits.reset();

    if (m_ipFilter) {
        theApp.ipFilter = nullptr;
        m_ipFilter.reset();
    }

    if (m_kadNodeCensus) {
        m_kadNodeCensus->save();
        theApp.kadNodeCensus = nullptr;
        m_kadNodeCensus.reset();
    }
    if (m_clientCensus) {
        m_clientCensus->save();
        theApp.clientCensus = nullptr;
        m_clientCensus.reset();
    }
    if (m_routeCensus) {
        m_routeCensus->save();
        theApp.routeCensus = nullptr;
        m_routeCensus.reset();
    }

    // After the client list: no client may ask the rules any more
    if (m_dlp) {
        theApp.dlp = nullptr;
        m_dlp.reset();
    }

    if (m_geoIpUpdater) {
        theApp.geoIpUpdater = nullptr;
        m_geoIpUpdater.reset();
    }
    if (m_ipFilterUpdater) {
        theApp.ipFilterUpdater = nullptr;
        m_ipFilterUpdater.reset();
    }
    if (m_ip2Country) {
        theApp.ip2Country = nullptr;
        m_ip2Country.reset();
    }
}

// ---------------------------------------------------------------------------
// initDownloadQueue — create DownloadQueue; loadStep() reads the .part files
// ---------------------------------------------------------------------------

void CoreSession::initDownloadQueue()
{
    if (theApp.downloadQueue)
        return;

    // Before the queue: its files hand their writes to it from the first block on.
    if (!m_partFileWriter) {
        m_partFileWriter = std::make_unique<PartFileWriteThread>();
        theApp.partFileWriter = m_partFileWriter.get();
    }

    m_downloadQueue = std::make_unique<DownloadQueue>(this);
    theApp.downloadQueue = m_downloadQueue.get();

    // Before the .part files load: one found with a wrong size asks it at once
    if (!m_partFileSizeLookup) {
        m_partFileSizeLookup = std::make_unique<PartFileSizeLookup>();
        theApp.partFileSizeLookup = m_partFileSizeLookup.get();
    }

    // Wire dependencies
    m_downloadQueue->setSharedFileList(theApp.sharedFileList);
    m_downloadQueue->setKnownFileList(theApp.knownFileList);
    m_downloadQueue->setIPFilter(theApp.ipFilter);
    m_downloadQueue->setClientList(theApp.clientList);
    // No setServerConnect() here: initServerConnect() runs after us and creates it,
    // so the pointer would still be null. It wires the queue itself (step 4).

    // No "Source Lists" folders here (MorphXT makes them in CPreferences::Init):
    // SourceListFile::write() creates one on its first save.
    // The core owns the data dirs; Preferences::load() no longer creates them (#104)
    // On the disk pool: mkpath on a stuck network drive held the core start 37 s
    diskPool().start([incoming = thePrefs.incomingDir(), temps = thePrefs.tempDirs()] {
        (void)ensureDataDirectories(incoming, temps);
    });

    // The .part files themselves are read by loadStep()
}

// ---------------------------------------------------------------------------
// shutdownDownloadQueue — save state and release DownloadQueue
// ---------------------------------------------------------------------------

void CoreSession::shutdownDownloadQueue()
{
    // Save all active downloads before destruction (matches MFC EmuleDlg::OnClose)
    if (m_downloadQueue) {
        const bool saveSources = thePrefs.useSaveLoadSources();
        for (auto* file : m_downloadQueue->files()) {
            if (file->status() != PartFileStatus::Complete) {
                file->flushBuffer();
                file->savePartFile();
                // Capture the live source list now: the 10-minute timer would otherwise
                // leave up to ten minutes of connections unrecorded, and the PartFile
                // destructor clears m_srcList before anything else could read it.
                if (saveSources)
                    file->sourceSaver().saveNow(file);
            }
        }
    }

    // Before the queue: its lookups find files through it
    if (theApp.partFileSizeLookup == m_partFileSizeLookup.get())
        theApp.partFileSizeLookup = nullptr;
    m_partFileSizeLookup.reset();

    if (m_downloadQueue && theApp.downloadQueue == m_downloadQueue.get())
        theApp.downloadQueue = nullptr;
    m_downloadQueue.reset();

    // After the files: each collected its own pending write on the way out.
    if (theApp.partFileWriter == m_partFileWriter.get())
        theApp.partFileWriter = nullptr;
    m_partFileWriter.reset();
}

// ---------------------------------------------------------------------------
// initClientUDP — create the shared client UDP socket and wire its non-Kad
// handlers. Always created (peer reasks, firewalled callbacks and the port
// test all need it), independent of the Kad/autoConnect gate.
// MFC: clientudp is created in the app ctor (Emule.cpp:610) and Create()d at
// boot regardless of autoconnect (EmuleDlg.cpp:725).
// ---------------------------------------------------------------------------

void CoreSession::initClientUDP()
{
    if (m_clientUDP)
        return;

    // Port 0 = UDP disabled: no socket, hence no Kad and no UDP re-asks
    // (MFC CClientUDPSocket::Create). Binding 0 would open an OS-chosen port.
    const uint16 udpPort = static_cast<uint16>(thePrefs.udpPort());
    if (udpPort == 0) {
        logInfo(QStringLiteral("Client UDP is disabled (UDP port 0)"));
        return;
    }

    // Create and bind the shared UDP socket (client + Kad traffic).
    m_clientUDP = std::make_unique<ClientUDPSocket>();
    if (!ed2kUdpWanted()) {
        logInfo(QStringLiteral("Client UDP port %1 closed: eD2K is disabled").arg(udpPort));
    } else if (m_clientUDP->rebind(udpPort)) {
        logDebug(QStringLiteral("Client UDP socket bound on port %1").arg(udpPort));
    } else if (BindAddress::outboundAllowed()) {
        logError(QStringLiteral("Failed to bind client UDP socket on port %1")
                     .arg(udpPort));
        m_clientUDP.reset();
        reportBindFailure(udpPort);
        return;
    }   // else: kept closed until the bound interface is there
    theApp.clientUDP = m_clientUDP.get();

    // Wire client UDP reask signals to upload queue
    if (theApp.uploadQueue) {
        connect(m_clientUDP.get(), &ClientUDPSocket::reaskFilePingReceived,
                theApp.uploadQueue, &UploadQueue::onReaskFilePing);
    }

    // Wire download-side UDP reask response signals.
    // MFC handles these in CClientUDPSocket::ProcessPacket (srchybrid/ClientUDPSocket.cpp:324-355).
    // The Qt ClientUDPSocket emits signals but they were never connected.

    // OP_REASKACK — remote source confirms our queue position via UDP.
    connect(m_clientUDP.get(), &ClientUDPSocket::reaskAckReceived,
        this, [](const Endpoint& senderEP, const uint8* data, uint32 size) {
            if (!theApp.downloadQueue)
                return;
            auto* sender = theApp.downloadQueue->downloadClientByIP_UDP(
                senderEP.address(), senderEP.port(), true);
            if (!sender || !sender->udpPacketPending())
                return;
            SafeMemFile io(data, size);
            // If UDPv4+, response contains part status first
            if (sender->udpVer() > 3 && sender->reqFile())
                sender->processFileStatus(true, io, sender->reqFile());
            uint16 rank = io.readUInt16();
            sender->setRemoteQueueFull(false);
            sender->udpReaskACK(rank);
            sender->incDownAskedCount();
        });

    // OP_FILENOTFOUND — remote source no longer has the file.
    connect(m_clientUDP.get(), &ClientUDPSocket::fileNotFoundReceived,
        this, [](const Endpoint& senderEP) {
            if (!theApp.downloadQueue)
                return;
            // Not MFC (amule#2922): a target without the Kad callback extension reads our
            // 0xAD as a reask for a zero file hash. The source is not dead.
            if (theApp.clientList
                && theApp.clientList->kadCallbackSent().takeNotFound(senderEP.address().toUint32(),
                                                                     getTickCount())) {
                kad::logKad(QStringLiteral("Kad: OP_FILENOTFOUND from %1 answers our 0xAD, source kept")
                                .arg(senderEP.address().toString()));
                return;
            }
            auto* sender = theApp.downloadQueue->downloadClientByIP_UDP(
                senderEP.address(), senderEP.port(), true);
            if (sender && sender->udpPacketPending())
                sender->udpReaskFNF(); // may delete sender
        });

    // OP_QUEUEFULL — remote source's upload queue is full.
    connect(m_clientUDP.get(), &ClientUDPSocket::queueFullReceived,
        this, [](const Endpoint& senderEP) {
            if (!theApp.downloadQueue)
                return;
            auto* sender = theApp.downloadQueue->downloadClientByIP_UDP(
                senderEP.address(), senderEP.port(), true);
            if (sender && sender->udpPacketPending())
                sender->udpReaskQueueFull();
        });

    // OP_REASKCALLBACKUDP — firewalled client asks us to relay reask to our buddy.
    // MFC: srchybrid/ClientUDPSocket.cpp:201-224
    connect(m_clientUDP.get(), &ClientUDPSocket::reaskCallbackReceived,
        this, [](const Endpoint& senderEP, const uint8* data, uint32 size) {
            if (!theApp.clientList)
                return;
            if (size < 17 || size > kMaxReaskCallbackUdpSize)
                return;
            // First 16 bytes = buddy ID, which picks the served node (MFC compares it
            // with its one buddy)
            auto* buddy = theApp.clientList->findServedBuddy(data);
            // Not MFC: a rendezvous we do not relay gets a failure frame (aMule), so its
            // requester stops waiting
            if (!buddy) {
                if (theApp.natRendezvous)
                    theApp.natRendezvous->handleBuddyRelayRefused(senderEP, data, size,
                                                                  natt::FailReason::UnknownTarget);
                return;
            }
            if (!buddy->allowBuddyRelay(relayedReaskSize(size, senderEP.address().isIPv6()))) {
                if (theApp.natRendezvous)
                    theApp.natRendezvous->handleBuddyRelayRefused(senderEP, data, size,
                                                                  natt::FailReason::Refused);
                return;
            }
            // Strip the 16-byte buddy ID and prepend the requester's address, producing the
            // OP_REASKCALLBACKTCP body processReaskCallbackTCP expects:
            //
            //   IPv4:  <ip 4><port 2><rest>                            header 6
            //   IPv6:  <0xFFFFFFFF 4><ipv6 16><port 2><rest>           header 22
            //
            // Stock builds the IPv4 form by poking the address over buddy-ID bytes 10-15 and
            // slicing from 10, which works only because 6 bytes happen to fit. There is no
            // room for 16, so both forms are rebuilt here instead; the IPv4 bytes come out
            // identical to the in-place version. The 0xFFFFFFFF sentinel and the trailing
            // 16-byte address are the compatibility target's layout, so its buddies and ours
            // relay for each other.
            //
            // Network byte order for the IPv4 field: the buddy forwards these bytes verbatim
            // and processReaskCallbackTCP reads them as an ED2K wire IP. Writing host order
            // here made the two ends of the relay disagree about the requester's address.
            constexpr uint32 kBuddyIdLen = 16;
            const Address& requester = senderEP.address();
            const bool useIPv6 = requester.isIPv6();
            const uint32 headerLen = useIPv6 ? (4u + 16u + 2u) : 6u;
            const uint32 tailLen = size - kBuddyIdLen;
            const uint32 relaySize = tailLen + headerLen;

            auto packet = std::make_unique<Packet>(OP_REASKCALLBACKTCP, relaySize, OP_EMULEPROT);
            auto* out = reinterpret_cast<uint8*>(packet->pBuffer);
            if (useIPv6) {
                pokeUInt32(out, IPV6_SOURCE_SENTINEL);
                std::memcpy(out + 4, requester.ipv6Bytes().data(), 16);
                pokeUInt16(out + 20, senderEP.port());
            } else {
                pokeUInt32(out, requester.toNetworkUint32());
                pokeUInt16(out + 4, senderEP.port());
            }
            std::memcpy(out + headerLen, data + kBuddyIdLen, tailLen);
            buddy->sendPacket(std::move(packet));
            // An OP_RENDEZVOUS envelope also gets the endpoint hint and a punch.
            if (theApp.natRendezvous)
                theApp.natRendezvous->handleBuddyRelay(senderEP, data, size, *buddy);
        });

    // Direct callback: remote firewalled client asks us to connect back via UDP.
    // The handler self-guards on Kad running + firewalled, so it is safe to wire
    // even when Kad has not been started yet.
    connect(m_clientUDP.get(), &ClientUDPSocket::directCallbackReceived,
            this, &CoreSession::handleDirectCallbackRequest);

    // UDP port test → send reply on TCP port-test connection.
    connect(m_clientUDP.get(), &ClientUDPSocket::portTestReceived,
        this, [this](const Endpoint&) {
            if (m_listenSocket)
                m_listenSocket->sendPortTestReply('1', true);
        });
}

// ---------------------------------------------------------------------------
// handleDirectCallbackRequest — OP_DIRECTCALLBACKREQ receive handler.
// Kept as a static next to the wiring above rather than inline in it, so the
// guard ladder is reachable from a test without a whole CoreSession.
// ---------------------------------------------------------------------------

void CoreSession::handleDirectCallbackRequest(const Endpoint& senderEP,
                                              const uint8* data, uint32 size)
{
    if (!theApp.clientList)
        return;
    // Only accept if we're firewalled and Kad is running
    auto* kadInst = kad::Kademlia::instance();
    if (!kadInst || !kadInst->isRunning() || !kadInst->isFirewalled())
        return;
    // tcpPort(2) + userHash(16) + connectOptions(1) = 19 bytes minimum
    if (size < 19)
        return;

    SafeMemFile io(data, size);
    uint16 tcpPort = io.readUInt16();
    uint8 userHash[16];
    io.readHash16(userHash);
    uint8 connectOptions = io.readUInt8();

    // Everything here is keyed on the full sender Address. The previous code
    // projected it through toNetworkUint32(), which is 0 for IPv6: the lookup then
    // matched on hash alone and, worse, the else-branch overwrote a good connect
    // address with a null one. It also passed the sender in the ctor's *serverIP*
    // slot with userId = 0, so the address landed in m_serverAddress and
    // m_connectAddress was never set at all — an IPv4 bug of its own.
    const Address& senderAddr = senderEP.address();
    if (!isGoodIP(senderAddr) || theApp.clientList->isBannedClient(senderAddr))
        return;
    if (theApp.ipFilter && theApp.ipFilter->isFiltered(senderAddr)) {
        theApp.ipFilter->logLastHit(u"direct callback");
        return;
    }

    // One direct callback per address per 3 minutes — MFC srchybrid/ClientUDPSocket.cpp:370.
    // Answering one costs us an outgoing TCP connection on a stranger's say-so, so without
    // the limit a single peer can drive our connect slots.
    if (!theApp.clientList->allowCallbackRequest(senderAddr))
        return;

    // The user hash is self-asserted. One we already know at another IP is someone
    // else's: don't dial a stranger on behalf of a client we can reach elsewhere.
    if (hashKnownElsewhere(userHash, senderAddr)) {
        logDebug([&]() -> QString { return QStringLiteral("Direct callback from %1 ignored: user hash known at another IP")
                     .arg(senderAddr.toString()); });
        return;
    }

    // Global cap: many addresses together must not drive our connect slots either.
    if (!takeDirectCallbackBudget()) {
        logDebug([&]() -> QString { return QStringLiteral("Direct callback from %1 ignored: global limit reached")
                     .arg(senderAddr.toString()); });
        // a NAT-T requester can stop waiting (aMule failure frame)
        if ((connectOptions & CONNECT_OPT_NATT_QUIC) && theApp.natRendezvous)
            theApp.natRendezvous->refuseDirectUdp(userHash, senderEP, connectOptions);
        return;
    }
    theApp.clientList->addTrackCallbackRequests(senderAddr);

    // Not MFC: a firewalled requester that speaks QUIC NAT-T can't take our TCP dial-back.
    // Arm QUIC for it instead; it dials our open UDP port (natt::DirectUdpNatPath).
    if ((connectOptions & CONNECT_OPT_NATT_QUIC) && senderAddr.isIPv4() && theApp.natRendezvous
        && theApp.natRendezvous->acceptDirectUdp(userHash, senderEP, tcpPort, connectOptions))
        return;

    auto* client = theApp.clientList->findByEndpoint_UDP(senderAddr, senderEP.port());
    if (!client)
        client = theApp.clientList->findByAddress(senderAddr, tcpPort);

    if (!client) {
        // The sender's IP goes in the ctor's userId slot, as MFC does
        // (srchybrid/ClientUDPSocket.cpp:384, `new CUpDownClient(NULL, nRemoteTCPPort, ip,
        // 0, 0, true)`). Passing 0 there — which this used to — leaves m_userIDHybrid at 0,
        // so hasLowID() is true for a peer that is plainly reachable, and tryToConnect()
        // refuses the direct TCP branch and then falls through every callback branch too.
        // The net effect was that an incoming direct callback request over IPv4 was never
        // answered at all. An IPv6 sender happened to work, via the isIPv6() bypass.
        //
        // ed2kID = true because senderAddr is network order, matching MFC's `ip`. It is 0
        // for an IPv6 sender, which leaves the Low-ID form and the IPv6 bypass that already
        // handles that case.
        client = new UpDownClient(tcpPort, senderAddr.toNetworkUint32(), 0, 0, nullptr, true);
        client->setUserHash(userHash);
        // setUserAddress fills m_userAddress *and* m_connectAddress; the former is
        // what findByEndpoint_UDP matches, so the next datagram finds this client.
        client->setUserAddress(senderAddr);
        if (senderAddr.isIPv6()) {
            client->setUserIPv6(senderAddr);
            client->setOpenIPv6(true);
        }
        theApp.clientList->addClient(client);
    } else {
        client->setConnectAddress(senderAddr);
        client->setUserPort(tcpPort);
        if (senderAddr.isIPv6()) {
            client->setUserIPv6(senderAddr);
            client->setOpenIPv6(true);
        }
    }
    client->setConnectOptions(connectOptions, true, false);
    // MFC srchybrid/ClientUDPSocket.cpp:391 — after setConnectOptions, which is what would
    // otherwise have just set the flag from the peer's own options byte.
    client->setDirectUDPCallbackSupport(false);
    client->tryToConnect();
}

void CoreSession::resetDirectCallbackBudget()
{
    g_directCallbackDials.clear();
}

// ---------------------------------------------------------------------------
// shutdownClientUDP — release the shared client UDP socket. Called after
// shutdownKademlia() so Kad has already stopped using the socket.
// ---------------------------------------------------------------------------

void CoreSession::shutdownClientUDP()
{
    if (theApp.clientUDP == m_clientUDP.get())
        theApp.clientUDP = nullptr;
    m_clientUDP.reset();
}

// ---------------------------------------------------------------------------
// initKademlia — create Kademlia; finishStart() starts it when autoConnect
// is on. Construction is independent of autoConnect so that
// Kademlia::instance() is addressable for a manual connect (GUI/IPC), matching
// MFC's always-addressable static CKademlia. The shared UDP socket is created
// separately in initClientUDP().
// ---------------------------------------------------------------------------

void CoreSession::initKademlia()
{
    // Construct Kademlia regardless of the kadEnabled pref, so a manual connect
    // (GUI/IPC BootstrapKad) can start it later even when Kad is not auto-enabled.
    // The pref gates *auto*-connect only (see the auto-start check below), matching
    // MFC's always-addressable static CKademlia. Construction binds no socket.
    if (m_kademlia)
        return;

    // 1. Create Kademlia (no internal socket binding; uses m_clientUDP).
    m_kademlia = std::make_unique<kad::Kademlia>();
    kad::Kademlia::setClientList(theApp.clientList);

    // Wire Kad keyword result callback → SearchList
    kad::Kademlia::setKadKeywordResultCallback(
        [](uint32 searchID, const uint8* fileHash, const QString& name,
           uint64 size, const QString& type, uint32 sources, uint32 completeSources,
           const kad::TagList& metaTags, uint32 fromIP) {
            if (theApp.searchList)
                theApp.searchList->addKadKeywordResult(searchID, fileHash, name, size,
                                                       type, sources, completeSources, metaTags,
                                                       fromIP);
        });

    // Wire Kad source result callback → DownloadQueue
    kad::Kademlia::setKadSourceResultCallback(
        [](const kad::Kademlia::KadSourceResult& result) {
            if (theApp.downloadQueue)
                theApp.downloadQueue->addKadSourceResult(result);

            // One result is both a source and a chunk carrier: the HTTP Cache
            // descriptors ride the peer's ordinary Kad source record, so they arrive
            // through the same lookup. Fed separately because the two are independent —
            // a chunk is fetched from the cache server and needs no connection to the
            // peer that published it, and may be usable when the source is not.
            if (theApp.httpCache && !result.httpCacheChunks.empty())
                theApp.httpCache->addKadChunks(result.httpCacheChunks);
        });

    // Wire Kad notes result callback. A notes search is the only Kad lookup that
    // returns filenames (and comments/ratings) for a given file hash, so this
    // populates the File Names + Comments tabs of the detail dialogs.
    //
    // Both sinks are offered the note, as in MFC
    // (srchybrid/kademlia/kademlia/Search.cpp:1015-1032): the hash may belong to a
    // download or shared file, to a plain search hit, or to both at once — the
    // user can ask for comments on a result that is not local in any way.
    kad::Kademlia::setKadNotesResultCallback(
        [](uint32 /*searchID*/, const uint8* fileHash, const uint8* publisherId,
           const QString& name, uint8 rating, const QString& comment) {
            if (theApp.searchList && publisherId) {
                const QByteArray pub(reinterpret_cast<const char*>(publisherId), 16);
                theApp.searchList->addNotes(fileHash, pub, rating, comment);
            }
            if (theApp.downloadQueue)
                theApp.downloadQueue->addKadNoteResult(
                    fileHash, publisherId, name, rating, comment);
        });

    // Re-wire UDP↔listener bridges each time Kad starts (including restarts).
    connect(m_kademlia.get(), &kad::Kademlia::started,
            this, &CoreSession::wireKadListener);
    // Connection checker: Kad is its main source and must see every change
    connect(m_kademlia.get(), &kad::Kademlia::started, this, &CoreSession::syncConnectionChecker);
    connect(m_kademlia.get(), &kad::Kademlia::stopped, this, &CoreSession::syncConnectionChecker);
    connect(m_kademlia.get(), &kad::Kademlia::networkOfflineChanged,
            this, &CoreSession::syncConnectionChecker);

    // Started by finishStart(), once the files are loaded and the UDP socket is open.
}

// ---------------------------------------------------------------------------
// wireKadListener — connect ClientUDPSocket ↔ KademliaUDPListener bridges
// ---------------------------------------------------------------------------
// Called each time Kademlia::started is emitted (including after reconnect).
// Old connections are automatically cleaned up when the previous listener
// was deleted in Kademlia::stop().

void CoreSession::wireKadListener()
{
    if (!m_kademlia || !m_clientUDP)
        return;

    auto* listener = m_kademlia->getUDPListener();
    auto* udp = m_clientUDP.get();
    if (!listener || !udp)
        return;

    // Receive bridge: ClientUDPSocket → KademliaUDPListener
    //    Reconstruct [opcode][payload] buffer for processPacket().
    connect(udp, &ClientUDPSocket::kadPacketReceived,
        listener, [listener](uint8 opcode, const uint8* data, uint32 size,
                             const Endpoint& sender,
                             bool validReceiverKey, uint32 senderVerifyKey,
                             bool receiverKeySent) {
            uint32 senderIP = sender.address().toUint32();
            uint16 senderPort = sender.port();
            QByteArray buf(1 + static_cast<qsizetype>(size), Qt::Uninitialized);
            buf[0] = static_cast<char>(opcode);
            if (size > 0)
                std::memcpy(buf.data() + 1, data, size);
            // The contact's UDP key is the *sender* key it just gave us, bound to
            // OUR public IP — that is the address the key was minted against, so
            // getKeyValue() only releases it while our IP is unchanged. MFC
            // ClientUDPSocket.cpp:122 builds CKadUDPKey(nSenderVerifyKey, GetPublicIP()).
            listener->processPacket(reinterpret_cast<const uint8*>(buf.constData()),
                                    static_cast<uint32>(buf.size()),
                                    senderIP, senderPort,
                                    validReceiverKey,
                                    kad::KadUDPKey(senderVerifyKey, theApp.publicIP()),
                                    receiverKeySent);
        });

    // Send bridge: KademliaUDPListener → ClientUDPSocket
    //    Build a Packet from the raw [opcode][payload] (packed if large) and queue it.
    connect(listener, &kad::KademliaUDPListener::packetToSend,
        udp, [udp](QByteArray data, uint32 destIP, uint16 destPort,
                    kad::KadUDPKey targetKey, kad::UInt128 cryptTargetID) {
            auto pkt = kad::KademliaUDPListener::buildWirePacket(data);
            if (!pkt)
                return;

            // Determine encryption parameters
            const bool hasTarget = !(cryptTargetID == kad::UInt128());
            const uint8* targetHash = hasTarget ? cryptTargetID.getData() : nullptr;

            // The target's own key rides along on EVERY Kad packet, crypt target or
            // not — MFC KademliaUDPListener.cpp:1885 passes it unconditionally. It is
            // what the peer recognises to mark our contact IP-verified, so gating it
            // on the absence of a KadID stripped it from precisely the packets the
            // verification handshake runs over (HELLO_RES, HELLO_RES_ACK), leaving
            // every contact permanently unverified.
            const uint32 receiverVerifyKey = targetKey.getKeyValue(theApp.publicIP());

            udp->sendPacket(std::move(pkt), destIP, destPort,
                            hasTarget || (receiverVerifyKey != 0),
                            targetHash,
                            true, receiverVerifyKey);
        });
}

// ---------------------------------------------------------------------------
// shutdownKademlia — stop and destroy Kademlia
// ---------------------------------------------------------------------------

void CoreSession::shutdownKademlia()
{
    kad::Kademlia::setKadKeywordResultCallback(nullptr);
    kad::Kademlia::setKadSourceResultCallback(nullptr);
    kad::Kademlia::setClientList(nullptr);
    if (m_kademlia)
        m_kademlia->stop();
    m_kademlia.reset();
    // The shared client UDP socket is released separately in shutdownClientUDP().
}

// ---------------------------------------------------------------------------
// initSearch — create SearchList
// ---------------------------------------------------------------------------

void CoreSession::schedulePurgeStaleRecords()
{
    if (thePrefs.staleRecordDays() == 0)
        return;
    // 10-60 min: off the busy start, and not the same moment every time
    const auto delayMs = static_cast<int>(QRandomGenerator::global()->bounded(MIN2S(10), MIN2S(60)) * 1000);
    QTimer::singleShot(delayMs, this, &CoreSession::purgeStaleRecords);
}

void CoreSession::purgeStaleRecords()
{
    const uint32 days = thePrefs.staleRecordDays();
    auto* known = theApp.knownFileList;
    auto* shared = theApp.sharedFileList;
    if (days == 0 || !known || !shared)
        return;
    const time_t cutoff = std::time(nullptr) - static_cast<time_t>(DAY2S(days));

    // shared entries start from their record's last-seen: read before records go
    // (only for singly shared files: 100k records are not walked for nothing)
    QHash<QString, time_t> recordSeen;
    if (shared->hasSingleSharedFiles()) {
        known->forEachFile([&](const KnownFile* file) {
            if (file->lastSeen() <= 0 || file->filePath().isEmpty())
                return;
            if (const QString key = shared->singleSharedKey(SharedFileList::pathKey(file->filePath())); !key.isNull())
                recordSeen.insert(key, file->lastSeen());
        });
    }
    shared->purgeUnseenEntries(cutoff, std::move(recordSeen));

    if (const int dropped = known->purgeUnseen(cutoff); dropped > 0)
        logInfo(QStringLiteral("known.met: removed %1 files not seen for %2 days")
                    .arg(argStr(dropped), argStr(days)));
}

void CoreSession::ensureSeenFileIndex()
{
    if (theApp.seenFileIndex)
        return;
    m_seenFileIndex = std::make_unique<SeenFileIndex>(this);
    m_seenFileIndex->setEnabled(thePrefs.seenFileIndex());
    // Opened even while switched off, so switching it on needs no restart. A failure
    // (no SQLite driver, unreadable file) leaves it inert and says so once.
    static_cast<void>(m_seenFileIndex->open(
        QDir(thePrefs.configDir()).filePath(QString::fromLatin1(kSeenFileDbName))));
    theApp.seenFileIndex = m_seenFileIndex.get();
}

void CoreSession::initSearch()
{
    ensureSeenFileIndex();

    // The user's bad-word rules; the built-in ones when the file was never seeded.
    const QString rulesPath = QDir(thePrefs.configDir()).filePath(QString::fromLatin1(kFakeFileFilterName));
    if (QFile::exists(rulesPath))
        setActiveFakeFileRules(FakeFileRules::load(rulesPath));

    if (!theApp.searchList) {
        m_searchList = std::make_unique<SearchList>(this);
        theApp.searchList = m_searchList.get();
        // What the user marked as spam in earlier sessions. MFC loads it on the first
        // rated result; here it is small enough to read up front.
        m_searchList->loadSpamFilter(thePrefs.configDir());
    }

    if (!theApp.globalSearch) {
        m_globalSearch = std::make_unique<GlobalSearchScheduler>(this);
        theApp.globalSearch = m_globalSearch.get();

        // A search holding globalSearchMaxFiles files stops asking the rest of the
        // server list. tabHeaderUpdated is emitted on every batch of results.
        if (theApp.searchList) {
            connect(theApp.searchList, &SearchList::tabHeaderUpdated,
                    m_globalSearch.get(), &GlobalSearchScheduler::onResultCountChanged);
            // The sweep is what ends a global search.
            connect(m_globalSearch.get(), &GlobalSearchScheduler::progress, theApp.searchList,
                    [](uint32 searchID, uint32, uint32, bool running) {
                        if (!running && theApp.searchList)
                            theApp.searchList->queue().onSweepFinished(searchID);
                    });
        }
    }
}

// ---------------------------------------------------------------------------
// shutdownSearch — release SearchList
// ---------------------------------------------------------------------------

void CoreSession::shutdownSearch()
{
    // The scheduler's timers reach into serverList/serverConnect, so it goes first.
    if (m_globalSearch && theApp.globalSearch == m_globalSearch.get())
        theApp.globalSearch = nullptr;
    m_globalSearch.reset();

    if (m_searchList)
        m_searchList->saveSpamFilter(thePrefs.configDir());   // MFC EmuleDlg.cpp:1707
    if (m_searchList && theApp.searchList == m_searchList.get())
        theApp.searchList = nullptr;
    m_searchList.reset();

    if (m_seenFileIndex && theApp.seenFileIndex == m_seenFileIndex.get())
        theApp.seenFileIndex = nullptr;
    m_seenFileIndex.reset();   // writes what is waiting
}

// ---------------------------------------------------------------------------
// initScheduler — create Scheduler, load schedules
// ---------------------------------------------------------------------------

void CoreSession::initScheduler()
{
    if (m_scheduler)
        return;

    m_scheduler = std::make_unique<Scheduler>(this);
    theApp.scheduler = m_scheduler.get();

    if (theApp.downloadQueue)
        m_scheduler->setDownloadQueue(theApp.downloadQueue);
    m_scheduler->setNetworkActions(theApp.scheduleNetworkActions);

    int loaded = m_scheduler->loadFromFile(thePrefs.configDir());
    if (loaded > 0)
        logDebug(QStringLiteral("Loaded %1 scheduler entries").arg(loaded));
}

// ---------------------------------------------------------------------------
// shutdownScheduler — drop overrides, save, release
// ---------------------------------------------------------------------------

void CoreSession::shutdownScheduler()
{
    if (!m_scheduler)
        return;

    m_scheduler->stop();
    m_scheduler->setNetworkActions(nullptr);
    m_scheduler->saveToFile(thePrefs.configDir());
    theApp.scheduler = nullptr;
    m_scheduler.reset();
}

// ---------------------------------------------------------------------------
// initPortMapper — race PCP / NAT-PMP / UPnP and keep the mappings alive
// ---------------------------------------------------------------------------

void CoreSession::initPortMapper()
{
    if (!thePrefs.enableUPnP() || m_portMapper)
        return;

    m_portMapper = std::make_unique<PortMapper>(this);
    theApp.portMapper = m_portMapper.get();

    m_portMapper->setEnabledMethods(thePrefs.portMapProtocols());
    m_portMapper->setLeaseSeconds(thePrefs.portMapLeaseSecs());
    m_portMapper->setPreferredMethod(
        static_cast<PortMapMethod>(thePrefs.portMapMethod()));

    connect(m_portMapper.get(), &PortMapper::statusChanged, this,
            [lastShown = PortMapStatus::Unknown](PortMapStatus status) mutable {
                // Probing/Unknown are transitions; a repeated result (e.g. a re-probe
                // after a Smart-LowID bounce landing on "Not forwarded" again) is noise.
                const QString line = QStringLiteral("Port mapping: %1").arg(portMapStatusName(status));
                if (status == PortMapStatus::Probing || status == PortMapStatus::Unknown
                    || status == lastShown) {
                    logDebug(line);
                } else {
                    logInfo(line);
                    lastShown = status;
                }
                // stop()/clearActive() drop mappings without a mappingChanged(false).
                if (status == PortMapStatus::Unknown || status == PortMapStatus::Disabled
                    || status == PortMapStatus::NotMapped || status == PortMapStatus::Failed)
                    theApp.noteIPv6Pinhole(Address{}, false);
                // Peers pick a changed port up with the next hello; a server keeps the
                // one from its login until we reconnect.
                const uint16 mapped = theApp.mappedTcpPort();
                const uint16 listening = theApp.listeningTcpPort();
                if (status == PortMapStatus::Mapped && mapped != 0 && mapped != listening)
                    logInfo(QStringLiteral("Router mapped TCP port %1 to external port %2: "
                                           "advertising %2%3")
                                .arg(listening).arg(mapped)
                                .arg(theApp.serverConnect && theApp.serverConnect->isConnected()
                                         ? QStringLiteral(" (the server learns it at the next connect)")
                                         : QString()));
            });
    connect(m_portMapper.get(), &PortMapper::statusChanged,
            this, &CoreSession::portMapStatusChanged);

    connect(m_portMapper.get(), &PortMapper::mappingChanged, this,
            [shown = QHash<QString, QString>{}](const PortMapping& mapping, bool ok) mutable {
                // An IPv6 pinhole for the eD2K TCP port proves inbound reachability.
                if (mapping.request.family == PortMapFamily::IPv6
                    && mapping.request.purpose == PortMapPurpose::Ed2kTcp) {
                    const Address internal = !mapping.request.internalClient.isNull()
                                                 ? mapping.request.internalClient
                                                 : mapping.externalAddress;
                    theApp.noteIPv6Pinhole(internal, ok && mapping.isUsable());
                }
                if (!ok)
                    return;
                // #156: a new external port (VPN) is told to the server
                if (mapping.request.family == PortMapFamily::IPv4
                    && mapping.request.purpose == PortMapPurpose::Ed2kTcp && theApp.reachabilityWatch)
                    theApp.reachabilityWatch->onMappedPortChanged(mapping.externalPort);
                const QString line = QStringLiteral("Port mapping: %1 port %2 -> external %3 (%4, %5s lease)")
                                         .arg(argStr(portMapPurposeName(mapping.request.purpose)),
                                              argStr(mapping.request.internalPort),
                                              argStr(mapping.externalPort),
                                              argStr(portMapMethodName(mapping.method)),
                                              argStr(mapping.lifetimeSecs));
                // every renewal emits it again: only a new mapping is a main-log line
                const QString key = QStringLiteral("%1/%2").arg(static_cast<int>(mapping.request.purpose))
                                        .arg(static_cast<int>(mapping.request.family));
                const QString what = QStringLiteral("%1/%2/%3").arg(mapping.request.internalPort)
                                         .arg(mapping.externalPort)
                                         .arg(static_cast<int>(mapping.method));
                if (shown.value(key) == what) {
                    logDebug(line);
                } else {
                    shown.insert(key, what);
                    logInfo(line);
                }
            });

    connect(m_portMapper.get(), &PortMapper::externalAddressChanged, this,
            [](const Address& address) {
                // Adopt the router's WAN address only when it is genuinely
                // routable and nothing better is known. setPublicIP() expires
                // the server UDP keys and drives the Kad-disagreement path, and
                // under CGNAT the IGD reports 100.64.0.0/10, which is flatly
                // wrong to publish as ours.
                if (!address.isIPv4() || !address.isPublicIP())
                    return;
                if (theApp.publicIP() != 0)
                    return;
                theApp.setPublicIP(address.toNetworkUint32());
            });

    // Remember the winner so the next run does not have to re-derive it.
    connect(m_portMapper.get(), &PortMapper::preferredMethodLearned, this,
            [](PortMapMethod method) {
                thePrefs.setPortMapMethod(static_cast<int>(method));
            });

    m_portMapper->setDesiredMappings(buildPortMapRequests());
    m_portMapper->start();
}

// ---------------------------------------------------------------------------
// initReachabilityWatch — notice a port that opens after start (#156)
// ---------------------------------------------------------------------------

void CoreSession::initReachabilityWatch()
{
    m_reachWatch = std::make_unique<ReachabilityWatch>();
    theApp.reachabilityWatch = m_reachWatch.get();

    ReachabilityWatch::Hooks hooks;
    hooks.state = [] {
        ReachabilityWatch::State st;
        if (ServerConnect* sc = theApp.serverConnect)
            st.ed2kLowId = sc->isConnected() && sc->isLowID();
        if (kad::Kademlia* kad = kad::Kademlia::instance(); kad && kad->isRunning()) {
            st.kadRunning = true;
            st.kadTcpFirewalled = kad->isFirewalled();
            st.kadUdpOpen = kad::UDPFirewallTester::isOpenAndVerified();
            st.lanMode = kad::Kademlia::shouldSkipFirewallChecks();
        }
        st.portMapped = theApp.mappedTcpPort() != 0;
        st.lastHighIdAt = static_cast<time_t>(thePrefs.lastHighIdAt());
        return st;
    };
    hooks.recheckKad = [] {
        kad::Kademlia* kad = kad::Kademlia::instance();
        return kad && kad->recheckFirewalled() == kad::RecheckFirewallResult::Started;
    };
    hooks.requestHighId = [](const QString& why, ReachabilityWatch::Ask ask) {
        ServerConnect* sc = theApp.serverConnect;
        if (!sc)
            return false;
        // a hint only asks: noted as evidence it could bounce us off a server
        if (ask == ReachabilityWatch::Ask::PortOpen && sc->notePortReachable(why))
            return true;
        return sc->requestHighIdRecheck(why, ask == ReachabilityWatch::Ask::PortChanged);
    };
    hooks.portTest = m_reachPortTest;
    m_reachWatch->setHooks(std::move(hooks));
    m_reachWatch->setEnabled(thePrefs.reachabilityWatch());

    // A HighID / open Kad says the port is normally reachable: gates the website test
    const auto noteReachable = [] { thePrefs.setLastHighIdAt(static_cast<int64>(time(nullptr))); };
    if (m_serverConnect) {
        connect(m_serverConnect.get(), &ServerConnect::clientIDChanged, this, [noteReachable](uint32 id) {
            if (id != 0 && !eMule::isLowID(id))
                noteReachable();
        });
    }
    if (m_kademlia) {
        connect(m_kademlia.get(), &kad::Kademlia::firewallStatusChanged, this,
                [noteReachable](bool tcpFirewalled) {
                    if (!tcpFirewalled)
                        noteReachable();
                });
        connect(m_kademlia.get(), &kad::Kademlia::tcpPortOpened, this, [this] {
            if (m_reachWatch)
                m_reachWatch->onReachable(QStringLiteral("Kad TCP firewall check"));
        });
    }
}

// ---------------------------------------------------------------------------
// shutdownPortMapper — release mappings and drop the subsystem
// ---------------------------------------------------------------------------

void CoreSession::shutdownPortMapper()
{
    if (!m_portMapper)
        return;

    m_portMapper->stop(thePrefs.closeUPnPOnExit());

    if (theApp.portMapper == m_portMapper.get())
        theApp.portMapper = nullptr;
    m_portMapper.reset();
}

// ---------------------------------------------------------------------------
// updatePortMappings — re-declare desired state after a port change
// ---------------------------------------------------------------------------

void CoreSession::updatePortMappings()
{
    if (m_portMapper)
        m_portMapper->setDesiredMappings(buildPortMapRequests());
}

// ---------------------------------------------------------------------------
// applyPortMapPreferences — make enableUPnP take effect without a restart
// ---------------------------------------------------------------------------

void CoreSession::applyPortMapPreferences()
{
    if (m_netSuspended)
        return;   // resumeNetworking() starts the mapper

    if (thePrefs.enableUPnP() && !m_portMapper) {
        initPortMapper();
    } else if (!thePrefs.enableUPnP() && m_portMapper) {
        shutdownPortMapper();
        logInfo(QStringLiteral("Port mapping: switched off"));
        emit portMapStatusChanged(PortMapStatus::Disabled);
    } else {
        updatePortMappings();
    }
}

// ---------------------------------------------------------------------------
// applyListenPorts — rebind after a port change, when nothing is connected
// ---------------------------------------------------------------------------

PortApplyResult CoreSession::applyListenPorts()
{
    const auto tcp = static_cast<uint16>(thePrefs.port());
    const auto udp = static_cast<uint16>(thePrefs.udpPort());
    const uint16 serverUdp = thePrefs.serverUDPPort();
    const bool tcpChanged = tcp != m_appliedTcpPort;
    const bool udpChanged = udp != m_appliedUdpPort;
    const bool serverUdpChanged = serverUdp != m_appliedServerUdpPort;
    if (!tcpChanged && !udpChanged && !serverUdpChanged)
        return PortApplyResult::Unchanged;

    if (m_netSuspended) {
        rememberAppliedPorts();   // resumeNetworking() binds from the prefs
        return PortApplyResult::Applied;
    }

    // A socket that never came up has nothing to move; UDP switched on or off
    // (port 0) creates or drops one, which only a start does.
    const bool udpToggled = udpChanged && (udp == 0 || m_appliedUdpPort == 0);
    const bool movable = (!tcpChanged || m_listenSocket) && (!udpChanged || m_clientUDP)
        && (!serverUdpChanged || m_serverUDP) && !udpToggled;
    if (!movable || !isNetworkIdle()) {
        logWarning(QStringLiteral("Port change (TCP %1, UDP %2) needs a restart: the core is "
                                  "connected. Still listening on TCP %3, UDP %4.")
                       .arg(tcp).arg(udp).arg(boundTcpPort()).arg(boundUdpPort()));
        return PortApplyResult::RestartRequired;
    }

    // ed3k waited on its own socket on this port (§14.1): it lets go, comes back shared
    if (udpChanged && theApp.yieldEd3kUdpPort)
        theApp.yieldEd3kUdpPort(udp);

    // eD2K hard off: closed ones stay closed, the new port comes with the switch
    const bool tcpOpen = !thePrefs.disableEd2k();
    const bool udpOpen = ed2kUdpWanted();
    bool ok = true;
    if (tcpChanged && tcpOpen && !m_listenSocket->rebind(tcp)) {
        ok = false;
        if (!m_listenSocket->rebind(m_appliedTcpPort))
            logError(QStringLiteral("TCP listen socket is closed: port %1 could not be reopened")
                         .arg(m_appliedTcpPort));
    }
    if (ok && udpChanged && udpOpen && !m_clientUDP->rebind(udp)) {
        ok = false;
        if (!m_clientUDP->rebind(m_appliedUdpPort))
            logError(QStringLiteral("Client UDP socket is closed: port %1 could not be reopened")
                         .arg(m_appliedUdpPort));
        // Both or neither: put TCP back too
        if (tcpChanged && tcpOpen)
            m_listenSocket->rebind(m_appliedTcpPort);
    }
    if (ok && udpChanged && !udpOpen)
        m_clientUDP->close();   // was open for ed3k on the old port
    if (ok && serverUdpChanged) {
        m_serverUDP->close();
        if (tcpOpen)
            m_serverUDP->create();   // 0 = server UDP off, not a failure
    }

    if (theApp.serverConnect) {
        ServerConnectConfig cfg = theApp.serverConnect->config();
        cfg.listenPort = boundTcpPort();
        theApp.serverConnect->setConfig(cfg);
    }
    updatePortMappings();

    if (!ok) {
        publishListenPorts();
        logError(QStringLiteral("Port change failed (TCP %1, UDP %2) — port in use? Still "
                                "listening on TCP %3, UDP %4.")
                     .arg(tcp).arg(udp).arg(boundTcpPort()).arg(boundUdpPort()));
        return PortApplyResult::BindFailed;
    }
    rememberAppliedPorts();
    logInfo(QStringLiteral("Ports changed: now listening on TCP %1, UDP %2")
                .arg(boundTcpPort()).arg(boundUdpPort()));
    return PortApplyResult::Applied;
}

// ---------------------------------------------------------------------------
// applyEd2kDisabled — eD2K hard off / back on
// ---------------------------------------------------------------------------

void CoreSession::applyEd2kDisabled()
{
    // also after any prefs save: ed3k on or off the eD2K UDP port keeps that one open
    syncEd2kPorts();
    if (thePrefs.disableEd2k() == m_ed2kOffApplied)
        return;
    m_ed2kOffApplied = thePrefs.disableEd2k();
    // ed3k-only files: hashed for eD2K now (KnownFile::isEd3kOnly); new ones follow the switch
    if (theApp.sharedFileList)
        theApp.sharedFileList->reload();
    if (thePrefs.disableEd2k()) {
        logWarning(QStringLiteral("eD2K disabled — closing every eD2K connection"));
        m_resumeEd2k = false;
        m_resumeKad = false;
        m_offlineResumeEd2k = false;
        if (theApp.serverConnect) {
            theApp.serverConnect->stopConnectionTry();
            theApp.serverConnect->disconnect();
        }
        if (m_kademlia && m_kademlia->isRunning())
            m_kademlia->stop();
        return;   // syncEd2kPorts() closed the peer connections
    }
    logInfo(QStringLiteral("eD2K enabled again"));
    if (!thePrefs.autoConnect())
        return;
    const bool ed2k = thePrefs.networkED2K();
    const bool kad = thePrefs.kadUsable();
    if (m_connectHold || m_netSuspended) {
        m_resumeEd2k = ed2k;
        m_resumeKad = kad;
        return;
    }
    if (ed2k && theApp.connectionOffline)
        m_offlineResumeEd2k = true;
    else if (ed2k && theApp.serverConnect && !theApp.serverConnect->isConnected()
             && !theApp.serverConnect->isConnecting())
        theApp.serverConnect->connectToAnyServer();
    if (kad && m_kademlia && !m_kademlia->isRunning())
        m_kademlia->start();
}

uint16 CoreSession::boundTcpPort() const
{
    return m_listenSocket && m_listenSocket->isListening() ? m_listenSocket->connectedPort()
                                                           : uint16{0};
}

uint16 CoreSession::boundUdpPort() const
{
    return m_clientUDP && m_clientUDP->isBound() ? m_clientUDP->connectedPort() : uint16{0};
}

// ---------------------------------------------------------------------------
// releaseConnectHold — the wizard is done: auto-connect now
// ---------------------------------------------------------------------------

void CoreSession::releaseConnectHold()
{
    if (!m_connectHold)
        return;
    m_connectHold = false;
    emit connectHoldReleased();
    if (theApp.loading)
        return;   // finishStart() does the connecting

    // Current prefs: the wizard may have switched a network off.
    const bool ed2k = thePrefs.networkED2K() && thePrefs.autoConnect();
    const bool kad = thePrefs.kadUsable() && thePrefs.autoConnect();
    if (m_netSuspended) {
        m_resumeEd2k = ed2k;
        m_resumeKad = kad;
        return;
    }
    logInfo(QStringLiteral("First start wizard finished — connecting"));
    if (ed2k && theApp.connectionOffline)
        m_offlineResumeEd2k = true;   // Kad still starts: it sees the way back
    else if (ed2k && theApp.serverConnect && !theApp.serverConnect->isConnected()
        && !theApp.serverConnect->isConnecting())
        theApp.serverConnect->connectToAnyServer();
    if (kad && m_kademlia && !m_kademlia->isRunning())
        m_kademlia->start();
}

// ---------------------------------------------------------------------------
// buildPortMapRequests — the mappings that should currently exist
// ---------------------------------------------------------------------------

std::vector<PortMapRequest> CoreSession::buildPortMapRequests() const
{
    std::vector<PortMapRequest> requests;

    auto add = [&requests](PortMapPurpose purpose, PortMapProtocol protocol, uint16 port,
                           const QString& description) {
        if (port == 0)
            return;
        PortMapRequest request;
        request.purpose = purpose;
        request.protocol = protocol;
        request.family = PortMapFamily::IPv4;
        request.internalPort = port;
        request.description = description;
        requests.push_back(request);

        // IPv6 has no NAT: the same port is opened as a firewall pinhole. On a
        // CGNAT line this is the only path that yields real inbound reachability,
        // so it is requested whenever we hold a routable address. Not for a NAT66
        // override: a pinhole needs an internal client on one of our interfaces.
        if (thePrefs.portMapIPv6() && theApp.hasConfidentPublicIPv6()
            && theApp.isLocalIPv6(theApp.publicIPv6())) {
            PortMapRequest v6 = request;
            v6.family = PortMapFamily::IPv6;
            v6.internalClient = theApp.publicIPv6();
            requests.push_back(v6);
        }
    };

    // Read the bound ports, not the preferences: with port 0 the OS assigns one,
    // and forwarding the configured value would open a port nothing listens on.
    const uint16 tcpPort = m_listenSocket ? m_listenSocket->connectedPort()
                                          : static_cast<uint16>(thePrefs.port());
    const uint16 udpPort = m_clientUDP ? m_clientUDP->connectedPort()
                                       : static_cast<uint16>(thePrefs.udpPort());

    // eD2K hard off: no mapping for a closed port; the UDP one stays for ed3k on it
    if (!thePrefs.disableEd2k())
        add(PortMapPurpose::Ed2kTcp, PortMapProtocol::Tcp, tcpPort, QStringLiteral("eMule TCP"));
    if (ed2kUdpWanted())
        add(PortMapPurpose::Ed2kClientUdp, PortMapProtocol::Udp, udpPort,
            QStringLiteral("eMule UDP"));

    // The server UDP port is deliberately absent. UDPSocket only ever receives
    // OP_GLOBSEARCHRES / OP_GLOBFOUNDSOURCES / OP_GLOBSERVSTATRES /
    // OP_SERVER_DESC_RES, every one of them a reply to a request we sent first,
    // so our own outbound datagram already opens the NAT binding. Mapping it
    // would add inbound attack surface for no gain — do not "fix" this.

    if (thePrefs.webServerEnabled() && thePrefs.webServerUPnP()) {
        add(PortMapPurpose::WebServer, PortMapProtocol::Tcp, m_webServerPort, QStringLiteral("eMule Web"));
    }

#ifdef EMULE_HAVE_BITTORRENT
    // libtorrent's own UPnP/NAT-PMP stay off (BtSettingsMap): one mapper per app
    if (thePrefs.btEnabled() && thePrefs.btPortMapping()) {
        const auto btPort = static_cast<uint16>(thePrefs.btListenPort());
        add(PortMapPurpose::BtTcp, PortMapProtocol::Tcp, btPort, QStringLiteral("eMule BitTorrent TCP"));
        add(PortMapPurpose::BtUdp, PortMapProtocol::Udp, btPort, QStringLiteral("eMule BitTorrent UDP"));
    }
    // the bundled I2P router's NTCP2/SSU2 port: reachable routers get faster tunnels
    if (thePrefs.btEnabled() && thePrefs.btPortMapping() && thePrefs.btI2pMode() == Preferences::kBtI2pBundled
        && thePrefs.btI2pRouterPort() != 0) {
        const uint16 i2pPort = thePrefs.btI2pRouterPort();
        add(PortMapPurpose::I2pTcp, PortMapProtocol::Tcp, i2pPort, QStringLiteral("eMule I2P TCP"));
        add(PortMapPurpose::I2pUdp, PortMapProtocol::Udp, i2pPort, QStringLiteral("eMule I2P UDP"));
    }
#endif

#ifdef EMULE_HAVE_ED3K
    // the ed3k node's own UDP socket (src/ed3k/Ed3kSession); 0 = not resolved yet. On the
    // eD2K UDP port it shares that socket and its mapping (§14.1)
    if (thePrefs.ed3kEnabled() && thePrefs.ed3kUdpPort() != udpPort)
        add(PortMapPurpose::Ed3kUdp, PortMapProtocol::Udp, thePrefs.ed3kUdpPort(),
            QStringLiteral("eMule ed3k UDP"));
#endif

    // the GUI/phone port, opt-in (ipc.upnp): only when it listens beyond this computer
    if (thePrefs.ipcUPnP()) {
        const QString listen = thePrefs.ipcListenAddress().trimmed();
        const QHostAddress at(listen);
        if (!listen.isEmpty() && !at.isLoopback())   // "*", a LAN address or a name
            add(PortMapPurpose::Ipc, PortMapProtocol::Tcp, thePrefs.ipcPort(), QStringLiteral("eMule GUI/phone"));
    }

    return requests;
}

// ---------------------------------------------------------------------------
// Local IPv6
// ---------------------------------------------------------------------------

void CoreSession::initLocalIPv6()
{
    // filterLANIPs is the existing "this is a real network" switch. Clearing it already means
    // "I am on a private/test network, stop rejecting non-routable peers" for Kad and the
    // server list; extend the same intent to IPv6 acceptance so an interop rig on ::1 or
    // 2001:db8::/32 works without a second, near-identical preference.
    Address::setLabNetworkMode(!thePrefs.filterLANIPs());
    if (Address::labNetworkMode())
        logWarning(QStringLiteral("IPv6: lab mode active (filterLANIPs is off) — accepting "
                                  "loopback, ULA, link-local and documentation addresses"));

    theApp.onPublicIPv6Changed = &CoreSession::markPeersForIPChange;
    theApp.onIPv6PinholeOpened = [] {
        if (theApp.serverConnect)
            theApp.serverConnect->ipv6PinholeOpened();
    };
    if (thePrefs.ipv6AssumeReachable())
        logInfo(QStringLiteral("IPv6: ipv6AssumeReachable set — advertising our IPv6 to peers "
                               "without proof"));

    // Publish first, then narrate: the advisory reports the address actually in effect,
    // which may come from publicIPv6Override rather than auto-selection.
    const IPv6PrivacyReport report = scanBoundIPv6();
    const Address effective = updatePublicIPv6(report);
    logIPv6PrivacyAdvisory(report, effective);   // the one and only call site
}

// ---------------------------------------------------------------------------
// markPeersForIPChange — AppContext::onPublicIPv6Changed hook, installed above.
//
// Queue an IPv6 IP-change notification for every connected peer that can use it.
// Only marks them: the packet goes out when the upload queue or a source list
// next walks the client, so an address rotation never fans a write out to every
// socket at once.
// ---------------------------------------------------------------------------

void CoreSession::markPeersForIPChange(const Address& effective)
{
    // The server too, when it takes OP_IPV6_UPDATE (a no-op when it holds this address)
    if (theApp.serverConnect)
        theApp.serverConnect->syncServerIPv6();
    if (effective.isNull() || !theApp.clientList || !theApp.shouldAdvertisePublicIPv6())
        return;
    int marked = 0;
    theApp.clientList->forEachClient([&](UpDownClient* client) {
        if (!client || !client->supportsIPv6())
            return;
        if (!client->socket() || !client->socket()->isConnected())
            return;
        client->markSendIPPending();
        ++marked;
    });
    if (marked > 0)
        logDebug(QStringLiteral("IPv6: queued IP-change notice for %1 connected peer(s)")
                    .arg(marked));
}

// ---------------------------------------------------------------------------
// ensureDataDirectories — Incoming + Temp, created by the core only
// ---------------------------------------------------------------------------

bool CoreSession::ensureDataDirectories(const QString& incomingDir, const QStringList& tempDirs)
{
    bool ok = true;
    QStringList dirs = tempDirs;
    dirs.prepend(incomingDir);
    for (const QString& dir : std::as_const(dirs)) {
        if (dir.isEmpty())
            continue;
        // unplugged: mkpath would make a stand-in on the boot disk that hides the mount
        if (!volumeMissing(dir) && QDir().mkpath(dir))
            continue;
        logWarning(QStringLiteral("Cannot create directory %1").arg(dir));
        ok = false;
    }
    return ok;
}

// ---------------------------------------------------------------------------
// suspendNetworking / resumeNetworking — the bound interface went away or changed
// ---------------------------------------------------------------------------

void CoreSession::suspendNetworking()
{
    m_netSuspended = true;
    m_resumeEd2k = (theApp.serverConnect
                    && (theApp.serverConnect->isConnected() || theApp.serverConnect->isConnecting()))
        || m_resumeConnectTimer.isActive();
    m_resumeConnectTimer.stop();
    m_resumeKad = m_kademlia && m_kademlia->isRunning();
    logWarning(QStringLiteral("Network interface changed or lost — closing all connections"));

    if (theApp.serverConnect) {
        theApp.serverConnect->stopConnectionTry();
        theApp.serverConnect->disconnect();
        theApp.serverConnect->noteNetworkChanged();
    }
    if (m_kademlia)
        m_kademlia->stop();
    if (m_portMapper)
        m_portMapper->stopForInterfaceChange();
    if (m_reachWatch)
        m_reachWatch->reset();
    if (m_listenSocket) {
        m_listenSocket->disconnectAll(QStringLiteral("Network interface lost"));
        m_listenSocket->stopListening();
    }
    if (m_clientUDP)
        m_clientUDP->close();
    if (m_serverUDP)
        m_serverUDP->close();
    if (theApp.onNetworkSuspended)
        theApp.onNetworkSuspended(true);
}

void CoreSession::resumeNetworking()
{
    m_netSuspended = false;
    logStatusInfo(QStringLiteral("Network interface available — reopening sockets"));

    // eD2K hard off: its ports stay closed, the client UDP one open for ed3k on it
    const bool ed2kOff = thePrefs.disableEd2k();
    if (m_listenSocket && !ed2kOff && !m_listenSocket->startListening(thePrefs.port()))
        logWarning(QStringLiteral("Failed to bind TCP listen socket on port %1").arg(thePrefs.port()));
    // Port 0 is UDP off, not "any port"
    if (m_clientUDP && thePrefs.udpPort() != 0 && ed2kUdpWanted()
        && !m_clientUDP->rebind(static_cast<uint16>(thePrefs.udpPort())))
        logError(QStringLiteral("Failed to bind client UDP socket on port %1").arg(thePrefs.udpPort()));
    if (m_serverUDP && !ed2kOff && !m_serverUDP->create())
        logWarning(QStringLiteral("Failed to bind server UDP socket"));
    rememberAppliedPorts();
    m_appliedListen = BindAddress::listenAddresses();

    if (theApp.serverConnect) {
        ServerConnectConfig cfg = theApp.serverConnect->config();
        cfg.bindAddress = BindAddress::ipv4Literal();
        if (const uint16 tcp = boundTcpPort())
            cfg.listenPort = tcp;   // the login announces it
        theApp.serverConnect->setConfig(cfg);
    }
    updatePublicIPv6(scanBoundIPv6());
    if (m_portMapper) {
        m_portMapper->start();
        updatePortMappings();
    }
    if (theApp.onNetworkSuspended)
        theApp.onNetworkSuspended(false);

    if (m_connectHold)
        return;   // releaseConnectHold() connects
    if (m_resumeEd2k && theApp.connectionOffline)
        m_offlineResumeEd2k = true;
    else if (m_resumeEd2k && theApp.serverConnect)
        startResumeConnect();
    if (m_resumeKad && m_kademlia)
        m_kademlia->start();
}

// #156: the server tests the port at login, and a fresh interface's port (VPN
// forward, router mapping) opens a while later. Wait a moment, longer while the
// port mapper still probes, so the test does not hit a closed port.
void CoreSession::startResumeConnect()
{
    m_resumeConnectWait.start();
    logInfo(QStringLiteral("Waiting for the port to open before connecting to a server"));
    m_resumeConnectTimer.start(kResumeConnectMinMs);
}

void CoreSession::onResumeConnectTimer()
{
    ServerConnect* sc = theApp.serverConnect;
    if (theApp.closing || m_netSuspended || m_connectHold || !sc || sc->isConnected() || sc->isConnecting())
        return;   // suspended again, or connected by hand meanwhile
    const bool probing = m_portMapper && m_portMapper->status() == PortMapStatus::Probing;
    if (probing && m_resumeConnectWait.elapsed() < kResumeConnectMaxMs) {
        m_resumeConnectTimer.start(1000);
        return;
    }
    if (theApp.connectionOffline) {
        m_offlineResumeEd2k = true;
        return;
    }
    sc->connectToAnyServer();
}

void CoreSession::syncListenAddresses()
{
    const QList<QHostAddress> now = BindAddress::listenAddresses();
    const bool changed = now != m_appliedListen;
    m_appliedListen = now;
    // also when unchanged: each retries its pending addresses (IPv6 DAD, port held)
    if (m_listenSocket)
        m_listenSocket->syncAddresses(now);
    if (m_clientUDP)
        m_clientUDP->syncAddresses(now);
    if (m_serverUDP)
        m_serverUDP->syncAddresses(now);
    if (theApp.onListenAddresses)
        theApp.onListenAddresses(now, changed);
}

void CoreSession::syncConnectionChecker()
{
    if (!m_connChecker || theApp.closing)
        return;
    // Kad first: configure() with a stale Kad state would start a URL-only probe
    const bool kadRunning = m_kademlia && m_kademlia->isRunning();
    m_connChecker->setKadState(kadRunning, kadRunning && m_kademlia->isNetworkOffline(),
                               kadRunning && m_kademlia->hasNetworkEvidence());
    m_connChecker->configure(thePrefs.connectionChecker(), thePrefs.connectionCheckerUrl(),
                             thePrefs.connectionCheckInterval());
}

void CoreSession::onConnectionOfflineChanged(bool offline)
{
    if (theApp.closing)
        return;
    theApp.connectionOffline = offline;
    theApp.connectionOfflineReason = offline ? m_connChecker->reason() : QString();
    theApp.connectionOfflineSince = offline ? static_cast<qint64>(m_connChecker->offlineSince()) : 0;
    ServerConnect* sc = theApp.serverConnect;
    if (offline) {
        // stops the dead-server count too: every server fails while the line is down
        m_offlineResumeEd2k = sc && (sc->isConnected() || sc->isConnecting() || m_resumeConnectTimer.isActive());
        m_resumeConnectTimer.stop();
        if (sc) {
            sc->noteNetworkChanged();   // #156: a VPN may come back with a fresh, late port
            sc->setOfflineHold(true);
            sc->stopConnectionTry();
            if (sc->disconnect())
                logInfo(QStringLiteral("Disconnected from the eD2K server until the internet is back"));
        }
    } else {
        if (sc)
            sc->setOfflineHold(false);
        const bool reconnect = m_offlineResumeEd2k
            || (thePrefs.autoConnect() && thePrefs.networkED2K() && thePrefs.reconnect());
        m_offlineResumeEd2k = false;
        if (reconnect && sc && !m_connectHold && !m_netSuspended && BindAddress::outboundAllowed()
            && !sc->isConnected() && !sc->isConnecting()) {
            logInfo(QStringLiteral("Internet back — reconnecting to an eD2K server"));
            sc->connectToAnyServer();
        }
    }
    if (theApp.onConnectionOfflineChanged)
        theApp.onConnectionOfflineChanged(offline);
}


bool CoreSession::isNetworkIdle() const
{
    if (theApp.serverConnect
        && (theApp.serverConnect->isConnected() || theApp.serverConnect->isConnecting()))
        return false;
    if (m_kademlia && m_kademlia->isRunning())
        return false;
    return !m_listenSocket || m_listenSocket->openSockets() == 0;
}

void CoreSession::rememberAppliedPorts()
{
    m_appliedTcpPort = static_cast<uint16>(thePrefs.port());
    m_appliedUdpPort = static_cast<uint16>(thePrefs.udpPort());
    m_appliedServerUdpPort = thePrefs.serverUDPPort();
    publishListenPorts();
}

void CoreSession::reportBindFailure(int port)
{
    if (!m_failedBindPorts.contains(port))
        m_failedBindPorts.append(port);
    emit portBindFailed(port);
}

void CoreSession::publishListenPorts()
{
    // Closed sockets (suspended, never bound) stand for the port they will get
    const uint16 tcp = m_netSuspended ? uint16{0} : boundTcpPort();
    const uint16 udp = m_netSuspended ? uint16{0} : boundUdpPort();
    theApp.setListeningPorts(tcp != 0 ? tcp : m_appliedTcpPort,
                             m_appliedUdpPort == 0 ? uint16{0}
                                                   : udp != 0 ? udp : m_appliedUdpPort);
}

// ---------------------------------------------------------------------------
// loadStep / finishStart — the part of start() that runs from the event loop
// ---------------------------------------------------------------------------

void CoreSession::loadStep()
{
    // Longest one slice may keep the event loop (and with it IPC) waiting
    constexpr qint64 kSliceMs = 50;
    const LoadStage announced = m_loadStage;

    switch (m_loadStage) {
    case LoadStage::IpFilter:
        // Before the part files: their sources are checked against it. The server
        // list re-checks itself on filterLoaded.
        // loadFromDefaultFile() logs the result (entry count, or why not loaded)
        // parsed on a worker (was: here, a list of MBs); the part files wait for it
        if (m_ipFilter) {
            ++m_startReads;
            m_ipFilter->loadFromDefaultFileAsync(thePrefs.configDir(), [this](int) { startReadDone(); });
        }
        m_loadStage = LoadStage::Credits;
        break;

    case LoadStage::Credits:
        // Before any client exists: loading replaces entries a client may point to
        if (m_clientCredits) {
            const QString creditsPath = QDir(thePrefs.configDir()).filePath(
                QStringLiteral("clients.met"));
            if (QFile::exists(creditsPath)) {
                // read on a worker (was: here); saved only once in (m_creditsLoaded)
                ++m_startReads;
                m_clientCredits->loadListAsync(creditsPath, this, [this](bool) {
                    m_creditsLoaded = true;
                    startReadDone();
                });
            } else {
                logInfo(QStringLiteral("Credit file not found, 0 clients are known"));
                m_creditsLoaded = true;
            }
        } else {
            m_creditsLoaded = true;
        }
        // Read even while switched off: turning it on later finds the old records. On a
        // worker (was: here); records made meanwhile stay, saves wait for it
        if (m_clientAnalyzer && QFile::exists(clientAnalyzerPath())) {
            ++m_startReads;
            m_clientAnalyzer->loadAsync(clientAnalyzerPath(), [this](bool) { startReadDone(); });
        }
        m_loadStage = LoadStage::KnownFiles;
        break;

    case LoadStage::KnownFiles:
        if (m_knownFileList) {
            // read and parsed on a worker (was: here); the shared files wait for it
            m_knownFileList->initAsync(thePrefs.configDir(), this, [this](bool) {
                m_knownFilesLoaded = true;
                if (std::exchange(m_knownFilesAwaited, false))
                    loadStep();
            });
        } else {
            m_knownFilesLoaded = true;
        }
        m_loadStage = LoadStage::SharedFiles;
        break;

    case LoadStage::SharedFiles:
        // shares match against the known records
        if (!m_knownFilesLoaded) {
            m_knownFilesAwaited = true;
            return;   // initAsync()'s done calls loadStep()
        }
        // own-drive folders (cloud mounted into a folder) before the first listing
        setManualFolderMounts(thePrefs.ownVolumeFolders());
        // Initial scan of shared files
        if (theApp.sharedFileList) {
            ensureSeenFileIndex();   // our own shares are files we have seen
            // The folders are listed off-thread (#84): the list exists once the first
            // full pass applied. MFC starts CAICHSyncThread then (srchybrid/EmuleDlg.cpp:641).
            auto* shared = theApp.sharedFileList;
            auto first = std::make_shared<QMetaObject::Connection>();
            *first = connect(shared, &SharedFileList::scanned, this, [this, shared, first](bool full) {
                if (!full || m_aichSync)
                    return;
                disconnect(*first);
                m_sharedFilesScanned = true;
                m_aichSync = std::make_unique<AICHSyncThread>(thePrefs.configDir(), shared);
                m_aichSync->setPurgeSource(theApp.knownFileList);
                m_aichSync->start(QThread::LowPriority);
                schedulePurgeStaleRecords();
            });
            shared->reload();
            shared->setPollMinutes(thePrefs.sharedDirsPollMinutes());
            shared->setWatchingEnabled(thePrefs.watchSharedDirs());
        }
        // Existing .part files from the configured temp directories, listed and read off-thread.
        // One job per dir: a slow one (network mount, disk asleep) must not hold the start
        listPartMetDirs();
        m_loadStage = LoadStage::PartFiles;
        break;

    case LoadStage::PartFiles: {
        // the IP filter and the credits first: sources are checked against them
        if (m_startReads > 0) {
            m_startReadsAwaited = true;
            return;   // startReadDone() calls loadStep()
        }
        if (!m_partMetsListed) {
            m_partMetsAwaited = true;
            return;   // the listing calls loadStep() when it lands
        }
        QElapsedTimer slice;
        slice.start();
        while (m_nextPartMet < m_pendingPartMets.size() && slice.elapsed() < kSliceMs) {
            const PartMetPreload& pre = m_pendingPartMets[m_nextPartMet++];
            m_downloadQueue->loadPartMet(pre.metPath, &pre);
        }
        if (m_nextPartMet >= m_pendingPartMets.size()) {
            m_pendingPartMets.clear();
            m_downloadQueue->sortByPriority();
            logInfo(QStringLiteral("DownloadQueue initialized — %1 files loaded")
                        .arg(m_downloadQueue->fileCount()));
            m_loadStage = LoadStage::Network;
        }
        break;
    }

    case LoadStage::Network:
        finishStart();
        m_loadStage = LoadStage::Done;
        theApp.loading = false;
        emit loaded();
        return;

    case LoadStage::Done:
        return;
    }

    // Ahead of the stage it names: a stage is one blocking step, and whoever
    // watches should know what it is waiting for
    if (m_loadStage != announced) {
        switch (m_loadStage) {
        case LoadStage::Credits:     emit loadStageChanged(QStringLiteral("credits")); break;
        case LoadStage::KnownFiles:  emit loadStageChanged(QStringLiteral("known-files")); break;
        case LoadStage::SharedFiles: emit loadStageChanged(QStringLiteral("shared-files")); break;
        case LoadStage::PartFiles:   emit loadStageChanged(QStringLiteral("part-files")); break;
        case LoadStage::Network:     emit loadStageChanged(QStringLiteral("network")); break;
        default: break;
        }
    }
    QTimer::singleShot(0, this, &CoreSession::loadStep);
}

void CoreSession::listPartMetDirs()
{
    m_partMetsListed = false;
    m_pendingPartMets.clear();
    m_nextPartMet = 0;
    m_partMetDirsPending.clear();
    for (const QString& dir : thePrefs.tempDirs())
        if (!m_partMetDirsPending.contains(dir))
            m_partMetDirsPending << dir;
    if (m_partMetDirsPending.isEmpty()) {
        m_partMetsListed = true;
        return;
    }
    QElapsedTimer started;
    started.start();
    for (const QString& dir : std::as_const(m_partMetDirsPending)) {
        diskPool().start([self = QPointer<CoreSession>(this), dir, started] {
            auto mets = std::make_shared<std::vector<PartMetPreload>>();   // the post takes copyable functions
            for (const QString& path : DownloadQueue::partMetFiles({dir})) {
                if (shuttingDown())
                    return;   // a partial list would load as the whole one
                mets->push_back(PartMetPreload::read(path));
            }
            postToMainThread([self, dir, started, mets] {
                if (self)
                    self->partMetDirListed(dir, std::move(*mets), started.elapsed());
            });
        });
    }
    // Go on without the dirs still listing then: they are taken up when they answer
    QTimer::singleShot(kSlowTempDirMs, this, [this] {
        if (m_partMetsListed)
            return;
        logInfo(QStringLiteral("Temp folder slow to answer, start goes on without it: %1")
                    .arg(m_partMetDirsPending.join(QStringLiteral(", "))));
        m_partMetsListed = true;
        if (std::exchange(m_partMetsAwaited, false))
            loadStep();
    });
}

void CoreSession::partMetDirListed(const QString& dir, std::vector<PartMetPreload> mets, qint64 tookMs)
{
    m_partMetDirsPending.removeOne(dir);
    if (!m_partMetsListed) {
        // in time: loaded with the others in loadStep()
        std::ranges::move(mets, std::back_inserter(m_pendingPartMets));
        if (m_partMetDirsPending.isEmpty()) {
            m_partMetsListed = true;
            if (std::exchange(m_partMetsAwaited, false))
                loadStep();
        }
        return;
    }
    // late: start went on without it
    if (m_loadStage == LoadStage::PartFiles) {
        std::ranges::move(mets, std::back_inserter(m_pendingPartMets));   // loadStep() still slicing
        logInfo(QStringLiteral("Temp folder answered after %1 s: %2").arg(tookMs / 1000).arg(dir));
        return;
    }
    const int added = m_downloadQueue ? m_downloadQueue->takeUpPartMets(mets) : 0;
    logInfo(QStringLiteral("Temp folder answered after %1 s: %2 — %3 eD2K download(s) taken up")
                .arg(tookMs / 1000).arg(dir).arg(added));
}

void CoreSession::finishStart()
{
    // After the queues are filled: its tick scans one and writes into the other.
    if (m_httpCache)
        m_httpCache->start();

    initListenSocket();
    initClientUDP();

    // Auto-connect to a server at startup, if enabled.
    // MFC: CemuleDlg::StartConnection() — emuleDlg.cpp:1978, reached from
    // DoAutoConnect() (EmuleDlg.cpp:742). autoConnect gates *connecting*;
    // networkED2K keeps the default Kad-only profile Kad-only.
    const bool autoConnect = thePrefs.autoConnect() && BindAddress::outboundAllowed() && !m_connectHold
                             && !thePrefs.disableEd2k();
    if (thePrefs.disableEd2k())
        logInfo(QStringLiteral("eD2K is disabled: no server, Kad or peer connections"));
    if (autoConnect && thePrefs.networkED2K() && m_serverConnect)
        m_serverConnect->connectToAnyServer();

    // Kad likewise: enabled AND auto-connect. Otherwise the object stays constructed
    // and addressable via Kademlia::instance(), so a manual connect from the GUI/IPC
    // (BootstrapKad) can start it later. MFC gates Start() the same way
    // (StartConnection, emuleDlg.cpp:1983) while CKademlia stays an always-addressable
    // static. A failed start is left constructed too, so a retry does not hit a null
    // instance.
    if (autoConnect && thePrefs.kadUsable() && m_kademlia) {
        m_kademlia->start();
        if (m_kademlia->isRunning())
            logDebug(QStringLiteral("Kademlia started."));
        else
            logWarning(QStringLiteral("Kademlia failed to start."));
    }

    initPortMapper();
    initReachabilityWatch();
    initScheduler();

    // After the auto-connect: it starts online and only Kad or the URL say otherwise
    m_connChecker = std::make_unique<ConnectionChecker>();
    connect(m_connChecker.get(), &ConnectionChecker::offlineChanged,
            this, &CoreSession::onConnectionOfflineChanged);
    syncConnectionChecker();

    if (!BindAddress::outboundAllowed()) {
        // Nothing was opened or dialled; pick up from here when the interface appears.
        m_netSuspended = true;
        m_resumeEd2k = thePrefs.networkED2K() && thePrefs.autoConnect();
        m_resumeKad = thePrefs.kadUsable() && thePrefs.autoConnect();
    }
    m_appliedBind = BindAddress::current();
    m_appliedListen = BindAddress::listenAddresses();
    rememberAppliedPorts();
    theApp.onBindSelectionChanged = [this] { return applyBindSelection(); };
    // addresses come and go between two watchdog ticks: follow them at once
    m_addressWatch = std::make_unique<AddressWatch>();
    connect(m_addressWatch.get(), &AddressWatch::changed, this, [this] {
        if (BindAddress::isConfigured() || m_netSuspended)
            applyBindSelection();
    });
    theApp.applyListenPorts = [this] { return applyListenPorts(); };
    m_ed2kOffApplied = thePrefs.disableEd2k();
    theApp.applyEd2kDisabled = [this] { applyEd2kDisabled(); };
    m_tickCounter = 0;
    m_timer.start();
}

void CoreSession::randomizeListenPorts()
{
    const uint16 lo = thePrefs.randomPortMin();
    const uint16 hi = thePrefs.randomPortMax();
    QSet<uint16> taken;
    const auto pick = [&](const std::function<bool(uint16)>& isFree) {
        const uint16 port = Preferences::randomPort(
            [&](uint16 p) { return !taken.contains(p) && isFree(p); }, lo, hi);
        taken.insert(port);
        return port;
    };

    // one port for TCP and UDP (and ed3k) stays one port
    const bool joined = thePrefs.udpPort() == thePrefs.port();
    [[maybe_unused]] const bool ed3kJoined = thePrefs.ed3kUdpPort() == thePrefs.port();
    if (joined) {
        const uint16 port = pick([](uint16 p) { return Preferences::tcpPortFree(p) && Preferences::udpPortFree(p); });
        thePrefs.setPort(port);
        thePrefs.setUdpPort(port);
    } else {
        thePrefs.setPort(pick(&Preferences::tcpPortFree));
        if (thePrefs.udpPort() != 0)   // 0 = UDP off
            thePrefs.setUdpPort(pick(&Preferences::udpPortFree));
    }
    // libtorrent listens on TCP and UDP of the one port
    if (thePrefs.btEnabled())
        thePrefs.setBtListenPort(pick([](uint16 p) {
            return Preferences::tcpPortFree(p) && Preferences::udpPortFree(p);
        }));
#ifdef EMULE_HAVE_ED3K
    if (ed3kJoined)
        thePrefs.setEd3kUdpPort(thePrefs.port());
    else if (thePrefs.ed3kEnabled())
        thePrefs.setEd3kUdpPort(pick(&Preferences::udpPortFree));
#endif

    logInfo(QStringLiteral("Random listen ports from %1-%2: TCP %3, UDP %4%5")
                .arg(lo).arg(hi).arg(thePrefs.port()).arg(thePrefs.udpPort())
                .arg(thePrefs.btEnabled()
                         ? QStringLiteral(", BitTorrent %1").arg(thePrefs.btListenPort())
                         : QString()));
}

QString CoreSession::clientAnalyzerPath()
{
    return QDir(thePrefs.configDir()).filePath(QStringLiteral("clientanalyzer.met"));
}


// ---------------------------------------------------------------------------
// syncEd2kPorts — eD2K hard off closes its ports; ed3k on the client UDP one keeps it
// ---------------------------------------------------------------------------

void CoreSession::syncEd2kPorts()
{
    if (m_netSuspended)
        return;   // resumeNetworking() opens by the same rule
    const bool off = thePrefs.disableEd2k();
    bool changed = false;
    if (m_listenSocket) {
        if (off && m_listenSocket->isListening()) {
            m_listenSocket->disconnectAll(QStringLiteral("eD2K is disabled"));
            m_listenSocket->stopListening();
            logInfo(QStringLiteral("TCP port %1 closed: eD2K is disabled").arg(m_appliedTcpPort));
            changed = true;
        } else if (!off && !m_listenSocket->isListening()) {
            if (m_listenSocket->startListening(thePrefs.port()))
                logInfo(QStringLiteral("TCP listen socket reopened on port %1").arg(thePrefs.port()));
            else
                logWarning(QStringLiteral("Failed to bind TCP listen socket on port %1").arg(thePrefs.port()));
            changed = true;
        }
    }
    const auto udpPort = static_cast<uint16>(thePrefs.udpPort());
    if (m_clientUDP && udpPort != 0) {
        const bool wanted = ed2kUdpWanted();
        if (!wanted && m_clientUDP->isBound()) {
            m_clientUDP->close();
            logInfo(QStringLiteral("Client UDP port %1 closed: eD2K is disabled").arg(udpPort));
            changed = true;
        } else if (wanted && !m_clientUDP->isBound()) {
            if (!m_clientUDP->rebind(udpPort))
                logError(QStringLiteral("Failed to bind client UDP socket on port %1").arg(udpPort));
            changed = true;
        }
    }
    if (m_serverUDP) {
        if (off && m_serverUDP->localPort() != 0) {
            m_serverUDP->close();
            changed = true;
        } else if (!off && m_serverUDP->localPort() == 0 && thePrefs.serverUDPPort() != 0) {
            if (!m_serverUDP->create())
                logWarning(QStringLiteral("Failed to bind server UDP socket"));
            changed = true;
        }
    }
    if (!changed)
        return;
    publishListenPorts();
    if (theApp.serverConnect) {
        ServerConnectConfig cfg = theApp.serverConnect->config();
        if (const uint16 tcp = boundTcpPort())
            cfg.listenPort = tcp;
        theApp.serverConnect->setConfig(cfg);
    }
    updatePortMappings();
}

bool CoreSession::ed2kUdpWanted()
{
    if (!thePrefs.disableEd2k())
        return true;
#ifdef EMULE_HAVE_ED3K
    // ed3k on the eD2K UDP port shares its socket (§14.1)
    return thePrefs.ed3kEnabled() && thePrefs.ed3kUdpPort() != 0
           && thePrefs.ed3kUdpPort() == thePrefs.udpPort();
#else
    return false;
#endif
}

void CoreSession::startReadDone()
{
    if (m_startReads > 0 && --m_startReads == 0 && std::exchange(m_startReadsAwaited, false))
        loadStep();
}

} // namespace eMule
