/// @file DaemonApp.cpp
/// @brief Orchestrator for the headless core daemon — implementation.

#include "DaemonApp.h"
#include "AutoUpdater.h"
#include "net/GuardedNetworkAccessManager.h"
#include "CoreNotifierBridge.h"
#include "geo/HostCountryResolver.h"
#include "geo/IP2Country.h"
#include "ApiEventFeeder.h"
#include "DaemonApiBackend.h"
#include "DaemonEd3kWebBackend.h"
#include "DaemonIndexerWebBackend.h"
#include "DaemonHosterWebBackend.h"
#include "DaemonMetaGrabWebBackend.h"
#include "DaemonTorrentWebBackend.h"
#include "DaemonUsenetWebBackend.h"
#include "IpcServer.h"
#include "IpcTlsIdentity.h"
#include "MetaSearchService.h"
#include "PowerManager.h"
#include "CompletionRunner.h"
#include "ScheduleNetworkBridge.h"
#include "BandwidthCoordinator.h"
#include "ArchiveListingBridge.h"
#include "BtBridge.h"
#include "BtFileIndex.h"
#include "LandedCategories.h"
#include "SharedFileRows.h"
#include "BtCreateBridge.h"
#include "Ed3kBridge.h"
#include "Ed3kCreditBridge.h"
#include "Ed3kFiltersBridge.h"
#include "Ed3kUploadsBridge.h"
#include "Ed3kHideBridge.h"
#include "Ed3kDownloadsBridge.h"
#include "Ed3kSetsBridge.h"
#include "Ed3kPaidBridge.h"
#include "Ed3kPaidSellerBridge.h"
#include "Ed3kOwnSetsBridge.h"
#include "Ed3kHosterBridge.h"
#include "ArchiveContentsBridge.h"
#include "archive/ArchiveContentsHook.h"
#include "post/UsenetUnpacker.h"
#include "Ed3kFriendsBridge.h"
#include "Ed3kRoomsBridge.h"
#include "Ed3kTunnelBridge.h"
#include "Ed3kNamesBridge.h"
#include "UsenetBridge.h"
#include "UsenetRetryGrabber.h"

#include "IpcMessage.h"
#include "LogRelay.h"
#include "IpcListenWatch.h"

#include "app/AppConfig.h"
#include "app/AppContext.h"
#include "app/CoreOps.h"
#include "app/CoreSession.h"
#include "PortTestRunner.h"
#include "net/PortTestApi.h"
#include "net/ReachabilityWatch.h"
#include "portmap/GluetunPortSync.h"
#include "webserver/ArrSearchBridge.h"
#include "webserver/ArrWanted.h"
#include "ipfilter/IPFilter.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadLog.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/Kademlia.h"
#include "media/FfmpegLog.h"
#include "net/BindAddress.h"
#include "net/ClientUDPSocket.h"
#include "net/HttpDefaults.h"
#include "net/I2pRouter.h"
#include "net/ListenConflict.h"
#include "net/OwnAddress.h"
#include "prefs/Preferences.h"
#include "stats/Statistics.h"
#include "stats/StatsHistory.h"
#include "stats/StatsSnapshot.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadQueue.h"
#include "UsenetSession.h"
#ifdef EMULE_HAVE_BITTORRENT
#include "BtSession.h"
#include "add/BtWatchFolder.h"
#include "BtTypes.h"
#endif
#ifdef EMULE_HAVE_ED3K
#include "Ed3kBootstrap.h"
#include "Ed3kBrowse.h"
#include "Ed3kChain.h"
#include "Ed3kCredit.h"
#include "Ed3kFilters.h"
#include "Ed3kUploads.h"
#include "Ed3kDownloads.h"
#include "Ed3kFriends.h"
#include "Ed3kRoomDirectory.h"
#include "Ed3kRooms.h"
#include "Ed3kSearch.h"
#include "Ed3kPlainCopies.h"
#include "Ed3kSets.h"
#include "Ed3kLive.h"
#include "Ed3kLiveBroadcast.h"
#include "Ed3kPaid.h"
#include "Ed3kPaidSeller.h"
#include "Ed3kOwnSets.h"
#include "Ed3kNames.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"
#include "SingleTransfer.h"
#include "Ed3kShared.h"
#include "Ed3kPowerShare.h"
#include "transfer/PowerShare.h"
#include "Ed3kMediaServer.h"
#include "Ed3kSiteServer.h"
#include "Ed3kUsenetJoin.h"
#include "Ed3kTorrentJoin.h"
#include "Ed3kCandidateSearch.h"
#include "Ed3kAliasHelpers.h"
#include "Ed3kCandidates.h"
#include "Ed3kEd2kJoin.h"
#include "MetaRowFiles.h"
#include "Ed3kHosterJoin.h"
#include "Ed3kProxy.h"
#include "Ed3kProxyBuyer.h"
#include "Ed3kProxyBridge.h"
#include "Ed3kArchiveContents.h"
#include "ArchiveFill.h"
#include "Ed3kHosterCatalog.h"
#include "Ed3kLinkGrabber.h"
#include "Ed3kFolderLinks.h"
#include "Ed3kFolderLookup.h"
#ifdef EMULE_HAVE_HOSTER_JD
#include "Ed3kJavaRuntime.h"
#include "Ed3kFfmpegTool.h"
#include "Ed3kStore.h"
#include "Ed3kJdResolver.h"
#include "Ed3kResolverUpdater.h"
#endif
#ifdef EMULE_HAVE_HOSTER_UPLOAD
#include "Ed3kHosterUpload.h"
#include "Ed3kHosterUploadBridge.h"
#include "net/PinnedRelay.h"
#endif
#endif
#include "net/ProxySettings.h"
#include "IndexerClient.h"
#include "IndexerFeedList.h"
#include "IndexerSearch.h"
#include "IndexerSearchList.h"
#include "IndexerGrab.h"
#include "IndexerResult.h"
#include "queue/UsenetQueue.h"
#include "queue/UsenetQueueItem.h"
#include "ipc/PushCoalescer.h"
#include "webserver/ApiEventHub.h"
#include "webserver/WebServer.h"
#include "client/UpDownClient.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "transfer/UploadDiskIOThread.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/BlockFileWriter.h"
#include "utils/DiskPool.h"
#include "utils/DriveWatch.h"
#include "utils/HashReads.h"
#include "utils/OtherFunctions.h"
#include "utils/ShutdownFlag.h"
#include "utils/Log.h"
#include "utils/SafeRemove.h"
#include "utils/SystemMemory.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QThreadPool>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSslSocket>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QUuid>

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>
#include <QElapsedTimer>


namespace eMule {

using namespace Ipc;

namespace {

/// The app proxy as a URL for helpers that run their own HTTP (JD sidecar, lockerup); empty: none
QString appProxyUrl()
{
    const ProxySettings p = thePrefs.proxySettings();
    if (!p.useProxy || p.host.isEmpty())
        return {};
    const QString scheme = p.type == PROXYTYPE_HTTP10 || p.type == PROXYTYPE_HTTP11 ? QStringLiteral("http") : QStringLiteral("socks5");
    const QString auth = p.enablePassword && !p.user.isEmpty()
                             ? QString::fromLatin1(QUrl::toPercentEncoding(p.user)) + QLatin1Char(':')
                                   + QString::fromLatin1(QUrl::toPercentEncoding(p.password)) + QLatin1Char('@')
                             : QString();
    return QStringLiteral("%1://%2%3:%4").arg(argStr(scheme), argStr(auth), argStr(p.host), argStr(p.port));
}

/// Logs start steps slower than 1 s: a slow core start names its step (the loop, and so the
/// stall watchdog's beat, waits for all of start())
class StartupSteps {
public:
    StartupSteps() { m_timer.start(); }

    void mark(const char* step)
    {
        if (const qint64 ms = m_timer.restart(); ms >= kSlowMs)
            logWarning(QStringLiteral("Core start: %1 took %2 ms").arg(QLatin1StringView(step)).arg(ms));
    }

private:
    static constexpr qint64 kSlowMs = 1000;
    QElapsedTimer m_timer;
};

} // namespace

DaemonApp* DaemonApp::s_instance = nullptr;
QtMessageHandler DaemonApp::s_previousHandler = nullptr;
QString DaemonApp::s_sessionToken;
QString DaemonApp::s_loadStage;

namespace {

/// Process lifetime, not DaemonApp's: a worker thread can log until it is joined.
Q_GLOBAL_STATIC(Ipc::LogRelay, s_logRelay)

QSet<QString> pathKeysOf(const QStringList& paths)
{
    QSet<QString> keys;
    for (const QString& p : paths)
        keys.insert(SharedFileList::pathKey(p));
    return keys;
}

} // namespace

DaemonApp::DaemonApp(QObject* parent)
    : QObject(parent)
{
}

DaemonApp::~DaemonApp()
{
    stop();
}

void DaemonApp::requestRestart()
{
    s_restartRequested = true;
    // Every GUI waits for the new core rather than launching its own
    if (s_instance && s_instance->m_ipcServer)
        s_instance->m_ipcServer->broadcast(IpcMessage(IpcMsgType::PushCoreRestarting, 0));
    // Queued: the caller's reply frame is flushed before teardown
    QMetaObject::invokeMethod(QCoreApplication::instance(), &QCoreApplication::quit,
                              Qt::QueuedConnection);
}

bool DaemonApp::start()
{
    if (m_running)
        return true;
    setShuttingDown(false);

    StartupSteps steps;

    // Install log forwarder first so all startup messages (including Kad start)
    // are captured in the buffer and visible to the GUI when it connects.
    installLogForwarder();

    // Start core session
    m_coreSession = std::make_unique<CoreSession>(this);
    // the wizard picks the networks: ed3k, BT, Usenet and hosters wait for it too (#103, #105)
    m_enginesHeld = m_connectHold;
    // ed3k connects at start like eD2K and Kad: only with autoConnect
    Ed3kBridge::setConnectWanted(thePrefs.autoConnect());
    connect(m_coreSession.get(), &CoreSession::connectHoldReleased, this, &DaemonApp::releaseEngines);
    if (m_connectHold) {
        logInfo(QStringLiteral("Auto-connect held until the first start wizard is done"));
        m_coreSession->setConnectHold(true);
        // No GUI ever showed up: don't sit offline for good. A GUI that leaves
        // releases it in IpcServer::onClientDisconnected().
        QTimer::singleShot(std::chrono::minutes(2), this, [this] {
            if (m_coreSession && m_coreSession->isConnectHeld()
                && (!m_ipcServer || m_ipcServer->clientCount() == 0))
                m_coreSession->releaseConnectHold();
        });
    }
    // #156: the watch runs the website eD2K port test from here, like TestPorts. Before
    // start(): the watch itself is made later, in finishStart().
    m_coreSession->setReachabilityPortTest([](ReachabilityWatch::PortTestDone done) {
        PortTestRunner::run(int(PortTestApi::Network::Ed2k),
                            [done](bool ok, const QCborMap& result, int, const QString& detail) {
            if (!ok) {
                logDebug(QStringLiteral("Reachability watch: port test failed: %1").arg(detail));
                done(PortTestApi::Verdict::Unknown);
                return;
            }
            // IPv4 only: the server gives a HighID for the IPv4 port alone. An open IPv6
            // port (no NAT, typical after the "prefer IPv6 on LowID" move) is no evidence.
            done(PortTestApi::tcpVerdict(result.value(QStringLiteral("targets")).toArray(),
                                         result.value(QStringLiteral("obfuscated")).toBool(),
                                         thePrefs.cryptLayerRequired(), 4));
        });
    });
    m_coreSession->start();
    MetaSearchService::instance();   // registers itself as theApp.metaSearch

    // Generate IPC auth token on first run
    auto tokens = thePrefs.ipcTokens();
    if (tokens.isEmpty()) {
        QByteArray raw(16, Qt::Uninitialized);
        RAND_bytes(reinterpret_cast<unsigned char*>(raw.data()), 16);
        QString token = QString::fromLatin1(raw.toHex());  // 32 hex chars
        tokens.append(token);
        thePrefs.setIpcTokens(tokens);
        thePrefs.save();
    }
    // the token itself is never logged: the logs are readable over REST/MCP
    logInfo(QStringLiteral("IPC auth token: see %1").arg(thePrefs.filePath()));

    // Resolve and log public IP (non-blocking, opt-in)
    if (thePrefs.logPublicIP()) {
        auto* nam = new GuardedNetworkAccessManager(this);
        // curl -6 ifconfig.me <- for v6 detection later
        QNetworkRequest req = Http::makeRequest(QUrl(QStringLiteral("https://api.ipify.org")));
        req.setTransferTimeout(5000);
        auto* reply = nam->get(req);
        connect(reply, &QNetworkReply::finished, this, [reply, nam]() {
            if (reply->error() == QNetworkReply::NoError) {
                const QString ip = QString::fromUtf8(reply->readAll()).trimmed();
                if (!ip.isEmpty())
                    logInfo(QStringLiteral("Public IP address: %1").arg(ip));
            }
            reply->deleteLater();
            nam->deleteLater();
        });
    }

    // Start IPC server
    steps.mark("core session");
    m_ipcServer = std::make_unique<IpcServer>(this);

    // TLS identity for remote GUIs; they pin its fingerprint on first connect
    QString tlsError;
    const IpcTlsIdentity tls = loadOrCreateIpcTlsIdentity(thePrefs.configDir(), &tlsError);
    if (!tls.cert.isNull()) {
        if (tls.replacedEc)
            logWarning(QStringLiteral("IPC TLS: EC certificate replaced by RSA — TLS backend %1 "
                                      "can't serve EC keys; GUIs ask once to trust the new one")
                           .arg(QSslSocket::activeBackend()));
        m_ipcServer->setTlsIdentity(tls.cert, tls.key);
        logInfo(QStringLiteral("IPC TLS certificate SHA-256: %1")
                    .arg(Ipc::certFingerprint(tls.cert)));
    } else {
        logError(QStringLiteral("IPC TLS: %1 — remote GUIs cannot connect").arg(tlsError));
    }

    const QString listenHost = thePrefs.ipcListenAddress().trimmed();
    const bool byName = !listenHost.isEmpty() && listenHost != u'*' && QHostAddress(listenHost).isNull();
    const QList<QHostAddress> addrs = Preferences::ipcBindAddressesOf(listenHost)
                                          .value_or(QList{Preferences::ipcBindAddressOf(listenHost)});
    if (byName) {
        if (addrs.size() == 1)
            logWarning(QStringLiteral("IPC listen host %1 is no address of this machine: "
                                      "listening on loopback only").arg(listenHost));
        else
            logInfo(QStringLiteral("IPC listen host %1 is %2").arg(listenHost, addressListText(addrs)));
    }
    const uint16 port = m_ipcPortOverride != 0 ? m_ipcPortOverride : thePrefs.ipcPort();

    if (!m_ipcServer->start(addrs, port)) {
        logError(QStringLiteral("Failed to start IPC server on %1 port %2")
                     .arg(argStr(addressListText(addrs)), argStr(port)));
        m_startError = m_ipcServer->errorText();
        m_coreSession->stop();
        m_coreSession.reset();
        removeLogForwarder();
        return false;
    }
    // A name follows its addresses: DHCP, a new network, a renamed host
    if (byName && !OwnAddress::isLocalhostName(OwnAddress::normalizedName(listenHost)))
        m_ipcListenWatch = std::make_unique<IpcListenWatch>(m_ipcServer.get(), listenHost);
    // Moved at runtime (ListenIpcAddress): a name gets its watch, an address none
    connect(m_ipcServer.get(), &IpcServer::listenHostChanged, this, [this](const QString& value) {
        m_ipcListenWatch.reset();
        if (!value.isEmpty() && value != u'*' && QHostAddress(value).isNull()
            && !OwnAddress::isLocalhostName(OwnAddress::normalizedName(value)))
            m_ipcListenWatch = std::make_unique<IpcListenWatch>(m_ipcServer.get(), value);
    });

    // Connect core signals to IPC push events
    m_notifierBridge = std::make_unique<CoreNotifierBridge>(m_ipcServer.get(), this);
    m_notifierBridge->connectAll();
    // Via the session, not the mapper: enableUPnP creates and drops mappers at runtime
    connect(m_coreSession.get(), &CoreSession::portMapStatusChanged,
            m_notifierBridge.get(), &CoreNotifierBridge::onPortMapStatusChanged);
    connect(m_coreSession.get(), &CoreSession::portBindFailed,
            m_notifierBridge.get(), &CoreNotifierBridge::onPortBindFailed);
    // Any that failed before this connection existed
    for (const int failedPort : m_coreSession->failedBindPorts())
        m_notifierBridge->onPortBindFailed(failedPort);

    // The bound interface went away, came back or was changed: the session has closed
    // the P2P sockets; the parts it does not own follow here.
    theApp.onNetworkSuspended = [this](bool suspended) {
        if (m_usenetSession)
            m_usenetSession->onNetworkRouteChanged();
        // libtorrent opens its own sockets: rebind to the new interface, pause when gone
        applyBtConfig();
#if defined(EMULE_HAVE_ED3K) && defined(EMULE_HAVE_HOSTER_JD)
        // the sidecar cannot pin: its direct connections leave from the selected address
        if (m_jdResolver)
            m_jdResolver->setBindAddress(thePrefs.ed3kHoster().direct ? QString() : BindAddress::sourceAddress());
#endif
        // lockerup leaves through the relay of the new binding
        applyHosterUpload();
        // the ed3k node's own socket is pinned at start: once the eD2K sockets are back
        if (!suspended)
            applyEd3kConfig();
        if (m_notifierBridge)
            m_notifierBridge->pushNetworkState();
    };
    // A whole interface's addresses changed (#190): the session's sockets followed; the
    // ed3k node's own and libtorrent's follow here
    theApp.onListenAddresses = [this](const QList<QHostAddress>& addresses, bool changed) {
#ifdef EMULE_HAVE_ED3K
        if (m_ed3kSession)
            m_ed3kSession->syncAddresses(addresses);   // also retries pending ones
#else
        Q_UNUSED(addresses);
#endif
        if (changed)
            applyBtConfig();
    };
    // Internet down / back (connection checker): BT and Usenet follow eD2K, Kad runs on
    theApp.onConnectionOfflineChanged = [this](bool offline) {
        if (m_usenetSession)
            m_usenetSession->setNetworkHold(offline);
        applyBtConfig();
        if (m_notifierBridge)
            m_notifierBridge->pushNetworkState();
    };

    // Events for the REST stream: the pushes the GUIs get, plus two the GUIs have
    // no use for as events (they refetch rows) but an API client waits on.
    m_eventHub = new ApiEventHub(this);
    m_eventFeeder = new ApiEventFeeder(m_eventHub, this);
    m_ipcServer->setPushTap([this](const Ipc::IpcMessage& msg) { m_eventFeeder->onPush(msg); });
    if (theApp.downloadQueue) {
        connect(theApp.downloadQueue, &DownloadQueue::fileCompleted, this, [this](PartFile* file) {
            if (!file)
                return;
            m_eventFeeder->event(QStringLiteral("downloads.completed"), QJsonObject{
                {QStringLiteral("hash"), md4str(file->fileHash())},
                {QStringLiteral("fileName"), file->fileName()},
                {QStringLiteral("path"), file->filePath()},
                {QStringLiteral("category"), static_cast<qint64>(file->category())},
            });
        });
    }
    if (theApp.sharedFileList) {
        const auto sharedChanged = [this] { m_eventFeeder->hint(QStringLiteral("shared.changed")); };
        connect(theApp.sharedFileList, &SharedFileList::fileAdded, this, sharedChanged);
        connect(theApp.sharedFileList, &SharedFileList::fileRemoved, this, sharedChanged);
    }

    // "Move to folder" made a temp dir. Queued: the move call ends first
    ops::setTempDirAdoptedHook([this, self = QPointer<DaemonApp>(this)] {
        if (!self)
            return;   // a start that failed
        QTimer::singleShot(0, this, [this] {
            if (!m_running)
                return;
            thePrefs.saveInBackground();   // a crash would lose the moved download
            applyEd3kDirs();
            applyHosterConfig();
        });
    });

    // Connect web server config changes from any IPC client
    connect(m_ipcServer.get(), &IpcServer::webServerConfigChanged,
            this, &DaemonApp::onWebServerConfigChanged);
    connect(m_ipcServer.get(), &IpcServer::webTemplateReloadRequested, this, [this] {
        if (m_webServer)
            m_webServer->reloadTemplate();
    });
    connect(m_ipcServer.get(), &IpcServer::usenetConfigChanged,
            this, &DaemonApp::applyUsenetServers);
    connect(m_ipcServer.get(), &IpcServer::indexerConfigChanged,
            this, &DaemonApp::applyIndexerConfig);
    connect(m_ipcServer.get(), &IpcServer::btConfigChanged,
            this, &DaemonApp::applyBtConfig);
    connect(m_ipcServer.get(), &IpcServer::ed3kConfigChanged,
            this, &DaemonApp::applyEd3kConfig);
#ifdef EMULE_HAVE_ED3K
    // after every SetPreferences: the "Messages and Comments" options of ed3k chat
    connect(m_ipcServer.get(), &IpcServer::webServerConfigChanged,
            this, &DaemonApp::applyEd3kChatOptions);
#endif

    // The web server starts in onCoreLoaded(): a REST client must not read
    // half-loaded lists or add a download whose part file is still unread.
    connect(m_coreSession.get(), &CoreSession::loaded, this, &DaemonApp::onCoreLoaded);
    connect(m_coreSession.get(), &CoreSession::loadStageChanged, this, [this](const QString& stage) {
        s_loadStage = stage;
        broadcastCoreLoading(true);
    });

    // Usenet. Always constructed; usenetEnabled() gates only the auto-start, so
    // the switch takes effect without a daemon restart.
    m_usenetSession = std::make_unique<usenet::UsenetSession>();
    m_usenetSession->queue()->setBackgroundRestore(true);   // stored items read off the main thread
    usenet::theUsenetSession = m_usenetSession.get();
    connectUsenetPushes();

    // The Download graph's Usenet line. Core cannot see the engine, so it is
    // handed a reader — through the global, which stop() nulls first.
    if (theApp.statsHistory) {
        theApp.statsHistory->setUsenetDownRateSource([] {
            const auto* session = usenet::theUsenetSession;
            return (session && session->queue())
                       ? static_cast<float>(session->queue()->currentRate()) / 1024.0f
                       : 0.0f;
        });
    }
    // usenetShareFiles (#177): published files are remembered either way, so switching
    // sharing off later covers earlier downloads too; off keeps them out of the share
    m_usenetLanded.setListPath(QDir(thePrefs.configDir()).filePath(QStringLiteral("Usenet/landed.txt")));
    m_usenetLanded.load();
    m_usenetLanded.setBlocking(!thePrefs.usenetShareFiles());
    if (theApp.sharedFileList)
        theApp.sharedFileList->setNeverShared([this](const QString& path) { return neverShared(path); });
    // Shared Files network filter
    m_sharedOrigins.setListPath(QDir(thePrefs.configDir()).filePath(QStringLiteral("shared_origins.txt")));
    m_sharedOrigins.load();
    LandedCategories::instance().load(QDir(thePrefs.configDir()).filePath(QStringLiteral("landed_categories.txt")));
    m_sharedOriginsSave.setSingleShot(true);
    m_sharedOriginsSave.setInterval(5000);
    connect(&m_sharedOriginsSave, &QTimer::timeout, this, [this] {
        m_sharedOrigins.save();
        LandedCategories::instance().save();
    });
    setSharedFileOriginSource([this](const QString& path, const QByteArray& hash) {
        return originsOfPath(path) | m_sharedOrigins.of(hash);
    });
    if (theApp.sharedFileList) {
        connect(theApp.sharedFileList, &SharedFileList::fileAdded, this,
                [this](KnownFile* f) { noteSharedOrigin(f); });
        connect(theApp.sharedFileList, &SharedFileList::fileRelocated, this,
                [this](KnownFile* f, const QString& oldPath) {
            if (!f)
                return;
            m_usenetLanded.rename(oldPath, f->filePath());
            // moved outside eMule: the Usenet history follows
            if (auto* queue = m_usenetSession ? m_usenetSession->queue() : nullptr)
                queue->relocatePublished(oldPath, f->filePath());
#ifdef EMULE_HAVE_ED3K
            m_hosterLanded.rename(oldPath, f->filePath());
#endif
            noteSharedOrigin(f);
        });
    }
    if (auto* queue = m_usenetSession->queue()) {
        // releases done before the list existed
        QStringList done;
        for (const auto* item : queue->items())
            done += item->publishedPaths;
        m_usenetLanded.add(done);
        connect(m_usenetSession.get(), &usenet::UsenetSession::itemFinished, this, [this](const QString& id, bool success) {
            const auto* item = success && m_usenetSession->queue() ? m_usenetSession->queue()->findItem(id) : nullptr;
            if (item)
                noteLandedCategory(item->publishedPaths, item->category);
        });
        connect(queue, &usenet::UsenetQueue::filesPublished, this, [this](const QStringList& paths) {
            m_usenetLanded.add(paths);
            noteSharedOriginsOf(pathKeysOf(paths));
            // a folder scan may have taken them meanwhile
            if (m_usenetLanded.blocking() && theApp.sharedFileList)
                theApp.sharedFileList->dropNeverShared();
            if (m_usenetLanded.blocking())
                syncEd3kAliasOnly();
        });
        // Move to of a complete release: its share follows (same name, size and date: no rehash)
        connect(queue, &usenet::UsenetQueue::fileRelocated, this, [this](const QString& from, const QString& to) {
            if (theApp.uploadQueue)
                theApp.uploadQueue->releaseUploadFile(from);
            m_usenetLanded.rename(from, to);
            noteSharedOriginsOf(pathKeysOf({to}));
            if (!theApp.sharedFileList || m_usenetLanded.blocking())
                return;
            if (!theApp.sharedFileList->shareCompletedFile(to))
                logDebug([&]() -> QString { return QStringLiteral("Usenet: %1 is not shared").arg(to); });
        });
    }
    m_completionRunner = std::make_unique<CompletionRunner>();
    m_completionRunner->watch(theApp.downloadQueue);
    m_completionRunner->watch(m_usenetSession.get());
    if (thePrefs.usenetEnabled() && !m_enginesHeld)
        m_usenetSession->start();

    // ed3k (packmule): after Usenet (E2's usenet join uses both). Its own UDP port,
    // mapped by CoreSession::buildPortMapRequests while ed3kEnabled()
#ifdef EMULE_HAVE_ED3K
    steps.mark("IPC server and Usenet");
    m_ed3kSession = std::make_unique<ed3k::Ed3kSession>();
    Ed3kBridge::setSession(m_ed3kSession.get());
    // the app's IP filter on ed3k too (#177), read live: no copy to refresh on a change.
    // Not on hoster downloads: those are HTTP to hoster servers, not peers
    m_ed3kSession->setPeerFilter([](const QHostAddress& addr) {
        if (!theApp.ipFilter || theApp.ipFilter->isEmpty())
            return false;
        if (!theApp.ipFilter->isFiltered(Address::fromQHostAddress(addr), thePrefs.ipFilterLevel()))
            return false;
        theApp.ipFilter->logLastHit(u"ed3k datagram");
        return true;
    });
    // eD2K Kad's UDP check proves the shared port open for ed3k (pref ed3kKadOpenProof)
    m_ed3kSession->setOpenProof([](const QHostAddress& ip, quint16 port) {
        const auto* kad = kad::Kademlia::instance();
        // checks skipped in LAN mode: "open" is assumed there, not proven
        if (!thePrefs.ed3kKadOpenProof() || !kad || !kad->isConnected() || kad::Kademlia::shouldSkipFirewallChecks()
            || !kad::UDPFirewallTester::isOpenAndVerified())
            return false;
        const auto* prefs = kad->getPrefs();
        return prefs && ip == QHostAddress(prefs->ipAddress())
               && port == (prefs->useExternKadPort() ? prefs->externalKadPort() : prefs->internKadPort());
    });
    // eD2K UDP takes the port of ed3k's own socket: ed3k lets go and comes back shared (§14.1)
    theApp.yieldEd3kUdpPort = [this](uint16 port) {
        if (m_ed3kSession && m_ed3kSession->isRunning() && !m_ed3kSession->settings().sharedSocket
            && m_ed3kSession->udpPort() == port)
            stopEd3kNode();
    };
    connect(m_ed3kSession.get(), &ed3k::Ed3kSession::statusChanged, this, [this] {
        if (!m_ipcServer)
            return;
        IpcMessage msg(IpcMsgType::PushEd3kStatus, 0);
        msg.append(Ed3kBridge::statusToCbor());
        m_ipcServer->broadcast(msg);
    });
    // before the node starts: it attaches on statusChanged
    if (auto* queue = m_usenetSession->queue()) {
        m_usenetJoinQueue = ed3k::Ed3kUsenetJoin::queueAdapter(*queue);
        m_usenetJoin = std::make_unique<ed3k::Ed3kUsenetJoin>(*m_ed3kSession, *m_usenetJoinQueue, thePrefs.configDir());
        m_usenetJoin->setBackgroundWrites(true);   // block writes off the main thread
        m_usenetJoin->connectQueue(*queue);
        m_usenetJoin->setHoldBack(!thePrefs.ed3kShareUsenetPosts());
        m_usenetJoin->setAnonKey(thePrefs.ed3kAnonUsenet());
        m_usenetJoin->setDeletedDays(thePrefs.ed3kDeletedFileDays());
    }
    // the share list over ed3k; also attaches on statusChanged
    if (theApp.sharedFileList) {
        steps.mark("ed3k session");
        m_ed3kSharedSource = ed3k::Ed3kShared::listAdapter(*theApp.sharedFileList);
        m_ed3kShared = std::make_unique<ed3k::Ed3kShared>(*m_ed3kSession, *m_ed3kSharedSource, thePrefs.configDir());
        m_ed3kShared->connectList(*theApp.sharedFileList);
        // own notes show the user's nick (Note.nick, Protocol.md §10.7)
        m_ed3kShared->setNoteNick([] { return thePrefs.nick(); });
        // a new file is read once: eD2K's hashing read hashes it for ed3k too
        theApp.sharedFileList->setSideHasher(m_ed3kShared->sideHasherFactory());
        m_ed3kShared->setLowRamPercent(thePrefs.ed3kHashCacheLowRamPercent());
        m_ed3kShared->setHashRamMiB(thePrefs.ed3kHashRamMiB());
        m_ed3kShared->setStaleDays(int(thePrefs.staleRecordDays()));
        // hops.md §1: an anonymous-key file also on eD2K/Kad: a pop-up
        connect(m_ed3kShared.get(), &ed3k::Ed3kShared::anonExposed, m_notifierBridge.get(),
                &CoreNotifierBridge::onEd3kAnonExposed);
        Ed3kBridge::setShared(m_ed3kShared.get());
        // hops.md §1 SHOULD: an eD2K download of a file shared under the anonymous key
        if (theApp.downloadQueue)
            connect(theApp.downloadQueue, &DownloadQueue::fileAdded, m_ed3kShared.get(), [s = m_ed3kShared.get()](PartFile* f) {
                if (f)
                    (void)s->tellDownloadElsewhere(QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16), f->fileName(),
                                                   QStringLiteral("eD2K"));
            });
        // a completed download stays the same object: no fileAdded
        if (theApp.downloadQueue)
            connect(theApp.downloadQueue, &DownloadQueue::fileCompleted, m_ed3kShared.get(), [s = m_ed3kShared.get()](PartFile* f) {
                if (f)
                    s->onFileChanged(QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16));
            });
        syncEd3kAliasOnly();
        m_ed3kShared->setEnabled(thePrefs.ed3kShareFiles());
        // declined-records.md §2: roots of listed MD4s known here go to the engine as roots too
        m_ed3kSession->setDeclineRootsOf([s = QPointer<ed3k::Ed3kShared>(m_ed3kShared.get())](const ed3k::DeclineList& list) {
            return s ? s->rootsOfListed(list) : std::vector<::ed3k::Root>{};
        });
    }
    // decline lists from URLs the operator set (pref ed3k.declineUrls; none by default)
    m_ed3kSession->setDeclineUrls(thePrefs.ed3kDeclineUrls());
    // friends and chat; attaches on statusChanged
    steps.mark("ed3k shared files");
    m_ed3kFriends = std::make_unique<ed3k::Ed3kFriends>(*m_ed3kSession);
    applyEd3kChatOptions();
    Ed3kFriendsBridge::setFriends(m_ed3kFriends.get());
    Ed3kFriendsBridge::connectPushes(*m_ed3kFriends, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // rooms (room.md); attaches on statusChanged and joins the saved rooms again
    m_ed3kRooms = std::make_unique<ed3k::Ed3kRooms>(*m_ed3kSession);
    Ed3kRoomsBridge::setRooms(m_ed3kRooms.get());
    // listed and recommended rooms (room.md §5.1, §5.2)
    m_ed3kRoomDirectory = std::make_unique<ed3k::Ed3kRoomDirectory>(*m_ed3kSession, *m_ed3kRooms, thePrefs.configDir());
    Ed3kRoomsBridge::setDirectory(m_ed3kRoomDirectory.get(), [f = m_ed3kFriends.get()](const QByteArray& node) {
        const auto id = ed3k::Ed3kFriends::nodeFrom(node);
        return id ? f->nameOf(*id) : QString();
    });
    m_ed3kRoomDirectory->setSkip([](const ::ed3k::NodeId& node) {
        return Ed3kTunnelBridge::isPeer(QByteArray(reinterpret_cast<const char*>(node.bytes.data()), qsizetype(node.bytes.size())));
    });
    Ed3kRoomsBridge::connectPushes(*m_ed3kRoomDirectory, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // paired phones over the ed3k tunnel (ALPN emuleqt-ipc/1); listens on statusChanged
    Ed3kTunnelBridge::setSession(m_ed3kSession.get(), m_ed3kFriends.get());
    Ed3kRoomsBridge::connectPushes(*m_ed3kRooms, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // node lists (bootstrap.md §3); an ed3k:nodes link is asked through the GUI, none refuses it
    m_ed3kBootstrap = std::make_unique<ed3k::Ed3kBootstrap>(*m_ed3kSession);
    m_ed3kBootstrap->setSources(thePrefs.ed3kNodeLists());
    m_ed3kBootstrap->setPolicy(thePrefs.ed3kNodeListAuto(), thePrefs.ed3kNodeListMaxAgeDays());
    m_ed3kBootstrap->setSeedFromEd2k(thePrefs.ed3kSeedFromEd2k());
    // bootstrap.md §1 source 4: eD2K peers with a derived user hash; LowID IPv4 has no
    // reachable address
    theApp.ed3kKadSeed = [b = m_ed3kBootstrap.get()](UpDownClient& client) {
        const Address& ip = client.connectAddress();
        if (ip.isNull() || (client.hasLowID() && !ip.isIPv6()))
            return;
        std::array<std::uint8_t, 16> hash{};
        std::memcpy(hash.data(), client.userHash(), hash.size());
        (void)b->offerEd2kPeer(hash, ip.toQHostAddress(), client.userPort());
    };
    // ed3k §11: an eD2K server's index node (ST_ED3K of its ident or description reply)
    theApp.ed3kIndexLink = [s = m_ed3kSession.get()](const QString& link) { (void)s->addIndexLink(link); };
    theApp.ed3kIndexDrop = [s = m_ed3kSession.get()](const QString& link) { (void)s->removeIndexLink(link); };
    theApp.ed3kIndexConnect = [s = m_ed3kSession.get()](const QString& link) { return s->connectIndexLink(link); };
    m_ed3kBootstrap->setAsker([this](std::uint64_t ask, const QString& host, const QString& url) {
        if (!m_ipcServer || !m_ipcServer->hasReadyClient())
            return false;
        IpcMessage msg(IpcMsgType::PushEd3kBootstrapAsk, 0);
        msg.append(qint64(ask));
        msg.append(host);
        msg.append(url);
        m_ipcServer->broadcast(msg);
        return true;
    });
    connect(m_ed3kBootstrap.get(), &ed3k::Ed3kBootstrap::sourceAdded, this, [](const QString& link) {
        QStringList links = thePrefs.ed3kNodeLists();
        if (links.contains(link))
            return;
        links.append(link);
        thePrefs.setEd3kNodeLists(links);
        thePrefs.saveInBackground();
    });
    Ed3kBridge::setBootstrap(m_ed3kBootstrap.get());
    // readable names (DNS duty, name lists) and the local website server; attach on statusChanged
    m_ed3kNames = std::make_unique<ed3k::Ed3kNames>(*m_ed3kSession, thePrefs.configDir());
    m_ed3kSites = std::make_unique<ed3k::Ed3kSiteServer>(*m_ed3kSession, *m_ed3kNames);
    m_ed3kSites->setPort(thePrefs.ed3kSitePort());
    // the media server (chaintube.md §5.6): listens only when the operator turned it on
    m_ed3kMedia = std::make_unique<ed3k::Ed3kMediaServer>(*m_ed3kSession, *m_ed3kNames);
    m_ed3kMedia->setConfig(thePrefs.ed3kMedia());
    Ed3kNamesBridge::setNames(m_ed3kNames.get(), m_ed3kSites.get());
    Ed3kNamesBridge::connectPushes(*m_ed3kNames, m_ed3kSites.get(), [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // credits (credit.md): key file, ledger from the prefs; configured on statusChanged
    m_ed3kCredit = std::make_unique<ed3k::Ed3kCredit>(*m_ed3kSession, thePrefs.configDir());
    Ed3kCreditBridge::setCredit(m_ed3kCredit.get());
    connect(m_ed3kCredit.get(), &ed3k::Ed3kCredit::statusChanged, this, [this] {
        if (!m_ipcServer)
            return;
        IpcMessage msg(IpcMsgType::PushEd3kStatus, 0);
        msg.append(Ed3kBridge::statusToCbor());
        m_ipcServer->broadcast(msg);
    });
    // the ledger moved (credit.md §6.10): the config names the new one
    connect(m_ed3kCredit.get(), &ed3k::Ed3kCredit::ledgerMoved, this, [](const QString& contract) {
        Ed3kCreditPrefs c = thePrefs.ed3kCredit();
        c.contract = contract;
        thePrefs.setEd3kCredit(c);
        thePrefs.saveInBackground();
    });
    // stake claims and transactions (credit.md §6.7)
    Ed3kCreditBridge::connectPushes(*m_ed3kCredit, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // batch 12 (G): the upload queue view, filter lists, the chaintube chain from the prefs
    m_ed3kUploads = std::make_unique<ed3k::Ed3kUploads>(*m_ed3kSession);
    m_ed3kUploads->setNameLookup([this](const ::ed3k::Root& root) -> std::optional<std::pair<QString, std::uint64_t>> {
        if (!m_ed3kShared)
            return std::nullopt;
        const auto e = m_ed3kShared->entryOfRoot(root);
        return e ? std::optional(std::pair{e->name, e->size}) : std::nullopt;
    });
    // hoster proxy streams: Upload list marks them (secondary hoster icon)
    m_ed3kUploads->setProxyLookup([this](const ::ed3k::Root& root) -> std::optional<std::pair<QString, std::uint64_t>> {
        return m_hosterProxy ? m_hosterProxy->uploadOf(root.bytes) : std::nullopt;
    });
    // Proxy cache: uploaded bytes and users per file; a shared file of the same root is served first
    connect(m_ed3kUploads.get(), &ed3k::Ed3kUploads::sent, this,
            [this](const ::ed3k::Root& root, const ::ed3k::NodeId& node, std::uint64_t bytes) {
        if (m_hosterProxy && m_hosterProxy->uploadOf(root.bytes) && !(m_ed3kShared && m_ed3kShared->entryOfRoot(root)))
            m_hosterProxy->addUploaded(root.bytes, QByteArray(reinterpret_cast<const char*>(node.bytes.data()),
                                                              qsizetype(node.bytes.size())), bytes);
    });
    Ed3kUploadsBridge::setUploads(m_ed3kUploads.get());
    // PowerShare: ed3k's requesters, source counts and uploaded bytes
    m_ed3kSession->setPowerShareSlots(thePrefs.powerShareSlotPercent());
    if (PowerShare* power = m_coreSession ? m_coreSession->powerShare() : nullptr; power && m_ed3kShared) {
        m_ed3kPowerShare = std::make_unique<ed3k::Ed3kPowerShare>(*m_ed3kSession, *m_ed3kShared, *m_ed3kUploads);
        power->setEd3k(m_ed3kPowerShare->side());
        connect(m_ed3kPowerShare.get(), &ed3k::Ed3kPowerShare::uploaded, this, [](const QByteArray& hash, std::uint64_t bytes) {
            KnownFile* file = theApp.sharedFileList
                ? theApp.sharedFileList->getFileByID(reinterpret_cast<const uint8*>(hash.constData())) : nullptr;
            if (!file)
                return;
            file->addEd3kUploaded(bytes);
            if (theApp.knownFileList)
                theApp.knownFileList->markDirty();
        });
    }
    m_ed3kFilters = std::make_unique<ed3k::Ed3kFilters>(*m_ed3kSession, thePrefs.configDir());
    Ed3kFiltersBridge::setFilters(m_ed3kFilters.get());
    Ed3kFiltersBridge::connectPushes(*m_ed3kFilters, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    m_ed3kChain = std::make_unique<ed3k::Ed3kChain>(*m_ed3kSession);
    // batch 13 (W): a refused chain read/write and the one-endpoint note in GetEd3kStatus "chain"
    Ed3kCreditBridge::setChain(m_ed3kChain.get());
    const auto pushChainStatus = [this] {
        if (!m_ipcServer)
            return;
        IpcMessage msg(IpcMsgType::PushEd3kStatus, 0);
        msg.append(Ed3kBridge::statusToCbor());
        m_ipcServer->broadcast(msg);
    };
    connect(m_ed3kChain.get(), &ed3k::Ed3kChain::refused, this, pushChainStatus);
    // batch 16: a write of unknown outcome is pushed like a refusal
    connect(m_ed3kChain.get(), &ed3k::Ed3kChain::txUnknown, this, pushChainStatus);
    // plain ed3k downloads; after Ed3kShared (it starts first on statusChanged and takes the
    // complete files of the share list: those are not shared twice)
    steps.mark("ed3k friends, rooms, names, credit, filters");
    m_ed3kDownloads = std::make_unique<ed3k::Ed3kDownloads>(*m_ed3kSession, thePrefs.configDir());
    m_ed3kDownloads->setBackgroundWrites(true);   // block writes off the main thread
    m_ed3kDownloads->setBackgroundScans(true);   // temp dirs on a sleeping disk stalled the start
    {
        const QStringList temps = thePrefs.tempDirs();
        m_ed3kDownloads->setDirs(temps.isEmpty() ? QStringList{thePrefs.incomingDir()} : temps, thePrefs.incomingDir());
    }
    m_ed3kDownloads->setCategoryDir([](int category) { return thePrefs.incomingDirForCategory(category); });
    // declined-records.md §2: a download of a declined root, added paused: a pop-up
    if (m_notifierBridge)
        connect(m_ed3kDownloads.get(), &ed3k::Ed3kDownloads::declinedAdded, m_notifierBridge.get(),
                [b = m_notifierBridge.get()](const ::ed3k::Root&, const QString& name) { b->onEd3kDeclinedAdded(name); });
    m_completionRunner->watch(m_ed3kDownloads.get());
    connect(m_ed3kDownloads.get(), &ed3k::Ed3kDownloads::completed, this, [this](const ::ed3k::Root& root, const QString& path) {
        if (const auto info = m_ed3kDownloads->info(root))
            noteLandedCategory({path}, info->category);
    });
    m_ed3kDownloads->setCompletedHook([this](const ed3k::Ed3kDownloadInfo& done) {
        // batch 15 #12: an opened plain copy of a sealed member is never shared
        if (m_ed3kSets && m_ed3kSets->plainCopies().contains(done.path))
            return;
        // eD2K hashes it, Ed3kShared then serves it (releaseShare); set members sit in
        // <incoming>/<set>/, shared by the incoming tree
        if (theApp.sharedFileList && !theApp.sharedFileList->shareCompletedFile(done.path))
            logDebug([&]() -> QString { return QStringLiteral("ed3k: %1 is not shared").arg(done.path); });
    });
    // the ed3k icon of Shared Files. Not SharedFileList::noteFileChanged: Ed3kShared listens to it
    if (m_ed3kShared && m_notifierBridge)
        connect(m_ed3kShared.get(), &ed3k::Ed3kShared::publishedChanged, m_notifierBridge.get(),
                &CoreNotifierBridge::onSharedFileChanged);
    if (m_ed3kShared) {
        m_ed3kDownloads->setSharedElsewhere([s = m_ed3kShared.get()](const ::ed3k::Root& root) { return s->sharesRoot(root); });
        connect(m_ed3kShared.get(), &ed3k::Ed3kShared::fileShared, m_ed3kDownloads.get(),
                [s = m_ed3kShared.get(), d = m_ed3kDownloads.get()](const QByteArray& md4) {
                    // an unfinished duplicate dropped closed the root on the engine: open it again
                    if (const auto root = s->rootOf(md4); root && d->releaseShare(*root))
                        (void)s->reopen(*root);
                });
    }
    Ed3kDownloadsBridge::setDownloads(m_ed3kDownloads.get());
    // hiding (batch 15): new key, moving a file's key, the Key columns, PushEd3kHideChanged
    Ed3kHideBridge::setTargets(m_ed3kSession.get(), m_ed3kShared.get(), m_ed3kDownloads.get());
    Ed3kHideBridge::connectPushes(*m_ed3kSession, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    Ed3kDownloadsBridge::connectPushes(*m_ed3kDownloads, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    }, [this] { return m_ipcServer && m_ipcServer->hasSubscriber(IpcMsgType::PushEd3kDownloads); });
    // single transfer mode: torrent/usenet/hoster jobs joined with ed3k as Transfers rows
    SingleTransfer::setSession(m_ed3kSession.get(), [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // followed sets: members into <incoming>/<set>/ through the downloads; live streams on
    // the website server's port (attach on statusChanged)
    // paid subscriptions (buying passes): the paid sets are followed there (batch 13)
    m_ed3kPaid = std::make_unique<ed3k::Ed3kPaid>(*m_ed3kSession, thePrefs.configDir());
    Ed3kPaidBridge::setPaid(m_ed3kPaid.get());
    Ed3kPaidBridge::connectPushes(*m_ed3kPaid, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    m_ed3kSets = std::make_unique<ed3k::Ed3kSets>(*m_ed3kSession, *m_ed3kDownloads, thePrefs.configDir());
    m_ed3kSets->setIncomingDir(thePrefs.incomingDir());
    m_ed3kSets->setPaid(m_ed3kPaid.get());
    // batch 15 #12 (hidden-set.md §4.2 MUST): opened plain copies of sealed members are never
    // shared, by eD2K nor ed3k; the sealed copy is
    // (neverShared()); also hoster downloads while ed3kHosterShareFiles is off (#177)
    {
        m_hosterLanded.setListPath(QDir(ed3k::stateDir(thePrefs.configDir())).filePath(QStringLiteral("hoster/landed.txt")));
        m_hosterLanded.load();
        m_hosterLanded.setBlocking(!thePrefs.ed3kHoster().shareFiles);
        m_hosterHeld.setListPath(QDir(ed3k::stateDir(thePrefs.configDir())).filePath(QStringLiteral("hoster/unproven.txt")));
        m_hosterHeld.load();
        m_hosterHeld.setBlocking(true);
        syncEd3kAliasOnly();
        if (theApp.sharedFileList) {
            // shared before the list was read
            theApp.sharedFileList->forEachFile([this](KnownFile* f) { noteSharedOrigin(f); });
            connect(&m_ed3kSets->plainCopies(), &ed3k::Ed3kPlainCopies::added, this, [] {
                if (theApp.sharedFileList)
                    theApp.sharedFileList->dropNeverShared();
            });
            theApp.sharedFileList->dropNeverShared();
        }
        if (m_ed3kShared)
            m_ed3kShared->setNeverShared([this](const QString& path) { return neverShared(path); });
    }
    // name.md §6.4: a set the user follows stays in the website cache, followed (batch 14)
    m_ed3kNames->keepUserSets(m_ed3kSets.get());
    m_ed3kLive = std::make_unique<ed3k::Ed3kLive>(*m_ed3kSession, *m_ed3kSites);
    m_ed3kLive->setPaid(m_ed3kPaid.get());   // paid channels watched (batch 14)
    // selling (batch 14): before the broadcast, so its scopes are on the engine when a paid
    // channel goes on air at an ed3k start
    m_ed3kSeller = std::make_unique<ed3k::Ed3kPaidSeller>(*m_ed3kSession, thePrefs.configDir());
    Ed3kPaidSellerBridge::connectPushes(*m_ed3kSeller, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // live broadcasting from an HLS folder (batch 13)
    m_ed3kLiveBroadcast = std::make_unique<ed3k::Ed3kLiveBroadcast>(*m_ed3kSession, thePrefs.configDir());
    m_ed3kSeller->serve(*m_ed3kLiveBroadcast);
    Ed3kPaidSellerBridge::setSeller(m_ed3kSeller.get(), m_ed3kLiveBroadcast.get());
    // My ed3k Sets (batch 15): published again at each ed3k start; sold through the seller
    steps.mark("ed3k downloads and sets");
    m_ed3kOwnSets = std::make_unique<ed3k::Ed3kOwnSets>(*m_ed3kSession, thePrefs.configDir());
    m_ed3kOwnSets->setSeller(m_ed3kSeller.get());
    m_ed3kOwnSets->setWatchFolders(thePrefs.ed3kOwnSetsWatch());
    if (m_ed3kShared)
        m_ed3kOwnSets->setSharedElsewhere([s = m_ed3kShared.get()](const ::ed3k::Root& root) { return s->sharesRoot(root); });
    // shareUnderKey (hops.md §1): a file Shared Files or the downloads hold is not moved
    m_ed3kOwnSets->setHeldElsewhere([s = m_ed3kShared.get(), d = m_ed3kDownloads.get()](const ::ed3k::Root& root) {
        return (s && s->holdsRoot(root)) || (d && d->contains(root));
    });
    // multi-author-set.md §2: a mount names the version of a set followed here
    m_ed3kOwnSets->setHeldVersion([s = m_ed3kSets.get()](const ::ed3k::Key32& key, const QByteArray& id) {
        std::optional<ed3k::Ed3kOwnSets::HeldVersion> out;
        if (const auto v = s ? s->heldVersion(key, id) : std::nullopt)
            out = ed3k::Ed3kOwnSets::HeldVersion{v->root, v->size, v->files, v->total};
        return out;
    });
    Ed3kOwnSetsBridge::setOwnSets(m_ed3kOwnSets.get());
    Ed3kPaidSellerBridge::setOwnSets(m_ed3kOwnSets.get());
    Ed3kOwnSetsBridge::connectPushes(*m_ed3kOwnSets, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // name.md §6.5, §6.6: visitor parts of websites; a post is published as this node's part
    m_ed3kSites->setPostAuthor([this](const ::ed3k::Key32& owner, const QByteArray& id) {
        if (!m_ed3kOwnSets)
            return ed3k::Ed3kOwnSets::PostAuthor{false, QStringLiteral("ed3k is not running")};
        return m_ed3kOwnSets->postAuthor(owner, id);
    });
    // authors a followed filter list marks (bad verdicts), or the user's own list, are left out
    m_ed3kSites->setAuthorHidden([this](const ::ed3k::Key32& author) {
        if (!m_ed3kFilters)
            return false;
        const auto j = m_ed3kFilters->judgeOne(::ed3k::FilterSubject::Author, ::ed3k::nodeIdOfKey(author).bytes);
        if (!j || j->shown)
            return false;
        const auto bad = [](::ed3k::FilterVerdict v) { return v != ::ed3k::FilterVerdict::None && v != ::ed3k::FilterVerdict::Good; };
        return j->hide || j->refuse || (j->own && bad(j->own->first)) || std::ranges::any_of(j->said, [&](const auto& x) { return bad(x.verdict); });
    });
    Ed3kOwnSetsBridge::setSites(m_ed3kSites.get());
    Ed3kOwnSetsBridge::connectPostPushes(*m_ed3kSites, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    Ed3kSetsBridge::setBroadcast(m_ed3kLiveBroadcast.get());
    Ed3kSetsBridge::connectBroadcastPushes(*m_ed3kLiveBroadcast, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    Ed3kDownloadsBridge::setSets(m_ed3kSets.get());
    Ed3kDownloadsBridge::connectSetPushes(*m_ed3kSets, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    }, [this] { return m_ipcServer && m_ipcServer->hasSubscriber(IpcMsgType::PushEd3kDownloads); });
    Ed3kSetsBridge::setSets(m_ed3kSets.get(), m_ed3kLive.get(), m_ed3kSites.get());
    Ed3kSetsBridge::connectPushes(*m_ed3kSets, *m_ed3kLive, m_ed3kSites.get(), [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // ed3k keyword search: SearchType::Ed3k through the Meta search runner
    steps.mark("ed3k own sets");
    m_ed3kSearch = std::make_unique<ed3k::Ed3kSearch>(*m_ed3kSession);
    MetaSearchService::instance().setEd3kRunner(m_ed3kSearch.get());
    // SearchType::Ed3kLive (batch 14): channel files fetched by the viewer's fetcher (kept for a watch)
    m_ed3kSearch->setLiveFetch([live = m_ed3kLive.get()](const ::ed3k::Root& root, std::uint64_t size, ed3k::Ed3kLiveFiles::Fetched done) {
        live->files().fetch(root, size, std::move(done), ed3k::Ed3kSearch::kLiveFetchMs);
    });
    // eD2K compat (§14.2, §14.4): eD2K downloads from ed3k too, hinted sources over ed3k
    // first; attaches on statusChanged
    if (theApp.downloadQueue) {
        m_ed2kJoin = std::make_unique<ed3k::Ed3kEd2kJoin>(*m_ed3kSession, *theApp.downloadQueue, thePrefs.configDir());
        m_ed2kJoin->setEnabled(thePrefs.ed3kJointDownloads());
        m_ed2kJoin->setAnonKey(thePrefs.ed3kAnonEd2k());
        Ed3kBridge::setEd2kJoin(m_ed2kJoin.get());
        Ed3kDownloadsBridge::setEd2kJoin(m_ed2kJoin.get());
        m_ed2kJoin->setRootTaken([d = m_ed3kDownloads.get()](const ::ed3k::Root& root) { return d && d->contains(root); });
        theApp.ed3kHint = [j = m_ed2kJoin.get()](UpDownClient& client, bool wait) { return j->offerHint(client, wait); };
        // the file row's speed counts its ed3k sources too
        theApp.jointDatarate = [](const PartFile& file) -> uint32 {
            const QByteArray root = Ed3kBridge::jointRoot(QByteArray(reinterpret_cast<const char*>(file.fileHash()), 16));
            return root.isEmpty() ? 0 : uint32(std::min<std::uint64_t>(Ed3kUploadsBridge::downloadRate(root), UINT32_MAX));
        };
        // queued: the verdict may come from a part file being destroyed
        theApp.partVerdict = [this, j = QPointer<ed3k::Ed3kEd2kJoin>(m_ed2kJoin.get())](PartFile& file, uint32 part, bool ok) {
            const QByteArray md4(reinterpret_cast<const char*>(file.fileHash()), 16);
            QMetaObject::invokeMethod(
                j.data(), [this, j, md4, part, ok] {
                    if (!j)
                        return;
                    j->onPartVerdict(md4, part, ok);
                    if (m_ed3kCandidates)
                        m_ed3kCandidates->onPartVerdict(md4, part, ok);
                },
                Qt::QueuedConnection);
        };
    }
    theApp.ed3kConnected = [s = m_ed3kSession.get()] { return s->isRunning() && s->contactCount() > 0; };
    // an ed3k search row's Comments: its NOTE records (Protocol.md §10.7)
    theApp.ed3kSearchNotes = [s = m_ed3kSearch.get()](const QByteArray& root) { return s->searchNotes(root); };
    Ed3kDownloadsBridge::setSearch(m_ed3kSearch.get());
    // §14.4: a dual peer queued on ed3k gets no 2nd place in the eD2K upload queue
    theApp.isEd3kUploadPeer = [u = m_ed3kUploads.get(), s = m_ed3kShared.get()](
                                  const uint8* hash, const uint8* fileHash, std::span<const Address> addrs) {
        if (!u)
            return false;
        // a file not shared on ed3k can only come over eD2K
        const auto root = s ? s->rootOf(QByteArray(reinterpret_cast<const char*>(fileHash), 16)) : std::nullopt;
        if (s && !root)
            return false;
        std::optional<std::array<std::uint8_t, 12>> hint;
        if (hash) {
            ::ed3k::Ed2kHash h{};
            std::memcpy(h.data(), hash, h.size());
            hint = ::ed3k::userHashHint(h);
        }
        // a place in either direction: the peer here, or this client there
        if (hint)
            return u->hasNodeStarting(*hint) || u->hasPlaceAtNodeStarting(*hint);
        // no derived hash: same public IP queued on ed3k for the same file
        return root && std::ranges::any_of(addrs, [&](const Address& a) { return u->hasPeerAt(a.toQHostAddress(), *root); });
    };
    // filter lists (filter-list.md §3): mark judged rows, drop them only when a list hides
    m_ed3kSearch->setJudge([this](const ::ed3k::FoundFile& f) {
        using J = ed3k::Ed3kSearch::Judged;
        ed3k::Ed3kSearch::Verdict v;
        if (!m_ed3kFilters)
            return v;
        // #18 (filter-list.md §1, §3): publisher + set author; never match Subject.ED2K against
        // unverified FileInfo.ed2k claims on Kad keyword search rows
        const auto setAuthor = m_ed3kSets ? m_ed3kSets->authorOfManifest(f.root) : std::nullopt;
        const auto j = m_ed3kFilters->judge(f.root, std::nullopt, f.publisher, setAuthor);
        if (!j)
            return v;
        v.shown = {int(j->verdict), false, j->own, j->shown, j->disagree, j->by, j->reason};
        if (j->hide)
            v.judged = J::Hide;
        else if (j->verdict != ::ed3k::FilterVerdict::Good && j->verdict != ::ed3k::FilterVerdict::None && !j->disagree)
            v.judged = J::Mark;
        return v;
    });
    // browsing shared files (browse.md): what others see of ours, and another node's list
    m_ed3kBrowse = std::make_unique<ed3k::Ed3kBrowse>(*m_ed3kSession, *m_ed3kFriends);
    applyEd3kBrowseOptions();
    m_ed3kBrowse->setJudge([s = QPointer(m_ed3kSearch.get())](SearchFile& file, const ::ed3k::FoundFile& f) {
        if (s)
            (void)ed3k::Ed3kSearch::applyVerdict(file, s->judge(f));
    });
    if (m_ed3kShared) {
        m_ed3kBrowse->setSources(
            [s = m_ed3kShared.get()](bool anonFiles) {
                std::vector<ed3k::Ed3kBrowse::Item> items;
                for (auto& f : s->browsable(anonFiles))
                    items.push_back({std::move(f.path), std::move(f.info)});
                return items;
            },
            [] {
                // eD2K's shown names: a folder below another shared one keeps that in front
                QHash<QString, QString> names;
                if (auto* list = theApp.sharedFileList)
                    for (const QString& name : list->browseDirectoryNames())
                        names.insert(SharedFileList::pathKey(list->dirNameByPseudo(name)), name);
                return names;
            });
        connect(m_ed3kShared.get(), &ed3k::Ed3kShared::browsableChanged, m_ed3kBrowse.get(), &ed3k::Ed3kBrowse::scheduleRefresh);
    }
    Ed3kFriendsBridge::setBrowse(m_ed3kBrowse.get());
    Ed3kFriendsBridge::connectPushes(*m_ed3kBrowse, [this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
    // rooms found: hidden and marked files as in a search
    if (m_ed3kRoomDirectory)
        m_ed3kRoomDirectory->setJudge([s = QPointer(m_ed3kSearch.get())](const ::ed3k::FoundFile& f) {
            return s ? s->judge(f) : ed3k::Ed3kSearch::Verdict{};
        });
    // a verdict, a mode or a set's manifest changed: the rows shown are judged again
    {
        auto rejudge = [s = m_ed3kSearch.get()] { (void)s->rejudge(); };
        connect(m_ed3kFilters.get(), &ed3k::Ed3kFilters::filtersChanged, m_ed3kSearch.get(), rejudge, Qt::QueuedConnection);
        connect(m_ed3kSets.get(), &ed3k::Ed3kSets::changed, m_ed3kSearch.get(), rejudge, Qt::QueuedConnection);
    }
    // hoster links (hoster.md); the resolver is the JDownloader sidecar when built in
    steps.mark("ed3k search and eD2K join");
    m_hosterJoin = std::make_unique<ed3k::Ed3kHosterJoin>(*m_ed3kSession, thePrefs.configDir());
    m_completionRunner->watch(m_hosterJoin.get());
    connect(m_hosterJoin.get(), &ed3k::Ed3kHosterJoin::downloadFinished, this, [this](quint32 id, const QStringList& files) {
        if (const auto item = m_hosterJoin->item(id))
            noteLandedCategory(files, item->category);
    });
    m_hosterJoin->setBackgroundScans(true);   // temp dirs on a sleeping disk stalled the start
    m_hosterJoin->setDeletedDays(thePrefs.ed3kDeletedFileDays());
    m_hosterJoin->setAnonKey(thePrefs.ed3kAnonHoster());
    // what unpacked archives hold (hoster.md §6.1): read on the unpacker's thread, published here.
    // Made after the usenet and hoster joins: joins start on statusChanged in this order, so
    // their loadDeleted (aliasKeepDeleted) comes before its kept PACKED/b3 records of deleted
    // volumes go out (else ED3K_ERR_STATE: root neither shared nor kept)
    m_archiveContents = std::make_unique<ed3k::Ed3kArchiveContents>(*m_ed3kSession, thePrefs.configDir());
    m_archiveContents->setPublish(thePrefs.ed3kArchiveContents());
    applyTorrentArchiveContents();
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    // uploads to hosters (docs/hoster-upload.local.md §6): packs, uploads through lockerup, publishes
    if (m_ed3kShared) {
        m_hosterUpload = std::make_unique<ed3k::Ed3kHosterUpload>(*m_ed3kSession, *m_ed3kShared, thePrefs.configDir());
        m_hosterUpload->setArchiveContents(m_archiveContents.get());
        m_hosterUpload->setFileLookup([](const QByteArray& md4) -> std::optional<ed3k::Ed3kHosterUpload::SourceFile> {
            if (md4.size() != 16 || !theApp.sharedFileList)
                return std::nullopt;
            const KnownFile* f = theApp.sharedFileList->getFileByID(reinterpret_cast<const uint8*>(md4.constData()));
            if (!f || f->isPartFile() || f->filePath().isEmpty())
                return std::nullopt;
            return ed3k::Ed3kHosterUpload::SourceFile{f->filePath(), f->fileName(), std::uint64_t(f->fileSize()), qint64(f->utcFileDate())};
        });
        m_hosterUpload->setCandidates([this]() {
            std::vector<ed3k::UploadCandidate> out;
            if (!theApp.sharedFileList)
                return out;
            // a category's incoming folder names its files' category
            QList<QPair<QString, QString>> cats;
            for (int i = 1; i < thePrefs.categoryCount(); ++i)
                cats.append({QDir::cleanPath(thePrefs.incomingDirForCategory(i)), thePrefs.category(i).title});
            const qint64 now = QDateTime::currentSecsSinceEpoch();
            theApp.sharedFileList->forEachFile([&](KnownFile* f) {
                if (!f || f->isPartFile())
                    return;
                ed3k::UploadCandidate c;
                c.md4 = QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16);
                c.name = f->fileName();
                c.size = std::uint64_t(f->fileSize());
                c.requests = f->statistic.allTimeRequests();
                c.completeSources = f->completeSourcesCount();
                // shared since: the file's date stands in (no share time is kept)
                c.sharedSecs = now - qint64(f->utcFileDate());
                const QString dir = QDir::cleanPath(f->path());
                for (const auto& [path, title] : cats)
                    if (dir == path)
                        c.category = title;
                if (m_ed3kShared)
                    if (const auto key = m_ed3kShared->keyOfFile(c.md4); key && *key == ::ed3k::KeyKind::Anon)
                        c.anon = true;
                out.push_back(std::move(c));
            });
            return out;
        });
        Ed3kHosterUploadBridge::setUpload(m_hosterUpload.get());
        connect(m_hosterUpload.get(), &ed3k::Ed3kHosterUpload::changed, this, [this] {
            if (m_ipcServer)
                Ed3kHosterUploadBridge::pushChanged(*m_ipcServer);
        });
    }
#endif
    m_archiveCancel->store(false);
    // a tap per set an unpack reads: hashed on that read, published here once it is good
    setArchiveContentsHook([ac = QPointer<ed3k::Ed3kArchiveContents>(m_archiveContents.get()),
                            cancel = m_archiveCancel]() -> std::unique_ptr<ArchiveContentsTap> {
        if (!thePrefs.ed3kArchiveContents() || cancel->load())
            return nullptr;
        return std::make_unique<ed3k::Ed3kContentsTap>([ac, cancel](ed3k::ArchiveListing listing) {
            if (cancel->load())
                return;
            postToMainThread([ac, l = std::move(listing)] {
                if (ac)
                    (void)ac->publishListing(l);
            });
        });
    });
    ArchiveContentsBridge::setTargets(m_archiveContents.get(), m_ed3kDownloads.get(), m_hosterJoin.get(), nullptr);
    // #224: entries of a Usenet download's archives on disk here fill its stored volumes
    if (auto* queue = m_usenetSession ? m_usenetSession->queue() : nullptr) {
        m_archiveFill = std::make_unique<ArchiveFill>(*m_archiveContents, *queue);
        m_archiveFill->setEnabled(thePrefs.ed3kArchiveContents());
    }
    // hops.md §1 SHOULD: an ed3k download under the anonymous key of a file in the eD2K queue
    // or a hoster download: the user is told (once, Ed3kShared::tellExposed)
    if (m_ed3kShared)
        // was: setAnonAddedHook([s = m_ed3kShared.get(), h = m_hosterJoin.get()](...)
        m_ed3kDownloads->setAnonAddedHook([this, s = m_ed3kShared.get(), h = m_hosterJoin.get()](const ::ed3k::Root& root, const QByteArray& md4,
                                                                                                const QString& name) {
            QStringList on;
            if (md4.size() == 16 && theApp.downloadQueue
                && theApp.downloadQueue->userFileByID(reinterpret_cast<const uint8*>(md4.constData())))
                on << QStringLiteral("eD2K");
            const QString hex = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(root.bytes.data()), qsizetype(root.bytes.size())).toHex());
            if (h && std::ranges::any_of(h->items(), [&](const auto& it) { return it.rootHex.compare(hex, Qt::CaseInsensitive) == 0; }))
                on << QStringLiteral("HTTP (hoster)");
#ifdef EMULE_HAVE_BITTORRENT
            // a torrent here holds the root (created later than this hook: looked up per call)
            if (m_torrentJoin && m_torrentJoin->holdsRoot(root))
                on << QStringLiteral("BitTorrent");
#else
            Q_UNUSED(this)
#endif
            if (!on.isEmpty())
                (void)s->tellExposed(root, name, on.join(QStringLiteral(", ")));
        });
    // done files and unpacked ones: eD2K shares them (Ed3kShared serves them on ed3k); a
    // package's subfolder of incoming is in the share tree, else
    // those are single shared files
    // downloaded through proxies and not proven (proxy.md §6.3): out of every share until it is
    m_hosterJoin->setHoldHook([this](const QStringList& files, bool held) {
        if (held)
            m_hosterHeld.add(files);
        else
            m_hosterHeld.remove(files);
        if (held && theApp.sharedFileList)
            theApp.sharedFileList->dropNeverShared();
    });
    steps.mark("hoster join and upload");
    m_proxyBuyer = std::make_unique<ed3k::Ed3kProxyBuyer>(*m_ed3kSession, thePrefs.configDir());
    m_proxyBuyer->setWallet([this] {
        ed3k::Ed3kProxyBuyer::Wallet w;
        w.hiding = m_ed3kSession && m_ed3kSession->hide().hidingWanted();
        if (m_ed3kCredit) {
            const auto c = m_ed3kCredit->status();
            w.configured = c.configured && c.endpoints > 0;
            w.balance = c.balance;
            w.overdrawn = c.overdrawn;
            w.ledgerDown = c.ledgerDown;
        }
        return w;
    });
    m_proxyBuyer->setBidGuard([this](const ::ed3k::Root& root, bool on) {
        if (m_ed3kCredit)
            m_ed3kCredit->setOwnBid(root, on);
    });
    m_hosterJoin->setProxyBuyer(m_proxyBuyer.get());
    // a done file is on ed3k at once (its block values); the share list takes it over once
    // eD2K hashed it, like a plain ed3k download
    if (m_ed3kShared) {
        m_hosterJoin->setSharedElsewhere([s = m_ed3kShared.get()](const ::ed3k::Root& root) { return s->sharesRoot(root); });
        connect(m_ed3kShared.get(), &ed3k::Ed3kShared::fileShared, m_hosterJoin.get(),
                [s = m_ed3kShared.get(), h = m_hosterJoin.get()](const QByteArray& md4) {
                    if (const auto root = s->rootOf(md4))
                        h->releaseShare(*root);
                });
        m_hosterJoin->setHashHook([s = m_ed3kShared.get()](const QString& path, const ed3k::Ed3kHosterJoin::FileHash& hashed) {
            s->keepHash(path, hashed);
        });
    }
    m_hosterJoin->setPublishedHook([this](const QStringList& files) {
        // remembered either way: switching sharing off later covers these too
        m_hosterLanded.add(files);
        noteSharedOriginsOf(pathKeysOf(files));
        if (m_hosterLanded.blocking())
            syncEd3kAliasOnly();   // their ed2k ALIAS alone
        if (!theApp.sharedFileList || m_hosterLanded.blocking())
            return;
        // one batch: an unpack can land 10k files (per-file adds rewrote sharedfiles.dat each time)
        for (const QString& f : theApp.sharedFileList->shareCompletedFiles(files))
            logDebug([&]() -> QString { return QStringLiteral("hoster: %1 is not shared").arg(f); });
    });
    // Move to folder of a done file: its share follows (same name, size and date: no rehash)
    m_hosterJoin->setRelocatedHook([this](const QString& from, const QString& to) {
        if (theApp.uploadQueue)
            theApp.uploadQueue->releaseUploadFile(from);
        m_hosterLanded.rename(from, to);
        noteSharedOriginsOf(pathKeysOf({to}));
        if (!theApp.sharedFileList || m_hosterLanded.blocking())
            return;
        if (!theApp.sharedFileList->shareCompletedFile(to))
            logDebug([&]() -> QString { return QStringLiteral("hoster: %1 is not shared").arg(to); });
    });
    {
        const auto pushStatus = [this] {
            if (!m_ipcServer)
                return;
            IpcMessage msg(IpcMsgType::PushEd3kStatus, 0);
            msg.append(Ed3kBridge::statusToCbor());
            m_ipcServer->broadcast(msg);
        };
        ed3k::Ed3kResolver* resolver = nullptr;
        ed3k::Ed3kJavaRuntime* java = nullptr;
#ifdef EMULE_HAVE_HOSTER_JD
        m_jdResolver = std::make_unique<ed3k::Ed3kJdResolver>();
        m_jdResolver->setBackgroundInstalls(true);   // unpacks and zip reads off the core thread
        // one folder for ed3k: config/ed3k/java; older versions fetched it to <eMuleQt>/runtime
        m_javaRuntime = std::make_unique<ed3k::Ed3kJavaRuntime>(
            ed3k::stateDir(thePrefs.configDir()),
            QDir(QFileInfo(thePrefs.configDir()).absolutePath()).filePath(QStringLiteral("runtime/jre")));
        resolver = m_jdResolver.get();
        java = m_javaRuntime.get();
        m_ffmpegTool = std::make_unique<ed3k::Ed3kFfmpegTool>(ed3k::stateDir(thePrefs.configDir()));
        // an HLS/DASH link and the sidecar has no ffmpeg: one found since, or ours fetched
        connect(m_jdResolver.get(), &ed3k::Ed3kJdResolver::toolsNeeded, this, [this] {
            const QString had = m_jdResolver->config().ffmpeg;
            m_ffmpegTool->locate();
            if (m_ffmpegTool->state() == ed3k::Ed3kFfmpegTool::State::Ready) {
                if (m_ffmpegTool->ffmpeg() != had)
                    applyHosterConfig();   // the new paths go to the sidecar
                else
                    m_jdResolver->toolsFailed(QStringLiteral("%1 is not usable").arg(had));
                return;
            }
            if (!m_ffmpegTool->download())
                m_jdResolver->toolsFailed(m_ffmpegTool->error());
        });
        connect(m_ffmpegTool.get(), &ed3k::Ed3kFfmpegTool::stateChanged, this, [this] {
            using S = ed3k::Ed3kFfmpegTool::State;
            switch (m_ffmpegTool->state()) {
            case S::Ready:
                if (m_ffmpegTool->ffmpeg() != m_jdResolver->config().ffmpeg)
                    applyHosterConfig();
                break;
            case S::Failed:
                m_jdResolver->toolsFailed(m_ffmpegTool->error());
                break;
            case S::Missing:   // download switched off
                m_jdResolver->toolsFailed(QStringLiteral("hoster downloads are off"));
                break;
            default:   // progress
                break;
            }
        });
        m_resolverUpdater = std::make_unique<ed3k::Ed3kResolverUpdater>(
            QDir(thePrefs.configDir()).filePath(QStringLiteral("ed3k/resolver/update")));
        m_resolverUpdater->setBackgroundReads(true);   // the bundled zip's revision: a scan of the whole zip
        // a new zip: the resolver swaps it in once its sidecar is idle
        connect(m_resolverUpdater.get(), &ed3k::Ed3kResolverUpdater::zipReady, this, [this] { applyHosterConfig(); });
        // bundles ship no zip: the first one when a hoster link wants it, not at start
        connect(m_jdResolver.get(), &ed3k::Ed3kJdResolver::pluginsNeeded, this, [this] {
            if (m_resolverUpdater->fetchFirst())
                m_jdResolver->setFetching(true);
        });
        connect(m_resolverUpdater.get(), &ed3k::Ed3kResolverUpdater::checked, this,
                [this] { m_jdResolver->setFetching(false); });
        connect(m_jdResolver.get(), &ed3k::Ed3kResolver::stateChanged, this, pushStatus);
        connect(m_javaRuntime.get(), &ed3k::Ed3kJavaRuntime::stateChanged, this, [this, pushStatus] {
            const auto h = thePrefs.ed3kHoster();
            // none found: fetch one when the user allows that
            if (m_javaRuntime->state() == ed3k::Ed3kJavaRuntime::State::Missing && thePrefs.hosterDownloadsOn()
                && !m_enginesHeld && h.autoJava)
                m_javaRuntime->download();
            applyHosterConfig();
            pushStatus();
        });
#endif
        m_hosterJoin->setResolver(resolver);
        // the Hoster tab says "loading" while unfinished items come in: at the start and end, else every 3 s
        connect(m_hosterJoin.get(), &ed3k::Ed3kJoinBase::metScanChanged, this,
                [this, pushStatus, since = std::make_shared<QElapsedTimer>(), was = std::make_shared<bool>(false)] {
                    const bool loading = m_hosterJoin->metsLoading();
                    if (loading == *was && since->isValid() && since->elapsed() < 3000)
                        return;
                    *was = loading;
                    since->start();
                    pushStatus();
                });
        // a login's plugin session (an OAuth token): kept with the login, encrypted
        connect(m_hosterJoin.get(), &ed3k::Ed3kHosterJoin::sessionSaved, this,
                [](const QString& host, const QString& user, const QByteArray& session) {
                    Ed3kHosterPrefs h = thePrefs.ed3kHoster();
                    bool hit = false;
                    for (QList<Ed3kHosterAccount>* list : {&h.accounts, &h.debrid, &h.solvers})
                        for (Ed3kHosterAccount& a : *list)
                            if (a.host == host && a.user == user && a.session != session) {
                                a.session = session;
                                hit = true;
                            }
                    if (!hit)
                        return;
                    thePrefs.setEd3kHoster(h);
                    thePrefs.save();
                });
        m_hosterJoin->setCounters(theApp.statistics ? &theApp.statistics->hosterSession() : nullptr);
        Ed3kHosterBridge::setHoster(m_hosterJoin.get(), resolver, java);
        // the hoster proxy (proxy.md): offers fetches with premium accounts, its blob store
        m_hosterProxy = std::make_unique<ed3k::Ed3kProxy>(*m_ed3kSession, *m_hosterJoin, thePrefs.configDir());
        Ed3kProxyBridge::setProxy(m_hosterProxy.get());
        // proxy.md §10.2: local operator policy only (own local Subject.FILE blocklist; never
        // user-followed shared filter lists)
        m_hosterProxy->setFilter([this](const ed3k::Ed3kProxy::Key& root) {
            if (!m_ed3kFilters || (!m_ed3kFilters->ownHide() && !m_ed3kFilters->ownRefuse()))
                return false;
            ::ed3k::Root r;
            std::copy(root.begin(), root.end(), r.bytes.begin());
            const auto j = m_ed3kFilters->judge(r, std::nullopt, std::nullopt);
            return j && j->own && j->verdict != ::ed3k::FilterVerdict::Good
                   && j->verdict != ::ed3k::FilterVerdict::None && !j->shown;
        }, [this] {
            return m_ed3kFilters && (m_ed3kFilters->ownHide() || m_ed3kFilters->ownRefuse());
        });
        m_hosterProxy->setCanSell([this] {
            if (!m_ed3kCredit)
                return false;
            const auto c = m_ed3kCredit->status();
            return c.configured && c.endpoints > 0;
        });
        connect(m_ed3kCredit.get(), &ed3k::Ed3kCredit::statusChanged, m_hosterProxy.get(), &ed3k::Ed3kProxy::creditChanged);
        connect(m_ed3kCredit.get(), &ed3k::Ed3kCredit::aboutToConfigure, m_hosterProxy.get(), &ed3k::Ed3kProxy::saveState);
        connect(m_ed3kCredit.get(), &ed3k::Ed3kCredit::configured, m_hosterProxy.get(), &ed3k::Ed3kProxy::reloadState);
        Ed3kProxyBridge::connectPushes(*m_hosterProxy, [this](const IpcMessage& msg) {
            if (m_ipcServer)
                m_ipcServer->broadcast(msg);
        }, [this] { return m_ipcServer && m_ipcServer->hasSubscriber(IpcMsgType::PushProxyCache); });
        Ed3kHosterBridge::connectPushes(*m_hosterJoin, [this](const IpcMessage& msg) {
            if (m_ipcServer)
                m_ipcServer->broadcast(msg);
        });
        // links fetched for nodes: read-only rows in the Hoster window
        Ed3kHosterBridge::setProxy(m_hosterProxy.get(), [this](const IpcMessage& msg) {
            if (m_ipcServer)
                m_ipcServer->broadcast(msg);
        });
        // the Link Grabber: crawls through the resolver, checks and downloads through the join
        m_linkGrabber = std::make_unique<ed3k::Ed3kLinkGrabber>(thePrefs.configDir());
        m_linkGrabber->setResolver(resolver);
        {
            ed3k::Ed3kLinkGrabber::Backend b;
            auto* join = m_hosterJoin.get();
            b.check = [join](const QStringList& urls) { return join->checkLinks(urls); };
            // the links' own "Find links on ed3k", for the add() right after
            const auto nextFind = std::make_shared<ed3k::Ed3kHosterJoin::FindChoice>();
            b.findOnEd3k = [] { return thePrefs.ed3kHoster().findOnEd3k; };
            b.findNext = [nextFind](int package, const QHash<QString, int>& links) { *nextFind = {package, links}; };
            b.add = [join, nextFind](const QList<QStringList>& files, const QString& package, const QStringList& passwords,
                           bool paused, const QString& destDir) {
                return join->addMirrored(files, package, 0, passwords, {}, paused, destDir, std::exchange(*nextFind, {}));
            };
            b.isItem = [join](const QString& url) {
                const auto items = join->items();
                return std::any_of(items.cbegin(), items.cend(), [&url](const auto& it) {
                    return it.url == url || it.mirrors.contains(url);
                });
            };
            b.wasRemoved = [join](const QString& url) { return join->wasRemoved(url); };
            b.defaultDestDir = [] { return thePrefs.ed3kHoster().grabberAddDir; };
            b.prioritize = [join](const QList<quint32>& ids, int packagePriority, const QHash<QString, int>& own) {
                join->batch([&] {
                    if (packagePriority != 0)
                        if (const auto first = join->item(ids.first()))
                            join->setPackagePriority(first->packageId, packagePriority);
                    if (own.isEmpty())
                        return;
                    for (const quint32 id : ids)
                        if (const auto it = join->item(id)) {
                            int prio = own.value(it->url);
                            for (qsizetype i = 0; prio == 0 && i < it->mirrors.size(); ++i)
                                prio = own.value(it->mirrors[i]);
                            if (prio != 0)
                                join->setPriority(id, prio);
                        }
                });
            };
            // folder links: their SET records once every file is here (hoster.md §4)
            m_folderLinks = std::make_unique<ed3k::Ed3kFolderLinks>(*m_ed3kSession, thePrefs.configDir());
            auto* folders = m_folderLinks.get();
            folders->setFiles([join] { return join->linkFiles(); });
            folders->setResolver(resolver);
            join->setForeignTasksOf(folders, [folders](ed3k::Ed3kResolver::TaskId t) { return folders->ownsTask(t); });
            connect(join, &ed3k::Ed3kHosterJoin::linkChecked, folders,
                    [folders](const QString& url, const ed3k::Ed3kHosterJoin::LinkCheck& c) { folders->onLinkChecked(url, c.status); });
            // not at every progress of a download: each look goes through all folders
            connect(join, &ed3k::Ed3kHosterJoin::itemChanged, folders, [folders, join](quint32 id) {
                using S = ed3k::Ed3kHosterJoin::State;
                if (const auto it = join->item(id); it && (it->state == S::Complete || it->state == S::Gone))
                    folders->touch();
            });
            connect(join, &ed3k::Ed3kHosterJoin::itemRemoved, folders, &ed3k::Ed3kFolderLinks::touch);
            folders->setConfig(thePrefs.ed3kHoster().publishLinks, thePrefs.ed3kHoster().enabled);
            folders->loadAsync();
            // and those of others: the files behind a folder link, also when the hoster gives no list
            m_folderLookup = std::make_unique<ed3k::Ed3kFolderLookup>(*m_ed3kSession, thePrefs.configDir());
            auto* lookup = m_folderLookup.get();
            lookup->setEnabled(thePrefs.ed3kHoster().enabled && thePrefs.ed3kHoster().findOnEd3k);
            lookup->loadAsync();
            join->setKnownFiles([lookup](const QString& url) { return lookup->knownFile(url); },
                                [lookup](const QString& url) { lookup->claimFalse(url); });
            b.expanded = [folders, lookup](const QString& url, const QList<ed3k::ResolverLink>& links) {
                folders->noteExpanded(url, links);
                lookup->expanded(url, links);
            };
            b.crawling = [lookup](const QString& url) { lookup->crawling(url); };
            b.published = [lookup](const QString& url, ed3k::Ed3kFolderLookup::Done done) { return lookup->listFor(url, std::move(done)); };
            b.knownInEd3k = [lookup](const QString& url) { return lookup->knownFile(url).has_value(); };
            b.mirrorsOf = [lookup](const QString& url) { return lookup->otherLinks(url); };
            connect(lookup, &ed3k::Ed3kFolderLookup::filesKnown, m_linkGrabber.get(), &ed3k::Ed3kLinkGrabber::onKnownInEd3k);
            m_linkGrabber->setBackend(std::move(b));
        }
        connect(m_hosterJoin.get(), &ed3k::Ed3kHosterJoin::linkChecked, m_linkGrabber.get(),
                [g = m_linkGrabber.get()](const QString& url, const ed3k::Ed3kHosterJoin::LinkCheck& c) {
                    g->onLinkChecked(url, int(c.status), c.host, c.name, c.size, c.folder);
                });
        Ed3kHosterBridge::setGrabber(m_linkGrabber.get());
        Ed3kHosterBridge::connectGrabberPushes(*m_linkGrabber, [this](const IpcMessage& msg) {
            if (m_ipcServer)
                m_ipcServer->broadcast(msg);
        });
        m_linkGrabber->loadAsync();   // linkgrabber.json read on a worker
        // what the Add account dialogs offer: account plugins and favicons
        m_hosterCatalog = std::make_unique<ed3k::Ed3kHosterCatalog>(thePrefs.configDir());
        m_hosterCatalog->setResolver(resolver);
        // server countries of the sites in the account dialogs
        m_hosterCatalog->setGeo([] { return theApp.ip2Country && theApp.ip2Country->isLoaded(); },
                                [](const QHostAddress& a) { return countryCodeOf(a); });
        // behind a proxy: DoH through it, or no lookups when DoH is off
        m_hosterCatalog->setDnsAllowed(std::function<bool()>(&countryDnsAvailable));
        m_hosterCatalog->setDnsLookup(&countryDnsLookup);
        // a download's real server: the site's flag from then on
        connect(m_hosterJoin.get(), &ed3k::Ed3kHosterJoin::downloadServer, m_hosterCatalog.get(),
                &ed3k::Ed3kHosterCatalog::noteServer);
        Ed3kHosterBridge::setCatalog(m_hosterCatalog.get(), [this](const IpcMessage& msg) {
            if (m_ipcServer)
                m_ipcServer->broadcast(msg);
        });
    }
    applyEd3kConfig();
    if (m_ed3kSession->isRunning()) {
        m_hosterJoin->start();
        if (m_hosterProxy)
            m_hosterProxy->start();
#ifdef EMULE_HAVE_HOSTER_UPLOAD
        if (m_hosterUpload)
            m_hosterUpload->start();
#endif
    }
#endif

    // BitTorrent. Like Usenet: always constructed, btEnabled() gates the start.
    // The listen port is mapped by the app's PortMapper (CoreSession::buildPortMapRequests);
    // libtorrent's UPnP/NAT-PMP are off (BtSettingsMap)
    bt::BtSession* btSession = nullptr;
#ifdef EMULE_HAVE_BITTORRENT
    m_btSession = std::make_unique<bt::BtSession>();
    btSession = m_btSession.get();
    m_btSession->setBackgroundResumeReads(true);   // .fastresume files read off the core thread
    m_btWatchFolder = std::make_unique<bt::BtWatchFolder>(m_btSession.get());
    BtBridge::setSession(m_btSession.get());
#ifdef EMULE_HAVE_ED3K
    ArchiveContentsBridge::setTargets(m_archiveContents.get(), m_ed3kDownloads.get(), m_hosterJoin.get(), m_btSession.get());
#endif
    // #124: libtorrent writes under the final names, so an unfinished torrent's files
    // stay out of the eD2K / ed3k share; a finished one's folder is scanned again, and
    // outside a shared folder (own BT dir, #131) its files are shared one by one
    // btShareMode (#177): finished torrents the mode leaves out stay out as well
    m_btShareGuard.setShareMode(static_cast<BtShareMode>(thePrefs.btShareMode()));
    if (theApp.sharedFileList)
        theApp.sharedFileList->setStillWriting([this](const QString& p) { return m_btShareGuard.blocks(p); });
    {
        // #212: which torrents cover a shared file (torrent mark, Remove Torrent keeping files).
        // Before the share guard: it judges by these files
        const auto refreshRows = [this](const QSet<QString>& keys) { noteSharedOriginsOf(keys); };
        const auto index = [this, refreshRows](const QString& id) {
            if (!m_btSession)
                return;
            const auto row = m_btSession->torrent(id);
            if (!row || row->name.isEmpty() || row->totalSize <= 0)
                return;   // no metadata yet
            const QString root = QDir::cleanPath(row->savePath + u'/' + row->name);
            auto& idx = BtFileIndex::instance();
            if (idx.isCurrent(id, root))
                return;
            // first ask may be empty: the next torrentChanged has the list
            const QList<bt::BtFileRow> files = m_btSession->files(id);
            if (files.isEmpty())
                return;
            QStringList paths;
            for (const bt::BtFileRow& f : files)
                if (!f.pad)
                    paths.append(QDir::cleanPath(row->savePath + u'/' + f.path));
            m_btShareGuard.setFiles(id, paths);
            refreshRows(idx.update(id, row->name, root, paths));
        };
        connect(m_btSession.get(), &bt::BtSession::torrentAdded, this, index);
        connect(m_btSession.get(), &bt::BtSession::torrentChanged, this, index);
        connect(m_btSession.get(), &bt::BtSession::metadataReceived, this, index);
        connect(m_btSession.get(), &bt::BtSession::torrentRemoved, this,
                [refreshRows](const QString& id) { refreshRows(BtFileIndex::instance().remove(id)); });
    }
    {
        const auto guard = [this](const QString& id) {
            if (!m_btSession)
                return;
            const auto change = m_btShareGuard.update(id, m_btSession->torrent(id),
                                                      [this, id] { return m_btSession->currentFiles(id); });
            if (!theApp.sharedFileList)
                return;
            if (change.blockedMore)
                theApp.sharedFileList->dropNeverShared();
            if (!change.released.isEmpty())
                theApp.sharedFileList->rescanTrees(change.released);
            QStringList singles;
            for (const QString& f : std::as_const(change.finished))
                if (!m_btShareGuard.blocks(f) && !theApp.sharedFileList->shouldBeShared(QFileInfo(f).absolutePath(), f, false))
                    singles.append(f);
            if (!singles.isEmpty())   // one batch: a big torrent's files
                for (const QString& f : theApp.sharedFileList->addSingleSharedFiles(singles))
                    logDebug([&]() -> QString { return QStringLiteral("BitTorrent: %1 is not shared").arg(f); });
            // complete files of an unfinished torrent (a restart): where a shared folder covers them
            for (const QString& f : std::as_const(change.completed))
                if (!m_btShareGuard.blocks(f))
                    (void)theApp.sharedFileList->addFileInSharedLocation(f);
        };
        connect(m_btSession.get(), &bt::BtSession::torrentAdded, this, guard);
        connect(m_btSession.get(), &bt::BtSession::torrentChanged, this, guard);
        connect(m_btSession.get(), &bt::BtSession::torrentFinished, this, guard);
        connect(m_btSession.get(), &bt::BtSession::metadataReceived, this, guard);
        connect(m_btSession.get(), &bt::BtSession::torrentChecked, this, guard);
        // a file of an unfinished torrent done and on disk: shared now if btShareMode allows;
        // a known one (same name, size, date) is not hashed again
        connect(m_btSession.get(), &bt::BtSession::fileCompleted, this, [this](const QString& id, const QString& path) {
            if (!m_btShareGuard.fileDone(id, path) || m_btShareGuard.blocks(path) || !theApp.sharedFileList)
                return;
            if (!theApp.sharedFileList->shareCompletedFile(path))
                logDebug([&]() -> QString { return QStringLiteral("BitTorrent: %1 is not shared").arg(path); });
        });
    }
    m_i2pRouter = std::make_unique<I2pRouter>();
    BtBridge::setI2pRouter(m_i2pRouter.get());
    // Ready hands libtorrent the SAM bridge, a crash takes it away
    const auto pushBtStatus = [this] {
        if (!m_ipcServer)
            return;
        IpcMessage msg(IpcMsgType::PushBtStatus, 0);
        msg.append(BtBridge::statusToCbor());
        m_ipcServer->broadcast(msg);
    };
    connect(m_i2pRouter.get(), &I2pRouter::stateChanged, this, [this, pushBtStatus] {
        applyBtConfig();
        pushBtStatus();
    });
    // the Options page shows the router download's percent
    connect(m_i2pRouter.get(), &I2pRouter::downloadProgressChanged, this, pushBtStatus);
    connectBtPushes();
    m_completionRunner->watch(m_btSession.get());
    // the app's IP filter (§7.6): kept by the session across stop/start
    BtBridge::applyIpFilter();
    // any change: a load, a clear, ranges removed in the IP Filter window (#177).
    // libtorrent drops the connected peers the new filter blocks (TCP and uTP alike)
    if (theApp.ipFilter)
        connect(theApp.ipFilter, &IPFilter::filterChanged, this, [] { BtBridge::applyIpFilter(); });
    m_btUploadFilter = std::make_unique<BtUploadFilter>(thePrefs.btStateDir(), [this](const auto& v4, const auto& v6) {
        if (m_btSession)
            m_btSession->setUploadBlockList(v4, v6);
    });
    m_btUploadFilter->applyPreferences();
    steps.mark("hoster resolver and link grabber");
    if (thePrefs.btEnabled() && !m_enginesHeld)
        m_btSession->start(BtBridge::settingsFromPrefs());
    else
        guardSavedTorrents();
    applyI2pRouter(BtBridge::settingsFromPrefs());
#endif
    startEd3kCandidates();   // after both sessions
    startEd3kAliasHelpers();
#if defined(EMULE_HAVE_ED3K) && defined(EMULE_HAVE_BITTORRENT)
    // after both sessions; the node may run already (statusChanged was before this)
    steps.mark("BitTorrent");
    m_torrentJoin = std::make_unique<ed3k::Ed3kTorrentJoin>(*m_ed3kSession, *m_btSession, thePrefs.configDir());
    m_torrentJoin->setBackgroundWrites(true);   // block writes off the main thread
    m_torrentJoin->setI2pJoins(thePrefs.btI2pEd3kJoin());
    m_torrentJoin->setAnonKey(thePrefs.ed3kAnonTorrent());
    // torrent.md §6.3: private torrents join only with btShareMode "all"
    m_torrentJoin->setPrivateJoins(thePrefs.btShareMode() >= int(BtShareMode::All));
    applyTorrentArchiveContents();
    if (m_ed3kSession->isRunning())
        m_torrentJoin->start();
    // hops.md §1 SHOULD: a member verified whose root Shared Files holds under the anonymous
    // key is on BitTorrent too: the user is told (once, Ed3kShared::tellExposed)
    connect(m_torrentJoin.get(), &ed3k::Ed3kTorrentJoin::memberVerified, this, [this](const QString& id, int index) {
        if (!m_ed3kShared || !m_torrentJoin)
            return;
        const auto m = m_torrentJoin->member(id, index);
        if (!m || !m->root || m_ed3kShared->keyOfRoot(*m->root) != ::ed3k::KeyKind::Anon)
            return;
        const auto entry = m_ed3kShared->entryOfRoot(*m->root);
        (void)m_ed3kShared->tellExposed(*m->root, entry ? entry->name : id, QStringLiteral("BitTorrent"));
    });
    // a torrent made here gets its BLAKE3 roots and set from the join (#191)
    BtCreateBridge::setSeededHook([this](const QString& id) {
        if (m_torrentJoin)
            m_torrentJoin->adoptCreated(id);
    });
#endif
    // The graphs' and toolbar's BitTorrent rates; reads BtBridge's session, nulled in stop()
    if (theApp.statsHistory)
        theApp.statsHistory->setBtRateSource(&BtBridge::ratesKb);

    // One split of the global limits for all three engines
    m_bandwidth = std::make_unique<BandwidthCoordinator>(m_usenetSession.get(), btSession);
#ifdef EMULE_HAVE_ED3K
    m_bandwidth->setEd3k(m_ed3kSession.get());
#endif
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    // hoster uploads last on the upload line, borrowing what the others leave idle
    if (m_hosterUpload) {
        m_bandwidth->setHosterUpload(
            [this] {
                return m_hosterUpload ? std::pair{m_hosterUpload->uploading(), quint64(m_hosterUpload->sentBytes())}
                                      : std::pair{false, quint64(0)};
            },
            [this](quint64 bps) {
                if (m_hosterUpload)
                    m_hosterUpload->setRate(bps);
            });
        const Ed3kHosterUploadPrefs u = thePrefs.ed3kHoster().upload;
        m_bandwidth->setHosterLimits(u.rateShare, u.maxRate);
        // toolbar and status bar upload rate
        if (theApp.statsHistory)
            theApp.statsHistory->setHosterUpSource([this] {
                return m_hosterUpload ? uint64(m_hosterUpload->sentBytes()) : uint64(0);
            });
    }
#endif
#if defined(EMULE_HAVE_ED3K) && defined(EMULE_HAVE_HOSTER_JD)
    // hoster downloads (the JD sidecar) last on the download line, borrowing what the others leave idle
    if (m_jdResolver) {
        m_bandwidth->setHosterDownload(
            [this] {
                const bool active = (m_hosterJoin && m_hosterJoin->anyOpenRunning())
                    || (m_hosterProxy && m_hosterProxy->fetching());
                // as the graphs: from hosters, own and for proxy peers
                const HosterCounters* h = theApp.statistics ? &theApp.statistics->hosterSession() : nullptr;
                return std::pair{active, h ? quint64(h->hosterBytes + h->proxyFetchedBytes) : quint64(0)};
            },
            [this](quint64 bps) {
                if (m_jdResolver)
                    m_jdResolver->setDownloadRate(bps);
            });
        const Ed3kHosterPrefs h = thePrefs.ed3kHoster();
        m_bandwidth->setHosterDownLimits(h.downRateShare, h.downMaxRate);
    }
#endif
    m_bandwidth->start();
    QTimer::singleShot(60 * 1000, this, &DaemonApp::applyMemoryLog);   // first the lists load

    // the scheduler's pause / resume of the other networks; the scheduler may come later
    bt::BtSession* scheduleBt = btSession;
    ed3k::Ed3kDownloads* scheduleEd3k = nullptr;
#ifdef EMULE_HAVE_ED3K
    scheduleEd3k = m_ed3kDownloads.get();
#endif
    m_scheduleNetwork = std::make_unique<ScheduleNetworkBridge>(scheduleBt, scheduleEd3k);
    theApp.scheduleNetworkActions = m_scheduleNetwork.get();
    if (theApp.scheduler)
        theApp.scheduler->setNetworkActions(m_scheduleNetwork.get());
#ifdef EMULE_HAVE_ED3K
    // the graphs' ed3k lines: the coordinator's file rates (B/s → KB/s), cleared before it goes
    // was: wire rates (ed3kDownRate/ed3kUpRate), overhead drawn as a download
    if (theApp.statsHistory)
        theApp.statsHistory->setEd3kRateSource([bw = m_bandwidth.get()] {
            const auto& s = bw->snapshot();
            return EngineRates{static_cast<float>(s.ed3kFileDownRate) / 1024.0f, static_cast<float>(s.ed3kFileUpRate) / 1024.0f};
        });
    m_ed3kStatsTimer = new QTimer(this);
    m_ed3kStatsTimer->setInterval(std::chrono::seconds(1));
    connect(m_ed3kStatsTimer, &QTimer::timeout, this, [] { Ed3kBridge::sampleCounters(); });
    m_ed3kStatsTimer->start();
#endif

    // Indexer search. No enable switch: an account list that is empty is the off
    // state, and there is nothing running to gate — a search only ever happens
    // because the user asked for one.
    m_indexerSearches = std::make_unique<indexer::IndexerSearchList>();
    indexer::theIndexerSearchList = m_indexerSearches.get();
    connectIndexerPushes();

    // Feeds. Constructed after the Usenet session, because the sink it is given
    // reaches into that session's queue.
    m_indexerFeeds = std::make_unique<indexer::IndexerFeedList>();
    indexer::theIndexerFeeds = m_indexerFeeds.get();
    m_indexerFeeds->setPasswordFlagStore(m_indexerSearches->passwordFlags());
    connectIndexerFeedSink();
    m_indexerFeeds->applyPreferences();
    if (m_usenetSession)
        m_usenetRetry = std::make_unique<UsenetRetryGrabber>(m_usenetSession.get());

    // Prevent standby. MFC ResetStandByIdleTimer's condition, plus ed3k, Usenet, BitTorrent, hosters.
    m_powerManager = std::make_unique<PowerManager>([this] {
        if (theApp.isConnectedAnyNetwork()
            || (theApp.uploadQueue && theApp.uploadQueue->uploadQueueLength() > 0)
            || (theApp.downloadQueue && theApp.downloadQueue->datarate() > 0)
            || (m_bandwidth && m_bandwidth->transferring()))
            return true;
        // verify, repair, unpack: no traffic, but still work
        bool processing = false;
        if (const auto* session = usenet::theUsenetSession; session && session->queue()) {
            session->queue()->forEachItem([&](const usenet::UsenetQueueItem& item, quint64, bool) {
                processing = processing || item.isPostProcessing();
            });
        }
        return processing;
    });
    connect(m_ipcServer.get(), &IpcServer::standbyConfigChanged,
            m_powerManager.get(), &PowerManager::evaluate);
    m_powerManager->start();

    steps.mark("the rest");
    m_running = true;
    logInfo(QStringLiteral("Daemon started — IPC server on %1 port %2")
                .arg(argStr(addressListText(m_ipcServer->listenAddresses())), argStr(port)));
    return true;
}

void DaemonApp::stop()
{
    if (!m_running)
        return;
    // read-only scans on workers end now: the exit waits for the global pool
    setShuttingDown(true);
    ops::setTempDirAdoptedHook({});

    // Bank this session's statistics before tearing down. The periodic flush in
    // CoreSession has probably already done it; the flush is idempotent, so this
    // only picks up whatever happened since.
    if (theApp.statistics) {
        flushCumulativeStats(thePrefs);
        thePrefs.save();
    }

    // Each step on record: a hung teardown names where it stopped (#129)
    logInfo(QStringLiteral("Daemon stopping..."));
    // The IPC server goes last: the GUIs see each step, and its end is the core's.
    // Nothing read or broadcast from here on, the objects behind it go away
    const auto announce = [this](const char* stage) {
        if (m_ipcServer)
            m_ipcServer->announceStop(QLatin1StringView(stage));
    };
    if (m_ipcServer)
        m_ipcServer->beginShutdown();
    announce("begin");
    m_autoUpdater.reset();

    // First: its predicate reads the Usenet session and core queues.
    m_powerManager.reset();
    m_driveWatch.reset();

    stopWebServer();
    // before the core goes: the bridge removes its searches from theApp.searchList
    m_gluetun.reset();
    m_arrWanted.reset();
    m_arrBridge.reset();

    // Before the IPC server goes away: a Test-button reply in flight holds a
    // QPointer to its handler, and the engine's own sockets must be torn down
    // while the event loop is still turning. UsenetSession::stop() is also where
    // the worker threads are joined, so by the time it returns nothing is left
    // running that could reach a half-destroyed daemon.
    // Feeds first: a poll in flight holds a QPointer to this list and a callback
    // that reaches the Usenet queue through the sink, and both have to stop
    // before either is torn down.
    indexer::theIndexerFeeds = nullptr;
    m_indexerFeeds.reset();

    indexer::theIndexerSearchList = nullptr;
    m_indexerSearches.reset();

    // undo the scheduler's runtime pauses while the sessions still run (BT saves resume data)
    if (theApp.scheduler) {
        theApp.scheduler->releaseNetworks();
        theApp.scheduler->setNetworkActions(nullptr);
    }
    theApp.scheduleNetworkActions = nullptr;
    m_scheduleNetwork.reset();
    m_completionRunner.reset();

    // before the sessions it throttles
    if (theApp.statsHistory)
        theApp.statsHistory->setEd3kRateSource({});
    m_bandwidth.reset();

    setSharedFileOriginSource({});
    m_sharedOriginsSave.stop();
    m_sharedOrigins.save();
    LandedCategories::instance().save();
#ifdef EMULE_HAVE_ED3K
    logInfo(QStringLiteral("Stopping ed3k..."));
    announce("ed3k");
    // the joins first: save themselves and close their downloads while the engines run
    theApp.ed3kHint = {};
    theApp.partVerdict = {};
    theApp.jointDatarate = {};
    theApp.isEd3kUploadPeer = {};
    theApp.ed3kConnected = {};
    theApp.ed3kSearchNotes = {};
    Ed3kDownloadsBridge::setSearch(nullptr);
    // no reader publishes once the contents service is gone
    m_archiveCancel->store(true);
    setArchiveContentsHook({});
    ArchiveContentsBridge::setTargets(nullptr, nullptr, nullptr, nullptr);
    m_archiveFill.reset();   // before the contents service it looks up with
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    if (m_hosterUpload)
        m_hosterUpload->setArchiveContents(nullptr);
#endif
    if (m_archiveContents)
        m_archiveContents->stop();
    m_archiveContents.reset();
    Ed3kBridge::setEd2kJoin(nullptr);
    Ed3kDownloadsBridge::setEd2kJoin(nullptr);
    if (m_aliasHelpers && m_hosterJoin) {
        m_hosterJoin->setForeignTasksOf(m_aliasHelpers.get(), {});
        m_hosterJoin->setForeignOpensOf(m_aliasHelpers.get(), {});
    }
    m_aliasHelpers.reset();     // its hidden torrents and grabs while their sessions run
    Ed3kBridge::setCandidates(nullptr);
    m_ed3kCandidates.reset();   // while the queue and libtorrent still run
    if (m_ed2kJoin)
        m_ed2kJoin->stop();
    m_ed2kJoin.reset();
#ifdef EMULE_HAVE_BITTORRENT
    if (m_torrentJoin)
        m_torrentJoin->stop();
    m_torrentJoin.reset();
#endif
    if (m_usenetJoin)
        m_usenetJoin->stop();
    m_usenetJoin.reset();
    m_usenetJoinQueue.reset();
    Ed3kFriendsBridge::setBrowse(nullptr);
    m_ed3kBrowse.reset();
    MetaSearchService::instance().setEd3kRunner(nullptr);
    m_ed3kSearch.reset();
    Ed3kSetsBridge::setSets(nullptr, nullptr, nullptr);
    Ed3kDownloadsBridge::setSets(nullptr);
    Ed3kSetsBridge::setBroadcast(nullptr);
    Ed3kPaidSellerBridge::setOwnSets(nullptr);
    Ed3kOwnSetsBridge::setOwnSets(nullptr);
    Ed3kOwnSetsBridge::setSites(nullptr);
    if (m_ed3kSites) {
        m_ed3kSites->setPostAuthor({});
        m_ed3kSites->setAuthorHidden({});
    }
    if (m_ed3kOwnSets)
        m_ed3kOwnSets->stop();
    m_ed3kOwnSets.reset();
    Ed3kPaidSellerBridge::setSeller(nullptr, nullptr);
    m_ed3kLiveBroadcast.reset();
    m_ed3kSeller.reset();
    m_ed3kLive.reset();
    m_ed3kSets.reset();
    Ed3kPaidBridge::setPaid(nullptr);
    m_ed3kPaid.reset();
    Ed3kDownloadsBridge::setDownloads(nullptr);
    SingleTransfer::setSession(nullptr);
    Ed3kHideBridge::setTargets(nullptr, nullptr, nullptr);
    if (m_ed3kDownloads)
        m_ed3kDownloads->stop();
    m_ed3kDownloads.reset();
    if (PowerShare* power = m_coreSession ? m_coreSession->powerShare() : nullptr)
        power->setEd3k({});
    m_ed3kPowerShare.reset();
    if (m_ed3kShared)
        m_ed3kShared->stop();
    if (theApp.sharedFileList)
        theApp.sharedFileList->setSideHasher({});
    Ed3kBridge::setShared(nullptr);
    m_ed3kShared.reset();
    m_ed3kSharedSource.reset();
    Ed3kRoomsBridge::setDirectory(nullptr);
    if (m_ed3kRoomDirectory)
        m_ed3kRoomDirectory->stop();
    m_ed3kRoomDirectory.reset();
    Ed3kFriendsBridge::setFriends(nullptr);
    m_ed3kFriends.reset();
    Ed3kRoomsBridge::setRooms(nullptr);
    Ed3kTunnelBridge::setSession(nullptr);
    m_ed3kRooms.reset();
    theApp.ed3kKadSeed = {};
    theApp.ed3kIndexLink = {};
    theApp.ed3kIndexDrop = {};
    theApp.ed3kIndexConnect = {};
    Ed3kBridge::setBootstrap(nullptr);
    m_ed3kBootstrap.reset();
    Ed3kNamesBridge::setNames(nullptr, nullptr);
    m_ed3kMedia.reset();
    m_ed3kSites.reset();
    Ed3kCreditBridge::setCredit(nullptr);
    m_ed3kCredit.reset();
    Ed3kUploadsBridge::setUploads(nullptr);
    m_ed3kUploads.reset();
    Ed3kFiltersBridge::setFilters(nullptr);
    if (m_ed3kFilters)
        m_ed3kFilters->stop();
    m_ed3kFilters.reset();
    Ed3kCreditBridge::setChain(nullptr);
    m_ed3kChain.reset();
    Ed3kHosterBridge::setGrabber(nullptr);
    Ed3kHosterBridge::setCatalog(nullptr, {});
    m_hosterCatalog.reset();
    if (m_linkGrabber) {
        m_linkGrabber->abortCrawls();
        m_linkGrabber->save();
    }
    m_linkGrabber.reset();
    if (m_folderLinks) {
        if (m_hosterJoin)
            m_hosterJoin->setForeignTasksOf(m_folderLinks.get(), {});
        m_folderLinks->stop();
    }
    m_folderLinks.reset();
    if (m_folderLookup) {
        if (m_hosterJoin)
            m_hosterJoin->setKnownFiles({}, {});
        m_folderLookup->stop();
    }
    m_folderLookup.reset();
    Ed3kProxyBridge::setProxy(nullptr);
    Ed3kHosterBridge::setProxy(nullptr, {});
    if (m_hosterProxy)
        m_hosterProxy->stop();
    m_hosterProxy.reset();
    Ed3kHosterBridge::setHoster(nullptr, nullptr, nullptr);
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    Ed3kHosterUploadBridge::setUpload(nullptr);
    if (theApp.statsHistory)
        theApp.statsHistory->setHosterUpSource({});
    if (m_hosterUpload)
        m_hosterUpload->stop();
    m_hosterUpload.reset();
    m_uploadRelay.reset();
#endif
    if (m_hosterJoin) {
        m_hosterJoin->setCounters(nullptr);   // banked already
        m_hosterJoin->stop();
    }
    if (m_hosterJoin)
        m_hosterJoin->setProxyBuyer(nullptr);
    m_hosterJoin.reset();
    m_proxyBuyer.reset();   // late receipts and the day's spending saved
#ifdef EMULE_HAVE_HOSTER_JD
    m_resolverUpdater.reset();
    m_ffmpegTool.reset();   // its signals reach the resolver
    m_jdResolver.reset();
    m_javaRuntime.reset();
#endif
    if (m_ed3kNames)
        m_ed3kNames->stop();
    m_ed3kNames.reset();
    // the last totals, banked by the flush below
    if (m_ed3kStatsTimer) {
        m_ed3kStatsTimer->stop();
        Ed3kBridge::sampleCounters();
    }
    // saves the node's state; before Usenet
    Ed3kBridge::setSession(nullptr);
    theApp.yieldEd3kUdpPort = {};
    if (theApp.clientUDP)
        theApp.clientUDP->setForeignHandler({});
    if (m_ed3kSession)
        m_ed3kSession->stop();
    m_ed3kSession.reset();
#endif

    logInfo(QStringLiteral("Stopping Usenet..."));
    announce("usenet");
    if (theApp.statsHistory)
        theApp.statsHistory->setUsenetDownRateSource({});
    usenet::theUsenetSession = nullptr;
    m_usenetRetry.reset();   // holds the session
    if (m_usenetSession)
        m_usenetSession->stop();
    m_usenetSession.reset();

    logInfo(QStringLiteral("Stopping BitTorrent..."));
    announce("bt");
    // saves resume data and the DHT state; before IPC and core go away
    if (theApp.statsHistory)
        theApp.statsHistory->setBtRateSource({});
    BtCreateBridge::shutdown();
    BtBridge::setSession(nullptr);
#ifdef EMULE_HAVE_BITTORRENT
    m_btWatchFolder.reset();
    m_btUploadFilter.reset();
    // its last disk jobs run on while the rest stops: waited for at the end
    if (m_btSession)
        m_btSession->stopInBackground();
    if (theApp.sharedFileList)
        theApp.sharedFileList->setStillWriting({});
    BtBridge::setI2pRouter(nullptr);
    if (m_i2pRouter)
        m_i2pRouter->disconnect(this);
#endif

    // stopWorkers() delivers its last results after the flush at the top, and
    // they are counted in core; bank them too. main() saves once more after this.
    if (theApp.statistics)
        flushCumulativeStats(thePrefs);

    theApp.onNetworkSuspended = nullptr;
    theApp.onListenAddresses = nullptr;
    theApp.onConnectionOfflineChanged = nullptr;
    m_notifierBridge.reset();

    m_ipcListenWatch.reset();

    logInfo(QStringLiteral("Stopping eD2K and Kad..."));
    announce("ed2k");
    if (m_coreSession)
        m_coreSession->stop();
    m_coreSession.reset();

    // resume data and ed3k joins written in the background land before exit
    announce("files");
    thePrefs.save();   // before the wait: a slow mount may hold that up to the quit deadline
    waitForFileWrites();
    // hashing and packing start again at the next start
    if (!HashReads::leavePools())
        logInfo(QStringLiteral("Hashing or packing: not waiting for a slow drive"));
    m_leftThreads = UploadDiskIOThread::leftReads() || HashReads::left();
#ifdef EMULE_HAVE_BITTORRENT
    // last: writes to a slow network mount may hold it up to the quit deadline, all else is
    // saved by now. Reads there are not waited for (main() leaves with _Exit then)
    if (m_btSession && m_btSession->isClosing()) {
        logInfo(QStringLiteral("Waiting for BitTorrent's last disk writes..."));
        announce("bt");
        if (m_diskWaitHook)
            m_diskWaitHook(true);
        if (!m_btSession->waitForWrites())
            m_leftThreads = true;
        if (m_diskWaitHook)
            m_diskWaitHook(false);
    }
    m_btSession.reset();
    // after libtorrent: its SAM sessions close first. SIGTERM, then a kill after 2 s
    m_i2pRouter.reset();
#endif
    if (m_ipcServer)
        m_ipcServer->stop();
    m_ipcServer.reset();
    m_running = false;
    logInfo(QStringLiteral("Daemon stopped."));

    // Last, so the whole teardown is on record. This used to run before the core
    // session went away, which closed the log file sink mid-shutdown and threw
    // away every line after it -- Kad's stop, the nodes.dat write and "Daemon
    // stopped." all vanished, making a shrunken routing table unforensic.
    // Forwarding to IPC clients is already a no-op by now (the relay's
    // connection null-checks m_ipcServer), so staying installed this long is free.
    removeLogForwarder();
}

bool DaemonApp::isRunning() const
{
    return m_running;
}

// ---------------------------------------------------------------------------
// Web server management
// ---------------------------------------------------------------------------

void DaemonApp::startWebServer()
{
    m_webServer = std::make_unique<WebServer>(this);

    // Inject dependencies from core
    m_webServer->setDownloadQueue(theApp.downloadQueue);
    m_webServer->setUploadQueue(theApp.uploadQueue);
    m_webServer->setServerList(theApp.serverList);
    m_webServer->setServerConnect(theApp.serverConnect);
    m_webServer->setSearchList(theApp.searchList);
    m_webServer->setSharedFileList(theApp.sharedFileList);
    m_webServer->setFriendList(theApp.friendList);
    m_webServer->setStatistics(theApp.statistics);
    m_webServer->setStatsHistory(theApp.statsHistory);
    m_webServer->setPreferences(&thePrefs);
    m_webServer->setTranslationRouter(m_translations);

    // Usenet preview. Injected as a callback rather than a pointer: WebServer
    // lives in eMule::Core and `core -> usenet` must never happen. DaemonApp is
    // the one object that links both, which is exactly the seam setLogProvider
    // below already uses.
    // ed3k preview: same seam, core never links ed3k
    // a download, else a whole shared file of the upload lists
    m_webServer->setEd3kFileResolver([](const QString& root, QString& path, QString& name) {
        return Ed3kDownloadsBridge::fileOf(root, path, name) || Ed3kUploadsBridge::fileOf(root, path, name);
    });
    m_webServer->setEd3kStreamResolver(&Ed3kDownloadsBridge::streamFrom);
    m_webServer->setBtStreamResolver(&BtBridge::streamFrom);
    m_webServer->setHosterStreamResolver(&Ed3kHosterBridge::streamFrom);
    m_webServer->setArchiveLister([server = m_webServer.get()](const QString& kind, const QString& id, int fileIndex,
                                                              bool fetch, const std::function<void(const WebServer::ArchiveListed&)>& done) {
        ArchiveListingBridge::list({kind, id, fileIndex}, fetch, server, done);
    });
    m_webServer->setArchiveExtractor([server = m_webServer.get()](const QString& kind, const QString& id, int fileIndex,
                                                                 const QStringList& names, const QString& folder,
                                                                 const WebServer::ArchiveExtracted& done) {
        ArchiveListingBridge::extract({kind, id, fileIndex}, QSet<QString>(names.begin(), names.end()), false, folder, server,
                                      [done, folder](const ArchiveListingBridge::ExtractOutcome& out) {
            QStringList files;
            const QDir base(folder);
            for (const QString& path : out.files)
                files << base.relativeFilePath(path);
            done(out.code, out.error, files);
        });
    });

    m_webServer->setUsenetStreamResolver(
        [](const UsenetStreamRequest& ask) -> UsenetStreamSource {
            UsenetStreamSource out;
            if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue())
                return out;

            const auto info = usenet::theUsenetSession->queue()->requestStream(
                ask.itemId, ask.fileIndex, ask.wantOffset, ask.wantLength, ask.entryOrdinal, ask.fetch);
            out.found             = info.found;
            out.fileName          = info.fileName;
            out.totalSize         = info.totalSize;
            out.availableEnd      = info.availableEnd;
            out.complete          = info.complete;
            out.notSeekableReason = info.notSeekableReason;

            // A stored RAR set resolves to one piece per volume; a raw post to
            // one. Either way the web server only ever sees paths and offsets.
            for (const auto& piece : info.pieces) {
                out.pieces.append({piece.path, piece.virtualOffset,
                                   piece.fileOffset, piece.length});
            }
            return out;
        });

    // The Usenet page and the /api/v1/usenet routes. Created once and kept across
    // web-server restarts: a URL fetch in flight holds on to it.
    if (!m_usenetWebBackend)
        m_usenetWebBackend = std::make_unique<DaemonUsenetWebBackend>();
    m_webServer->setUsenetBackend(m_usenetWebBackend.get());

#ifdef EMULE_HAVE_BITTORRENT
    // The /api/v1/torrents routes; stateless, it asks BtBridge each time.
    if (!m_torrentWebBackend)
        m_torrentWebBackend = std::make_unique<DaemonTorrentWebBackend>();
    m_webServer->setTorrentBackend(m_torrentWebBackend.get());
#endif

    // The Hoster page and routes, the meta-row grabs, the ed3k download and indexer routes.
    if (!m_hosterWebBackend)
        m_hosterWebBackend = std::make_unique<DaemonHosterWebBackend>();
    m_webServer->setHosterBackend(m_hosterWebBackend.get());
    if (!m_metaGrabWebBackend)
        m_metaGrabWebBackend = std::make_unique<DaemonMetaGrabWebBackend>();
    m_webServer->setMetaGrabBackend(m_metaGrabWebBackend.get());
    if (!m_ed3kWebBackend)
        m_ed3kWebBackend = std::make_unique<DaemonEd3kWebBackend>();
    m_webServer->setEd3kBackend(m_ed3kWebBackend.get());
    if (!m_indexerWebBackend)
        m_indexerWebBackend = std::make_unique<DaemonIndexerWebBackend>([this] { applyIndexerConfig(); });
    m_webServer->setIndexerBackend(m_indexerWebBackend.get());
    // Sonarr/Radarr Torznab searches and feed: kept across restarts like the backends
    if (!m_arrBridge)
        m_arrBridge = std::make_unique<ArrSearchBridge>();
    m_webServer->setArrBridge(m_arrBridge.get());

    // The REST API's daemon half and its event source, kept the same way.
    if (!m_apiBackend)
        m_apiBackend = std::make_unique<DaemonApiBackend>(m_ipcServer.get());
    m_webServer->setApiBackend(m_apiBackend.get());
    m_webServer->setEventHub(m_eventHub);

    m_webServer->setLogProvider([](bool debug) {
        // One flat page: the newest lines of all channels together
        constexpr size_t kMaxLines = 500;
        auto entries = DaemonApp::logsSince(0);
        if (!debug)
            std::erase_if(entries, [](const auto& e) { return e.severity == QtDebugMsg; });
        if (entries.size() > kMaxLines)
            entries.erase(entries.begin(), entries.end() - kMaxLines);
        QString text;
        for (const auto& e : entries) {
            text += QDateTime::fromSecsSinceEpoch(e.timestamp).toString(QStringLiteral("HH:mm:ss"));
            text += QLatin1Char(' ');
            text += e.message;
            text += QLatin1Char('\n');
        }
        return text;
    });

    const WebServerConfig config = WebServerConfig::fromPreferences(thePrefs);

    m_webServer->start(config);
    applyArrAndGluetun();

    // The web port only needs forwarding while the server is actually up, and
    // only when the user asked for it. This is what finally gives the
    // webServerUPnP preference an effect — the old UPnPManager exposed
    // enableWebServerPort() but nothing ever called it. Map the bound port: 0 when
    // the listen failed (e.g. a second instance on the same port)
    if (m_coreSession) {
        m_coreSession->setWebServerPort(m_webServer->port());
        m_coreSession->updatePortMappings();
    }
}

namespace {

/// Matches CoreNotifierBridge's kPushWindowMs: below the GUI's 500 ms poll, so a
/// push still beats the poll to the data, while per-segment progress on a large
/// release collapses into a handful of sends.
constexpr int kUsenetPushWindowMs = 250;

/// Feed reports are not a live meter — a poll is minutes apart — so the only
/// burst worth merging is the start/finish pair of one poll.
constexpr int kFeedPushWindowMs = 250;

} // namespace

void DaemonApp::connectUsenetPushes()
{
    if (!m_usenetSession || !m_ipcServer)
        return;

    auto* coalescer = new Ipc::PushCoalescer(this);
    connect(coalescer, &Ipc::PushCoalescer::ready, this, [this](const IpcMessage& msg) {
        m_ipcServer->broadcast(msg);
    });

    auto pushItem = [this, coalescer](const QString& id) {
        // Keyed on the item, so a 10 000-article release cannot suppress pushes
        // for a second NZB queued beside it. PushCoalescer's subKey is 32 bits and
        // the id is a UUID string, so hash it down.
        const auto subKey = static_cast<quint32>(qHash(id));
        coalescer->post(IpcMsgType::PushUsenetQueueItem, [this, id] {
            IpcMessage msg(IpcMsgType::PushUsenetQueueItem, 0);
            // no row for a list off screen; the empty message still hints the REST events
            if (auto* session = m_usenetSession.get();
                session && session->queue() && m_ipcServer->hasSubscriber(IpcMsgType::PushUsenetQueueItem)) {
                if (const auto* item = session->queue()->findItem(id))
                    msg.append(UsenetBridge::itemToCbor(*item));
            }
            return msg;
        }, kUsenetPushWindowMs, subKey);
    };

    connect(m_usenetSession.get(), &usenet::UsenetSession::itemChanged, this, pushItem);
    connect(m_usenetSession.get(), &usenet::UsenetSession::itemAdded, this, pushItem);

    connect(m_usenetSession.get(), &usenet::UsenetSession::itemRemoved, this,
            [this](const QString& id) {
        // Not coalesced: a removal that arrives after a later change for the same
        // key would be dropped, and the GUI would keep showing a row for an item
        // that no longer exists.
        IpcMessage msg(IpcMsgType::PushUsenetItemRemoved, 0);
        msg.append(id);
        m_ipcServer->broadcast(msg);
    });

    connect(m_usenetSession.get(), &usenet::UsenetSession::itemFinished, this,
            [this](const QString& id, bool success, const QString& message) {
        // Also uncoalesced, and for the reason onServerStateChanged is: this is a
        // transition rather than a latest value. A completion collapsed inside a
        // window is a notification the user asked for and never got.
        IpcMessage msg(IpcMsgType::PushUsenetItemFinished, 0);
        msg.append(id);
        msg.append(success);
        msg.append(message);
        m_ipcServer->broadcast(msg);
    });

    // Uncoalesced for the same reason: a pause and a resume inside one window
    // would otherwise leave a client showing whichever came first.
    connect(m_usenetSession.get(), &usenet::UsenetSession::enginePausedChanged, this,
            [this](bool paused) {
        IpcMessage msg(IpcMsgType::PushUsenetEngineState, 0);
        msg.append(QCborMap{{QStringLiteral("paused"), paused}});
        m_ipcServer->broadcast(msg);
    });
}

void DaemonApp::connectBtPushes()
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!m_btSession || !m_ipcServer)
        return;

    auto* coalescer = new Ipc::PushCoalescer(this);
    connect(coalescer, &Ipc::PushCoalescer::ready, this, [this](const IpcMessage& msg) {
        m_ipcServer->broadcast(msg);
    });

    // A row per second per torrent: coalesced on the id
    connect(m_btSession.get(), &bt::BtSession::torrentChanged, this, [this, coalescer](const QString& id) {
        if (!m_ipcServer->hasSubscriber(IpcMsgType::PushTorrentUpdate))
            return;   // Torrents refetches when it shows
        coalescer->post(IpcMsgType::PushTorrentUpdate, [id] {
            IpcMessage msg(IpcMsgType::PushTorrentUpdate, 0);
            msg.append(BtBridge::rowToCbor(id));
            return msg;
        }, kUsenetPushWindowMs, static_cast<quint32>(qHash(id)));
    });

    // Transitions: uncoalesced (see connectUsenetPushes)
    connect(m_btSession.get(), &bt::BtSession::torrentAdded, this, [this](const QString& id) {
        IpcMessage msg(IpcMsgType::PushTorrentAdded, 0);
        msg.append(BtBridge::rowToCbor(id));
        m_ipcServer->broadcast(msg);
    });
    connect(m_btSession.get(), &bt::BtSession::torrentRemoved, this, [this](const QString& id) {
        IpcMessage msg(IpcMsgType::PushTorrentRemoved, 0);
        msg.append(id);
        m_ipcServer->broadcast(msg);
    });
    connect(m_btSession.get(), &bt::BtSession::torrentFinished, this, [this](const QString& id) {
        IpcMessage msg(IpcMsgType::PushTorrentFinished, 0);
        msg.append(id);
        m_ipcServer->broadcast(msg);
    });
    connect(m_btSession.get(), &bt::BtSession::statusChanged, this, [this] {
        IpcMessage msg(IpcMsgType::PushBtStatus, 0);
        msg.append(BtBridge::statusToCbor());
        m_ipcServer->broadcast(msg);
    });
    // torrent creator (#191): progress and the end, uncoalesced
    BtCreateBridge::setPushSink([this](const IpcMessage& msg) {
        if (m_ipcServer)
            m_ipcServer->broadcast(msg);
    });
#endif
}

void DaemonApp::applyBtConfig()
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!m_btSession)
        return;
    const bt::BtSettings settings = BtBridge::settingsFromPrefs();
    const bool enabled = thePrefs.btEnabled() && !m_enginesHeld;
    if (enabled && !m_btSession->isRunning()) {
        // start() waits for the last session's disk jobs: again once they are done
        if (m_btSession->isClosing())
            QTimer::singleShot(500, this, &DaemonApp::applyBtConfig);
        else
            m_btSession->start(settings);
    } else if (!enabled && m_btSession->isRunning())
        m_btSession->stopInBackground();   // was: stop(), a settings save hung on a dead drive
    else if (enabled)
        m_btSession->applySettings(settings);
    applyI2pRouter(settings);
    if (m_btWatchFolder) {
        m_btWatchFolder->setDirectory(thePrefs.btWatchDir());
        m_btWatchFolder->applyPreferences();
    }
#ifdef EMULE_HAVE_ED3K
    if (m_torrentJoin) {
        m_torrentJoin->setI2pJoins(thePrefs.btI2pEd3kJoin());
        m_torrentJoin->setPrivateJoins(thePrefs.btShareMode() >= int(BtShareMode::All));
    }
#endif
    BtBridge::applyIpFilter(true);
    if (m_btUploadFilter)
        m_btUploadFilter->applyPreferences();
    // btShareMode: narrower drops the shared torrent files now, wider scans them in again
    const auto oldShareMode = m_btShareGuard.shareMode();
    if (m_btShareGuard.setShareMode(static_cast<BtShareMode>(thePrefs.btShareMode())) && theApp.sharedFileList) {
        if (m_btShareGuard.shareMode() > oldShareMode)
            theApp.sharedFileList->reload();
        else
            theApp.sharedFileList->dropNeverShared();
    }
    // port, enable switch or btPortMapping may have changed; diff-based, cheap
    if (m_coreSession)
        m_coreSession->updatePortMappings();
#endif
}

void DaemonApp::guardSavedTorrents()
{
#ifdef EMULE_HAVE_BITTORRENT
    const bt::BtSettings settings = BtBridge::settingsFromPrefs();
    // resume files with info dicts, MBs: was read here, on the core thread
    QThreadPool::globalInstance()->start([self = QPointer<DaemonApp>(this), stateDir = settings.stateDir,
                                          downloadDir = settings.downloadDir] {
        auto saved = std::make_shared<QList<bt::BtSavedTorrent>>(bt::BtSession::savedTorrents(stateDir, downloadDir));
        QCoreApplication* const app = QCoreApplication::instance();
        if (!app)
            return;
        QMetaObject::invokeMethod(app, [self, saved] {
            // started meanwhile: the session's own rows feed the guard
            if (self && !(self->m_btSession && self->m_btSession->isRunning()))
                self->guardTorrents(*saved);
        }, Qt::QueuedConnection);
    });
#endif
}

#ifdef EMULE_HAVE_BITTORRENT
void DaemonApp::guardTorrents(const QList<bt::BtSavedTorrent>& saved)
{
    QStringList released;
    QStringList completed;
    bool blockedMore = false;
    for (const bt::BtSavedTorrent& t : saved) {
        QStringList paths;
        for (const bt::BtFileRow& f : t.files)
            if (!f.pad)
                paths.append(QDir::cleanPath(t.row.savePath + u'/' + f.path));
        if (!paths.isEmpty())
            m_btShareGuard.setFiles(t.row.id, paths);
    }
    for (const bt::BtSavedTorrent& t : saved) {
        const auto change = m_btShareGuard.update(t.row.id, t.row, [&t] { return std::optional(t.files); });
        released += change.released;
        blockedMore = blockedMore || change.blockedMore;
        completed += change.completed;
    }
    if (!theApp.sharedFileList)
        return;
    if (blockedMore)
        theApp.sharedFileList->dropNeverShared();
    if (!released.isEmpty())
        theApp.sharedFileList->rescanTrees(released);
    for (const QString& f : std::as_const(completed))
        if (!m_btShareGuard.blocks(f))
            (void)theApp.sharedFileList->addFileInSharedLocation(f);
}
#endif

void DaemonApp::applyI2pRouter(const bt::BtSettings& settings)
{
#ifdef EMULE_HAVE_BITTORRENT
    // each router state change comes here (stateChanged -> applyBtConfig)
    applyI2pHttpRoute();
    if (!m_i2pRouter)
        return;
    if (!BtBridge::wantsI2pRouter(settings, m_enginesHeld)) {
        m_i2pRouter->stop();
        return;
    }
    I2pRouter::Config c;
    c.dataDir = QDir(thePrefs.configDir()).filePath(QStringLiteral("I2P"));
    c.routerPort = thePrefs.btI2pRouterPort();
    c.share = thePrefs.btI2pShare();
    if (thePrefs.btI2pBrowserProxy()) {
        c.browserProxyAddress = thePrefs.btI2pBrowserProxyAddress();
        c.browserProxyPort = thePrefs.btI2pBrowserProxyPort();
    }
    // status page on the proxy's host
    if (thePrefs.btI2pStatusPage()) {
        c.statusPageAddress = thePrefs.btI2pBrowserProxyAddress();
        c.statusPagePort = thePrefs.btI2pStatusPagePort();
        c.statusPageUser = thePrefs.btI2pStatusPageUser();
        c.statusPagePassword = thePrefs.btI2pStatusPagePassword();
    }
    // the bind selection, as libtorrent's: one address per family
    for (const QString& a : settings.bindAddresses) {
        QString& slot = a.contains(QLatin1Char(':')) ? c.address6 : c.address4;
        if (slot.isEmpty())
            slot = a;
    }
    m_i2pRouter->start(c);
#else
    Q_UNUSED(settings)
#endif
}

void DaemonApp::applyEd3kConfig()
{
#ifdef EMULE_HAVE_ED3K
    if (!m_ed3kSession)
        return;
    applyEd3kDirs();   // hoster downloads: applyHosterConfig() below
    // hiding (hops.md §1): live, no restart; applied at start too
    // forwarding for others: always on while hiding (§1, §5), else the pref
    ed3k::Ed3kHideSettings hide{thePrefs.ed3kHide(), thePrefs.ed3kHops(), thePrefs.ed3kHopShare()};
    // subscription.md §5.3: anonymous share reports only through the report proxy (off: none)
    if (const ProxySettings rp = thePrefs.ed3kReportProxy(); rp.useProxy)
        if (const QNetworkProxy p = toNetworkProxy(rp); p.type() != QNetworkProxy::NoProxy)
            hide.reportProxy = p;
    // hops.md §1: anonymous downloads' HTTP sources only through that proxy
    hide.anonHttp = thePrefs.ed3kAnonHttp();
    hide.forward = thePrefs.ed3kForward();
    hide.fallbackDays = thePrefs.ed3kHideFallbackDays();
    m_ed3kSession->setHideSettings(hide);
    // a server's index node: on is live; off keeps a connection made (no restart)
    m_ed3kSession->setAutoIndexNodes(thePrefs.ed3kAutoIndexNode());
    // room gateway for phones (gateway.md): live both ways
    m_ed3kSession->setRoomGateway(thePrefs.ed3kRoomGateway(), std::uint32_t(thePrefs.ed3kRoomGatewayPuzzleBits()));
    // ed3kEnabled = the feature; connectWanted = autoConnect at start, then the Connect button
    const bool enabled = thePrefs.ed3kEnabled() && Ed3kBridge::connectWanted() && !m_enginesHeld;
    const uint16 port = thePrefs.ed3kUdpPort();
    // dev aid: a named (test) network, private addresses dialable (live rigs on one host)
    const QString network = qEnvironmentVariable("EMULE_ED3K_NETWORK");
    // credit.md §7.1: a named network never uses the public ledger
    Ed3kCreditPrefs credit = thePrefs.ed3kCredit();
    QStringList creditRpc = thePrefs.ed3kCreditRpc();
    if (!network.isEmpty() && credit.isPublicLedger()) {
        credit.chainId = 0;
        credit.contract.clear();
        creditRpc.clear();
    }
    // was: ToDo: the bindAddress pref (interface selection) for the ed3k socket (done: its
    // listen address; a selected interface pins the socket in Ed3kSession::start)
    const std::optional<QHostAddress> bind = BindAddress::listenAddress();
    QStringList unknownExt;
    const std::uint64_t extOff = ed3k::extOffBits(thePrefs.ed3kExtOff(), &unknownExt);
    if (!unknownExt.isEmpty())
        logWarning(QStringLiteral("ed3k: unknown extension(s) in ed3k.extOff ignored: %1").arg(unknownExt.join(QLatin1Char(' '))));
    // a port change takes a restart of the node; the state is saved in between. So do the
    // extensions, LAN discovery and the bind address (read once at start)
    // ed3k on the eD2K UDP port: one socket, eD2K's (§14.1); else its own
    const bool wantShared = port != 0 && port == thePrefs.udpPort();
    // eD2K UDP still on its old port, the move waits for a restart: ed3k stays where it is
    const bool udpMovePending = wantShared && theApp.clientUDP && theApp.clientUDP->isBound()
                                && theApp.clientUDP->connectedPort() != port;
    const bool holdNode = udpMovePending && enabled && m_ed3kSession->isRunning();
    if (holdNode)
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: stays on UDP port %1 until eD2K UDP moves to %2")
                         .arg(m_ed3kSession->udpPort()).arg(port); });
    UdpSocketSet* shared = nullptr;
    if (theApp.clientUDP) {
        if (wantShared && !udpMovePending)
            shared = &theApp.clientUDP->socket();
        theApp.clientUDP->setForeignHandler([session = QPointer<ed3k::Ed3kSession>(m_ed3kSession.get())](
                                                const QNetworkDatagram& d) { return session && session->offerDatagram(d); });
    }
    const auto& running = m_ed3kSession->settings();
    const bool startChanged = m_ed3kSession->isRunning()
                              && (running.extOff != extOff || running.lan != thePrefs.ed3kLan() || running.forceOpen != thePrefs.ed3kForceOpen()
                                  || (bind && running.bindAddress != *bind)
                                  || (!running.sharedSocket && !BindAddress::sameBinding(BindAddress::current(), m_ed3kBind))
                                  || running.sharedSocket.data() != shared);
    if (m_ed3kSession->isRunning() && !holdNode
        && (!enabled || !bind || startChanged || (port != 0 && m_ed3kSession->udpPort() != port)))
        stopEd3kNode();
    const bool waits = enabled && !m_ed3kSession->isRunning() && wantShared && !shared;
    // loaded and still no socket: off
    const bool waited = std::exchange(Ed3kBridge::nodeStarting, waits && theApp.loading);
    if (waits) {
        // the eD2K socket opens once the core is loaded (onCoreLoaded comes back here)
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: waits for the eD2K UDP socket on port %1").arg(port); });
    } else if (enabled && !m_ed3kSession->isRunning()) {
        ed3k::Ed3kSettings settings;
        settings.udpPort = port;
        settings.sharedSocket = shared;
        settings.configDir = thePrefs.configDir();
        settings.creditRpc = creditRpc;
        settings.chaintubeRpc = thePrefs.ed3kChaintubeRpc();
        settings.nick = thePrefs.nick();
        settings.extOff = extOff;
        settings.lan = thePrefs.ed3kLan();
        settings.forceOpen = thePrefs.ed3kForceOpen();
        settings.network = network;
        if (thePrefs.ed3kKadStoreMiB() == 0) {   // first start (or reset to 0): by this machine's RAM
            const auto mem = systemMemory();
            thePrefs.setEd3kKadStoreMiB(ed3k::Ed3kSettings::storeMiBFor(mem ? mem->total : 0));
            thePrefs.saveInBackground();
            logInfo(QStringLiteral("ed3k: Kad record store set to %1 MiB").arg(thePrefs.ed3kKadStoreMiB()));
        }
        settings.storeMiB = static_cast<std::uint32_t>(thePrefs.ed3kKadStoreMiB());
        settings.farEvict = thePrefs.ed3kKadFarEvict();
        settings.linkFilesMax = static_cast<std::uint32_t>(thePrefs.ed3kHoster().maxSharedLinkFiles);
        settings.queueMax = thePrefs.queueSize();   // same limit as the eD2K upload queue
        if (bind) {
            settings.bindAddress = *bind;
            m_ed3kBind = BindAddress::current();
            m_ed3kSession->start(settings);
            // a node started later (Connect) brings the hoster downloads back
            if (m_hosterJoin && m_ed3kSession->isRunning())
                m_hosterJoin->start();
            if (m_hosterProxy && m_ed3kSession->isRunning())
                m_hosterProxy->start();
#ifdef EMULE_HAVE_HOSTER_UPLOAD
            if (m_hosterUpload && m_ed3kSession->isRunning())
                m_hosterUpload->start();
#endif
        } else {
            logWarning(QStringLiteral("ed3k: the bind address %1 does not resolve; the node is not started")
                           .arg(thePrefs.bindAddress()));
        }
    } else if (enabled) {
        // the RPC endpoints take no restart
        m_ed3kSession->setRpcEndpoints(::ed3k::RpcClass::Credit, creditRpc);
        m_ed3kSession->setRpcEndpoints(::ed3k::RpcClass::Chaintube, thePrefs.ed3kChaintubeRpc());
    }
    if (waited != Ed3kBridge::nodeStarting && !m_ed3kSession->isRunning())
        emit m_ed3kSession->statusChanged();   // PushEd3kStatus; a started node told already
    // ed3kSitePort: the website server rebinds (it listens only while the node runs)
    if (m_ed3kSites)
        m_ed3kSites->setPort(thePrefs.ed3kSitePort());
    // ed3kMedia*: the media server rebinds (switch, port, addresses), the rest at once
    if (m_ed3kMedia)
        m_ed3kMedia->setConfig(thePrefs.ed3kMedia());
    // ed3kCredit*, ed3kCreditRpc: no restart; reconfigured when the ledger moved
    if (m_ed3kCredit)
        m_ed3kCredit->setConfig(credit, int(creditRpc.size()));
    // ed3kChain*, ed3kChaintubeRpc: no restart; chainConfigure again when they moved
    if (m_ed3kChain)
        m_ed3kChain->setConfig(thePrefs.ed3kChain(), thePrefs.ed3kChaintubeRpc());
    // ed3kNodeLists, ed3kNodeListAuto, ed3kNodeListMaxAgeDays, ed3kSeedFromEd2k: no restart
    if (m_ed3kBootstrap) {
        m_ed3kBootstrap->setSources(thePrefs.ed3kNodeLists());
        m_ed3kBootstrap->setPolicy(thePrefs.ed3kNodeListAuto(), thePrefs.ed3kNodeListMaxAgeDays());
        m_ed3kBootstrap->setSeedFromEd2k(thePrefs.ed3kSeedFromEd2k());
    }
    // ed3kRoomHistoryStore / ed3kRoomHistoryMax: no restart
    if (m_ed3kRooms) {
        m_ed3kRooms->applyHistoryPrefs();
        m_ed3kRooms->applyInvitePref();   // chatRoomPrivateMessages
    }
    applyEd3kBrowseOptions();
    m_ed3kSession->setPowerShareSlots(thePrefs.powerShareSlotPercent());
    // ed3kShareFiles: on/off while the node runs (starts with it otherwise)
    if (m_ed3kShared) {
        m_ed3kShared->setLowRamPercent(thePrefs.ed3kHashCacheLowRamPercent());
        m_ed3kShared->setHashRamMiB(thePrefs.ed3kHashRamMiB());
        syncEd3kAliasOnly();
        m_ed3kShared->setEnabled(thePrefs.ed3kShareFiles());
    }
    // ed3kJointDownloads: on/off while the node runs
    if (m_ed2kJoin)
        m_ed2kJoin->setEnabled(thePrefs.ed3kJointDownloads());
    if (m_ed3kCandidates) {
        m_ed3kCandidates->setLimits(thePrefs.ed3kCandidateSources(), thePrefs.ed3kCandidateAliasPercent());
        m_ed3kCandidates->setEnabled(thePrefs.ed3kCandidates());
    }
    // ed3kJoinAskFiles: no restart (ed3kJoinPremiumHostersOnly is read by the gate)
    if (m_aliasHelpers)
        m_aliasHelpers->setAskFiles(thePrefs.ed3kJoinAskFiles());
    // ed3kShareUsenetPosts: a change restarts the usenet join (kept lists and records follow)
    if (m_usenetJoin)
        m_usenetJoin->setHoldBack(!thePrefs.ed3kShareUsenetPosts());
    // ed3kAnon*: a change restarts that join (hops.md §1)
    applyJoinKeys();
    // ed3kArchiveContents: off withdraws the published contents records
    if (m_archiveContents)
        m_archiveContents->setPublish(thePrefs.ed3kArchiveContents());
    if (m_archiveFill)
        m_archiveFill->setEnabled(thePrefs.ed3kArchiveContents());
    applyTorrentArchiveContents();
    // ed3kOwnSetsWatch: no restart
    if (m_ed3kOwnSets)
        m_ed3kOwnSets->setWatchFolders(thePrefs.ed3kOwnSetsWatch());
    // ed3kHoster*: no restart
    applyHosterConfig();
    if (m_coreSession)
        m_coreSession->updatePortMappings();
#endif
}

void DaemonApp::applyTorrentArchiveContents()
{
#if defined(EMULE_HAVE_ED3K) && defined(EMULE_HAVE_BITTORRENT)
    if (!m_torrentJoin)
        return;
    // the verify read of a finished torrent's archive sets lists them too (hoster.md §6.1)
    std::function<void(ed3k::ArchiveListing)> publish;
    if (thePrefs.ed3kArchiveContents())
        publish = [ac = QPointer<ed3k::Ed3kArchiveContents>(m_archiveContents.get())](ed3k::ArchiveListing l) {
            if (ac)
                (void)ac->publishListing(l);
        };
    m_torrentJoin->setArchiveContents(std::move(publish), thePrefs.archivePasswords(), thePrefs.usenetExternalUnpacker());
#endif
}

void DaemonApp::applyJoinKeys()
{
#ifdef EMULE_HAVE_ED3K
    if (m_ed2kJoin)
        m_ed2kJoin->setAnonKey(thePrefs.ed3kAnonEd2k());
    if (m_usenetJoin)
        m_usenetJoin->setAnonKey(thePrefs.ed3kAnonUsenet());
    if (m_hosterJoin)
        m_hosterJoin->setAnonKey(thePrefs.ed3kAnonHoster());
#endif
#if defined(EMULE_HAVE_ED3K) && defined(EMULE_HAVE_BITTORRENT)
    if (m_torrentJoin)
        m_torrentJoin->setAnonKey(thePrefs.ed3kAnonTorrent());
#endif
}

void DaemonApp::startEd3kCandidates()
{
#ifdef EMULE_HAVE_ED3K
    if (!m_ed3kSession || !m_ed3kDownloads)
        return;
    // beside the part files, on their volume; not scanned for part files
    const QString dir = QDir(DownloadQueue::defaultTempDir()).filePath(QStringLiteral("ed3k-candidates"));
    m_ed3kCandidates = std::make_unique<ed3k::Ed3kCandidates>(*m_ed3kSession, theApp.downloadQueue, m_ed2kJoin.get(), *m_ed3kDownloads,
                                                              thePrefs.configDir(), dir);
    ed3k::CandidateTorrentFetch torrent;
#ifdef EMULE_HAVE_BITTORRENT
    // the row is gone when the torrent is wanted: what its fetch needs is kept
    torrent = [this](const SearchFile& f) -> std::function<void(std::function<void(QByteArray)>)> {
        if (!m_btSession || !m_btSession->isRunning())
            return {};
        const MetaRow row = metaRowOf(f, QByteArray(reinterpret_cast<const char*>(f.fileHash()), 16));
        const QByteArray magnet = f.meta().magnet.toUtf8();
        if (!magnet.isEmpty() && (f.meta().isMagnetOnly() || !row.target))
            return [magnet](const auto& done) { done(magnet); };
        if (!row.target)
            return {};
        return [row, magnet](std::function<void(QByteArray)> done) {
            MetaSearchService::instance().fetch(*row.target, row.hash16, row.catalogId, 0,
                                                [magnet, done = std::move(done)](Ipc::MetaStatus status, const QString&, const QCborMap&,
                                                                                 const enodemeta::pb::MetaFile& file) {
                                                    done(status == Ipc::MetaStatus::Ok ? file.content() : magnet);
                                                });
        };
    };
#endif
    if (theApp.searchList)
        m_ed3kCandidates->setSearch(ed3k::candidateSearch(*theApp.searchList, torrent));
    m_ed3kCandidates->setOpenFeed([this](const ed3k::CandidateHit& hit, const ed3k::Ed3kCandidates::Query& q,
                                         const QString& dir) -> std::unique_ptr<ed3k::Ed3kCandidateFeed> {
        using Kind = ed3k::CandidateHit::Kind;
        if (hit.kind == Kind::Ed2k && theApp.downloadQueue && thePrefs.networkED2K())
            return std::make_unique<ed3k::Ed2kCandidateFeed>(*theApp.downloadQueue, hit.id, q.size, hit.name, dir);
#ifdef EMULE_HAVE_BITTORRENT
        if (hit.kind == Kind::Torrent && m_btSession && m_btSession->isRunning())
            return std::make_unique<ed3k::BtCandidateFeed>(*m_btSession, hit.fetch, q.size, q.name, dir, -1, hit.magnet);
#endif
        return nullptr;
    });
#ifdef EMULE_HAVE_BITTORRENT
    // #300: torrents as downloads too. Not under the anonymous key (the name search would tie
    // the torrent to this node); its §4.2 set search goes first
    if (m_btSession)
        m_ed3kCandidates->setTorrents(
            m_btSession.get(), [](const bt::BtTorrentRow&) { return !thePrefs.ed3kAnonTorrent(); },
            [this](const QString& id) { return m_torrentJoin && m_torrentJoin->setSearchFirst(id); });
#endif
    m_ed3kCandidates->setLimits(thePrefs.ed3kCandidateSources(), thePrefs.ed3kCandidateAliasPercent());
    m_ed3kCandidates->setEnabled(thePrefs.ed3kCandidates());
    Ed3kBridge::setCandidates(m_ed3kCandidates.get());   // #320: the GUI's rows
#endif
}

void DaemonApp::startEd3kAliasHelpers()
{
#ifdef EMULE_HAVE_ED3K
    if (!m_ed3kSession || !m_ed3kDownloads)
        return;
    // beside the part files, on their volume, like the candidates' folder
    const QString dir = QDir(DownloadQueue::defaultTempDir()).filePath(QStringLiteral("ed3k-helpers"));
    m_aliasHelpers = std::make_unique<ed3k::Ed3kAliasHelpers>(*m_ed3kSession, *m_ed3kDownloads, thePrefs.configDir(), dir);
    using Net = ed3k::Ed3kAliasHelpers::Network;
    // hops.md §1: under the anonymous key only the networks whose own switch says so
    m_aliasHelpers->setAllowed([this](Net net, ::ed3k::KeyKind key) {
        const bool anon = key == ::ed3k::KeyKind::Anon;
        switch (net) {
        case Net::Torrent:
#ifdef EMULE_HAVE_BITTORRENT
            return m_btSession && m_btSession->isRunning() && (!anon || thePrefs.ed3kAnonTorrent());
#else
            return false;
#endif
        case Net::Usenet: {
            const auto servers = thePrefs.usenetServers();
            const bool any = std::ranges::any_of(servers, [](const NewsServer& s) { return s.enabled && s.isValid(); });
            return any && (!anon || thePrefs.ed3kAnonUsenet());
        }
        case Net::Hoster:
            return thePrefs.hosterDownloadsOn() && m_hosterJoin && m_hosterJoin->resolver() && m_hosterJoin->resolver()->available()
                && (!anon || thePrefs.ed3kAnonHoster());
        }
        return false;
    });
    // no second download of a root the network's own join holds (a torrent of the user's …)
    m_aliasHelpers->setRootTaken([this](const ::ed3k::Root& root, Net net) {
        const QString tag = net == Net::Torrent ? QStringLiteral("torrent") : net == Net::Usenet ? QStringLiteral("usenet") : QStringLiteral("hoster");
        const auto jobs = ed3k::Ed3kJoinBase::aliasJobsAt(*m_ed3kSession, root);
        return std::ranges::any_of(jobs, [&tag](const auto& j) { return j.tag == tag; });
    });
    m_aliasHelpers->setHosterGate([this](const QString& link) {
        if (!thePrefs.ed3kJoinPremiumHostersOnly())
            return true;
        // 2: a premium login of its own or a multi-hoster's
        return m_hosterJoin && m_hosterJoin->accountTier(QUrl(link).host().toLower()) >= 2;
    });
    m_aliasHelpers->setOpenFeed([this](const ed3k::Ed3kAliasHelpers::Helper& h, const QString& dir) -> std::unique_ptr<ed3k::Ed3kCandidateFeed> {
        switch (h.network) {
        case Net::Torrent: {
#ifdef EMULE_HAVE_BITTORRENT
            if (!m_btSession || !m_btSession->isRunning())
                return nullptr;
            const QByteArray magnet = !h.torrent.btih.isEmpty()
                ? QByteArray("magnet:?xt=urn:btih:") + h.torrent.btih.toHex()
                : QByteArray("magnet:?xt=urn:btmh:1220") + h.torrent.btmh.toHex();
            return std::make_unique<ed3k::BtCandidateFeed>(*m_btSession, [magnet](const auto& done) { done(magnet); }, h.size,
                                                           h.name, dir, h.member);
#else
            return nullptr;
#endif
        }
        case Net::Usenet: {
            QList<NewsServer> servers = thePrefs.usenetServers();
            auto* queue = m_usenetSession ? m_usenetSession->queue() : nullptr;
            for (NewsServer& s : servers)
                if (queue && queue->isOverQuota(s))
                    s.enabled = false;
            auto feed = std::make_unique<ed3k::UsenetHelperFeed>(std::move(servers), toNetworkProxy(thePrefs.usenetProxySettings()),
                                                                 h.name, h.size, h.post.ids, dir);
            // charged like the queue's own reads
            connect(feed.get(), &ed3k::UsenetHelperFeed::bytesUsed, this, [this](const QString& account, qint64 bytes) {
                if (auto* q = m_usenetSession ? m_usenetSession->queue() : nullptr)
                    q->chargeUsage(account, bytes);
            });
            return feed;
        }
        case Net::Hoster: {
            auto* r = m_hosterJoin ? m_hosterJoin->resolver() : nullptr;
            if (!r)
                return nullptr;
            auto login = [hj = QPointer(m_hosterJoin.get())](const QString& host) { return hj ? hj->loginFor(host) : std::nullopt; };
            // an archive that holds the file (hoster.md §6): its volumes, then unpacked
            if (!h.volumes.empty())
                return std::make_unique<ed3k::PackedHosterFeed>(*r, h.volumes, login, h.size, h.entry, h.password, dir);
            return std::make_unique<ed3k::HosterHelperFeed>(*r, h.links, login, h.size, dir);
        }
        }
        return nullptr;
    });
    // the helpers' resolver tasks are theirs (no puzzles to the user) and count at the hoster
    if (m_hosterJoin) {
        m_hosterJoin->setForeignTasksOf(m_aliasHelpers.get(), [](ed3k::Ed3kResolver::TaskId t) { return ed3k::HosterHelperFeed::ownsTask(t); });
        m_hosterJoin->setForeignOpensOf(m_aliasHelpers.get(), [hj = QPointer(m_hosterJoin.get())](const QString& site) {
            return ed3k::HosterHelperFeed::opens([&](const QString& host) { return hj && hj->hosterSite(host) == site; });
        });
    }
    // a claim beats a guess: the candidates leave the downloads the helpers feed
    if (m_ed3kCandidates)
        m_ed3kCandidates->setRootServed([h = m_aliasHelpers.get()](const ::ed3k::Root& root) { return h->serves(root); });
    connect(m_aliasHelpers.get(), &ed3k::Ed3kAliasHelpers::askFiles, this,
            [this](const ::ed3k::Root& root, const QString& name, const ::ed3k::Root& set, const QString& title,
                   const QStringList& networks, const std::vector<ed3k::Ed3kSetEntry>& files) {
                if (!m_ipcServer)
                    return;
                const auto hex = [](const auto& bytes) {
                    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size())).toHex());
                };
                QCborArray nets;
                for (const QString& n : networks)
                    nets.append(n);
                QCborArray list;
                for (const ed3k::Ed3kSetEntry& f : files) {
                    if (f.isSet || f.isSealed())
                        continue;
                    list.append(QCborMap{{QStringLiteral("path"), f.path},
                                         {QStringLiteral("size"), qint64(f.size)},
                                         {QStringLiteral("root"), hex(f.root.bytes)},
                                         {QStringLiteral("ed2k"), QString::fromLatin1(f.ed2k.toHex())}});
                }
                IpcMessage m(IpcMsgType::PushEd3kJoinFiles, 0);
                m.append(hex(root.bytes));
                m.append(name);
                m.append(hex(set.bytes));
                m.append(title);
                m.append(nets);
                m.append(list);
                m_ipcServer->broadcast(m);
            });
    m_aliasHelpers->setAskFiles(thePrefs.ed3kJoinAskFiles());
    if (m_ed3kSession->isRunning())
        m_aliasHelpers->start();
#endif
}

void DaemonApp::stopEd3kNode()
{
#ifdef EMULE_HAVE_ED3K
    if (!m_ed3kSession || !m_ed3kSession->isRunning())
        return;
    if (m_usenetJoin)
        m_usenetJoin->stop();   // restarted on statusChanged
    if (m_ed2kJoin)
        m_ed2kJoin->stop();   // its clients go back to eD2K
    if (m_ed3kDownloads)
        m_ed3kDownloads->stop();
    if (m_ed3kShared)
        m_ed3kShared->stop();
    if (m_hosterProxy)
        m_hosterProxy->stop();
    if (m_hosterJoin)
        m_hosterJoin->stop();
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    if (m_hosterUpload)
        m_hosterUpload->stop();
#endif
    if (m_proxyBuyer)
        m_proxyBuyer->stopAll();
    if (m_archiveContents)
        m_archiveContents->stop();
    if (m_folderLinks)
        m_folderLinks->stop();
    if (m_folderLookup)
        m_folderLookup->stop();
#ifdef EMULE_HAVE_BITTORRENT
    if (m_torrentJoin)
        m_torrentJoin->stop();
#endif
    m_ed3kSession->stop();
#endif
}

void DaemonApp::applyEd3kDirs()
{
#ifdef EMULE_HAVE_ED3K
    if (m_ed3kDownloads) {
        const QStringList temps = thePrefs.tempDirs();
        m_ed3kDownloads->updateDirs(temps.isEmpty() ? QStringList{thePrefs.incomingDir()} : temps, thePrefs.incomingDir());
    }
    if (m_ed3kSets)
        m_ed3kSets->setIncomingDir(thePrefs.incomingDir());
#endif
}

void DaemonApp::applyHosterConfig()
{
#ifdef EMULE_HAVE_ED3K
    if (!m_hosterJoin)
        return;
    const Ed3kHosterPrefs h = thePrefs.ed3kHoster();
    const QStringList temps = thePrefs.tempDirs();
    m_hosterJoin->setConfig(h, temps, thePrefs.incomingDir());
    if (m_bandwidth)
        m_bandwidth->setHosterDownLimits(h.downRateShare, h.downMaxRate);
    if (m_hosterProxy) {
        Ed3kHosterPrefs p = h;
        if (p.proxyCacheDir.isEmpty())
            p.proxyCacheDir = thePrefs.hosterProxyTempDir();
        m_hosterProxy->setConfig(p, thePrefs.hosterDownloadsOn() && !m_enginesHeld);
    }
    // shareFiles: off drops the shared hoster files now, on scans them in again (#177)
    if (m_hosterLanded.setBlocking(!h.shareFiles) && theApp.sharedFileList) {
        if (h.shareFiles)
            theApp.sharedFileList->reload();
        else
            theApp.sharedFileList->dropNeverShared();
        syncEd3kAliasOnly();
    }
    if (m_linkGrabber)
        m_linkGrabber->setEnabled(h.linkGrabber, h.grabAll);
    if (m_folderLinks)
        m_folderLinks->setConfig(h.publishLinks, h.enabled);
    if (m_folderLookup)
        m_folderLookup->setEnabled(h.enabled && h.findOnEd3k);
    applyHosterUpload();
    // the GUI shows the Link Grabber tab and watches the clipboard by these: tell it now
    if (const int flags = (h.clipboard ? 1 : 0) | (h.linkGrabber ? 2 : 0) | (h.grabAll ? 4 : 0) | (h.findOnEd3k ? 8 : 0); flags != m_hosterUiFlags) {
        const bool first = m_hosterUiFlags < 0;
        m_hosterUiFlags = flags;
        if (!first && m_ipcServer) {
            IpcMessage msg(IpcMsgType::PushEd3kStatus, 0);
            msg.append(Ed3kBridge::statusToCbor());
            m_ipcServer->broadcast(msg);
        }
    }
#ifdef EMULE_HAVE_HOSTER_JD
    if (!m_javaRuntime || !m_jdResolver || !m_ffmpegTool)
        return;
    // nothing is fetched or unpacked unless hoster downloads are on (and so is the ed3k node
    // they run on); off stops a fetch and creates nothing under config/ed3k
    const bool on = thePrefs.hosterDownloadsOn() && !m_enginesHeld;
    // sharedPluginDir (YAML only, relative: to the config folder): plugins, their updates and
    // the Java runtime once for all instances. Read-only (filled by an admin): used as it is,
    // no updates; read-only and empty: per instance
    const QString sharedDir = h.sharedPluginDir.isEmpty()
                                  ? QString()
                                  : QDir::cleanPath(QDir(thePrefs.configDir()).absoluteFilePath(h.sharedPluginDir));
    const QString instanceUpdates = QDir(thePrefs.configDir()).filePath(QStringLiteral("ed3k/resolver/update"));
    const bool sharedWritable = on && !sharedDir.isEmpty() && ed3k::Ed3kJdResolver::dirWritable(sharedDir);
    const bool sharedReadOnly = on && !sharedDir.isEmpty() && !sharedWritable;
    const bool sharedPlugins = !sharedDir.isEmpty()
                               && (!sharedReadOnly || !ed3k::Ed3kJdResolver::sharedVersion(sharedDir).isEmpty());
    if (sharedReadOnly && m_hosterSharedWarned != sharedDir) {
        m_hosterSharedWarned = sharedDir;
        logHosterWarning(sharedPlugins
                             ? QStringLiteral("hoster: %1 is read-only: its resolver plugins are used, not updated").arg(sharedDir)
                             : QStringLiteral("hoster: %1 is read-only and holds no resolver plugins: per instance").arg(sharedDir));
    }
    m_javaRuntime->setAllowed(on);
    m_ffmpegTool->setAllowed(on);
    // once hosters are on: a cheap file lookup, no process started
    if (on && m_ffmpegTool->state() == ed3k::Ed3kFfmpegTool::State::Unknown)
        m_ffmpegTool->locate();
    if (on)
        m_javaRuntime->setSharedDir(sharedDir, sharedWritable);
    if (!on)
        m_javaLookedFor = QStringLiteral("\x01");
    // the runtime is looked for once the user switched hosters on, and again for a new path
    if (const QString key = h.java + u'\n' + sharedDir + (sharedWritable ? u'w' : u'r'); on && m_javaLookedFor != key) {
        m_javaLookedFor = key;
        m_javaRuntime->locate(h.java);
    }
    const QString proxy = appProxyUrl();
    ed3k::JdResolverConfig cfg;
    if (const auto rt = m_javaRuntime->runtime())
        cfg.java = rt->java;
    cfg.dataDir = QDir(thePrefs.configDir()).filePath(QStringLiteral("ed3k/resolver"));
    cfg.ffmpeg = m_ffmpegTool->ffmpeg();
    cfg.ffprobe = m_ffmpegTool->ffprobe();
    if (sharedPlugins)
        cfg.sharedDir = sharedDir;
    cfg.zip = ed3k::Ed3kJdResolver::findBundledZip();
    if (m_resolverUpdater) {
        // shared: one update folder for all; the instance's own goes (its zip copied along)
        if (on) {
            m_resolverUpdater->setDir(sharedWritable ? QDir(sharedDir).filePath(QStringLiteral("update")) : instanceUpdates);
            if (sharedWritable)
                removeDirTree(instanceUpdates);
        }
        // a fetched zip when newer than the bundled one and of our api
        m_resolverUpdater->setBundledZip(cfg.zip);
        cfg.zip = m_resolverUpdater->zipToUse();
        m_resolverUpdater->setSchedule(on && h.autoUpdate && !(sharedReadOnly && sharedPlugins), h.autoUpdateHours);
    }
    if (sharedReadOnly && sharedPlugins)
        cfg.zip.clear();   // nothing can go in: the best version there
    cfg.proxy = proxy;
    // direct: leaves like JD itself, not over the bound interface (a VPN can be 10x slower)
    cfg.bindAddress = thePrefs.ed3kHoster().direct ? QString() : BindAddress::sourceAddress();
    cfg.askPuzzles = h.askPuzzles;
    cfg.genericHttp = h.genericHttp;
    if (h.solversEnabled)
        for (const Ed3kHosterAccount& a : h.solvers)
            if (!a.password.isEmpty())
                cfg.solvers.append({a.host, a.user, a.password});
    cfg.enabled = on;
    m_jdResolver->setConfig(cfg);
#endif
#endif
}

void DaemonApp::applyHosterUpload()
{
#ifdef EMULE_HAVE_HOSTER_UPLOAD
    if (!m_hosterUpload)
        return;
    const Ed3kHosterPrefs h = thePrefs.ed3kHoster();
    const Ed3kHosterUploadPrefs& u = h.upload;
    m_hosterUpload->setConfig(u, h.accounts, thePrefs.tempDirs(), h.recheckHours);
#ifdef EMULE_HAVE_HOSTER_JD
    m_hosterUpload->setResolver(m_jdResolver.get());
#endif
    // same network as every HTTP client here: the app proxy, else a bound interface through the
    // pinned relay (interface-pin), else direct
    QString proxy = appProxyUrl();
    const BindAddress::Resolution bind = hosterBind(u.direct);
    if (proxy.isEmpty() && bind.state == BindAddress::State::Bound) {
        if (!m_uploadRelay)
            m_uploadRelay = std::make_unique<PinnedRelay>();
        const QNetworkProxy p = m_uploadRelay->proxy();
        proxy = QStringLiteral("socks5h://%1:%2@%3:%4")
                    .arg(argStr(QString::fromLatin1(QUrl::toPercentEncoding(p.user()))),
                         argStr(QString::fromLatin1(QUrl::toPercentEncoding(p.password()))), argStr(p.hostName()), argStr(p.port()));
    } else if (bind.state != BindAddress::State::Bound) {
        m_uploadRelay.reset();
    }
    m_hosterUpload->setNetwork(proxy, bind.state == BindAddress::State::Unrestricted ? QString() : BindAddress::sourceAddress(),
                               bind.state == BindAddress::State::Blocked);
    // was: a fixed rate, own limit or rateShare of maxUpload; now the bandwidth coordinator's
    // split (eD2K > BitTorrent > hosters): rateShare is a floor, idle line is borrowed
    // std::uint64_t rate = std::uint64_t(u.maxRate) * 1024;
    // if (rate == 0)
    //     if (const uint32 up = thePrefs.maxUpload(); up > 0 && up != UNLIMITED)
    //         rate = std::uint64_t(up) * 1024 * std::uint64_t(u.rateShare) / 100;
    // m_hosterUpload->setRate(rate);
    if (m_bandwidth)
        m_bandwidth->setHosterLimits(u.rateShare, u.maxRate);
#endif
}

void DaemonApp::applyUsenetServers()
{
    if (!m_usenetSession)
        return;

    m_usenetSession->applyPreferences();

    // usenetShareFiles: off drops the shared Usenet files now, on scans them in again (#177)
    if (m_usenetLanded.setBlocking(!thePrefs.usenetShareFiles()) && theApp.sharedFileList) {
        if (thePrefs.usenetShareFiles())
            theApp.sharedFileList->reload();
        else
            theApp.sharedFileList->dropNeverShared();
        syncEd3kAliasOnly();
    }

    // The enable switch can flip in the same save that changed the servers.
    const bool enabled = thePrefs.usenetEnabled() && !m_enginesHeld;
    if (enabled && !m_usenetSession->isRunning())
        m_usenetSession->start();
    else if (!enabled && m_usenetSession->isRunning())
        m_usenetSession->stop();
}

void DaemonApp::applyIndexerConfig()
{
    if (m_indexerSearches)
        m_indexerSearches->applyPreferences();
    if (m_indexerFeeds)
        m_indexerFeeds->applyPreferences();
}

void DaemonApp::connectIndexerFeedSink()
{
    if (!m_indexerFeeds)
        return;

    // The one place the modules meet. eMule::Indexer must not depend on
    // eMule::Usenet or BitTorrent, so the feed poller hands out an .nzb,
    // .torrent or magnet and this maps the engine's answer back onto its own
    // vocabulary. handleGrabIndexerResult performs the same join, and
    // for the same reason.
    m_indexerFeeds->setNzbSink(
        [](const indexer::FeedAddRequest& request, QString& error) {
            if (request.fileLink) {
                const FileLinkAdd added = addFileLink(QString::fromUtf8(request.payload), request.downloadCategory,
                                                      thePrefs.addNewFilesPaused(), /*automatic*/ true);
                error = added.error;
                switch (added.outcome) {
                case FileLinkAdd::Outcome::Added:       return indexer::FeedAddOutcome::Added;
                case FileLinkAdd::Outcome::AlreadyHave: return indexer::FeedAddOutcome::AlreadyHave;
                case FileLinkAdd::Outcome::Invalid:     return indexer::FeedAddOutcome::Rejected;
                case FileLinkAdd::Outcome::Failed:      break;
                }
                return indexer::FeedAddOutcome::Retry;
            }
            if (request.torrent) {
                // Torznab row: .torrent or magnet to the Torrents tab
                const QCborMap added = request.payload.startsWith("magnet:")
                    ? BtBridge::addMagnetUri(QString::fromUtf8(request.payload), false, request.downloadCategory)
                    : BtBridge::addTorrentData(request.payload, false, {}, request.downloadCategory);
                error = added.value(QStringLiteral("message")).toString();
                // BtAddOutcome values (IPC): 0 added, 1 duplicate, 2 invalid, 3 not running, 4 failed
                switch (added.value(QStringLiteral("outcome")).toInteger(4)) {
                case 0:
                    return indexer::FeedAddOutcome::Added;
                case 1:
                    return indexer::FeedAddOutcome::AlreadyHave;
                case 2:
                    return indexer::FeedAddOutcome::Rejected;
                default:   // engine off or failed: keep the release
                    break;
                }
                return indexer::FeedAddOutcome::Retry;
            }

            if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
                error = QObject::tr("The Usenet engine is not running.");
                // Retry, not Rejected: the release is fine, the daemon is not.
                return indexer::FeedAddOutcome::Retry;
            }

            usenet::UsenetAddOutcome outcome = usenet::UsenetAddOutcome::Failed;
            // a bare RSS link has no account to ask for a replacement
            usenet::UsenetOrigin origin;
            if (!request.indexerName.isEmpty()) {
                origin.indexerName = request.indexerName;
                origin.guid = request.guid;
                origin.title = request.title;
                origin.failureUrl = indexer::IndexerClient::failureUrlFor(request.downloadUrl)
                                        .toString(QUrl::FullyEncoded);
            }
            usenet::theUsenetSession->queue()->addNzb(
                request.payload, request.title, error,
                {.source = usenet::UsenetAddSource::Automatic,
                 .password = request.password,
                 .category = request.downloadCategory,
                 .origin = origin},
                &outcome);
            usenet::theUsenetSession->queue()->stats().noteAdd(usenet::UsenetAddOrigin::Feed,
                                                               outcome);

            switch (outcome) {
            case usenet::UsenetAddOutcome::Added:
                return indexer::FeedAddOutcome::Added;
            case usenet::UsenetAddOutcome::Duplicate:
            case usenet::UsenetAddOutcome::AlreadyDownloaded:
            case usenet::UsenetAddOutcome::EpisodeDuplicate:
                // Terminal. The feed must stop asking — this is not a failure,
                // it is the answer. AlreadyDownloaded joins it deliberately: a
                // person re-downloading something on purpose is a legitimate act
                // and a feed doing it is a mistake, so the feed never gets the
                // question, only the verdict.
                return indexer::FeedAddOutcome::AlreadyHave;
            case usenet::UsenetAddOutcome::Invalid:
                return indexer::FeedAddOutcome::Rejected;
            case usenet::UsenetAddOutcome::Failed:
                break;
            }
            return indexer::FeedAddOutcome::Retry;
        });

    if (m_indexerSearches) {
        connect(m_indexerFeeds.get(), &indexer::IndexerFeedList::itemsAdded,
                m_indexerSearches.get(), &indexer::IndexerSearchList::appendFeedRows);
    }

    if (!m_ipcServer)
        return;

    auto* coalescer = new Ipc::PushCoalescer(this);
    connect(coalescer, &Ipc::PushCoalescer::ready, this, [this](const IpcMessage& msg) {
        m_ipcServer->broadcast(msg);
    });

    connect(m_indexerFeeds.get(), &indexer::IndexerFeedList::feedStatusChanged, this,
            [coalescer](const indexer::IndexerFeedStatus& status) {
        // Keyed on the feed, so a busy feed cannot suppress another's report.
        // A status is a latest value rather than a transition, which is exactly
        // what coalescing is for.
        coalescer->post(IpcMsgType::PushIndexerFeedStatus, [status] {
            IpcMessage msg(IpcMsgType::PushIndexerFeedStatus, 0);
            msg.append(QCborMap{
                {QStringLiteral("name"),        status.name},
                {QStringLiteral("lastPolled"),
                 status.lastPolled.isValid() ? status.lastPolled.toSecsSinceEpoch() : qint64(0)},
                {QStringLiteral("lastError"),   status.lastError},
                {QStringLiteral("lastMatched"), status.lastMatched},
                {QStringLiteral("seenCount"),   status.seenCount},
                {QStringLiteral("itemCount"),   status.itemCount},
                {QStringLiteral("polling"),     status.polling},
            });
            return msg;
        }, kFeedPushWindowMs, static_cast<quint32>(qHash(status.name)));
    });
}

void DaemonApp::connectIndexerPushes()
{
    if (!m_indexerSearches || !m_ipcServer)
        return;

    connect(m_indexerSearches.get(), &indexer::IndexerSearchList::resultsReady, this,
            [this](quint32 searchId, const QList<indexer::IndexerResult>& rows) {
        // Not coalesced. Every push carries a *different* batch of rows — this is
        // an append, not a latest value — so a coalescing window would not merge
        // them, it would throw all but the last away.
        IpcMessage msg(IpcMsgType::PushIndexerResults, 0);
        msg.append(static_cast<qint64>(searchId));
        const indexer::IndexerSearch* search = m_indexerSearches->search(searchId);
        const QString expression = search ? search->query().text : QString();
        QCborArray out;
        for (const auto& row : rows)
            out.append(indexerResultToCbor(row, expression));
        msg.append(out);
        m_ipcServer->broadcast(msg);
    });

    connect(m_indexerSearches.get(), &indexer::IndexerSearchList::searchProgress, this,
            [this](quint32 searchId, int done, int total) {
        IpcMessage msg(IpcMsgType::PushIndexerProgress, 0);
        msg.append(static_cast<qint64>(searchId));
        msg.append(static_cast<qint64>(done));
        msg.append(static_cast<qint64>(total));
        m_ipcServer->broadcast(msg);
    });

    connect(m_indexerSearches.get(), &indexer::IndexerSearchList::searchFinished, this,
            [this](quint32 searchId, const QString& error) {
        IpcMessage msg(IpcMsgType::PushIndexerSearchDone, 0);
        msg.append(static_cast<qint64>(searchId));
        msg.append(error);
        m_ipcServer->broadcast(msg);
    });
}

void DaemonApp::watchTempDirs()
{
    constexpr int kTempDirLookMs = 60'000;
    if (!m_tempDirWatch) {
        m_tempDirWatch = new QTimer(this);
        m_tempDirWatch->setInterval(kTempDirLookMs);
        connect(m_tempDirWatch, &QTimer::timeout, this, &DaemonApp::watchTempDirs);
        m_tempDirWatch->start();
    }
    if (m_tempDirLooking)
        return;
    m_tempDirLooking = true;
    // stat calls of an offline share block: on a worker, the .part.met files of a dir back too
    diskPool().start([self = QPointer<DaemonApp>(this), dirs = thePrefs.tempDirs(), gone = m_tempDirsGone] {
        QSet<QString> nowGone;
        QStringList back;
        for (const QString& d : dirs) {
            if (!QFileInfo(d).isDir())
                nowGone.insert(d);
            else if (gone.contains(d))
                back << d;
        }
        std::vector<PartMetPreload> mets;
        for (const QString& path : DownloadQueue::partMetFiles(back)) {
            if (shuttingDown())
                return;   // nothing taken up any more
            mets.push_back(PartMetPreload::read(path));
        }
        postToMainThread([self, nowGone, back, mets = std::move(mets)] {
            if (!self)
                return;
            self->m_tempDirLooking = false;
            for (const QString& d : nowGone)
                if (!self->m_tempDirsGone.contains(d))
                    logWarning(QStringLiteral("Temp folder not available: %1").arg(d));
            self->m_tempDirsGone = nowGone;
            if (back.isEmpty())
                return;
            const int ed2k = theApp.downloadQueue ? theApp.downloadQueue->takeUpPartMets(mets) : 0;
            logInfo(QStringLiteral("Temp folder available again: %1 — %2 eD2K download(s) taken up")
                        .arg(back.join(QStringLiteral(", "))).arg(ed2k));
#ifdef EMULE_HAVE_ED3K
            if (self->m_ed3kDownloads)
                self->m_ed3kDownloads->rescanTempDirs();
            if (self->m_hosterJoin)
                self->m_hosterJoin->rescanTempDirs();
#endif
        });
    });
}

void DaemonApp::watchDrives()
{
    m_driveWatch = std::make_unique<DriveWatch>([] {
        QStringList dirs = thePrefs.allIncomingDirs() + thePrefs.tempDirs() + thePrefs.sharedDirs();
        if (thePrefs.btEnabled())
            dirs << thePrefs.btDownloadDir();
        if (thePrefs.usenetEnabled())
            dirs << thePrefs.usenetTempDir();
        dirs.removeAll(QString());
        return dirs;
    });
    if (m_notifierBridge) {
        connect(m_driveWatch.get(), &DriveWatch::lost, m_notifierBridge.get(), &CoreNotifierBridge::onDriveLost);
        connect(m_driveWatch.get(), &DriveWatch::back, m_notifierBridge.get(), &CoreNotifierBridge::onDriveBack);
    }
    m_driveWatch->start();
}

void DaemonApp::onCoreLoaded()
{
    logInfo(QStringLiteral("Core loaded — networks starting"));
    startWebServer();
    watchTempDirs();
    watchDrives();
    s_loadStage.clear();
    // Ahead of the replay: the GUI should drop its "loading" notice before the
    // lists it was waiting for arrive
    broadcastCoreLoading(false);
    if (m_ipcServer)
        m_ipcServer->replayDeferred();
#ifdef EMULE_HAVE_ED3K
    // the eD2K UDP socket is open now: an ed3k node sharing it starts
    applyEd3kConfig();
#endif
    startAutoUpdater();
}

bool DaemonApp::autoUpdateEnabled()
{
    return s_instance && s_instance->m_autoUpdateOn && AutoUpdater::selfUpdateBlocker().isEmpty();
}

void DaemonApp::startAutoUpdater()
{
    if (!m_autoUpdateOn || m_autoUpdater)
        return;
    if (const QString why = AutoUpdater::selfUpdateBlocker(); !why.isEmpty()) {
        logWarning(why);
        return;
    }
    m_autoUpdater = std::make_unique<AutoUpdater>(
        QDir(thePrefs.configDir()).filePath(QStringLiteral("update")), m_autoUpdateHours);
    AutoUpdater::Hooks hooks;
    hooks.localGuis = [this] {
        std::vector<AutoUpdater::Gui> out;
        if (m_ipcServer) {
            for (const auto& g : m_ipcServer->localGuis())
                out.push_back({g.pid, g.relaunch});
        }
        return out;
    };
    hooks.announce = [this](const QString& version) {
        if (!m_ipcServer)
            return;
        m_ipcServer->notifyCoreUpdating(version);
    };
    m_autoUpdater->setHooks(std::move(hooks));
    m_autoUpdater->start();
}

void DaemonApp::broadcastCoreLoading(bool loading)
{
    if (!m_ipcServer)
        return;
    IpcMessage msg(IpcMsgType::PushCoreLoading, 0);
    msg.append(loading);
    msg.append(s_loadStage);
    m_ipcServer->broadcast(msg);
}

void DaemonApp::stopWebServer()
{
    if (m_webServer) {
        m_webServer->stop();
        m_webServer.reset();
    }
    if (m_coreSession) {
        m_coreSession->setWebServerPort(0);
        m_coreSession->updatePortMappings();
    }
}

void DaemonApp::onWebServerConfigChanged()
{
    applyArrAndGluetun();
    // Fired after every preference save. A restart ends all web sessions and changes
    // the stream token, so only do it when a setting the server uses has changed.
    if (m_webServer && m_webServer->isRunning()
        && m_webServer->config() == WebServerConfig::fromPreferences(thePrefs)) {
        if (m_coreSession)
            m_coreSession->applyPortMapPreferences();   // enableUPnP / webServerUPnP may have flipped
        return;
    }
    if (m_coreSession)
        m_coreSession->applyPortMapPreferences();
    restartWebServer();
}

void DaemonApp::applyArrAndGluetun()
{
    if (!m_arrBridge)
        return;   // before the core loaded: startWebServer() comes back here
    if (!m_arrWanted)
        m_arrWanted = std::make_unique<ArrWanted>(m_arrBridge.get());
    m_arrWanted->applyPreferences();
    if (!m_gluetun) {
        m_gluetun = std::make_unique<GluetunPortSync>();
        connect(m_gluetun.get(), &GluetunPortSync::forwardedPortChanged, this, &DaemonApp::onGluetunPort);
    }
    m_gluetun->applyPreferences();
}

void DaemonApp::onGluetunPort(quint16 port)
{
    if (!m_apiBackend)
        return;
    // the same path as an Options save, so the sockets move with it
    PrefChanges changes;
    if (thePrefs.gluetunPortTarget() == QLatin1StringView("bt")) {
        if (thePrefs.btListenPort() == port)
            return;
        changes.append({QStringLiteral("btListenPort"), qint64(port)});
    } else {
        if (thePrefs.port() != port)
            changes.append({QStringLiteral("port"), qint64(port)});
        if (thePrefs.udpPort() != 0 && thePrefs.udpPort() != port)   // UDP off stays off
            changes.append({QStringLiteral("udpPort"), qint64(port)});
        if (changes.isEmpty())
            return;
    }
    const ApiBackend::PrefApplyReport report = m_apiBackend->applyPreferences(changes);
    if (report.ports == PortApplyResult::RestartRequired)
        logInfo(QStringLiteral("Gluetun: port %1 stored, used after the next restart").arg(port));
    else if (report.ports == PortApplyResult::BindFailed)
        logWarning(QStringLiteral("Gluetun: port %1 is in use, the old port stays").arg(port));
    else
        logInfo(QStringLiteral("Gluetun: %1 port set to %2")
                    .arg(thePrefs.gluetunPortTarget() == QLatin1StringView("bt") ? QStringLiteral("BitTorrent")
                                                                                : QStringLiteral("eD2K"))
                    .arg(port));
}

void DaemonApp::restartWebServer()
{
    stopWebServer();
    startWebServer();
}

// ---------------------------------------------------------------------------
// Log forwarding to IPC clients
// ---------------------------------------------------------------------------

void DaemonApp::installLogForwarder()
{
    s_instance = this;
    if (s_sessionToken.isEmpty())
        s_sessionToken = QUuid::createUuid().toString(QUuid::WithoutBraces);

    // First touch, so the relay is created here on the main thread -- it forwards
    // from the thread it lives on. Lines logged before the IPC server exists reach
    // nobody and stay buffered for SyncLogs.
    connect(s_logRelay(), &Ipc::LogRelay::ready, this, [this](const std::vector<Ipc::LogEntry>& entries) {
        if (m_ipcServer)
            m_ipcServer->sendLogs(entries);
    });
    s_previousHandler = qInstallMessageHandler(logMessageHandler);
}

void DaemonApp::waitForFileWrites()
{
    using namespace std::chrono_literals;
    auto& writer = BackgroundFileWriter::instance();
    QElapsedTimer waited;
    waited.start();
    bool told = false;
    // most stops: done in no time. Later ones on record, a kill at the deadline then tells
    // which files are missing
    for (auto step = 2000ms; !writer.flushFor(step) || !BlockFileWriter::waitRetired(told ? 1000ms : step); step = 10'000ms) {
        const QStringList left = writer.outstanding() + BlockFileWriter::retiredPaths();
        if (left.isEmpty())
            continue;
        if (!std::exchange(told, true) && m_diskWaitHook)
            m_diskWaitHook(true);   // expected: no stall dumps
        logInfo(QStringLiteral("Still writing %1 file(s) after %2 s: %3%4")
                    .arg(argStr(left.size()), argStr(waited.elapsed() / 1000), argStr(left.mid(0, 3).join(QStringLiteral(", "))),
                         left.size() > 3 ? QStringLiteral(", ...") : QString()));
    }
    if (!told)
        return;
    if (m_diskWaitHook)
        m_diskWaitHook(false);
    logInfo(QStringLiteral("All files written after %1 s").arg(waited.elapsed() / 1000));
}

void DaemonApp::removeLogForwarder()
{
    if (s_instance == this) {
        qInstallMessageHandler(s_previousHandler);
        s_previousHandler = nullptr;
        s_instance = nullptr;
        if (auto* relay = s_logRelay())
            disconnect(relay, nullptr, this, nullptr);
        closeLogFileSink();
    }
}

std::vector<Ipc::LogEntry> DaemonApp::logsSince(int64_t lastLogId, int channels)
{
    auto* relay = s_logRelay();
    return relay ? relay->since(lastLogId, channels) : std::vector<Ipc::LogEntry>{};
}

std::array<int64_t, Ipc::kLogChannelCount> DaemonApp::newestLogIds()
{
    auto* relay = s_logRelay();
    return relay ? relay->newestIds() : std::array<int64_t, Ipc::kLogChannelCount>{};
}

QString DaemonApp::sessionToken()
{
    return s_sessionToken;
}

QString DaemonApp::loadStage()
{
    return s_loadStage;
}

void DaemonApp::logMessageHandler(QtMsgType type, const QMessageLogContext& context,
                                  const QString& msg)
{
    // Always chain to previous handler (console output)
    if (s_previousHandler)
        s_previousHandler(type, context, msg);

    const char* cat = context.category ? context.category : "";
    if (std::strncmp(cat, "emule.", 6) != 0)
        return;

    // Runs on whichever thread logged, so no socket is touched here: the relay
    // buffers the line and broadcasts it from the main thread, which owns them.
    if (auto* relay = s_logRelay())
        relay->append(QString::fromUtf8(cat), type, msg);
}

void DaemonApp::applyLogFilterRules()
{
    // Refresh the emit-site gate for the dedicated server-verbose channel.
    setServerVerboseLogging(thePrefs.serverVerboseLog());
    kad::setKadLogging(thePrefs.kadVerboseLog());

    // Compose category filter rules. Rules are evaluated top-to-bottom, so the
    // per-subsystem overrides below win over the "all off" baseline. Enabling a
    // subsystem's *.debug just lets its qCDebug lines reach the handler; the
    // actual show/hide is still gated by the pref (verbose) or the emit-site
    // bool (kad / server-verbose), so this never leaks one channel into another.
    QStringList rules;
    rules << QLatin1StringView(kQuietMediaLogRule);
    rules << QStringLiteral("emule.*.debug=false");
    if (thePrefs.verbose())
        rules << QStringLiteral("emule.*.debug=true");
    if (thePrefs.kadVerboseLog())
        rules << QStringLiteral("emule.kad.debug=true");
    if (thePrefs.serverVerboseLog())
        rules << QStringLiteral("emule.serverv.debug=true");
    // ed3k's Kad debug lines follow the Kad switch, like eD2K's Kad
    if (thePrefs.kadVerboseLog())
        rules << QStringLiteral("emule.ed3k.kad.debug=true");
    // own switches, whatever verbose says: Torrent / Hoster / ed3k Verbose tabs
    // (exact categories, so emule.ed3k.kad keeps the rule above)
    const auto own = [&rules](const char* cat, bool on) {
        rules << QString::fromLatin1(cat) + (on ? QStringLiteral(".debug=true") : QStringLiteral(".debug=false"));
    };
    own("emule.torrent", thePrefs.btVerboseLog());
    own("emule.hoster", thePrefs.hosterVerboseLog());
    // hoster uploads: few lines, debug and the rest share one tab
    own("emule.hoster.upload", true);
    own("emule.ed3k", thePrefs.ed3kVerboseLog());
    // Usenet's were always on: its rate-share line alone was the biggest pattern (#139)
    own("emule.usenet", thePrefs.usenetVerboseLog());
    own("emule.sharedv", thePrefs.sharedFilesVerboseLog());
    own("emule.uss", thePrefs.ussVerboseLog());

    QLoggingCategory::setFilterRules(rules.join(QLatin1Char('\n')));
}

void DaemonApp::applyLogFileSettings()
{
    applyLogFileSink(AppConfig::configDir(), QStringLiteral("emulecored"),
                     thePrefs.logToDiskCore(), thePrefs.maxLogFileSize());
}

#ifdef EMULE_HAVE_ED3K
void DaemonApp::applyEd3kChatOptions()
{
    if (!m_ed3kFriends)
        return;
    ed3k::Ed3kFriends::ChatOptions o;
    o.friendsOnly = thePrefs.msgOnlyFriends();
    o.rateLimit = thePrefs.enableSpamFilter();
    o.filter = thePrefs.messageFilter().split(QLatin1Char('|'), Qt::SkipEmptyParts);
    m_ed3kFriends->setChatOptions(o);
}

void DaemonApp::applyEd3kBrowseOptions()
{
    if (m_ed3kBrowse)
        m_ed3kBrowse->setOptions({ed3k::Ed3kBrowse::Access(thePrefs.ed3kBrowseAccess()), thePrefs.ed3kBrowseAnon()});
}
#endif

void DaemonApp::releaseEngines()
{
    if (!m_enginesHeld)
        return;
    m_enginesHeld = false;
    logInfo(QStringLiteral("First start wizard done — starting the chosen networks"));
    if (m_usenetSession)
        applyUsenetServers();
    applyBtConfig();
    // the wizard may have set autoConnect
    Ed3kBridge::setConnectWanted(thePrefs.autoConnect());
    // waits for the eD2K UDP socket while the core loads (onCoreLoaded comes back); hosters too
    applyEd3kConfig();
}

void DaemonApp::syncEd3kAliasOnly()
{
#ifdef EMULE_HAVE_ED3K
    if (!m_ed3kShared)
        return;
    // eD2K disabled: nothing new hashed for it; ed2k ALIAS records known before stay out
    m_ed3kShared->setEd2kHashing(!thePrefs.disableEd2k());
    QStringList paths;
    for (const LandedFiles* landed : {&m_usenetLanded, &m_hosterLanded}) {
        if (!landed->blocking())
            continue;   // in eD2K's share: Ed3kShared publishes them as shared files
        for (const QString& p : landed->paths())
            if (!m_ed3kSets || !m_ed3kSets->plainCopies().contains(p))   // hidden-set.md §4.2: never named
                paths << p;
    }
    m_ed3kShared->setAliasOnlyFiles(paths);
#endif
}

SharedFileOrigins::Origins DaemonApp::originsOfPath(const QString& path) const
{
    SharedFileOrigins::Origins origins;
#ifdef EMULE_HAVE_BITTORRENT
    if (!BtFileIndex::instance().torrentsOf(path).isEmpty())
        origins |= SharedFileOrigins::Torrent;
#endif
    if (m_usenetLanded.contains(path))
        origins |= SharedFileOrigins::Usenet;
#ifdef EMULE_HAVE_ED3K
    if (m_hosterLanded.contains(path))
        origins |= SharedFileOrigins::Hoster;
#endif
    return origins;
}

int DaemonApp::takeCategoryOfPath(const QString& path) const
{
    const int landed = LandedCategories::instance().take(path);
#ifdef EMULE_HAVE_BITTORRENT
    if (m_btSession)
        for (const auto& t : BtFileIndex::instance().torrentsOf(path))
            if (const int category = m_btSession->category(t.id); category > 0)
                return category;
#endif
    return landed;
}

void DaemonApp::noteLandedCategory(const QStringList& paths, int category)
{
    if (category <= 0 || paths.isEmpty())
        return;
    LandedCategories::instance().note(paths, category);
    if (!m_sharedOriginsSave.isActive())
        m_sharedOriginsSave.start();
    noteSharedOriginsOf(pathKeysOf(paths));   // known files are shared already
}

void DaemonApp::noteSharedOrigin(KnownFile* file)
{
    // a part file's bytes are eD2K's own
    if (!file || file->isPartFile())
        return;
    if (file->adoptCategory(static_cast<uint32>(takeCategoryOfPath(file->filePath()))) && theApp.knownFileList)
        theApp.knownFileList->markDirty();
    const bool originNew = m_sharedOrigins.note(QByteArray(reinterpret_cast<const char*>(file->fileHash()), 16),
                                                originsOfPath(file->filePath()));
    if ((originNew || LandedCategories::instance().isDirty()) && !m_sharedOriginsSave.isActive())
        m_sharedOriginsSave.start();
}

void DaemonApp::noteSharedOriginsOf(const QSet<QString>& pathKeys)
{
    if (pathKeys.isEmpty() || !theApp.sharedFileList)
        return;
    // told after the list's lock (re-entry)
    std::vector<MD4Key> hashes;
    QSet<QString> dirs;
    for (const QString& key : pathKeys)
        dirs.insert(key.left(std::max<qsizetype>(key.lastIndexOf(u'/'), 0)));
    theApp.sharedFileList->forEachFileIn(dirs, [&](KnownFile* f) {
        if (!pathKeys.contains(SharedFileList::pathKey(f->filePath())))
            return;
        noteSharedOrigin(f);
        hashes.emplace_back(f->fileHash());
    });
    for (const MD4Key& h : hashes)
        theApp.sharedFileList->noteFileChanged(h.data.data());
}

bool DaemonApp::neverShared(const QString& path) const
{
    if (m_usenetLanded.blocks(path))
        return true;
#ifdef EMULE_HAVE_ED3K
    // batch 15 #12 (hidden-set.md §4.2): opened plain copies of sealed set members
    if (m_ed3kSets && m_ed3kSets->plainCopies().contains(path))
        return true;
    if (m_hosterLanded.blocks(path) || m_hosterHeld.blocks(path))
        return true;
#endif
    return false;
}

BindAddress::Resolution DaemonApp::hosterBind(bool direct)
{
    if (direct)
        return {};   // Unrestricted: no pin, no relay
    return BindAddress::current();
}

void DaemonApp::applyI2pHttpRoute()
{
#ifdef EMULE_HAVE_BITTORRENT
    QNetworkProxy p(QNetworkProxy::NoProxy);
    // a router of the user's: its HTTP proxy on the SAM host (Java I2P and i2pd: 4444)
    if (thePrefs.btI2pMode() == Preferences::kBtI2pExternal && !thePrefs.btI2pHost().isEmpty())
        p = QNetworkProxy(QNetworkProxy::HttpProxy, thePrefs.btI2pHost(), thePrefs.btI2pBrowserProxyPort());
    else if (m_i2pRouter)
        p = m_i2pRouter->httpProxy();
    GuardedNetworkAccessManager::setI2pProxy(p);
#endif
}

} // namespace eMule
