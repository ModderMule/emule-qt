#include "pch.h"
/// @file ServerConnect.cpp
/// @brief ED2K server connection state machine — replaces MFC CServerConnect.

#include "server/ServerConnect.h"
#include "net/BindAddress.h"
#include "server/ServerList.h"
#include "server/Server.h"
#include "app/AppContext.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "prefs/Preferences.h"
#include "net/LocalIPv6.h"
#include "net/ServerSocket.h"
#include "net/UDPSocket.h"
#include "net/natt/NatRendezvous.h"
#include "net/Packet.h"
#include "protocol/Tag.h"
#include "stats/Statistics.h"
#include "transfer/DownloadQueue.h"
#include "portmap/PortMapper.h"
#include "utils/Log.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"
#include "utils/StringUtils.h"
#include "files/SharedFileList.h"

#include <QDateTime>
#include <QHostAddress>
#include <QNetworkInterface>
#include <QTime>

#include <algorithm>
#include <utility>




namespace eMule {

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

ServerConnect::ServerConnect(ServerList& serverList, QObject* parent)
    : QObject(parent)
    , m_serverList(serverList)
{
    m_elapsedTimer.start();

    m_retryTimer.setSingleShot(true);
    connect(&m_retryTimer, &QTimer::timeout, this, &ServerConnect::onRetryTimer);

    m_handoverTimer.setSingleShot(true);
    connect(&m_handoverTimer, &QTimer::timeout, this, [this] {
        if (m_handoverSocket)
            failHandover(m_handoverSocket, QStringLiteral("timed out"));
    });

    // eNode-go throttles or drops a recheck silently: give up waiting for its answer
    m_recheckAnswerTimer.setSingleShot(true);
    connect(&m_recheckAnswerTimer, &QTimer::timeout, this, [this] {
        logInfo(QStringLiteral("HighID recheck: no answer from the server"));
        finishRecheck(!isLowID());
    });
}

ServerConnect::~ServerConnect()
{
    stopConnectionTry();

    destroySocket(m_connectedSocket);
    m_connectedSocket = nullptr;

    // UDPSocket is not owned by us — just clear the pointer
    m_udpSocket = nullptr;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

void ServerConnect::setConfig(const ServerConnectConfig& config)
{
    m_config = config;
    m_maxSimCons = m_config.safeServerConnect ? 1 : 2;
}

// ---------------------------------------------------------------------------
// UDP socket
// ---------------------------------------------------------------------------

void ServerConnect::setUDPSocket(UDPSocket* socket)
{
    m_udpSocket = socket;
}

// ---------------------------------------------------------------------------
// TryAnotherConnectionRequest
// ---------------------------------------------------------------------------

void ServerConnect::tryAnotherConnectionRequest()
{
    if (static_cast<int>(m_connectionAttempts.size()) < m_maxSimCons) {
        // Skip a candidate that is already being dialled. nextServer() ends the pass
        // with nullptr; maxTries only bounds the loop.
        Server* next = nullptr;
        const size_t maxTries = m_serverList.serverCount();
        for (size_t attempt = 0; attempt < maxTries; ++attempt) {
            Server* candidate = m_serverList.nextServer(m_tryObfuscated);
            if (!candidate)
                break;
            // refused our login lately (banned, full): asking again every pass only
            // gets the same answer (and keeps a ban alive)
            if (candidate->autoConnectHoldUntil() > getTickCount())
                continue;

            bool alreadyConnecting = false;
            for (const auto& [ts, sock] : m_connectionAttempts) {
                const Server* cs = sock ? sock->currentServer() : nullptr;
                if (cs && cs->serverId() == candidate->serverId()) {
                    alreadyConnecting = true;
                    break;
                }
            }
            if (!alreadyConnecting) {
                next = candidate;
                break;
            }
        }

        if (!next) {
            if (m_connectionAttempts.empty()) {
                if (m_tryObfuscated && !m_config.cryptLayerRequired) {
                    // Retry all servers on the non-obfuscated port
                    m_tryObfuscated = false;
                    connectToAnyServer(0, true, true, true);
                } else if (!m_retryTimer.isActive()) {
                    // A short list would be hammered without the pause (MFC ServerConnect.cpp:55-59).
                    // Not MFC: every server on hold (refused our login) → wait for the first
                    // hold to end, not 30 s
                    const uint64 now = getTickCount();
                    uint64 firstHoldEnd = 0;
                    bool allHeld = m_serverList.serverCount() > 0;
                    for (size_t i = 0; i < m_serverList.serverCount() && allHeld; ++i) {
                        const Server* srv = m_serverList.serverAt(i);
                        if (srv->isDisabled())
                            continue;
                        if (srv->autoConnectHoldUntil() <= now)
                            allHeld = false;
                        else if (firstHoldEnd == 0 || srv->autoConnectHoldUntil() < firstHoldEnd)
                            firstHoldEnd = srv->autoConnectHoldUntil();
                    }
                    allHeld = allHeld && firstHoldEnd != 0;   // not all just disabled
                    const int retrySec = allHeld
                        ? std::max(kRetryConnectTimeSec, static_cast<int>((firstHoldEnd - now + 999) / 1000))
                        : kRetryConnectTimeSec;
                    logInfo(allHeld ? QStringLiteral("Every listed server refused our login lately.")
                                    : QStringLiteral("Failed to connect to all servers listed."));
                    logInfo(QStringLiteral("Automatic connection to server will retry in %1 seconds").arg(retrySec));
                    m_startAutoConnectPos = 0;
                    m_retryTimer.start(retrySec * 1000);
                }
            }
        } else {
            // Only auto-connect to static servers if configured
            if (!m_config.autoConnectStaticOnly || next->isStaticMember()) {
                logServerVerbose([&]() -> QString { return QStringLiteral("tryAnotherConnectionRequest: next candidate %1 (%2) obfuscated=%3 (slot %4/%5)")
                                     .arg(argStr(next->name()), argStr(next->addressWithPort()),
                                          argStr(m_tryObfuscated),
                                          argStr(m_connectionAttempts.size() + 1), argStr(m_maxSimCons)); });
                connectToServer(next, true, !m_tryObfuscated);
            } else {
                logServerVerbose([&]() -> QString { return QStringLiteral("tryAnotherConnectionRequest: skipping non-static %1 (static-only auto-connect)")
                                     .arg(next->name()); });
            }
        }
    }
    // NB: the "connection slots full" path is intentionally not logged — it is
    // polled ~once/second from checkForTimeout() while a connect is in flight and
    // would flood the verbose log with identical lines.
}

// ---------------------------------------------------------------------------
// ConnectToAnyServer
// ---------------------------------------------------------------------------

void ServerConnect::connectToAnyServer(size_t startAt, bool prioSort,
                                       bool isAuto, bool noCrypt)
{
    logServerVerbose([&]() -> QString { return QStringLiteral("connectToAnyServer: %1 servers in list, startAt=%2 prioSort=%3 isAuto=%4 noCrypt=%5")
                         .arg(argStr(m_serverList.serverCount()), argStr(startAt), argStr(prioSort), argStr(isAuto), argStr(noCrypt)); });
    if (thePrefs.disableEd2k()) {
        logInfo(QStringLiteral("Not connecting: eD2K is disabled"));
        return;
    }
    if (!BindAddress::outboundAllowed()) {
        logWarning(QStringLiteral("Not connecting: %1").arg(BindAddress::current().reason));
        return;
    }
    stopConnectionTry();
    disconnect();
    m_connecting = true;
    m_singleConnecting = false;
    m_preferredRetriedId = 0;   // one preferred-server redial per pass
    emit stateChanged();

    m_tryObfuscated = m_config.cryptLayerPreferred && !noCrypt;

    // If only connecting to static servers, verify at least one exists
    if (m_config.autoConnectStaticOnly && isAuto) {
        bool anyStatic = false;
        const size_t count = m_serverList.serverCount();
        for (size_t i = 0; i < count; ++i) {
            if (m_serverList.serverAt(i)->isStaticMember()) {
                anyStatic = true;
                break;
            }
        }
        if (!anyStatic) {
            m_connecting = false;
            emit stateChanged();
            logError(QStringLiteral("No valid servers found (static-only mode)."));
            return;
        }
    }

    m_serverList.setServerPosition(startAt);
    // #24: the persistent m_servers order already reflects the user's manual
    // arrangement (applied via the SetServerOrder IPC → ServerList::applyUserOrder
    // when useUserSortedServerList is enabled in the GUI). sortByPreference() below
    // is a *stable* sort, so that arrangement is preserved within each priority
    // tier — the daemon/GUI-split equivalent of MFC's "GetUserSortedServers() then
    // Sort()". No separate re-fetch step is needed here.
    if (m_config.useServerPriorities && prioSort)
        m_serverList.sortByPreference();

    if (m_serverList.serverCount() == 0) {
        m_connecting = false;
        emit stateChanged();
        logError(QStringLiteral("No valid servers found."));
    } else {
        tryAnotherConnectionRequest();
    }
}

// ---------------------------------------------------------------------------
// ConnectToServer
// ---------------------------------------------------------------------------

void ServerConnect::connectToServer(Server* server, bool multiconnect, bool noCrypt,
                                    const Address& dialAddress, std::vector<Address> nextAddresses)
{
    if (!server)
        return;
    if (thePrefs.disableEd2k()) {
        logInfo(QStringLiteral("Not connecting: eD2K is disabled"));
        return;
    }
    if (!BindAddress::outboundAllowed()) {
        logWarning(QStringLiteral("Not connecting: %1").arg(BindAddress::current().reason));
        return;
    }

    if (!multiconnect) {
        stopConnectionTry();
        disconnect();
    }

    // An obfuscation-capable server gets the encrypted attempt (and its fallback) every
    // cycle. One without is dialled on its plain port either way: mark it, so the
    // obfuscated pass skips it from now on and the plain pass dials it once.
    // MFC srchybrid/ServerSocket.cpp:642.
    if (!noCrypt)
        server->setTriedCrypt(!server->supportsObfuscationTCP());

    m_connecting = true;
    m_singleConnecting = !multiconnect;
    emit stateChanged();

    // Always IPv4 first, even after an earlier LowID handover to IPv6: only an IPv4
    // session lets the server re-test the port, so a port opened since then turns
    // into a HighID. A LowID again just repeats the handover without going offline.
    auto* socket = createServerSocket(m_singleConnecting);

    logServerVerbose([&]() -> QString { return QStringLiteral("connectToServer: %1 (%2) multiconnect=%3 noCrypt=%4 openSockets=%5")
                         .arg(argStr(server->name()), argStr(server->addressWithPort()),
                              argStr(multiconnect), argStr(noCrypt), argStr(m_openSockets.size())); });

    // Registered before the dial: a connect that fails inside connectTo() (an
    // unusable bind address does) is torn down on the spot, and an entry added
    // afterwards would hand checkForTimeout() a deleted socket.
    qint64 timestamp = m_elapsedTimer.elapsed();
    while (m_connectionAttempts.contains(timestamp))
        ++timestamp;    // several dials can share a millisecond
    m_connectionAttempts[timestamp] = socket;

    socket->initProxySupport(thePrefs.proxySettings());
    socket->connectTo(*server, noCrypt, dialAddress, false, std::move(nextAddresses));
}

bool ServerConnect::isConnectedOrConnectingTo(const Server* server) const
{
    if (!server)
        return false;
    if (m_connected) {
        const Server* current = currentServer();
        return current && current->serverId() == server->serverId();
    }
    // Auto-connect dials several servers at once: picking one of them still switches
    // to a single connect, so only a single connect counts here.
    if (!m_connecting || !m_singleConnecting)
        return false;
    return std::ranges::any_of(m_openSockets, [this, server](const ServerSocket* sock) {
        return listEntryFor(sock->currentServer()) == server;
    });
}

// ---------------------------------------------------------------------------
// StopConnectionTry
// ---------------------------------------------------------------------------

void ServerConnect::stopConnectionTry()
{
    if (!m_connectionAttempts.empty() || !m_openSockets.empty())
        logServerVerbose([&]() -> QString { return QStringLiteral("stopConnectionTry: %1 pending attempt(s), %2 open socket(s)")
                             .arg(m_connectionAttempts.size()).arg(m_openSockets.size()); });

    m_connectionAttempts.clear();
    m_connecting = false;
    m_singleConnecting = false;

    if (m_retryTimer.isActive())
        m_retryTimer.stop();

    // Close all sockets except the connected one and those already being deleted
    auto socketsCopy = m_openSockets; // copy — destroySocket modifies m_openSockets
    for (auto* sock : socketsCopy) {
        if (sock != m_connectedSocket)
            destroySocket(sock);
    }

    emit stateChanged();
}

// ---------------------------------------------------------------------------
// Connection state change handler
// ---------------------------------------------------------------------------

void ServerConnect::onConnectionStateChanged(ServerSocket* socket, ServerConnState newState)
{
    if (newState == ServerConnState::WaitForLogin ||
        newState == ServerConnState::Connected) {
        connectionEstablished(socket);
    }
}

void ServerConnect::onConnectionFailed(ServerSocket* socket, ServerConnState /*reason*/)
{
    connectionFailed(socket);
}

// ---------------------------------------------------------------------------
// ConnectionEstablished
// ---------------------------------------------------------------------------

void ServerConnect::connectionEstablished(ServerSocket* sender)
{
    if (sender == m_handoverSocket) {
        if (sender->connectionState() == ServerConnState::WaitForLogin) {
            // Logs in beside the live session (or after it, closeFirst)
            initLocalIP();
            logInfo(QStringLiteral("%1: connected to %2 (%3), sending login request")
                        .arg(handoverName(),
                             sender->currentServer() ? sender->currentServer()->name() : QString(),
                             ipstr(sender->sessionAddress())));
            m_handoverLoginSent = true;
            sendLoginPacket(sender);
        } else if (sender->connectionState() == ServerConnState::Connected) {
            finishHandover(sender);
        }
        return;
    }

    if (!m_connecting) {
        // Already connected to another server
        destroySocket(sender);
        return;
    }

    initLocalIP();

    if (sender->connectionState() == ServerConnState::WaitForLogin) {
        // TCP connected, send login request
        const Server* cserver = sender->currentServer();
        if (cserver) {
            // not "Connected to" yet: that line comes with the login answer (MFC wording)
            logInfo(QStringLiteral("Reached %1 (%2), sending login request%3")
                       .arg(argStr(cserver->name()), argStr(sender->dialEndpoint().toString()),
                            argStr(sender->isObfuscating() ? QStringLiteral(" (obfuscated)") : QString())));

        }

        sendLoginPacket(sender);

    } else if (sender->connectionState() == ServerConnState::Connected) {
        // Login successful — we are now connected
        m_connected = true;
        m_connectedSocket = sender;

        // MFC counts the server clock from here, not from the TCP connect
        // (srchybrid/ServerConnect.cpp:212). A smart-LowID bounce never reaches
        // this branch, so it is not counted as a connection.
        if (auto* stats = theApp.statistics)
            stats->serverConnected();

        const Server* cserver = sender->currentServer();
        if (cserver) {
            logInfo(QStringLiteral("Connected to %1 (%2)")
                       .arg(cserver->name(), sender->dialEndpoint().toString()));
        }

        // Stop other connection attempts now that we're connected
        stopConnectionTry();

        // Request server list from connected server if configured
        if (m_config.addServersFromServer) {
            auto pkt = std::make_unique<Packet>(OP_GETSERVERLIST, 0);
            sendPacket(std::move(pkt));
        }

        // aMule way too: the address may have moved since the login packet (or arrived
        // only now); a server taking OP_IPV6_UPDATE gets it right after OP_IDCHANGE
        syncServerIPv6();

        // Update obfuscation info on the server list entry
        if (cserver) {
            Server* listServer = listEntryFor(cserver);
            // The login was accepted: that, not the TCP connect, clears the count.
            if (listServer) {
                listServer->resetFailedCount();
                m_serverList.notifyServerUpdated(listServer);
            }
            if (listServer && cserver->supportsObfuscationTCP()) {
                listServer->setTCPFlags(cserver->tcpFlags() | SrvTcpFlag::TcpObfuscation);
                listServer->setObfuscationPortTCP(cserver->obfuscationPortTCP());
                if (!listServer->supportsObfuscationUDP())
                    listServer->setObfuscationPortUDP(cserver->obfuscationPortUDP());
            }
        }

        if (const Server* entry = cserver ? listEntryFor(cserver) : nullptr) {
            m_lastLoginServerId = entry->serverId();
            // Taken over, or the old session was gone already: spent either way
            m_parkedTokens.erase(entry->serverId());
        }
        m_preferredRetriedId = 0;

        // known from its description reply, else its ident brings it (onServerIdent)
        setIndexLink(cserver ? cserver->ed3kLink() : QString());

        emit stateChanged();
        emit connectedToServer(cserver ? listEntryFor(cserver) : nullptr);

        // #156: kept a LowID although the port was seen open: ask this server again
        if (isLowID() && portSeenOpen())
            QTimer::singleShot(0, this, [this] {
                if (m_connected && isLowID())
                    requestHighIdRecheck(QStringLiteral("port was seen open"));
            });

        // LowID over IPv4 on a dual-stack server: we are online now, move to IPv6
        // in the background. Deferred: we are inside this socket's packet handler.
        if (m_handoverServerId != 0 && !m_handoverSocket && sender->sessionAddress().isIPv4())
            QTimer::singleShot(0, this, [this] {
                m_handoverReason = HandoverReason::IPv6Switch;
                startHandover(false);
            });
    }
}

// ---------------------------------------------------------------------------
// ConnectionFailed
// ---------------------------------------------------------------------------

void ServerConnect::connectionFailed(ServerSocket* sender)
{
    if (sender == m_handoverSocket) {
        QString why = QStringLiteral("connection failed");
        if (sender->connectionState() == ServerConnState::ServerFull) {
            why = sender->loginRejectReason().isEmpty()
                ? QStringLiteral("closed by the server")
                : QStringLiteral("refused by the server: %1").arg(sender->loginRejectReason());
        }
        failHandover(sender, why);
        return;
    }

    if (!m_connecting && sender != m_connectedSocket)
        return;

    // The server closed the live session because the handover login took it over
    // (eNode-go releases it right before accepting the new one). Not a loss: keep it
    // as the live session, closed, until the answer: finishHandover() replaces it,
    // failHandover() drops it and reconnects. Sends meanwhile are dropped.
    if (m_connected && sender == m_connectedSocket && m_handoverSocket && m_handoverLoginSent) {
        logInfo(QStringLiteral("%1: server closed the old session").arg(handoverName()));
        m_liveSessionClosed = true;
        sender->disconnect(this);
        sender->close();
        return;
    }

    const ServerConnState failState = sender->connectionState();

    // Was this our live connection? Read up front: destroySocket() at the tail of
    // this function clears m_connectedSocket and m_connected.
    const bool lostLiveConnection = m_connected && sender == m_connectedSocket;
    const Server* lostServer = lostLiveConnection ? currentServer() : nullptr;
    const QString lostServerName = lostServer ? lostServer->name() : QString();
    const qint64 loginAtMs = lostLiveConnection ? m_loginAtMs : 0;

    const Server* cserver = sender->currentServer();
    Server* listServer = cserver ? listEntryFor(cserver) : nullptr;

    // Dual-stack: a server unreachable on one family gets one attempt on the other
    // before the failure counts against it; a dynIP name every address it resolved to.
    const NextDial next = (!lostLiveConnection
                           && (failState == ServerConnState::ServerDead
                               || failState == ServerConnState::FatalError))
        ? nextDialFor(sender, listServer)
        : NextDial{};
    const Address& otherFamily = next.address;

    if (const ServerFailure& failure = sender->lastFailure(); failure.isSet()) {
        logServerVerbose([&]() -> QString { return QStringLiteral("[%1] failure: phase=%2 reason=%3")
                             .arg(argStr(cserver ? cserver->name() : QStringLiteral("?")),
                                  argStr(failure.phaseName()), argStr(failure.reasonName())); });
    }

    switch (sender->connectionState()) {
    case ServerConnState::FatalError:
        logError(QStringLiteral("Fatal connection error"));
        break;

    case ServerConnState::Disconnected:
        if (cserver)
            logInfo(lostConnectionText(*sender, *cserver, loginAtMs));
        break;

    case ServerConnState::ServerDead:
        if (cserver) {
            const ServerFailure& f = sender->lastFailure();
            logInfo(QStringLiteral("Server %1 (%2) is dead%3")
                        .arg(argStr(cserver->name()), argStr(sender->dialEndpoint().toString()),
                             argStr(f.isSet() ? QStringLiteral(": %1 at %2").arg(failureText(f), f.phaseName())
                                              : QString())));
        }
        if (listServer && otherFamily.isNull())
            countFailure(listServer);
        break;

    case ServerConnState::Error:
        break;

    case ServerConnState::ServerFull:
        if (cserver) {
            // eMule reads any close before the login answer as "full"; show the
            // server's own reason when it sent one.
            const QString endpoint = sender->dialEndpoint().toString();
            const QString& reason = sender->loginRejectReason();
            // Not MFC: held out of auto-connect for a while, else a short list
            // dials the same refusing servers every ~40 s for hours (report 85)
            const bool banned = reason.contains(QLatin1StringView("ban"), Qt::CaseInsensitive);
            const uint32 holdMin = banned ? kBannedHoldMin : kFullHoldMin;
            if (listServer)
                listServer->setAutoConnectHoldUntil(getTickCount() + MIN2MS(uint64{holdMin}));
            const QString hold = QStringLiteral(" — auto-connect skips it for %1 min").arg(holdMin);
            // the reason is the server's ERROR/WARNING line, logged just above
            if (!reason.isEmpty())
                logInfo(QStringLiteral("Server %1 (%2) refused the login (its message above)%3").arg(cserver->name(), endpoint, hold));
            else
                logInfo(QStringLiteral("Server %1 (%2) is full%3").arg(cserver->name(), endpoint, hold));
        }
        break;

    default:
        break;
    }

    if (!otherFamily.isNull() && listServer) {
        logInfo(QStringLiteral("Server %1 unreachable over %2 — trying %3")
                    .arg(listServer->name(), ipstr(sender->sessionAddress()), ipstr(otherFamily)));
        const bool single = m_singleConnecting;
        std::vector<Address> rest = next.rest;
        destroySocket(sender);
        connectToServer(listServer, !single, false, otherFamily, std::move(rest));
        return;
    }

    // Handle the failure based on state
    switch (sender->connectionState()) {
    case ServerConnState::FatalError: {
        bool autoretry = m_connecting && !m_singleConnecting;
        stopConnectionTry();
        if (m_config.reconnectOnDisconnect && autoretry && !m_retryTimer.isActive()) {
            logInfo(QStringLiteral("Automatic connection to server will retry in %1 seconds")
                       .arg(kRetryConnectTimeSec));

            m_startAutoConnectPos = 0;
            if (listServer) {
                // Start from the next server to avoid getting stuck
                for (size_t i = 0; i < m_serverList.serverCount(); ++i) {
                    if (m_serverList.serverAt(i) == listServer) {
                        m_startAutoConnectPos = (i + 1) % m_serverList.serverCount();
                        break;
                    }
                }
            }
            m_retryTimer.start(kRetryConnectTimeSec * 1000);
        }
        break;
    }

    case ServerConnState::Disconnected:
        // The teardown, the disconnectedFromServer() signal and the auto-reconnect
        // are all handled uniformly after destroySocket() below, so that FatalError
        // and ServerFull on a live connection get the same treatment.
        break;

    case ServerConnState::Error:
    case ServerConnState::NotConnected:
    case ServerConnState::ServerDead:
    case ServerConnState::ServerFull:
        if (!m_connecting)
            break;

        if (m_singleConnecting) {
            // For single-connect, try without obfuscation before giving up
            if (retryWithoutObfuscation(listServer))
                break;
            stopConnectionTry();
            break;
        }

        // Remove this socket from connection attempts
        for (auto it = m_connectionAttempts.begin(); it != m_connectionAttempts.end(); ++it) {
            if (it->second == sender) {
                m_connectionAttempts.erase(it);
                break;
            }
        }
        tryAnotherConnectionRequest();
        break;

    default:
        break;
    }

    // Clean up the failed socket (this also clears m_connectedSocket / m_connected)
    destroySocket(sender);

    // Any terminal state on the live socket is a disconnect for everyone downstream.
    // Normally that is Disconnected — ServerSocket maps a peer close on an
    // established connection there — but FatalError and ServerFull reach here too
    // and must not leave a stale client ID or public IP behind: both were this
    // server's claim about us. MFC: CServerConnect::Disconnect() — sockets.cpp:506.
    if (lostLiveConnection) {
        clearServerIdentity();
        emit disconnectedFromServer();
        emit connectionLost(lostServerName);
    }

    emit stateChanged();

    // Auto-reconnect only for a clean drop, and only once the dead socket is gone:
    // stopConnectionTry() inside connectToAnyServer() skips m_connectedSocket, so
    // reconnecting before destroySocket() would strand it. FatalError keeps its own
    // 30-second retry-timer path above, matching MFC — autoretry is false for a live
    // connection, so a fatal error deliberately leaves us disconnected.
    if (lostLiveConnection && failState == ServerConnState::Disconnected
        && m_config.reconnectOnDisconnect && !m_connecting && !m_offlineHold) {
        connectToAnyServer();
    }
}

// ---------------------------------------------------------------------------
// SendPacket
// ---------------------------------------------------------------------------

bool ServerConnect::sendPacket(std::unique_ptr<Packet> packet, ServerSocket* to)
{
    if (!to) {
        if (!m_connected || !m_connectedSocket) {
            return false;
        }
        m_connectedSocket->sendPacket(std::move(packet), true);
    } else {
        to->sendPacket(std::move(packet), true);
    }
    return true;
}

// ---------------------------------------------------------------------------
// SendUDPPacket
// ---------------------------------------------------------------------------

bool ServerConnect::sendUDPPacket(std::unique_ptr<Packet> packet, const Server& host,
                                  uint16 specialPort)
{
    // MFC: CServerConnect::SendUDPPacket — ServerConnect.cpp:270 gates on
    // theApp.IsConnected() (ED2K *or* Kad), not on our own ED2K connection.
    // Server stat pings and global UDP search keep working in Kad-only mode.
    if (theApp.isConnected() && m_udpSocket)
        m_udpSocket->sendPacket(std::move(packet), host, specialPort);
    return true;
}

bool ServerConnect::sendRawUDPPacket(const Server& host, uint16 specialPort,
                                     const uint8* data, uint32 size)
{
    // Same connectivity gate as sendUDPPacket (ED2K or Kad).
    if (theApp.isConnected() && m_udpSocket)
        m_udpSocket->sendRawPacket(host, specialPort, data, size);
    return true;
}

// ---------------------------------------------------------------------------
// Disconnect
// ---------------------------------------------------------------------------

bool ServerConnect::disconnect()
{
    if (m_connected && m_connectedSocket) {
        m_connected = false;
        clearServerIdentity();

        destroySocket(m_connectedSocket);
        m_connectedSocket = nullptr;

        emit stateChanged();
        emit disconnectedFromServer();
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// RetryTimer
// ---------------------------------------------------------------------------

void ServerConnect::setOfflineHold(bool held)
{
    m_offlineHold = held;
    if (held)
        m_retryTimer.stop();
}

void ServerConnect::onRetryTimer()
{
    logServerVerbose([&]() -> QString { return QStringLiteral("Retry timer fired — re-attempting auto-connect from position %1")
                         .arg(m_startAutoConnectPos); });
    stopConnectionTry();
    if (isConnected() || m_offlineHold)
        return;
    if (m_startAutoConnectPos >= m_serverList.serverCount())
        m_startAutoConnectPos = 0;
    connectToAnyServer(m_startAutoConnectPos, true, true);
}

void ServerConnect::countFailure(Server* listServer)
{
    // Static servers are the user's own list: they only accumulate.
    if (listServer->noteFailure(thePrefs.deadServerRetries())) {
        logInfo(QStringLiteral("Disabling dead server %1 (failed %2 times)")
                    .arg(argStr(listServer->name()), argStr(listServer->failedCount())));
    }
    m_serverList.notifyServerUpdated(listServer);
}

// ---------------------------------------------------------------------------
// CheckForTimeout
// ---------------------------------------------------------------------------

void ServerConnect::checkForTimeout()
{
    // #22: proactively top up connection-attempt slots while auto-connecting, so a
    // slot freed without a failure/timeout event is refilled promptly. MFC calls
    // this ~every second from CUploadQueue::Process — UploadQueue.cpp:921.
    if (m_connecting && !m_singleConnecting)
        tryAnotherConnectionRequest();

    // #20: behind a proxy the connect handshake is slower — extend the per-attempt
    // timeout to CONNECTION_TIMEOUT. MFC: CServerConnect::ConnectToServer() —
    // ServerConnect.cpp:406-409.
    uint32 timeout = m_config.connectionTimeout;
    if (thePrefs.proxySettings().useProxy)
        timeout = std::max<uint32>(timeout, CONNECTION_TIMEOUT);

    const qint64 curTick = m_elapsedTimer.elapsed();

    // Iterate over a copy because we may modify m_connectionAttempts
    auto attemptsCopy = m_connectionAttempts;
    for (const auto& [startTime, socket] : attemptsCopy) {
        if (!socket) {
            m_connectionAttempts.erase(startTime);
            continue;
        }

        if (curTick >= startTime + timeout) {
            const Server* cserver = socket->currentServer();
            if (cserver) {
                logInfo(QStringLiteral("Connection attempt timed out: %1 (%2)")
                           .arg(cserver->name(), socket->dialEndpoint().toString()));
            }

            Server* listServer = cserver ? listEntryFor(cserver) : nullptr;
            NextDial next = nextDialFor(socket, listServer);
            const Address otherFamily = next.address;
            const Address tried = socket->sessionAddress();
            // TCP never came up: the server did not answer at all, which counts like a
            // refusal. A stall after the connect (handshake, login) says it is alive.
            // An obfuscation port alone proves nothing while the plain port is still
            // to be tried.
            const bool unreachable = !socket->tcpConnected()
                && (!socket->isServerCryptEnabledConnection() || m_config.cryptLayerRequired);
            logServerVerbose([&]() -> QString { return QStringLiteral("[%1] failure: phase=%2 reason=timeout-unreachable")
                                 .arg(cserver ? cserver->name() : QStringLiteral("?"),
                                      socket->tcpConnected() ? QStringLiteral("handshake")
                                                             : QStringLiteral("connect")); });
            m_connectionAttempts.erase(startTime);
            destroySocket(socket);

            if (unreachable && listServer && otherFamily.isNull())
                countFailure(listServer);

            if (!otherFamily.isNull()) {
                logInfo(QStringLiteral("Server %1 unreachable over %2 — trying %3")
                            .arg(listServer->name(), ipstr(tried), ipstr(otherFamily)));
                const bool single = m_singleConnecting;
                connectToServer(listServer, !single, false, otherFamily, std::move(next.rest));
                if (single)
                    break;      // stopConnectionTry() ran; the remaining copy is stale
                continue;
            }

            if (m_singleConnecting) {
                // An obfuscated attempt that just stalls gets the same plain retry a
                // failed one does.
                if (!retryWithoutObfuscation(listServer))
                    stopConnectionTry();
                break;      // either way the remaining copy is stale
            }
            tryAnotherConnectionRequest();
        }
    }
}

// ---------------------------------------------------------------------------
// KeepConnectionAlive
// ---------------------------------------------------------------------------

void ServerConnect::keepConnectionAlive()
{
    if (!m_connected || !m_connectedSocket)
        return;

    const Server* cur = m_connectedSocket->currentServer();
    const uint64 timeout = keepAliveInterval(m_config.serverKeepAliveTimeout,
                                             cur && cur->supportsNatWake());

    // Only our own sends count: the server's idle deadline ignores what it sends us.
    // Same clock as the socket's stamp; two separate timers put the idle time off by
    // however long after us the socket was created.
    const uint64 elapsed = getTickCount();
    const uint64 lastTx = m_connectedSocket->lastSent();

    if (elapsed >= lastTx + timeout) {
        // "Ping" the server with an empty publish files packet
        SafeMemFile files;
        files.writeUInt32(0); // nr. of files
        auto packet = std::make_unique<Packet>(files);
        packet->opcode = OP_OFFERFILES;

        logServerVerbose([&]() -> QString { return QStringLiteral("Refreshing server connection (keep-alive, idle %1 ms)")
                             .arg(elapsed - lastTx); });
        m_connectedSocket->sendPacket(std::move(packet));
    }
}

uint64 ServerConnect::keepAliveInterval(uint64 configured, bool natWake)
{
    // With the PR_NAT wake-up we send no keepalives over UDP, and those also counted as
    // activity for this session on eNode-go. An empty OP_OFFERFILES after 20 min of
    // silence replaces them: 10 bytes instead of ~200 a minute.
    const uint64 cap = natWake ? kNatWakeKeepAliveMs : kIdleKeepAliveMs;
    return (configured == 0 || configured > cap) ? cap : configured;
}

// ---------------------------------------------------------------------------
// State queries
// ---------------------------------------------------------------------------

bool ServerConnect::isLowID() const
{
    return eMule::isLowID(m_clientID);
}

void ServerConnect::setClientID(uint32 newid)
{
    if (newid == 0)
        m_loginAtMs = 0;
    else if (m_clientID == 0)
        m_loginAtMs = QDateTime::currentMSecsSinceEpoch();
    m_clientID = newid;

    // MFC: CServerConnect::SetClientID() — sockets.cpp:562. A HighID *is* our
    // public IP: the server only issues one after routing a callback to it.
    if (!eMule::isLowID(newid))
        theApp.setPublicIP(newid);

    emit clientIDChanged(newid);
    emit stateChanged();
}

Server* ServerConnect::currentServer() const
{
    if (m_connected && m_connectedSocket)
        return m_connectedSocket->currentServer();
    return nullptr;
}

Address ServerConnect::sessionAddress() const
{
    if (m_connected && m_connectedSocket)
        return m_connectedSocket->sessionAddress();
    return {};
}

// The field is the IP the server sees us on (eMule, eNode-go, ed2k-server >= 0.9.77).
// ed2k-server <= 0.9.76 sent its own IP to everyone; newer ones still do for a client
// behind the server's own NAT (hairpin), where that IS our IP. Both look the same from
// here, so the server's own address needs a second source. A server reached by its LAN
// address reports a different (public) one and is taken as is.
bool ServerConnect::acceptReportedIP(uint32 reportedIP, const Address& session,
                                     const Server* server, uint32 knownIP)
{
    if (reportedIP == 0)
        return false;
    const Address reported = Address::fromNetworkOrder(reportedIP);
    const bool serversOwn = reported == session || (server && server->hasAddress(reported));
    return !serversOwn || reportedIP == knownIP;
}

bool ServerConnect::isLocalServer(uint32 ip, uint16 port) const
{
    if (!m_connected || !m_connectedSocket || !m_connectedSocket->currentServer())
        return false;
    return m_connectedSocket->currentServer()->ipAddress().toNetworkUint32() == ip &&
           m_connectedSocket->currentServer()->port() == port;
}

bool ServerConnect::awaitingTestFromIP(uint32 ip) const
{
    const auto waitsFor = [ip](const ServerSocket* socket) {
        return socket && socket->currentServer()
            && socket->currentServer()->ipAddress().toNetworkUint32() == ip
            && socket->connectionState() == ServerConnState::WaitForLogin;
    };
    for (const auto& [timestamp, socket] : m_connectionAttempts) {
        if (waitsFor(socket))
            return true;
    }
    // A background login is tested like any other (#156: crypt-required rejected it).
    // eNode-go also re-tests on OP_RECHECKFIREWALL, from the live session's server.
    if (waitsFor(m_handoverSocket))
        return true;
    return m_recheckAnswerTimer.isActive() && m_connected && m_connectedSocket
        && m_connectedSocket->currentServer()
        && m_connectedSocket->currentServer()->ipAddress().toNetworkUint32() == ip;
}

bool ServerConnect::isHandoverLoggingIn() const
{
    return (m_handoverSocket && m_handoverLoginSent) || m_recheckAnswerTimer.isActive();
}

bool ServerConnect::isReloginPending() const
{
    return m_connected && m_connectedSocket && m_handoverSocket && m_handoverLoginSent;
}

bool ServerConnect::isConnectedObfuscated() const
{
    return m_connectedSocket != nullptr && m_connectedSocket->isObfuscating();
}

// ---------------------------------------------------------------------------
// DestroySocket
// ---------------------------------------------------------------------------

void ServerConnect::destroySocket(ServerSocket* socket)
{
    if (!socket)
        return;

    if (const Server* cs = socket->currentServer())
        logServerVerbose([&]() -> QString { return QStringLiteral("destroySocket: %1 (%2)")
                             .arg(cs->name(), Endpoint(socket->sessionAddress(), cs->port()).toString()); });

    // Remove from open sockets list
    auto it = std::find(m_openSockets.begin(), m_openSockets.end(), socket);
    if (it != m_openSockets.end())
        m_openSockets.erase(it);

    // Remove from connection attempts
    for (auto atIt = m_connectionAttempts.begin(); atIt != m_connectionAttempts.end(); ++atIt) {
        if (atIt->second == socket) {
            m_connectionAttempts.erase(atIt);
            break;
        }
    }

    if (socket == m_handoverSocket)
        resetHandover();
    if (socket == m_connectedSocket)
        parkSessionToken(socket);
    // The answer to a recheck can only come on the live session
    if (socket == m_connectedSocket && m_recheckAnswerTimer.isActive())
        finishRecheck(false);

    // Never leave m_connectedSocket pointing at a socket we are about to delete.
    // connectionFailed() funnels every terminal state here, but only its
    // ServerConnState::Disconnected case clears the pointer — FatalError, Error,
    // NotConnected, ServerDead and ServerFull all fall through to destroySocket()
    // with m_connectedSocket still set and m_connected still true. The stale
    // pointer is then dereferenced by disconnect(), sendPacket(), currentServer(),
    // isConnectedTo() and isObfuscating(); the shutdown path
    // (~CoreSession → disconnect()) hits it deterministically and segfaults.
    if (m_connectedSocket == socket) {
        m_connectedSocket = nullptr;
        m_connected = false;
        m_liveSessionClosed = false;

        // The one funnel every ended connection passes through — disconnect(),
        // connectionFailed(), a LowID bounce and the destructor alike — so the
        // server clock is banked exactly once per connection, wherever it died.
        if (auto* stats = theApp.statistics)
            stats->serverDisconnected();
    }

    // Disconnect all signals from this socket
    socket->disconnect(this);

    // Close and schedule deletion
    socket->close();
    socket->deleteLater();
}

// ---------------------------------------------------------------------------
// InitLocalIP
// ---------------------------------------------------------------------------

void ServerConnect::initLocalIP()
{
    // #25: MFC derives the local IP from getaddrinfo(gethostname()) (the OS "primary"
    // address). The port keeps the Qt approach below (first non-loopback IPv4) on
    // purpose: it is non-blocking and idiomatic, and getaddrinfo(gethostname()) often
    // returns loopback/.local on macOS. On multi-homed hosts the two can pick
    // different addresses — an accepted, low-impact divergence.
    m_localIP = 0;

    // IPv6 public address refresh (independent of the IPv4 selection below). Unlike
    // IPv4-behind-NAT, a local global-unicast IPv6 is routable end to end, so we use one
    // as our public IPv6. Routable != reachable: a stateful router firewall often drops
    // unsolicited inbound v6 — the server's dial-back (ST_IPV6_STATUS) is the arbiter. Selection prefers a stable address over an RFC 4941
    // temporary one and honours the publicIPv6Override pref — see net/LocalIPv6.h.
    // Running it here (per connect) picks up a prefix renumber without a restart; it is
    // silent unless the selected address actually changed. The startup advisory is
    // emitted once from CoreSession::initLocalIPv6().
    updatePublicIPv6(scanBoundIPv6());

    // Use bind address if configured. Deliberately IPv4-only: an IPv6 literal here is
    // skipped so the fallback below still supplies the ED2K IPv4 identity that the
    // LowID checks depend on. Pin a public IPv6 with publicIPv6Override instead.
    if (!m_config.bindAddress.isEmpty()) {
        QHostAddress bindAddr(m_config.bindAddress);
        if (!bindAddr.isNull() && bindAddr.protocol() == QAbstractSocket::IPv4Protocol) {
            m_localIP = htonl(bindAddr.toIPv4Address());
            return;
        }
    }

    // Fall back to first non-loopback IPv4 address
    const auto addresses = QNetworkInterface::allAddresses();
    for (const auto& addr : addresses) {
        if (addr.protocol() == QAbstractSocket::IPv4Protocol && !addr.isLoopback()) {
            m_localIP = htonl(addr.toIPv4Address());
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Login packet construction
// ---------------------------------------------------------------------------

void ServerConnect::sendLoginPacket(ServerSocket* socket)
{
    SafeMemFile data;

    // User hash
    data.writeHash16(m_config.userHash.data());

    // Client ID
    data.writeUInt32(m_clientID);

    // Listening port — the router's, when it mapped us to another one
    data.writeUInt16(loginTcpPort());

    // IPv6: advertise our public IPv6 to the server so it can publish us as a v6 source
    // and mark this session sentinel-safe. This is safe against legacy servers (they skip
    // the unknown login tag) AND is only sent alongside the inline-sentinel parser
    // (DownloadQueue::parseServerSourceBlock), per the S1/S3a coordination rule.
    // Server gate, not the peer gate: sent unverified (even after a failed probe) so the
    // server can dial-back-probe it. Its verdict then opens or keeps closed the peer gate
    // (hello, Kad source publish, links).
    const Address publicIPv6 = theApp.publicIPv6();
    const bool sendIPv6Tag = theApp.shouldAdvertisePublicIPv6ToServer();
    // Deliberate divergence from aMule (eNode-go agrees): aMule sends only a proven address
    // here and an unproven one in OP_IPV6_UPDATE to a probing server (0x400000), since a
    // non-probing server would publish it unchecked. We always send it at login so servers
    // without 0x8000 (older eNode-go) can probe it; both servers probe the login tag too.
    // What this connection's server holds from us; later changes go in OP_IPV6_UPDATE.
    if (Server* cur = socket ? socket->currentServer() : nullptr)
        cur->setIPv6Told(sendIPv6Tag ? publicIPv6 : Address{});

    // NAT traversal: CT_EMULE_UDPPORTS opts in to ed2k-server's hole punch (safe on any
    // server). The Lugdunum bit makes eserver hand us LowID sources, so only set it while
    // we can use them (IPv6 handoff; later the QUIC transport).
    const uint16 natUdpPort = m_config.natTraversal ? theApp.advertisedUdpPort() : uint16{0};
    const bool sendUdpPorts = natUdpPort != 0;
    const bool lugdunumNat = m_config.natTraversal && natt::NatRendezvous::hasDataPath();

    // eNode-go: a handover login hands back the live session's ST_NATT_TOKEN, so the server
    // lets it take that session over (any family) instead of refusing a second one. Servers
    // without takeover ignore it and keep the token live: never over a plainer link than the
    // one it came on. Any other login sends the token parked from a session we dropped
    // (interface lost): the server may still hold that session (discussion #318).
    const Server* live = (socket == m_handoverSocket && m_connectedSocket)
                             ? m_connectedSocket->currentServer() : nullptr;
    const std::array<uint8, 16>* token = nullptr;
    if (live && live->hasNatToken()
        && (socket->isObfuscating() || !m_connectedSocket->isObfuscating()))
        token = &live->natToken();
    else if (!live)
        token = parkedTokenFor(socket);
    const bool sendToken = token != nullptr;

    // Tag count — base 5 (with the OFFERFILES v1 request), plus CT_MOD_IP_V6,
    // CT_EMULE_UDPPORTS and ST_NATT_TOKEN when sent.
    data.writeUInt32(5u + (sendIPv6Tag ? 1u : 0u) + (sendUdpPorts ? 1u : 0u) + (sendToken ? 1u : 0u));

    // Tag: CT_NAME — user nick
    // Use old-format tags (writeTagToFile) in the login packet. The server hasn't
    // seen our SRVCAP_NEWTAGS flag yet when it begins parsing these tags, so it
    // expects the classic tag format. New-format tags would cause a parse failure
    // and immediate disconnection on real servers.
    Tag tagName(static_cast<uint8>(CT_NAME), m_config.userNick);
    tagName.writeTagToFile(data);

    // Tag: CT_VERSION — ED2K version
    Tag tagVersion(static_cast<uint8>(CT_VERSION), static_cast<uint32>(EDONKEYVERSION));
    tagVersion.writeTagToFile(data);

    // Tag: CT_SERVER_FLAGS — our capabilities
    uint32 cryptFlags = 0;
    if (m_config.cryptLayerEnabled)
        cryptFlags |= SRVCAP_SUPPORTCRYPT;
    if (m_config.cryptLayerPreferred)
        cryptFlags |= SRVCAP_REQUESTCRYPT;
    if (m_config.cryptLayerRequired)
        cryptFlags |= SRVCAP_REQUIRECRYPT;

    uint32 srvCaps = SRVCAP_NEWTAGS | SRVCAP_LARGEFILES | SRVCAP_UNICODE | cryptFlags;
    srvCaps |= SRVCAP_ZLIB;
    srvCaps |= SRVCAP_META_SEARCH;   // eNode: we can act on torrent/Usenet rows
    if (lugdunumNat)
        srvCaps |= SRVCAP_NATTRAVERSAL | SRVCAP_HOLEPUNCH_EXT;   // ed2k-server#39: always together
    // eNode-go PR_NAT wake-up: the server wakes us over TCP instead of us keeping a standing
    // registration. Not gated on the data path (it may come after login): a 7-byte
    // OP_NAT_WAKE is ignored while we are no usable target (EnodeNatPath::active).
    if (sendUdpPorts)
        srvCaps |= SRVCAP_NAT_WAKE;
    // Remembered on the connection's server copy: supportsNatWake() needs both sides.
    if (Server* cur = socket ? socket->currentServer() : nullptr)
        cur->setLoginCaps(srvCaps);
    Tag tagFlags(static_cast<uint8>(CT_SERVER_FLAGS), srvCaps);
    tagFlags.writeTagToFile(data);

    // Tag: CT_EMULE_VERSION
    Tag tagEmuleVer(static_cast<uint8>(CT_EMULE_VERSION), m_config.emuleVersionTag);
    tagEmuleVer.writeTagToFile(data);

    // Tag: CT_MOD_IP_V6 — our public IPv6 as a 16-byte hash tag (old format: the server
    // hasn't parsed SRVCAP_NEWTAGS yet). Only present when sendIPv6Tag (tag count is 5).
    if (sendIPv6Tag) {
        Tag tagIPv6(static_cast<uint8>(CT_MOD_IP_V6), publicIPv6.ipv6Bytes().data());
        tagIPv6.writeTagToFile(data);
    }

    // Tag: CT_EMULE_UDPPORTS — (kadPort << 16) | udpPort; Kad shares the client UDP socket.
    if (sendUdpPorts) {
        const uint32 kadPort = thePrefs.kadUsable() ? natUdpPort : 0u;
        Tag tagUdp(static_cast<uint8>(CT_EMULE_UDPPORTS), (kadPort << 16) | natUdpPort);
        tagUdp.writeTagToFile(data);
    }

    if (sendToken) {
        Tag tagToken(static_cast<uint8>(ST_NATT_TOKEN), token->data());
        tagToken.writeTagToFile(data);
    }

    // OFFERFILES v1 (#185): ask the server for a publishing pace faster than the legacy
    // 200 files a minute. A string-named uint32 in old format, which every server skips
    // when it does not know it; one that does answers in the post-login OP_SERVERIDENT
    // (ServerSocket), and SharedFileList publishes within what it was told.
    Tag tagOfferV1(QByteArray(OFFERFILES_TAG_VERSION), static_cast<uint32>(OFFERFILES_V1_VERSION));
    tagOfferV1.writeTagToFile(data);

    auto packet = std::make_unique<Packet>(data);
    packet->opcode = OP_LOGINREQUEST;

    logServerVerbose([&]() -> QString { return QStringLiteral(">>> Sending OP_LoginRequest (clientID=%1 port=%2 nick=%3 caps=0x%4)")
                         .arg(argStr(m_clientID), argStr(m_config.listenPort), argStr(m_config.userNick),
                              argFmt(srvCaps, 0, 16)); });
    // forceImmediateSend=true: write the login to the socket NOW rather than
    // deferring via QTimer::singleShot(0).  After a DH handshake the login
    // must reach the server in the same event-loop iteration, otherwise
    // servers with short timeouts close the connection before the deferred
    // send fires.
    socket->sendPacket(std::move(packet), true /*controlPacket*/, 0, true /*forceImmediateSend*/);
}

// ---------------------------------------------------------------------------
// Smart LowID check — onLoginReceived
// ---------------------------------------------------------------------------

void ServerConnect::onLoginReceived(ServerSocket* socket, uint32 clientID, uint32 tcpFlags,
                                    uint32 serverReportedIP)
{
    logServerVerbose([&]() -> QString { return QStringLiteral("onLoginReceived: clientID=%1 (%2) tcpFlags=0x%3 serverReportedIP=%4 smartIdState=%5")
                         .arg(argStr(clientID),
                              argStr(eMule::isLowID(clientID) ? QStringLiteral("LowID") : QStringLiteral("HighID")),
                              argFmt(tcpFlags, 0, 16),
                              argStr(Address::fromNetworkOrder(serverReportedIP).toString()),
                              argStr(m_smartIdState)); });

    // #14: the socket applied the server's capability flags only to its throwaway
    // copy; push them (including the obfuscation bit the IDCHANGE handler OR-ed in
    // for an obfuscated connection) to the persistent list entry. srchybrid also
    // applies the TCP flags before the smart-ID check (ServerSocket.cpp:301).
    applyServerFlags(socket, tcpFlags);

    // #156: a fresh OP_IDCHANGE on the live session (eNode-go answering
    // OP_RECHECKFIREWALL). No smart-LowID bounce and no IPv6 move: same session.
    if (m_connected && socket == m_connectedSocket) {
        const bool wasLowID = isLowID();
        setClientID(clientID);
        if (eMule::isLowID(clientID) && serverReportedIP != 0
            && acceptReportedIP(serverReportedIP, socket->sessionAddress(), socket->currentServer(),
                                theApp.publicIP()))
            theApp.setPublicIP(serverReportedIP);
        if (wasLowID && !eMule::isLowID(clientID))
            logInfo(QStringLiteral("Port is reachable now: the server gave us a HighID"));
        if (m_recheckAnswerTimer.isActive())
            finishRecheck(!eMule::isLowID(clientID));
        return;
    }

    // Smart-LowID retry — faithful port of srchybrid CServerSocket::ProcessPacket
    // OP_IDCHANGE (ServerSocket.cpp:326-350). The retry is *armed* only after we
    // have seen a HighID this session (m_smartIdState set to 1); a consistently
    // firewalled client (state stays 0) therefore accepts its first LowID instead
    // of bouncing forever. Once armed, at most two consecutive LowIDs bounce
    // (state 1→2→0, one UPnP re-map on the first) before a LowID is accepted.
    //
    // This runs BEFORE the socket promotes to Connected (the OP_IDCHANGE handler
    // calls us ahead of setConnectionState), so a bounce never flaps the app to
    // "connected" and never clears the connect flags. The manual/auto distinction
    // uses the *immutable* per-socket flag — not the mutable m_singleConnecting,
    // which the old post-promotion ordering had already cleared — so a manual
    // single-server connect is honoured and never wanders to another server.
    // The IPv6 handover login is the same server by choice: never bounced elsewhere
    //
    // #156 (not MFC): a network change disarms it (noteNetworkChanged: the port of a
    // fresh interface opens late, another server would not help), and port open
    // evidence arms it once (the port is open, so this server's test failed). A
    // preferred server (High priority, last login) gets one more dial before the next.
    const bool handover = socket == m_handoverSocket;
    if (m_config.smartLowIdCheck && !handover) {
        if (!eMule::isLowID(clientID)) {
            m_smartIdState = 1;                       // armed: saw a HighID this run
            m_evidenceArmed = false;
        } else if (m_smartIdState == 0 && !m_evidenceArmed && portSeenOpen()) {
            m_smartIdState = 1;
            m_evidenceArmed = true;
            logInfo(QStringLiteral("Smart LowID: port was seen open (%1 s ago), the server's test failed")
                        .arg((m_elapsedTimer.elapsed() - m_portOpenAtMs) / 1000));
        }
        if (eMule::isLowID(clientID) && m_smartIdState > 0) {
            Server* entry = listEntryFor(socket->currentServer());
            if (!socket->isManualSingleConnect() && entry && isPreferredServer(entry)
                && m_preferredRetriedId != entry->serverId()) {
                m_preferredRetriedId = entry->serverId();
                logInfo(QStringLiteral("Smart LowID: got LowID from %1, trying it once more")
                            .arg(entry->name()));
                socket->requestLowIDBounce();
                destroySocket(socket);
                m_connecting = true;
                connectToServer(entry, true, !m_tryObfuscated);
                return;                                // do NOT commit this LowID
            }
            const bool firstRetry = (m_smartIdState == 1);
            ++m_smartIdState;
            m_smartIdState = (m_smartIdState > 2) ? 0 : m_smartIdState;  // 1→2, 2→0
            if (firstRetry && theApp.portMapper)
                theApp.portMapper->reprobe();   // one-shot re-map, as MFC does
            if (!socket->isManualSingleConnect()) {
                logInfo(QStringLiteral("Smart LowID: got LowID from server, trying another"));
                // Suppress promotion (srchybrid's `break`), then reap this socket
                // and advance to the next server. srchybrid relies on parallel
                // sockets / timeouts to progress; under safeServerConnect we only
                // have one socket at a time, so we drive the next attempt here.
                socket->requestLowIDBounce();
                destroySocket(socket);
                m_connecting = true;
                tryAnotherConnectionRequest();
                return;                                // do NOT commit this LowID
            }
            // Manual single connect: accept the LowID (fall through).
        }
        // state == 0 (never armed): accept the first LowID (firewalled client).
    }

    // serverPreferIPv6 (not MFC): a LowID we would keep, on the IPv4 side of a
    // dual-stack server — accept it, then move to IPv6 in the background once
    // connected (startHandover). Committing first keeps us online meanwhile.
    if (Server* entry = listEntryFor(socket->currentServer()); entry && !handover) {
        if (!eMule::isLowID(clientID)) {
            if (socket->sessionAddress().isIPv4())
                entry->setIPv6SwitchFailed(false);
        } else if (wantsIPv6Switch(socket, entry)) {
            logWarning(QStringLiteral("You have a Low ID over IPv4 on %1 — moving to its IPv6 address in the background.")
                           .arg(entry->name()));
            m_handoverReason = HandoverReason::IPv6Switch;
            m_handoverServerId = entry->serverId();
        }
    }

    // Commit the assigned ID (HighID, an accepted LowID, or a manual connect). This
    // runs just before the socket promotes to Connected, matching srchybrid's order
    // (m_clientid set, then SetConnectionState(CS_CONNECTED), then SetClientID).
    setClientID(clientID);

    // Old ed2k-server reports its own IP here; hairpin clients get it from new ones too.
    if (serverReportedIP != 0
        && !acceptReportedIP(serverReportedIP, socket->sessionAddress(), socket->currentServer(),
                             theApp.publicIP())) {
        logServerVerbose([&]() -> QString { return QStringLiteral("OP_IDCHANGE: reported IP %1 is the server's own address — ignored")
                             .arg(Address::fromNetworkOrder(serverReportedIP).toString()); });
        serverReportedIP = 0;
    }
    if (eMule::isLowID(clientID) && serverReportedIP != 0)
        theApp.setPublicIP(serverReportedIP);
}

void ServerConnect::clearServerIdentity()
{
    // MFC: CServerConnect::Disconnect() — sockets.cpp:506. Both the client ID and
    // the public IP were this server's claim about us; with it gone they are no
    // longer ours to assert. Kad still backs theApp.publicIP() if it is running,
    // which is what makes clearing safe here.
    setClientID(0);
    theApp.setPublicIP(0);
    // The server-observed IPv6 (and its reachability verdict) were this server's
    // observation of us; drop them too so a stale value can't outlive the session.
    theApp.clearPublicIPv6Observed();
    setIndexLink({});
}

void ServerConnect::setIndexLink(const QString& link)
{
    if (link == m_indexLink)
        return;
    const QString old = std::exchange(m_indexLink, link);
    if (!old.isEmpty() && theApp.ed3kIndexDrop)
        theApp.ed3kIndexDrop(old);
    // Connected server's node only. Other servers' links are known too (Server::ed3kLink):
    // the user can pick one as 2nd connection (ops::connectToIndexNode); may do so
    // automatically later, once ed3k is more mature
    if (!link.isEmpty() && theApp.ed3kIndexLink)
        theApp.ed3kIndexLink(link);
}

// ---------------------------------------------------------------------------
// Learned-metadata handlers (#14–#18) — push socket-copy state to the real entry
// ---------------------------------------------------------------------------

Server* ServerConnect::resolveListEntry(ServerSocket* socket)
{
    if (!socket || !theApp.serverList)
        return nullptr;
    return listEntryFor(socket->currentServer());   // the socket's throwaway copy
}

Server* ServerConnect::listEntryFor(const Server* copy) const
{
    if (!copy)
        return nullptr;
    // The copy keeps the entry's id, which neither an ident IP rewrite nor a
    // dual-stack merge changes. Fall back to IP (either family), then the address
    // string (a dynIP server whose numeric IP changed). MFC: GetServerByAddress().
    if (Server* entry = m_serverList.findById(copy->serverId()))
        return entry;
    if (Server* entry = m_serverList.findByIPTcp(copy->ipAddress(), copy->port()))
        return entry;
    return m_serverList.findByAddress(copy->address(), copy->port());
}

bool ServerConnect::retryWithoutObfuscation(Server* listServer)
{
    if (!listServer || m_config.cryptLayerRequired
        || !listServer->supportsObfuscationTCP() || listServer->triedCrypt())
        return false;

    listServer->setTriedCrypt(true);
    connectToServer(listServer, false, true /*noCrypt*/);
    return true;
}

bool ServerConnect::wantsIPv6Switch(const ServerSocket* socket, const Server* entry) const
{
    return m_config.preferIPv6OnLowID && socket && entry
        && socket->sessionAddress().isIPv4() && !entry->ipv6Address().isNull()
        && entry->hasBothFamilies() && !entry->ipv6SwitchFailed();
}

Address ServerConnect::otherFamilyFor(const ServerSocket* socket, const Server* listServer) const
{
    if (!m_connecting || !socket || !listServer || socket->tcpConnected()
        || socket->isFamilyFallback())
        return {};
    return listServer->otherFamilyAddress(socket->sessionAddress());
}

ServerConnect::NextDial ServerConnect::nextDialFor(const ServerSocket* socket,
                                                  const Server* listServer) const
{
    if (!m_connecting || !socket || !listServer || socket->tcpConnected())
        return {};
    if (const auto& left = socket->nextAddresses(); !left.empty())
        return {left.front(), std::vector<Address>(left.begin() + 1, left.end())};
    return {otherFamilyFor(socket, listServer), {}};
}

void ServerConnect::startHandover(bool closeFirst)
{
    Server* entry = m_serverList.findById(m_handoverServerId);
    if (m_handoverSocket)
        return;
    const bool recheck = m_handoverReason == HandoverReason::HighIdRecheck;
    if (!entry || !m_connected || !m_connectedSocket
        || listEntryFor(m_connectedSocket->currentServer()) != entry
        || (!recheck && !wantsIPv6Switch(m_connectedSocket, entry))) {
        m_handoverServerId = 0;
        if (recheck && closeFirst)
            finishRecheck(!isLowID());   // deferred retry found nothing left to do
        return;
    }
    const uint32 serverId = m_handoverServerId;
    // IPv6 switch: the server's IPv6. Recheck: the live session's address, but IPv4 when
    // that is IPv6 (only an IPv4 session gets a HighID)
    const Address session = m_connectedSocket->sessionAddress();
    const Address dial = !recheck            ? entry->ipv6Address()
                         : session.isIPv6() ? entry->ipv4Address()
                                            : session;

    if (closeFirst) {
        // One session per user hash and no takeover: go offline for the new login
        logInfo(QStringLiteral("%1: %2 refused a second session — closing the current one first")
                    .arg(handoverName(), entry->name()));
        m_connecting = true;
        m_singleConnecting = true;
        // our IPv4 outlives a re-login to the same server; an IPv6 login never reports it
        const uint32 keepIP = theApp.ed2kSessionIP();
        disconnect();
        m_handoverKeepIP = keepIP;
    }

    auto* socket = createServerSocket(false);
    m_handoverSocket = socket;
    m_handoverServerId = serverId;
    m_handoverLoginSent = false;
    m_handoverCloseFirst = closeFirst;

    uint32 timeout = m_config.connectionTimeout;
    if (thePrefs.proxySettings().useProxy)
        timeout = std::max<uint32>(timeout, CONNECTION_TIMEOUT);
    m_handoverTimer.start(static_cast<int>(timeout));

    logInfo(QStringLiteral("%1: dialing %2 (%3)")
                .arg(handoverName(), entry->name(), Endpoint(dial, entry->port()).toString()));
    socket->initProxySupport(thePrefs.proxySettings());
    socket->connectTo(*entry, false, dial, !recheck);
}

void ServerConnect::finishHandover(ServerSocket* socket)
{
    Server* entry = listEntryFor(socket->currentServer());
    const bool closeFirst = m_handoverCloseFirst;
    const HandoverReason reason = m_handoverReason;
    const QString name = handoverName();
    uint32 keepIP = m_handoverKeepIP;
    resetHandover();

    // Still up: the server let the two overlap (ed2k-server keeps the old socket), or
    // closed it for this login (eNode-go takeover) and we held it
    if (m_connected && m_connectedSocket) {
        keepIP = theApp.ed2kSessionIP();   // an IPv6 login never reports it
        destroySocket(m_connectedSocket);
        emit sessionHandedOver();
    }
    if (entry && reason == HandoverReason::IPv6Switch)
        entry->setIPv6SwitchFailed(false);
    logInfo(QStringLiteral("%1 to %2 complete%3")
                .arg(name, entry ? entry->name() : QString(),
                     closeFirst ? QString() : QStringLiteral(" without going offline")));

    // The ordinary login path makes it the live session
    m_connecting = true;
    connectionEstablished(socket);
    if (keepIP != 0 && theApp.ed2kSessionIP() == 0)
        theApp.setPublicIP(keepIP);
    if (reason != HandoverReason::HighIdRecheck)
        return;
    finishRecheck(!isLowID());
    // came over from IPv6 for the test and still LowID: back to IPv6, as after a login
    if (isLowID() && entry && wantsIPv6Switch(socket, entry)) {
        m_handoverServerId = entry->serverId();
        QTimer::singleShot(0, this, [this] {
            if (m_handoverSocket)
                return;   // another handover took over meanwhile
            m_handoverReason = HandoverReason::IPv6Switch;
            startHandover(false);
        });
    }
}

void ServerConnect::failHandover(ServerSocket* socket, const QString& reason)
{
    Server* entry = m_serverList.findById(m_handoverServerId);
    const bool closeFirst = m_handoverCloseFirst;
    const bool recheck = m_handoverReason == HandoverReason::HighIdRecheck;
    const QString name = handoverName();
    // eNode-go refuses a second session for the hash with a message and a close
    const bool refused = m_handoverLoginSent && socket->connectionState() == ServerConnState::ServerFull;
    // Any other failure after the login went out (timeout, reset): ed2k-server may have
    // taken it, and a taken login replaces the live session at once (no sources, new
    // 0x9F token, closed on its next frame). Log in again rather than keep it.
    const bool mayBeReplaced = m_handoverLoginSent && !refused;
    destroySocket(socket);   // resets the handover state
    // the server closed the old session for this login: nothing left to keep
    if (m_liveSessionClosed && m_connectedSocket) {
        destroySocket(m_connectedSocket);
        emit stateChanged();
    }

    if (m_connected && m_connectedSocket && mayBeReplaced)
        logInfo(QStringLiteral("%1 to %2: login sent, no answer — the server may have replaced the current session")
                    .arg(name, entry ? entry->name() : QString()));
    if (m_connected && m_connectedSocket && !mayBeReplaced) {
        if (!entry) {
            if (recheck)
                finishRecheck(!isLowID());
            return;
        }
        if (refused && !closeFirst) {
            m_handoverServerId = entry->serverId();
            QTimer::singleShot(0, this, [this] { startHandover(true); });
            return;
        }
        logInfo(QStringLiteral("%1 to %2 failed (%3) — %4")
                    .arg(name, entry->name(), reason,
                         recheck ? QStringLiteral("keeping the current session")
                                 : QStringLiteral("staying on IPv4")));
        if (recheck)
            finishRecheck(!isLowID());
        else
            entry->setIPv6SwitchFailed(true);
        return;
    }

    // The old session is gone already (or replaced): back to it
    setIndexLink({});
    if (!entry) {
        disconnect();
        stopConnectionTry();
        if (recheck)
            finishRecheck(false);
        return;
    }
    logWarning(QStringLiteral("%1 to %2 failed (%3) — reconnecting%4")
                   .arg(name, entry->name(), reason,
                        recheck ? QString() : QStringLiteral(" over IPv4")));
    if (!recheck)
        entry->setIPv6SwitchFailed(true);
    connectToServer(entry);
    if (recheck)
        finishRecheck(false);
}

void ServerConnect::resetHandover()
{
    m_handoverTimer.stop();
    m_handoverSocket = nullptr;
    m_handoverServerId = 0;
    m_handoverLoginSent = false;
    m_handoverCloseFirst = false;
    m_handoverKeepIP = 0;
}

QString ServerConnect::handoverName() const
{
    return m_handoverReason == HandoverReason::HighIdRecheck ? QStringLiteral("HighID recheck")
                                                             : QStringLiteral("IPv6 handover");
}

// ---------------------------------------------------------------------------
// HighID recheck (#156)
// ---------------------------------------------------------------------------

namespace {
constexpr qint64 kRecheckOpcodeIntervalMs  = 2 * 60 * 1000;    // eNode-go throttles at 120 s
constexpr qint64 kRecheckReloginIntervalMs = 10 * 60 * 1000;   // a re-login costs the server more
constexpr int    kRecheckAnswerTimeoutMs   = 30 * 1000;        // its dial-back takes <= ~4 s
} // namespace

bool ServerConnect::requestHighIdRecheck(const QString& why, bool portChanged)
{
    if (!m_connected || !m_connectedSocket || m_handoverSocket || isRecheckPending())
        return false;
    if (!portChanged && !isLowID())
        return false;
    const Server* live = m_connectedSocket->currentServer();
    Server* entry = listEntryFor(live);
    if (!live || !entry)
        return false;

    // Only an IPv4 session gets a HighID: from IPv6, log in over IPv4 in the background
    const bool fromIPv6 = m_connectedSocket->sessionAddress().isIPv6();
    if (fromIPv6 && entry->ipv4Address().isNull())
        return false;
    const bool viaOpcode = !fromIPv6 && (live->tcpFlags() & SrvTcpFlag::FirewallRecheck) != 0;
    // Each recheck that kept a LowID doubles the wait, up to 4x
    const qint64 interval = (viaOpcode ? kRecheckOpcodeIntervalMs : kRecheckReloginIntervalMs)
                            << std::min(m_recheckLowIdResults, 2);
    const qint64 now = m_elapsedTimer.elapsed();
    if (m_lastRecheckMs >= 0 && now - m_lastRecheckMs < interval) {
        logServerVerbose([&]() -> QString {
            return QStringLiteral("HighID recheck (%1) skipped: last one %2 s ago")
                .arg(argStr(why), argStr((now - m_lastRecheckMs) / 1000));
        });
        return false;
    }
    m_lastRecheckMs = now;

    if (viaOpcode) {
        SafeMemFile data;
        data.writeUInt16(loginTcpPort());
        auto packet = std::make_unique<Packet>(data);
        packet->opcode = OP_RECHECKFIREWALL;
        logInfo(QStringLiteral("HighID recheck (%1): asking %2 to test port %3 again")
                    .arg(argStr(why), argStr(entry->name()), argStr(loginTcpPort())));
        if (!sendPacket(std::move(packet)))
            return false;
        m_recheckAnswerTimer.start(kRecheckAnswerTimeoutMs);
        return true;
    }

    logInfo(QStringLiteral("HighID recheck (%1): logging in to %2 again%3 in the background")
                .arg(why, entry->name(), fromIPv6 ? QStringLiteral(" over IPv4") : QString()));
    m_handoverReason = HandoverReason::HighIdRecheck;
    m_handoverServerId = entry->serverId();
    startHandover(false);
    return m_handoverSocket != nullptr;
}

bool ServerConnect::isRecheckPending() const
{
    return m_recheckAnswerTimer.isActive()
        || (m_handoverSocket && m_handoverReason == HandoverReason::HighIdRecheck);
}

void ServerConnect::noteNetworkChanged()
{
    if (m_smartIdState != 0)
        logDebug(QStringLiteral("Smart LowID: network changed, earlier HighID no longer counts"));
    m_smartIdState = 0;
    m_evidenceArmed = false;
    m_preferredRetriedId = 0;
    m_portOpenAtMs = -1;
    m_netChangedAtMs = m_elapsedTimer.elapsed();
}

bool ServerConnect::notePortReachable(const QString& why)
{
    const qint64 now = m_elapsedTimer.elapsed();
    m_portOpenAtMs = now;
    // The watch (pref) rechecks at other times; this only covers a late port after a change
    if (!m_connected || !isLowID() || m_netChangedAtMs < 0 || now - m_netChangedAtMs > kNetChangeWindowMs)
        return false;
    return requestHighIdRecheck(why);
}

bool ServerConnect::portSeenOpen() const
{
    return m_portOpenAtMs >= 0 && m_elapsedTimer.elapsed() - m_portOpenAtMs <= kPortOpenEvidenceMs;
}

uint16 ServerConnect::loginTcpPort() const
{
    const uint16 mappedPort = theApp.mappedTcpPort();
    return mappedPort != 0 ? mappedPort : m_config.listenPort;
}

bool ServerConnect::syncServerIPv6()
{
    Server* live = ipv6UpdateTarget();
    if (!live)
        return false;
    // Same gate as the login tag: the server needs the unproven address to probe it
    const Address want = theApp.shouldAdvertisePublicIPv6ToServer() ? theApp.publicIPv6() : Address{};
    if (want == live->ipv6Told())
        return false;
    live->setIPv6Told(want);
    return sendIPv6Update(want, want.isNull() ? QStringLiteral("withdraw") : QStringLiteral("address changed"));
}

bool ServerConnect::ipv6PinholeOpened()
{
    Server* live = ipv6UpdateTarget();
    if (!live || !(live->tcpFlags() & SrvTcpFlag::Ipv6Probe))
        return false;
    const Address cur = theApp.publicIPv6();
    // Only a failed server probe of the address it holds is worth a second dial, once
    if (cur.isNull() || !(cur == live->ipv6Told()) || live->ipv6Repeated()
        || !theApp.publicIPv6ProbedUnreachable())
        return false;
    live->setIPv6Repeated();
    return sendIPv6Update(cur, QStringLiteral("pinhole opened, probe again"));
}

void ServerConnect::finishRecheck(bool highId)
{
    m_recheckAnswerTimer.stop();
    m_recheckLowIdResults = highId ? 0 : m_recheckLowIdResults + 1;
    if (!highId)
        logInfo(QStringLiteral("HighID recheck: still a LowID"));
    emit highIdRecheckFinished(highId);
}

void ServerConnect::applyServerFlags(ServerSocket* socket, uint32 tcpFlags)
{
    Server* entry = resolveListEntry(socket);
    if (!entry)
        return;
    entry->setTCPFlags(tcpFlags);
    // On an obfuscated connection reset the tried-crypt marker and default the TCP
    // obfuscation port to the server's own port when unset. MFC: ServerSocket.cpp:296-301.
    if ((tcpFlags & SrvTcpFlag::TcpObfuscation) != 0) {
        entry->setTriedCrypt(false);
        if (entry->obfuscationPortTCP() == 0)
            entry->setObfuscationPortTCP(entry->port());
    }
    theApp.serverList->notifyServerUpdated(entry);
}

void ServerConnect::onServerIdent(ServerSocket* socket, const uint8* serverHash,
                                  const QString& name, const QString& description)
{
    if (socket == m_connectedSocket && socket->currentServer())
        setIndexLink(socket->currentServer()->ed3kLink());
    Server* entry = resolveListEntry(socket);
    if (!entry)
        return;
    entry->setServerHash(serverHash);
    if (!name.isEmpty())
        entry->setName(name);
    entry->setDescription(description);
    // the socket parsed ST_META_API into its own copy of the server; an ident
    // without it clears what an earlier session (or server.met) left
    if (const Server* cur = socket->currentServer(); cur && cur != entry) {
        entry->setMetaApi(cur->metaApiUrl(), cur->metaApiPin());
        entry->setNatPort(cur->natPort());   // PR_NAT port of this session, never saved
        entry->setEd3kLink(cur->ed3kLink());
    }
    // A hash of "****" (0x2A2A2A2A) marks an eFarm server. MFC: ServerSocket.cpp:463-470.
    if (serverHash != nullptr
        && serverHash[0] == 0x2A && serverHash[1] == 0x2A
        && serverHash[2] == 0x2A && serverHash[3] == 0x2A
        && !entry->version().startsWith(QLatin1String("eFarm"))) {
        entry->setVersion(QStringLiteral("eFarm ") + entry->version());
    }
    theApp.serverList->notifyServerUpdated(entry);
}

void ServerConnect::onServerStatus(ServerSocket* socket, uint32 users, uint32 files)
{
    Server* entry = resolveListEntry(socket);
    if (!entry)
        return;
    entry->setUsers(users);
    entry->setFiles(files);
    theApp.serverList->notifyServerUpdated(entry);
}

void ServerConnect::onServerMessage(ServerSocket* socket, const QString& message)
{
    // 16.40+ servers batch several lines into one OP_SERVERMESSAGE. Parse each for
    // control markers before display. MFC: CServerSocket::ProcessPacket()
    // OP_SERVERMESSAGE — ServerSocket.cpp:170-232.
    //
    // The reference tokenises on _T("\r\n"), and CString::Tokenize treats that as a
    // SET OF CHARACTERS, not a substring — so it breaks on a lone \r or \n too.
    // Splitting on the literal "\r\n" missed servers that use bare newlines (eMule
    // Sunrise does), collapsing the whole greeting into one "line" so an ERROR or
    // [emDynIP:] marker after the first newline was never recognised.
    QString normalised = message;
    normalised.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    const QStringList lines = normalised.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    const QStringList& iter = lines.isEmpty() ? QStringList{message} : lines;

    Server* entry = resolveListEntry(socket);

    for (const QString& line : iter) {
        bool outputMessage = true;

        // "server version X.Y" — record the version, and still show the line. The
        // reference anchors this at the start of the line (_tcsnicmp(msg, ..., 14)),
        // so a server whose greeting merely mentions the phrase mid-sentence does
        // not overwrite the recorded version with the rest of that sentence.
        if (line.startsWith(QLatin1String("server version"), Qt::CaseInsensitive)) {
            QString ver = line.mid(14).trimmed();
            if (!ver.isEmpty() && entry) {
                // Normalise "16.4" to "16.04" as the reference does, so the server
                // list sorts and compares versions consistently.
                if (const auto dot = ver.indexOf(QLatin1Char('.')); dot > 0) {
                    bool majOk = false, minOk = false;
                    const uint maj = QStringView{ver}.left(dot).toUInt(&majOk);
                    const uint min = QStringView{ver}.mid(dot + 1).toUInt(&minOk);
                    if (majOk && minOk)
                        ver = QStringLiteral("%1.%2").arg(maj).arg(min, 2, 10, QLatin1Char('0'));
                }
                entry->setVersion(ver);
                theApp.serverList->notifyServerUpdated(entry);
            }
        } else if (line.startsWith(QLatin1String("ERROR"))) {
            // Case-sensitive, matching the reference's _tcsncmp. Diverted to the log
            // (with the server identified) and never echoed into the info pane.
            logError(serverMessageLogLine(QStringLiteral("ERROR"), entry, socket, line.mid(5)));
            outputMessage = false;
        } else if (line.startsWith(QLatin1String("WARNING"))) {
            logWarning(serverMessageLogLine(QStringLiteral("WARNING"), entry, socket, line.mid(7)));
            outputMessage = false;
        }

        // "[emDynIP: host]" — refresh the server's dynamic DN and collapse any
        // duplicate entries that now share it. Only accept a real DN, not an IP.
        // The marker is consumed for its side effect but the line is still shown,
        // as in the reference (bOutputMessage is left untouched here).
        const qsizetype dynStart = line.indexOf(QLatin1String("[emDynIP:"));
        if (dynStart >= 0) {
            const qsizetype dynEnd = line.indexOf(QLatin1Char(']'), dynStart);
            if (dynEnd > dynStart) {
                const QString dynField = line.mid(dynStart + 9, dynEnd - (dynStart + 9)).trimmed();
                // parseHostPort strips an optional ":port" without truncating an IPv6
                // literal at its first colon (which used to leave e.g. "2001", a string
                // QHostAddress rejects — so it was stored as if it were a hostname).
                QString dn = dynField;
                if (const auto hp = parseHostPort(dynField); hp)
                    dn = hp->host;
                if (!dn.isEmpty() && Address::fromString(dn).isNull() && entry) {
                    if (entry->dynIP() != dn) {
                        entry->setDynIP(dn);
                        theApp.serverList->removeDuplicatesByAddress(entry);
                        theApp.serverList->notifyServerUpdated(entry);
                    }
                }
            }
        }

        if (!outputMessage)
            continue;

        // First displayed line of this connection opens a new block in the pane:
        // a blank separator plus a timestamped, blue "connection established"
        // header. MFC: m_bStartNewMessageLog — ServerSocket.cpp:234-245.
        if (socket && socket->startNewMessageLog()) {
            socket->clearStartNewMessageLog();
            emit serverMessageReceived(ServerMsgType::Info, QString{});
            if (const Server* srv = socket->currentServer()) {
                // MFC: "<time>: Connection established on: <listname> (<addr>:<port>)"
                // — ServerSocket.cpp:238-244. The obfuscated variant reports the
                // obfuscation port, which is the one actually connected.
                const bool obfu = socket->isObfuscating();
                emit serverMessageReceived(
                    ServerMsgType::Success,
                    QStringLiteral("%1: %2 %3 (%4)")
                        .arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")),
                             obfu ? tr("Connection established on (obfuscated):")
                                  : tr("Connection established on:"),
                             srv->name().isEmpty() ? srv->address() : srv->name(),
                             Endpoint(socket->sessionAddress(),
                                      obfu ? srv->obfuscationPortTCP() : srv->port()).toString()));
            }
        }

        emit serverMessageReceived(ServerMsgType::Info, line);
    }
}

QString ServerConnect::serverMessageLogLine(const QString& prefix, const Server* entry,
                                            const ServerSocket* socket, const QString& body)
{
    // MFC: "%s %s (%s:%u) - %s" — ServerSocket.cpp:189-201. The prefix is stripped
    // from the body and any leading " :" separator trimmed off with it.
    const Server* srv = entry ? entry : (socket ? socket->currentServer() : nullptr);
    QString rest = body;
    while (!rest.isEmpty() && (rest.front() == QLatin1Char(' ') || rest.front() == QLatin1Char(':')))
        rest.remove(0, 1);

    return QStringLiteral("%1 %2 (%3) - %4")
        .arg(prefix,
             srv && !srv->name().isEmpty() ? srv->name() : tr("Server"),
             srv ? srv->addressWithPort() : QString{},
             rest.trimmed());
}

// ---------------------------------------------------------------------------
// Socket creation
// ---------------------------------------------------------------------------

ServerSocket* ServerConnect::createServerSocket(bool manualSingleConnect)
{
    auto* socket = new ServerSocket(manualSingleConnect, this);
    m_openSockets.push_back(socket);

    // Connect signals from this socket using lambda captures for sender identification
    connect(socket, &ServerSocket::connectionStateChanged, this,
            [this, socket](ServerConnState state) {
                onConnectionStateChanged(socket, state);
            });

    connect(socket, &ServerSocket::connectionFailed, this,
            [this, socket](ServerConnState reason) {
                onConnectionFailed(socket, reason);
            });

    // Parse server messages for [emDynIP], "server version X.Y" and ERROR/WARNING
    // before display (#17), then re-emit the surviving text for the GUI.
    connect(socket, &ServerSocket::serverMessage, this,
            [this, socket](const QString& msg) { onServerMessage(socket, msg); });

    connect(socket, &ServerSocket::loginReceived, this,
            [this, socket](uint32 clientID, uint32 tcpFlags, uint32 serverReportedIP) {
                onLoginReceived(socket, clientID, tcpFlags, serverReportedIP);
            });

    connect(socket, &ServerSocket::foundSourcesReceived, this,
            [](const uint8* data, uint32 size, bool obfuscated) {
                if (thePrefs.wantsSourceExchangeLog() && size >= 17)
                    logDebug([&]() -> QString { return QStringLiteral("SXRecv: Server source response; Count=%1, File=%2")
                                 .arg(data[16]).arg(md4str(data)); });
                if (theApp.downloadQueue)
                    theApp.downloadQueue->addServerSourceResult(data, size, obfuscated);
            });

    // Servers a connected server advertises (OP_SERVERLIST). Gated on the pref,
    // matching MFC (CServerSocket::ProcessPacket, GetAddServersFromServer()).
    connect(socket, &ServerSocket::serverListReceived, this,
            [](const uint8* data, uint32 size) {
                if (theApp.serverList && thePrefs.addServersFromServer())
                    theApp.serverList->addServersFromPacket(data, size);
            });

    // Learned server metadata (name/description/version — #15, user/file counts —
    // #16) reaches only the socket's throwaway copy; wire it to the persistent list
    // entry. MFC: CServerSocket::ProcessPacket() — ServerSocket.cpp:390-397,463-470.
    connect(socket, &ServerSocket::serverIdentReceived, this,
            [this, socket](const uint8* serverHash, uint32 /*ip*/, uint16 /*port*/,
                           const QString& name, const QString& description) {
                onServerIdent(socket, serverHash, name, description);
            });

    // Dual-stack: the ident named the server's other address — one row per server.
    connect(socket, &ServerSocket::serverAddressLearned, this,
            [this, socket](const Address& addr) {
                Server* entry = resolveListEntry(socket);
                if (!entry)
                    return;
                m_serverList.attachAddress(entry, addr);
                // The IPv6 arrived after an accepted IPv4 LowID. Deferred: we are
                // inside this socket's packet handler.
                if (socket == m_connectedSocket && m_connected && isLowID() && !m_handoverSocket
                    && wantsIPv6Switch(socket, entry)) {
                    QTimer::singleShot(0, this, [this, id = entry->serverId()] {
                        if (m_handoverSocket || !m_connected || !isLowID())
                            return;
                        logInfo(QStringLiteral("Low ID over IPv4 — moving to the server's IPv6 address in the background"));
                        m_handoverReason = HandoverReason::IPv6Switch;
                        m_handoverServerId = id;
                        startHandover(false);
                    });
                }
            });

    connect(socket, &ServerSocket::serverStatusReceived, this,
            [this, socket](uint32 users, uint32 files) {
                onServerStatus(socket, users, files);
            });

    // A resolved dynIP server: store the IP on the list entry and collapse its IP
    // twins (MFC: CServerSocket::OnHostNameResolved — ServerSocket.cpp:79), plus
    // same-DN duplicates (#18, RemoveDuplicatesByAddress).
    connect(socket, &ServerSocket::dynIPResolved, this,
            [this, socket](const Address& addr, const QString& hostname) {
                const Server* connected = socket->currentServer();
                if (!connected)
                    return;
                if (Server* entry = m_serverList.applyResolvedIP(hostname, connected->port(), addr))
                    m_serverList.removeDuplicatesByAddress(entry);
            });

    // Resolved into the IP filter: delete the entry. Look up by DN — the socket copy
    // has no IP yet. MFC: CServerSocket::OnHostnameResolved() — ServerSocket.cpp:91.
    connect(socket, &ServerSocket::dynIPFiltered, this,
            [this, socket](const Address& /*addr*/) {
                const Server* connected = socket->currentServer();
                if (!connected)
                    return;
                if (Server* entry = listEntryFor(connected))
                    m_serverList.removeServer(entry);
            });

    connect(socket, &ServerSocket::searchResultReceived,
            this,   &ServerConnect::searchResultReceived);

    // NAT rendezvous notices: only from the live session.
    connect(socket, &ServerSocket::natPacketReceived, this,
            [this, socket](uint8 opcode, const QByteArray& payload) {
                if (socket == m_connectedSocket)
                    emit natServerPacket(opcode, payload);
            });

    // Only the live session's callbacks are ours to attribute.
    connect(socket, &ServerSocket::callbackFailed, this, [this, socket] {
        if (socket == m_connectedSocket && theApp.clientList)
            theApp.clientList->serverCallbackFailed(socket->currentServer());
    });

    // A refused OP_IPV6_CALLBACK_REQUEST (ed2k-server#62) or OP_CALLBACKREQUEST (#63).
    // Reasons 1-3 answer only the IPv6 request: they are about us, not the peer, and hold
    // until the next ident: stop asking this server till then. The source itself goes on
    // to its next route at once.
    connect(socket, &ServerSocket::callbackRefused, this,
            [this, socket](uint32 targetID, uint8 reason) {
                if (socket != m_connectedSocket)
                    return;
                if (reason == IPV6CB_REFUSED_NOT_OFFERED || reason == IPV6CB_REFUSED_REQUESTER_HIGHID
                    || reason == IPV6CB_REFUSED_UNVERIFIED) {
                    if (Server* live = socket->currentServer())
                        live->setIPv6CallbackOffered(false);
                }
                if (theApp.clientList)
                    theApp.clientList->serverCallbackRefused(targetID, reason, socket->currentServer());
            });

    connect(socket, &ServerSocket::callbackRequested, this,
            [](uint32 clientIP, uint16 clientPort, const uint8* cryptData, uint32 cryptSize) {
                if (!theApp.clientList)
                    return;
                if (theApp.clientList->isBannedClient(Address::fromNetworkOrder(clientIP)))
                    return;

                auto* client = theApp.clientList->findByConnIP(clientIP, clientPort);
                if (!client) {
                    // The requester's IP is its user ID (network order, ed2kID). With 0 there
                    // it reads as LowID and is never dialled. MFC ServerSocket.cpp:536.
                    client = new UpDownClient(clientPort, clientIP, 0, 0, nullptr, true);
                    theApp.clientList->addClient(client);
                }

                // Apply crypt options if present (options[1] + hash[16] = 17 bytes)
                if (cryptData && cryptSize >= 17) {
                    uint8 byCryptOptions = cryptData[0];
                    const uint8* userHash = cryptData + 1;
                    if (client->hasValidHash()) {
                        if (md4equ(client->userHash(), userHash)) {
                            client->setConnectOptions(byCryptOptions, true, false);
                        } else {
                            // Userhash mismatch — the real hash is unknown, so drop
                            // all crypt-layer flags defensively (options=0, no
                            // encryption). MFC: CServerSocket — ServerSocket.cpp:553-556.
                            client->setConnectOptions(0, false, false);
                        }
                    } else {
                        client->setUserHash(userHash);
                        client->setConnectOptions(byCryptOptions, true, false);
                    }
                }

                client->tryToConnect();
            });

    // IPv6 LowID callback (ed2k-server#62): we opted in, and the server relays the
    // dialled-back IPv6 endpoint of a LowID requester; we connect back over IPv6 exactly as
    // the classic 0x35 handler does over IPv4, crypt trailer included.
    connect(socket, &ServerSocket::callbackRequestedIPv6, this,
            [](const Endpoint& requester, const uint8* cryptData, uint32 cryptSize) {
                if (!theApp.clientList)
                    return;
                const Address& addr = requester.address();
                if (theApp.clientList->isBannedClient(addr))
                    return;

                // clientID=1 = LowID marker (no IPv4). setUserAddress points both
                // userAddress and connectAddress at the IPv6 so tryToConnect dials v6.
                auto* client = new UpDownClient(requester.port(), 1, 0, 0, nullptr);
                client->setUserAddress(addr);
                client->setUserIPv6(addr);
                client->setOpenIPv6(true);
                // <options 1><user hash 16>, as in 0x35: the hash keys the obfuscation
                if (cryptData && cryptSize >= 17) {
                    client->setUserHash(cryptData + 1);
                    client->setConnectOptions(cryptData[0], true, false);
                }
                theApp.clientList->addClient(client);
                client->tryToConnect();
            });

    return socket;
}

Server* ServerConnect::ipv6UpdateTarget() const
{
    if (!m_connected || !m_connectedSocket || m_connectedSocket->sessionAddress().isIPv6())
        return nullptr;
    Server* live = m_connectedSocket->currentServer();
    return live && live->supportsIPv6Update() ? live : nullptr;
}

bool ServerConnect::sendIPv6Update(const Address& addr, const QString& why)
{
    SafeMemFile data;
    std::array<uint8, 16> raw{};
    if (addr.isIPv6())
        raw = addr.ipv6Bytes();
    data.write(raw.data(), raw.size());
    auto packet = std::make_unique<Packet>(data);
    packet->opcode = OP_IPV6_UPDATE;
    logInfo(QStringLiteral("IPv6: telling %1 our address (%2): %3")
                .arg(m_connectedSocket->currentServer()->name(), why,
                     addr.isNull() ? QStringLiteral("none") : addr.toString()));
    return sendPacket(std::move(packet));
}

bool ServerConnect::isPreferredServer(const Server* entry) const
{
    return entry && (entry->preference() == ServerPriority::High
                     || (m_lastLoginServerId != 0 && entry->serverId() == m_lastLoginServerId));
}

// ---------------------------------------------------------------------------
// Parked session tokens (eNode-go takeover)
// ---------------------------------------------------------------------------

namespace {
// eNode-go reaps a silent session after tcp.disconnectTimeout (3600 s default): the
// token cannot take over anything older. A stale one is only ignored by the server.
constexpr qint64 kParkedTokenMaxAgeMs = 60 * 60 * 1000;
} // namespace

void ServerConnect::parkSessionToken(const ServerSocket* socket)
{
    const Server* copy = socket ? socket->currentServer() : nullptr;
    if (!copy || !copy->hasNatToken())
        return;
    const Server* entry = listEntryFor(copy);
    if (!entry)
        return;
    m_parkedTokens[entry->serverId()] = ParkedToken{copy->natToken(), socket->isObfuscating(),
                                                    m_elapsedTimer.elapsed()};
    logServerVerbose([&]() -> QString { return QStringLiteral("Parked session token of %1 for the next login")
                         .arg(entry->name()); });
}

const std::array<uint8, 16>* ServerConnect::parkedTokenFor(const ServerSocket* socket) const
{
    const Server* entry = socket ? listEntryFor(socket->currentServer()) : nullptr;
    if (!entry)
        return nullptr;
    const auto it = m_parkedTokens.find(entry->serverId());
    if (it == m_parkedTokens.end()
        || m_elapsedTimer.elapsed() - it->second.atMs > kParkedTokenMaxAgeMs)
        return nullptr;
    // never over a plainer link than the one it came on
    if (it->second.obfuscated && !socket->isObfuscating())
        return nullptr;
    return &it->second.token;
}

QString ServerConnect::failureText(const ServerFailure& failure)
{
    using Reason = ServerFailure::Reason;
    switch (failure.reason) {
    case Reason::ConnectionRefused:     return QStringLiteral("connection refused");
    case Reason::DnsResolution:         return QStringLiteral("name not resolved");
    case Reason::LocalBindInterface:    return QStringLiteral("network problem on our side (interface, route or proxy)");
    case Reason::TimeoutUnreachable:    return QStringLiteral("no answer (timeout)");
    case Reason::ProtocolRejection:     return QStringLiteral("closed by the server");
    case Reason::EstablishedDisconnect: return QStringLiteral("connection dropped");
    case Reason::TransportOther:        return QStringLiteral("network error");
    case Reason::None:                  break;
    }
    return QStringLiteral("unknown reason");
}

QString ServerConnect::lostConnectionText(const ServerSocket& socket, const Server& server, qint64 loginAtMs)
{
    QString text = QStringLiteral("Lost connection to %1 (%2)").arg(server.name(), socket.dialEndpoint().toString());
    const qint64 upMs = loginAtMs > 0 ? QDateTime::currentMSecsSinceEpoch() - loginAtMs : -1;
    if (upMs >= 0)
        text += QStringLiteral(" after %1").arg(formatDuration(std::chrono::seconds(upMs / 1000)));
    const ServerFailure& failure = socket.lastFailure();
    if (failure.isSet())
        text += QStringLiteral(": ") + failureText(failure);
    // Closed by the server soon after our OP_OFFERFILES: the usual reason is the list itself
    const uint64 offerTick = theApp.sharedFileList ? theApp.sharedFileList->lastServerOfferMs() : 0;
    if (failure.reason == ServerFailure::Reason::ProtocolRejection && upMs >= 0 && offerTick != 0) {
        const uint64 sinceOfferMs = getTickCount() - offerTick;
        if (sinceOfferMs <= static_cast<uint64>(upMs) && sinceOfferMs < 2 * 60 * 1000)
            text += QStringLiteral(", %1 s after we sent our shared files list. Servers close on clients sharing "
                                   "files they do not accept, and some ban them for a while (see the server's "
                                   "messages)")
                        .arg(sinceOfferMs / 1000);
    }
    return text;
}

} // namespace eMule
