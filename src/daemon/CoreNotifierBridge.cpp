/// @file CoreNotifierBridge.cpp
/// @brief Core signal to IPC push event bridge — implementation.

#include "CoreNotifierBridge.h"
#include "ipc/CborSerializers.h"
#include "Ed3kBridge.h"
#include "SharedFileRows.h"
#include "IpcServer.h"

#include "IpcMessage.h"
#include "PushCoalescer.h"
#include "DaemonApp.h"
#include "webserver/WebServer.h"

#include "app/AppContext.h"
#include "app/CoreInfo.h"
#include "net/SmtpClient.h"
#include "prefs/Preferences.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/PartFile.h"
#include "friends/FriendList.h"
#include "geo/IP2Country.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadPrefs.h"
#include "portmap/PortMapper.h"
#include "utils/Log.h"
#include "utils/TimeUtils.h"
#include "files/SharedFileList.h"
#include "search/GlobalSearchScheduler.h"
#include "search/SearchList.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "stats/Statistics.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadQueue.h"
#include "UsenetBridge.h"

#include <QBuffer>

namespace eMule {

using namespace Ipc;

namespace {

/// Cap on the Server Info backlog. A greeting is a handful of lines and a session
/// reconnects to a small number of servers, so this is generous headroom rather
/// than a limit anyone should hit.
constexpr std::size_t kMaxServerMessageBacklog = 200;

/// Minimum spacing between two broadcasts of the same push. Kept below the GUI's
/// 500 ms local poll (IpcClient::LocalPollingMs) so a push still beats the poll to
/// the data, while a per-item signal storm collapses into a handful of sends.
constexpr int kPushWindowMs = 250;
/// Downloads added within this window share one pop-up (a collection adds many)
constexpr int kAddedNamesWindowMs = 1000;
/// Names listed in that pop-up; the rest are only counted
constexpr qsizetype kAddedNamesMax = 10;

/// Shared-file rows go out in batches: this often, at most this many at a time. A
/// scan that adds thousands of files becomes a few pushes a second, each row sent once.
constexpr int kSharedFlushMs = 250;
constexpr int kSharedFlushRows = 500;

/// Function-local static: the backlog outlives individual GUI connections but is
/// per-daemon-process, mirroring how DaemonApp keeps its log ring buffer.
std::deque<CoreNotifierBridge::ServerMessage>& serverMessageBacklog()
{
    static std::deque<CoreNotifierBridge::ServerMessage> backlog;
    return backlog;
}

} // namespace

CoreNotifierBridge::CoreNotifierBridge(IpcServer* ipcServer, QObject* parent)
    : QObject(parent)
    , m_ipcServer(ipcServer)
    , m_pushes(new Ipc::PushCoalescer(this))
{
    connect(m_pushes, &Ipc::PushCoalescer::ready, this, [this](const IpcMessage& msg) {
        m_ipcServer->broadcast(msg);
    });
    connect(m_ipcServer, &IpcServer::clientReady, this, [this] {
        for (const IpcMessage& msg : std::exchange(m_heldEvents, {}))
            m_ipcServer->sendToClients(msg);
        m_sharedHashingSent[0] = -1;   // the new client learns the count at the next tick
    });

    m_sharedFlushTimer.setSingleShot(true);
    m_sharedFlushTimer.setInterval(kSharedFlushMs);
    connect(&m_sharedFlushTimer, &QTimer::timeout, this, &CoreNotifierBridge::flushSharedFiles);

    // The transferred counters and the rate of a file being uploaded change with
    // every block and have no signal; only the handful of files in upload slots do.
    m_sharedRatesTimer.setInterval(1000);
    connect(&m_sharedRatesTimer, &QTimer::timeout, this, [this] {
        if (m_ipcServer->clientCount() == 0)
            return;
        // Hashing count and progress for the Shared Files header; the hash queue has no signal
        if (theApp.sharedFileList) {
            HashProgress progress = theApp.sharedFileList->hashProgress();
            // ed3k's own queue (files eD2K knows already) counts too: one entry for its disks
            if (const auto ed3k = Ed3kBridge::hashingBytes(); ed3k.files > 0) {
                progress.files += static_cast<int>(ed3k.files);
                progress.disks.push_back({&m_hashEta, ed3k.done, ed3k.left});
            }
            m_hashEta.sample(progress, static_cast<qint64>(getTickCount()));
            const std::array<qint64, 5> state{progress.files, progress.percent(), m_hashEta.secondsLeft(),
                                              theApp.sharedFileList->failedHashCount(),
                                              theApp.sharedFileList->pausedHashVolumes()};
            if (state != m_sharedHashingSent) {
                m_sharedHashingSent = state;
                IpcMessage msg(IpcMsgType::PushSharedHashing, 0);
                for (const qint64 value : state)
                    msg.append(value);
                m_ipcServer->broadcast(msg);
            }
        }
        if (!theApp.uploadQueue)
            return;
        theApp.uploadQueue->forEachUploading([this](UpDownClient* c) {
            onSharedFileChanged(QByteArray(reinterpret_cast<const char*>(c->reqUpFileId()), 16));
        });
    });
    m_sharedRatesTimer.start();

    m_addedNamesTimer.setSingleShot(true);
    m_addedNamesTimer.setInterval(kAddedNamesWindowMs);
    connect(&m_addedNamesTimer, &QTimer::timeout, this, &CoreNotifierBridge::flushAddedNames);
}

CoreNotifierBridge::~CoreNotifierBridge() = default;

void CoreNotifierBridge::connectAll()
{
    // DownloadQueue
    if (theApp.downloadQueue) {
        connect(theApp.downloadQueue, &DownloadQueue::fileAdded,
                this, &CoreNotifierBridge::onDownloadAdded);
        connect(theApp.downloadQueue, &DownloadQueue::fileRemoved,
                this, &CoreNotifierBridge::onDownloadRemoved);
        connect(theApp.downloadQueue, &DownloadQueue::fileCompleted,
                this, &CoreNotifierBridge::onDownloadCompleted);

        // Wire source signals for existing PartFiles (downloading tab)
        for (auto* pf : theApp.downloadQueue->files()) {
            watchDiskSpace(pf);
            connect(pf->partNotifier(), &PartFileNotifier::sourceAdded,
                    this, &CoreNotifierBridge::onDownloadSourcesChanged);
            connect(pf->partNotifier(), &PartFileNotifier::sourceRemoved,
                    this, &CoreNotifierBridge::onDownloadSourcesChanged);
        }
        // Wire source signals for newly added PartFiles
        connect(theApp.downloadQueue, &DownloadQueue::fileAdded, this, [this](PartFile* pf) {
            watchDiskSpace(pf);
            connect(pf->partNotifier(), &PartFileNotifier::sourceAdded,
                    this, &CoreNotifierBridge::onDownloadSourcesChanged);
            connect(pf->partNotifier(), &PartFileNotifier::sourceRemoved,
                    this, &CoreNotifierBridge::onDownloadSourcesChanged);
        });
    }

    // ServerConnect
    if (theApp.serverConnect) {
        connect(theApp.serverConnect, &ServerConnect::stateChanged,
                this, &CoreNotifierBridge::onServerStateChanged);
        connect(theApp.serverConnect, &ServerConnect::stateChanged,
                this, &CoreNotifierBridge::onKadStateChanged);
        connect(theApp.serverConnect, &ServerConnect::serverMessageReceived,
                this, &CoreNotifierBridge::onServerMessage);
        connect(theApp.serverConnect, &ServerConnect::connectionLost, this,
                [this](const QString& serverName) {
            raiseNotifierEvent(Ipc::NotifierEvent::ConnectionLost, serverName);
        });
    }

    // Server counts feed the status bar via the coalesced Kad push
    if (theApp.serverList) {
        connect(theApp.serverList, &ServerList::serverUpdated,
                this, [this](Server*) { onKadStateChanged(); });
        connect(theApp.serverList, &ServerList::serverAdded,
                this, [this](Server*) { onKadStateChanged(); });
        connect(theApp.serverList, &ServerList::serverAboutToBeRemoved,
                this, [this](const Server*) { onKadStateChanged(); });
        connect(theApp.serverList, &ServerList::listReloaded,
                this, &CoreNotifierBridge::onKadStateChanged);
    }

    // Statistics
    if (theApp.statistics) {
        connect(theApp.statistics, &Statistics::statsUpdated,
                this, &CoreNotifierBridge::onStatsUpdated);
    }

    // SearchList
    if (theApp.searchList) {
        connect(theApp.searchList, &SearchList::resultAdded,
                this, &CoreNotifierBridge::onSearchResultAdded);
        connect(theApp.searchList, &SearchList::resultUpdated,
                this, &CoreNotifierBridge::onSearchResultAdded);
        connect(theApp.searchList, &SearchList::searchStateChanged,
                this, &CoreNotifierBridge::onSearchStateChanged);
    }

    // Global (UDP) search sweep — one progress event per server queried.
    if (theApp.globalSearch) {
        connect(theApp.globalSearch, &GlobalSearchScheduler::progress,
                this, &CoreNotifierBridge::onGlobalSearchProgress);
    }

    // SharedFileList
    if (theApp.sharedFileList) {
        const auto changed = [this](KnownFile* file) {
            onSharedFileChanged(QByteArray(reinterpret_cast<const char*>(file->fileHash()), 16));
        };
        connect(theApp.sharedFileList, &SharedFileList::fileAdded, this, changed);
        connect(theApp.sharedFileList, &SharedFileList::fileRelocated, this, changed);
        connect(theApp.sharedFileList, &SharedFileList::fileChanged,
                this, &CoreNotifierBridge::onSharedFileChanged);
        connect(theApp.sharedFileList, &SharedFileList::fileRemoved,
                this, &CoreNotifierBridge::onSharedFileRemoved);
    }

    // UploadQueue
    if (theApp.uploadQueue) {
        connect(theApp.uploadQueue, &UploadQueue::uploadStarted,
                this, &CoreNotifierBridge::onUploadChanged);
        connect(theApp.uploadQueue, &UploadQueue::uploadEnded,
                this, &CoreNotifierBridge::onUploadChanged);
        connect(theApp.uploadQueue, &UploadQueue::clientAddedToQueue,
                this, &CoreNotifierBridge::onUploadChanged);
        connect(theApp.uploadQueue, &UploadQueue::clientRemovedFromQueue,
                this, &CoreNotifierBridge::onUploadChanged);

        // Each of these moves a count on the row of the file the client asks for.
        const auto fileOfClient = [this](UpDownClient* c) {
            if (c)
                onSharedFileChanged(QByteArray(reinterpret_cast<const char*>(c->reqUpFileId()), 16));
        };
        connect(theApp.uploadQueue, &UploadQueue::uploadStarted, this, fileOfClient);
        connect(theApp.uploadQueue, &UploadQueue::uploadEnded, this, fileOfClient);
        connect(theApp.uploadQueue, &UploadQueue::clientAddedToQueue, this, fileOfClient);
        connect(theApp.uploadQueue, &UploadQueue::clientRemovedFromQueue, this, fileOfClient);
    }

    // ClientList (Known Clients tab)
    if (theApp.clientList) {
        connect(theApp.clientList, &ClientList::clientAdded,
                this, &CoreNotifierBridge::onKnownClientsChanged);
        connect(theApp.clientList, &ClientList::clientRemoved,
                this, &CoreNotifierBridge::onKnownClientsChanged);

        // Wire chat signals for existing clients
        theApp.clientList->forEachClient([this](UpDownClient* c) {
            connectClientChatSignal(c);
            connectClientSharedFilesSignal(c);
        });
        // Wire chat signals for newly added clients
        connect(theApp.clientList, &ClientList::clientAdded,
                this, &CoreNotifierBridge::connectClientChatSignal);
        connect(theApp.clientList, &ClientList::clientAdded,
                this, &CoreNotifierBridge::connectClientSharedFilesSignal);
    }

    // FriendList
    if (theApp.friendList) {
        connect(theApp.friendList, &FriendList::friendAdded,
                this, &CoreNotifierBridge::onFriendListChanged);
        connect(theApp.friendList, &FriendList::friendRemoved,
                this, [this](const QString&) { onFriendListChanged(); });
        connect(theApp.friendList, &FriendList::friendUpdated,
                this, [this](Friend*) { onFriendListChanged(); });
        connect(theApp.friendList, &FriendList::friendConnectionProgress,
                this, &CoreNotifierBridge::onFriendConnectionProgress);
        connect(theApp.friendList, &FriendList::friendConnectingResult,
                this, &CoreNotifierBridge::onFriendConnectingResult);
    }

    // Kademlia
    if (auto* kad = kad::Kademlia::instance()) {
        connect(kad, &kad::Kademlia::started,  this, &CoreNotifierBridge::onKadStateChanged);
        connect(kad, &kad::Kademlia::stopped,  this, &CoreNotifierBridge::onKadStateChanged);
        connect(kad, &kad::Kademlia::connected, this, &CoreNotifierBridge::onKadStateChanged);
        connect(kad, &kad::Kademlia::disconnected, this, &CoreNotifierBridge::onKadStateChanged);
        connect(kad, &kad::Kademlia::firewallStatusChanged,
                this, [this](bool) { onKadStateChanged(); });
        connect(kad, &kad::Kademlia::searchesChanged,
                this, &CoreNotifierBridge::onKadSearchesChanged);
        connect(kad, &kad::Kademlia::statsUpdated,
                this, [this](uint32_t, uint32_t) { onKadStateChanged(); });
    }

    // Port mapping: DaemonApp wires CoreSession::portMapStatusChanged to
    // onPortMapStatusChanged — mappers come and go with the enableUPnP pref.
}

// ---------------------------------------------------------------------------
// Push event handlers
// ---------------------------------------------------------------------------

void CoreNotifierBridge::onDownloadAdded(PartFile* file)
{
    m_pushes->post(IpcMsgType::PushDownloadAdded,
                   [] { return IpcMessage(IpcMsgType::PushDownloadAdded, 0); },
                   kPushWindowMs);

    // Pop-up with the name (MFC DownloadQueue.cpp:317). Not in the push above: that
    // one is a coalesced state hint and may be dropped for a slow client.
    if (!file || !m_ipcServer || m_ipcServer->clientCount() == 0)
        return;
    ++m_addedCount;
    if (m_addedNames.size() < kAddedNamesMax)
        m_addedNames.append(file->fileName());
    if (!m_addedNamesTimer.isActive())
        m_addedNamesTimer.start();
}

void CoreNotifierBridge::flushAddedNames()
{
    if (m_addedNames.isEmpty())
        return;
    raiseNotifierEvent(Ipc::NotifierEvent::DownloadAdded, m_addedNames.join(u'\n'),
                       QCborValue(m_addedCount));
    m_addedNames.clear();
    m_addedCount = 0;
}

void CoreNotifierBridge::onDownloadRemoved(PartFile* file)
{
    m_pushes->post(IpcMsgType::PushDownloadRemoved,
                   [] { return IpcMessage(IpcMsgType::PushDownloadRemoved, 0); },
                   kPushWindowMs);
    // GetSharedFiles also lists part files not in the shared map yet (some data, no
    // full part): no fileRemoved from SharedFileList for those, so the Shared Files
    // row stayed until the next resync. A file still shared (Clear Completed) stays.
    if (file && file->isPartFile() && MD4Key(file->fileHash()) != m_lastSharedRemoved
        && !(theApp.sharedFileList && theApp.sharedFileList->getFileByID(file->fileHash())))
        onSharedFileRemoved(file);
}

void CoreNotifierBridge::onDownloadCompleted(PartFile* file)
{
    // Broadcast IPC event (reuses PushDownloadUpdate)
    m_pushes->post(IpcMsgType::PushDownloadUpdate,
                   [] { return IpcMessage(IpcMsgType::PushDownloadUpdate, 0); },
                   kPushWindowMs);

    // Pop-up and mail (MFC PartFile.cpp:3021). Deliberately outside the coalescer:
    // a suppressed state push costs the GUI nothing, but a suppressed event would
    // lose a completion the user asked to be told about.
    // Full path too: a local GUI opens the file when the pop-up is clicked
    raiseNotifierEvent(Ipc::NotifierEvent::DownloadFinished,
                       file ? file->fileName() : QStringLiteral("Unknown"),
                       file ? QCborValue(file->filePath()) : QCborValue());
}

void CoreNotifierBridge::watchDiskSpace(PartFile* file)
{
    connect(file->partNotifier(), &PartFileNotifier::outOfDiskSpace, this, [this, file] {
        raiseNotifierEvent(Ipc::NotifierEvent::OutOfDiskSpace, file->fileName());
    });
}

void CoreNotifierBridge::onPortBindFailed(int port)
{
    raiseNotifierEvent(Ipc::NotifierEvent::PortBindFailed, QString::number(port));
}

void CoreNotifierBridge::onEd3kAnonExposed(const QString& name, const QString& networks, int more)
{
    raiseNotifierEvent(Ipc::NotifierEvent::Ed3kAnonExposed, name, QCborArray{networks, more});
}

void CoreNotifierBridge::onEd3kDeclinedAdded(const QString& name)
{
    raiseNotifierEvent(Ipc::NotifierEvent::Ed3kDeclinedAdded, name);
}

void CoreNotifierBridge::onDriveLost(const QString& drive, const QStringList& folders)
{
    raiseNotifierEvent(Ipc::NotifierEvent::DriveLost, drive, QCborArray::fromStringList(folders));
}

void CoreNotifierBridge::onDriveBack(const QString& drive)
{
    m_heldEvents.removeIf([&drive](const IpcMessage& m) {
        return m.fieldInt(0) == static_cast<qint64>(Ipc::NotifierEvent::DriveLost) && m.fieldString(1) == drive;
    });
}

void CoreNotifierBridge::raiseNotifierEvent(Ipc::NotifierEvent kind, const QString& text,
                                            const QCborValue& extra)
{
    IpcMessage msg(IpcMsgType::PushNotifierEvent, 0);
    msg.append(static_cast<qint64>(kind));
    msg.append(text);
    if (!extra.isUndefined() && !extra.isNull())
        msg.append(extra);
    if (m_ipcServer) {
        // A port that did not open is still closed when the GUI arrives, a lost drive
        // still gone; the other events are news of the moment and are not kept.
        if ((kind == Ipc::NotifierEvent::PortBindFailed || kind == Ipc::NotifierEvent::DriveLost)
            && !m_ipcServer->hasReadyClient())
            m_heldEvents.append(msg);
        m_ipcServer->broadcast(msg);
    }

    // The mail follows the same option as the pop-up (MFC emuleDlg.cpp:2103-2140).
    QString subject;
    QString body;
    bool wanted = thePrefs.notifyOnUrgent();
    switch (kind) {
    case Ipc::NotifierEvent::DownloadAdded:
        return;   // pop-up only, no mail (MFC SendNotificationMail)
    case Ipc::NotifierEvent::DownloadFinished:
        wanted = thePrefs.notifyOnDownloadFinished();
        subject = QStringLiteral("eMule: Download finished");
        body = QStringLiteral("Download completed: %1").arg(text);
        break;
    case Ipc::NotifierEvent::ConnectionLost:
        subject = QStringLiteral("eMule: Server connection lost");
        body = QStringLiteral("Warning: the connection to %1 has been lost.")
                   .arg(text.isEmpty() ? QStringLiteral("the server") : text);
        break;
    case Ipc::NotifierEvent::OutOfDiskSpace:
        subject = QStringLiteral("eMule: Out of disk space");
        body = QStringLiteral("You have insufficient disk space to download \"%1\"!").arg(text);
        break;
    case Ipc::NotifierEvent::PortBindFailed:
        subject = QStringLiteral("eMule: Port not available");
        body = QStringLiteral("Fatal Error: Unable to create socket on port %1").arg(text);
        break;
    case Ipc::NotifierEvent::Ed3kAnonExposed:
        return;   // pop-up only: a mail naming a hidden file is no better place for it
    case Ipc::NotifierEvent::Ed3kDeclinedAdded:
        return;   // pop-up only, like Ed3kAnonExposed
    case Ipc::NotifierEvent::DriveLost:
        subject = QStringLiteral("eMule: Drive not available");
        body = QStringLiteral("Drive or network share not available: %1").arg(text);
        break;
    }
    if (wanted && thePrefs.notifyEmailEnabled())
        sendEmailNotification(subject, body);
}

void CoreNotifierBridge::pushNetworkState()
{
    broadcastServerState();
}

void CoreNotifierBridge::onServerStateChanged()
{
    // A lost connection is reported by ServerConnect::connectionLost — this runs for
    // every state change, connecting and manual disconnects included.
    broadcastServerState();
}

// One snapshot to every client; true when connected to a server.
bool CoreNotifierBridge::broadcastServerState()
{
    // Not coalesced, unlike every other state snapshot. It is low-rate, and it is
    // the one push whose *transitions* matter rather than just its latest value —
    // the GUI raises a "Connection Lost" notification from it. Collapsing a
    // connected → lost → connected blip inside a window would drop that silently.
    IpcMessage msg(IpcMsgType::PushServerState, 0);
    QCborMap info;
    // ED2K-only: drives the GUI's eD2K indicator and the "connection lost"
    // notification/email below — theApp.isConnected() is true for Kad too.
    bool connected = theApp.serverConnect && theApp.serverConnect->isConnected();
    info.insert(QStringLiteral("connected"),  connected);
    info.insert(QStringLiteral("connecting"),
                theApp.serverConnect && theApp.serverConnect->isConnecting());
    info.insert(QStringLiteral("firewalled"), theApp.isFirewalled());
    // Per-network eD2K LowID — "firewalled" above is the combined ed2k+kad state and
    // goes false as soon as Kad is open, so it cannot drive the eD2K LowID indicators.
    info.insert(QStringLiteral("lowID"),
                theApp.serverConnect && theApp.serverConnect->isConnected()
                    && theApp.serverConnect->isLowID());
    info.insert(QStringLiteral("clientID"),   static_cast<qint64>(theApp.ed2kClientID()));
    insertBindState(info);
    ops::insertListenPorts(info);
    if (connected && theApp.serverConnect) {
        info.insert(QStringLiteral("publicIP"),
                    static_cast<qint64>(theApp.publicIP()));
        info.insert(QStringLiteral("publicIPv6"), theApp.publicIPv6().toString());
        ops::insertOwnCountries(info);
        info.insert(QStringLiteral("obfuscated"),
                    theApp.serverConnect->isConnectedObfuscated());
        if (const auto* srv = theApp.serverConnect->currentServer()) {
            info.insert(QStringLiteral("serverIP"), static_cast<qint64>(srv->ipAddress().toNetworkUint32()));
            info.insert(QStringLiteral("serverAddr"), srv->ipAddress().toString());
            info.insert(QStringLiteral("serverPort"), static_cast<qint64>(srv->port()));
            info.insert(QStringLiteral("serverId"), static_cast<qint64>(srv->serverId()));
            info.insert(QStringLiteral("serverName"), srv->name());
            info.insert(QStringLiteral("serverUsers"), static_cast<qint64>(srv->users()));
            info.insert(QStringLiteral("serverDescription"), srv->description());
            // "Search Related Files" is offered only on a server that answers it
            info.insert(QStringLiteral("serverRelatedSearch"), srv->supportsRelatedSearch());
            // The address this session dialed: a dual-stack server may be on its IPv6
            info.insert(QStringLiteral("serverAddress"),
                        srv->hasDynIP() ? srv->address()
                                        : theApp.serverConnect->sessionAddress().toString());
            info.insert(QStringLiteral("serverVersion"), srv->version());
            info.insert(QStringLiteral("serverUsers"), static_cast<qint64>(srv->users()));
            info.insert(QStringLiteral("serverFiles"), static_cast<qint64>(srv->files()));
        }
    }
    msg.append(info);
    m_ipcServer->broadcast(msg);
    return connected;
}

void CoreNotifierBridge::onServerMessage(ServerMsgType type, const QString& text)
{
    // Deliberately NOT routed through the log: the reference writes this pane via
    // CemuleDlg::AddServerMessageLine, a channel separate from AddLogText (no
    // per-line timestamp, no disk log, no notifier) — srchybrid/EmuleDlg.cpp:961-972.
    static qint64 nextId = 1;
    const qint64 id = nextId++;

    serverMessageBacklog().push_back({id, type, text});
    while (serverMessageBacklog().size() > kMaxServerMessageBacklog)
        serverMessageBacklog().pop_front();

    IpcMessage msg(IpcMsgType::PushServerMessage, 0);
    msg.append(id);
    msg.append(static_cast<qint64>(type));
    msg.append(text);
    m_ipcServer->broadcast(msg);
}

const std::deque<CoreNotifierBridge::ServerMessage>& CoreNotifierBridge::serverMessageHistory()
{
    return serverMessageBacklog();
}

void CoreNotifierBridge::onStatsUpdated()
{
    // Snapshot push: the payload is built when it is actually sent, so a suppressed
    // event costs nothing and the message that does go out carries the newest
    // figures rather than the ones that happened to open the window.
    m_pushes->post(IpcMsgType::PushStatsUpdate, [] {
        IpcMessage msg(IpcMsgType::PushStatsUpdate, 0);
        QCborMap stats;
        if (theApp.statistics) {
            stats.insert(QStringLiteral("sessionSentBytes"),
                         static_cast<qint64>(theApp.statistics->sessionSentBytes()));
            stats.insert(QStringLiteral("sessionReceivedBytes"),
                         static_cast<qint64>(theApp.statistics->sessionReceivedBytes()));
        }
        // Same key as GetStats. The Transfer window's "Clients on queue: N" label is
        // on screen whichever client list is showing, and this is the only thing it
        // needs — without it the GUI had to refetch the whole waiting list twice a
        // second just to count it, even with both queue lists hidden.
        if (theApp.uploadQueue) {
            stats.insert(QStringLiteral("upWaiting"),
                         static_cast<qint64>(theApp.uploadQueue->waitingUserCount()));
            // only while the line is far from full: the GUI then shows why
            if (theApp.uploadQueue->wellBelowLimit())
                stats.insert(QStringLiteral("upReachable"),
                             static_cast<qint64>(theApp.uploadQueue->reachableWaitingCount()));
        }
        // The Usenet panel says why its rate stops where it does, and the split
        // moves with the other engine's demand, so it rides the once-a-second push.
        UsenetBridge::insertDownloadSplit(stats);
        if (!stats.isEmpty())
            msg.append(stats);
        return msg;
    }, kPushWindowMs);
}

void CoreNotifierBridge::onSearchResultAdded(SearchFile* file)
{
    // Both resultAdded and resultUpdated land here, so every source-count bump on an
    // existing row is another event. Keyed by search so a busy tab cannot suppress
    // a quiet one running beside it.
    const auto searchID = file ? file->searchID() : 0u;
    if (theApp.searchList && theApp.searchList->isInternal(searchID))
        return;   // the core's own size lookup
    m_pushes->post(IpcMsgType::PushSearchResult, [searchID] {
        IpcMessage msg(IpcMsgType::PushSearchResult, 0);
        if (searchID != 0)
            msg.append(static_cast<qint64>(searchID));
        return msg;
    }, kPushWindowMs, searchID);
}

void CoreNotifierBridge::onSearchStateChanged(const SearchStatus& status)
{
    if (theApp.searchList && theApp.searchList->isInternal(status.searchID))
        return;   // the core's own size lookup
    // Keyed by search: when two changes fall into one window the newer is the one
    // sent, and that is the one that still holds.
    m_pushes->post(IpcMsgType::PushSearchState, [status] {
        IpcMessage msg(IpcMsgType::PushSearchState, 0);
        msg.append(static_cast<qint64>(status.searchID));
        msg.append(static_cast<qint64>(status.state));
        msg.append(status.reason);
        msg.append(status.error);
        msg.append(static_cast<qint64>(status.type));
        msg.append(status.keyword);
        msg.append(status.primaryKeyword);
        msg.append(status.hasMore);
        return msg;
    }, kPushWindowMs, status.searchID);
}

void CoreNotifierBridge::onGlobalSearchProgress(uint32 searchID, uint32 asked,
                                                uint32 total, bool running)
{
    if (theApp.searchList && theApp.searchList->isInternal(searchID))
        return;   // a candidate sweep
    // Ticks are 750ms apart so the window is normally a no-op; it only bounds a
    // burst. The coalescer always sends the newest builder when a window closes, so
    // the final running=false is never the one dropped.
    m_pushes->post(IpcMsgType::PushGlobalSearchProgress, [searchID, asked, total, running] {
        IpcMessage msg(IpcMsgType::PushGlobalSearchProgress, 0);
        msg.append(static_cast<qint64>(searchID));
        msg.append(static_cast<qint64>(asked));
        msg.append(static_cast<qint64>(total));
        msg.append(running);
        return msg;
    }, kPushWindowMs, searchID);
}

void CoreNotifierBridge::onSharedFileChanged(const QByteArray& fileHash)
{
    // Nobody to tell: a client that connects later starts from the full list.
    if (fileHash.size() != 16 || !m_ipcServer->hasSubscriber(IpcMsgType::PushSharedFileUpdate))
        return;
    m_dirtySharedFiles.insert(MD4Key(reinterpret_cast<const uint8*>(fileHash.constData())));
    if (!m_sharedFlushTimer.isActive())
        m_sharedFlushTimer.start();
}

void CoreNotifierBridge::onSharedFileRemoved(KnownFile* file)
{
    if (!file)
        return;
    m_dirtySharedFiles.erase(MD4Key(file->fileHash()));
    m_lastSharedRemoved = MD4Key(file->fileHash());
    // Not held back: an update for the same file that is sent later must find the
    // removal already delivered.
    IpcMessage msg(IpcMsgType::PushSharedFileRemoved, 0);
    msg.append(md4str(file->fileHash()));
    m_ipcServer->broadcast(msg);
}

void CoreNotifierBridge::flushSharedFiles()
{
    if (!m_ipcServer->hasSubscriber(IpcMsgType::PushSharedFileUpdate)) {
        m_dirtySharedFiles.clear();   // Shared Files refetches when it shows
        return;
    }

    const SharedFileList::ShareRules rules = theApp.sharedFileList
        ? theApp.sharedFileList->shareRules() : SharedFileList::ShareRules{};
    // one walk of the upload queue for a big batch, one per file for a small one
    const bool bulk = m_dirtySharedFiles.size() > 8;
    const auto loads = bulk ? sharedFileLoads() : std::unordered_map<MD4Key, SharedFileLoad>{};

    QCborArray rows;
    auto it = m_dirtySharedFiles.begin();
    while (it != m_dirtySharedFiles.end() && rows.size() < kSharedFlushRows) {
        const MD4Key key = *it;
        it = m_dirtySharedFiles.erase(it);

        KnownFile* file = theApp.sharedFileList
            ? theApp.sharedFileList->getFileByID(key.data.data()) : nullptr;
        if (!file && theApp.downloadQueue) {
            // listed too: a part file with data that is not shared yet
            PartFile* part = theApp.downloadQueue->fileByID(key.data.data());
            if (part && static_cast<uint64>(part->completedSize()) > 0)
                file = part;
        }
        if (!file)
            continue;   // hashed but not shared, or gone since

        SharedFileLoad load;
        if (bulk) {
            if (const auto loadIt = loads.find(key); loadIt != loads.end())
                load = loadIt->second;
        } else {
            load = sharedFileLoad(key.data.data());
        }
        rows.append(sharedFileRow(file, rules, load));
    }

    if (!rows.isEmpty()) {
        IpcMessage msg(IpcMsgType::PushSharedFileUpdate, 0);
        msg.append(rows);
        m_ipcServer->broadcast(msg);
    }
    if (!m_dirtySharedFiles.empty())
        m_sharedFlushTimer.start();
}

void CoreNotifierBridge::onUploadChanged()
{
    m_pushes->post(IpcMsgType::PushUploadUpdate,
                   [] { return IpcMessage(IpcMsgType::PushUploadUpdate, 0); },
                   kPushWindowMs);
}

void CoreNotifierBridge::onKadStateChanged()
{
    m_pushes->post(IpcMsgType::PushKadUpdate, [] { return buildKadUpdate(); }, kPushWindowMs);
}

void CoreNotifierBridge::onKadSearchesChanged()
{
    m_pushes->post(IpcMsgType::PushKadSearchesChanged,
                   [] { return IpcMessage(IpcMsgType::PushKadSearchesChanged, 0); },
                   kPushWindowMs);
}

void CoreNotifierBridge::onDownloadSourcesChanged()
{
    // Fires per source added or removed, on every PartFile — the busiest push the
    // daemon produces. Reuses PushDownloadUpdate; the GUI already handles it.
    m_pushes->post(IpcMsgType::PushDownloadUpdate,
                   [] { return IpcMessage(IpcMsgType::PushDownloadUpdate, 0); },
                   kPushWindowMs);
}

void CoreNotifierBridge::onKnownClientsChanged()
{
    m_pushes->post(IpcMsgType::PushKnownClientsChanged,
                   [] { return IpcMessage(IpcMsgType::PushKnownClientsChanged, 0); },
                   kPushWindowMs);
}

void CoreNotifierBridge::onFriendListChanged()
{
    m_pushes->post(IpcMsgType::PushFriendListChanged,
                   [] { return IpcMessage(IpcMsgType::PushFriendListChanged, 0); },
                   kPushWindowMs);
}

IpcMessage CoreNotifierBridge::buildKadUpdate()
{
    IpcMessage msg(IpcMsgType::PushKadUpdate, 0);
    auto* kad = kad::Kademlia::instance();
    QCborMap info;
    const bool kadRunning   = kad && kad->isRunning();
    const bool kadConnected = kad && kad->isConnected();
    info.insert(QStringLiteral("running"),    kadRunning);
    info.insert(QStringLiteral("connected"),  kadConnected);
    info.insert(QStringLiteral("firewalled"), kad && kad->isFirewalled());
    info.insert(QStringLiteral("firewalledVerified"), kad && kad->isFirewalledVerified());
    info.insert(QStringLiteral("buddyMissing"), kad && kad->isBuddyMissing());
    info.insert(QStringLiteral("users"),  static_cast<qint64>(kad ? kad->getKademliaUsers() : 0));
    info.insert(QStringLiteral("files"),  static_cast<qint64>(kad ? kad->getKademliaFiles() : 0));
    // Status bar shows eD2K (Kad) counts from this one push (#167)
    ops::insertEd2kCounts(info);
    ops::insertListenPorts(info);
    if (kadConnected && kad) {
        info.insert(QStringLiteral("usersExperimental"),
                    static_cast<qint64>(kad->getKademliaUsers(true)));
        info.insert(QStringLiteral("udpFirewalled"),
                    kad::UDPFirewallTester::isFirewalledUDP(true));
        info.insert(QStringLiteral("udpVerified"),
                    kad::UDPFirewallTester::isVerified());
        auto* prefs = kad->getPrefs();
        if (prefs) {
            info.insert(QStringLiteral("ip"),
                        static_cast<qint64>(prefs->ipAddress()));
            info.insert(QStringLiteral("ipCC"), countryCodeOf(QHostAddress(prefs->ipAddress())));
            info.insert(QStringLiteral("id"),
                        static_cast<qint64>(prefs->ipAddress()));
            info.insert(QStringLiteral("internPort"), prefs->internKadPort());
            info.insert(QStringLiteral("externPort"),
                        prefs->useExternKadPort()
                            ? prefs->externalKadPort() : 0);
        }
    }
    msg.append(info);
    return msg;
}

void CoreNotifierBridge::onChatMessageReceived(const QString& fromUser,
                                                const QString& message)
{
    auto* client = qobject_cast<UpDownClient*>(sender());
    IpcMessage msg(IpcMsgType::PushChatMessage, 0);
    msg.append(client ? md4str(client->userHash()) : QString());
    msg.append(fromUser);
    msg.append(message);
    m_ipcServer->broadcast(msg);
    // and the web UI's Messages page
    if (auto* da = DaemonApp::instance(); da && da->webServer())
        da->webServer()->noteChatMessage(client ? md4str(client->userHash()).toUpper() : QString(),
                                         fromUser, message, /*incoming*/ true);
}

void CoreNotifierBridge::onCaptchaRequestReceived(const QString& fromUser,
                                                  const QImage& captchaImage)
{
    auto* client = qobject_cast<UpDownClient*>(sender());
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    if (!client || !captchaImage.save(&buffer, "PNG"))
        return;

    IpcMessage msg(IpcMsgType::PushChatCaptcha, 0);
    msg.append(md4str(client->userHash()));
    msg.append(fromUser);
    msg.append(QString::fromLatin1(png.toBase64()));
    m_ipcServer->broadcast(msg);
    if (auto* da = DaemonApp::instance(); da && da->webServer())
        da->webServer()->noteChatCaptcha(md4str(client->userHash()).toUpper(), fromUser, png);
}

void CoreNotifierBridge::onCaptchaResultReceived(const QString& fromUser, bool solved)
{
    auto* client = qobject_cast<UpDownClient*>(sender());
    if (!client)
        return;
    IpcMessage msg(IpcMsgType::PushChatCaptchaResult, 0);
    msg.append(md4str(client->userHash()));
    msg.append(solved);
    m_ipcServer->broadcast(msg);
    if (auto* da = DaemonApp::instance(); da && da->webServer())
        da->webServer()->noteChatCaptchaResult(md4str(client->userHash()).toUpper(), fromUser, solved);
}

// These are transitions, not a latest value, so they go out uncoalesced — a swallowed
// "*** Connecting" leaves the chat window with a gap in the story.
void CoreNotifierBridge::onFriendConnectionProgress(Friend* f, ChatConnectProgress step)
{
    if (!f)
        return;
    IpcMessage msg(IpcMsgType::PushChatState, 0);
    msg.append(f->hasUserhash() ? md4str(f->userHash().data()) : QString());
    msg.append(static_cast<qint64>(step));
    // key of a friend added by IP; with the hash: moves its chat to the hash
    msg.append(f->lastUsedAddress().toString());
    msg.append(static_cast<qint64>(f->lastUsedPort()));
    m_ipcServer->broadcast(msg);
}

void CoreNotifierBridge::onFriendConnectingResult(Friend* f, bool success)
{
    onFriendConnectionProgress(f, success ? ChatConnectProgress::Connected
                                          : ChatConnectProgress::Failed);
}

void CoreNotifierBridge::connectClientChatSignal(UpDownClient* client)
{
    connect(client, &UpDownClient::chatMessageReceived,
            this, &CoreNotifierBridge::onChatMessageReceived);
    connect(client, &UpDownClient::captchaRequestReceived,
            this, &CoreNotifierBridge::onCaptchaRequestReceived);
    connect(client, &UpDownClient::captchaResultReceived,
            this, &CoreNotifierBridge::onCaptchaResultReceived);
}

void CoreNotifierBridge::connectClientSharedFilesSignal(UpDownClient* client)
{
    connect(client, &UpDownClient::sharedFileListReceived,
            this, &CoreNotifierBridge::onClientSharedFilesReceived);
    connect(client, &UpDownClient::previewAnswerReceived,
            this, &CoreNotifierBridge::onPreviewAnswerReceived);
}

void CoreNotifierBridge::onPreviewAnswerReceived(const std::array<uint8, 16>& fileHash,
                                                 const std::vector<QImage>& images)
{
    auto* client = qobject_cast<UpDownClient*>(sender());
    QCborArray frames;
    for (const QImage& image : images) {
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        if (image.save(&buffer, "PNG"))
            frames.append(QCborValue(png));
    }
    if (frames.isEmpty())
        logStatusWarning(QStringLiteral("No preview from %1")
                             .arg(client ? client->userName() : QString()));

    IpcMessage msg(IpcMsgType::PushSearchPreview, 0);
    msg.append(md4str(fileHash.data()));
    msg.append(client ? client->userName() : QString());
    msg.append(frames);
    m_ipcServer->broadcast(msg);
}

void CoreNotifierBridge::onClientSharedFilesReceived(const QByteArray& userHash,
                                                      const QString& userName,
                                                      uint32 searchID, bool first)
{
    IpcMessage msg(IpcMsgType::PushClientSharedFiles, 0);
    msg.append(md4str(reinterpret_cast<const uint8*>(userHash.constData())));
    msg.append(userName);
    msg.append(static_cast<qint64>(searchID));
    msg.append(first);
    m_ipcServer->broadcast(msg);
}

void CoreNotifierBridge::onPortMapStatusChanged(eMule::PortMapStatus status)
{
    // Push it, rather than only logging as the old UPnP handler did: the GUI
    // needs the state to show real forwarding status instead of the wizard's
    // 30-second guess.
    if (m_ipcServer == nullptr)
        return;

    m_pushes->post(IpcMsgType::PushPortMapStatus, [status] {
        IpcMessage msg(IpcMsgType::PushPortMapStatus, 0);
        QCborMap info;
        info.insert(QStringLiteral("status"), static_cast<int>(status));
        info.insert(QStringLiteral("statusText"), eMule::portMapStatusName(status));
        if (theApp.portMapper != nullptr) {
            info.insert(QStringLiteral("method"), static_cast<int>(theApp.portMapper->activeMethod()));
            info.insert(QStringLiteral("methodText"),
                        eMule::portMapMethodName(theApp.portMapper->activeMethod()));
            info.insert(QStringLiteral("externalAddress"),
                        theApp.portMapper->externalAddress().toString());
        }
        msg.append(info);
        return msg;
    }, kPushWindowMs);
}

void CoreNotifierBridge::sendEmailNotification(const QString& subject, const QString& body)
{
    if (!thePrefs.notifyEmailEnabled())
        return;

    if (!m_smtp)
        m_smtp = new SmtpClient(this);

    m_smtp->sendMail(
        thePrefs.notifyEmailSmtpServer(),
        thePrefs.notifyEmailSmtpPort(),
        static_cast<SmtpSecurity>(thePrefs.notifyEmailSmtpSecurity()),
        static_cast<SmtpAuth>(thePrefs.notifyEmailSmtpAuth()),
        thePrefs.notifyEmailSmtpUser(),
        thePrefs.notifyEmailSmtpPassword(),
        thePrefs.notifyEmailSender(),
        thePrefs.notifyEmailRecipient(),
        subject,
        body);
}

} // namespace eMule
