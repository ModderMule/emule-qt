#pragma once

/// @file ListenSocket.h
/// @brief TCP server accepting incoming peer connections — replaces MFC CListenSocket.
///
/// Uses QTcpServer instead of CAsyncSocketEx. Manages connection pool,
/// rate limiting, and connection state statistics.

#include "net/AddressLogLimiter.h"
#include "net/ListenAddressSet.h"
#include "net/ProxiedPeerCheck.h"
#include "utils/Types.h"

#include <QTcpServer>
#include <QElapsedTimer>

#include <list>
#include <memory>
#include <vector>

namespace eMule {

class ClientReqSocket;
class StreamTransport;
enum class PeerSocketState : uint8;

// ---------------------------------------------------------------------------
// ListenSocket
// ---------------------------------------------------------------------------

/// TCP server that accepts incoming peer-to-peer connections.
///
/// Each incoming connection creates a ClientReqSocket. Provides
/// connection pool management, rate limiting, and statistics.
/// A whole selected interface listens on each of its addresses (#190): this server on the
/// first, a helper server per further one; all accept the same way.
class ListenSocket : public QTcpServer, public ListenAddressSet {
    Q_OBJECT

public:
    explicit ListenSocket(QObject* parent = nullptr);
    ~ListenSocket() override;

    /// Start listening on the specified port.
    bool startListening(uint16 port);

    /// Stop listening and close all connections.
    void stopListening();

    /// Rebind to a new port (for port change).
    bool rebind(uint16 port);

    /// Follow the listen addresses of now (BindAddress::listenAddresses()): the ones
    /// that stay keep listening. True when the bound addresses changed.
    bool syncAddresses(const QList<QHostAddress>& addresses);

    /// Periodic maintenance (timeout checks, cleanup).
    void process();

    // -- Connection management -----------------------------------------------

    /// Register a socket in the connection pool.
    void addSocket(ClientReqSocket* socket);

    /// Remove a socket from the connection pool.
    void removeSocket(ClientReqSocket* socket);

    /// Check if a socket is in the pool.
    [[nodiscard]] bool isValidSocket(ClientReqSocket* socket) const;

    /// Close and delete all sockets.
    void killAllSockets();
    /// Disconnect every peer socket the normal way (clients are told).
    void disconnectAll(const QString& reason);

    /// Whether too many connections are open (for rate limiting).
    [[nodiscard]] bool tooManySockets(bool ignoreInterval = false) const;

    /// An accepted NAT-T stream (QUIC): handled like an accepted TCP connection.
    void adoptTransport(std::shared_ptr<StreamTransport> transport);

    /// Record a new connection attempt, inbound or outbound, for rate tracking.
    void addConnection();

    /// A pooled socket moved between Other / Half / Complete: keeps the half-open
    /// count the dial limiter reads (MFC CClientReqSocket::SetConState).
    void noteSocketState(PeerSocketState from, PeerSocketState to);

    /// Send a port test reply.
    bool sendPortTestReply(char result, bool doDisconnect = false);

    // -- Statistics -----------------------------------------------------------

    /// Count the pooled sockets by transport state.
    void recalculateStats();

    /// Once a second: active / peak count and the running average the per-5-s
    /// limit scales by.
    void updateConnectionsStatus();

    [[nodiscard]] uint32 openSockets() const { return static_cast<uint32>(m_socketList.size()); }
    /// RAM the pooled sockets hold in buffers and send queues.
    [[nodiscard]] uint64 bufferedBytes() const;
    [[nodiscard]] uint32 maxConnectionReached() const { return m_maxConnectionReached; }
    [[nodiscard]] bool isAcceptPaused() const { return m_acceptPaused; }
    [[nodiscard]] uint32 peakConnections() const { return m_peakConnections; }
    [[nodiscard]] uint32 totalConnectionChecks() const { return m_totalConnectionChecks; }
    [[nodiscard]] float  averageConnections() const { return m_averageConnections; }
    [[nodiscard]] uint32 activeConnections() const { return m_activeConnections; }
    [[nodiscard]] uint16 connectedPort() const { return m_port; }
    [[nodiscard]] uint32 totalHalfOpen() const { return m_nHalfOpen; }
    [[nodiscard]] uint32 totalComplete() const { return m_nComplete; }

    /// Connection rate modifier (for MAXCONPER5SEC scaling).
    [[nodiscard]] float maxConPerFiveModifier() const;

signals:
    /// New incoming connection accepted.
    void newClientConnection(eMule::ClientReqSocket* socket);

protected:
    void incomingConnection(qintptr socketDescriptor) override;

    BindResult bindOne(const QHostAddress& address, uint16 port, QString& error) override;
    void closeOne(const QHostAddress& address) override;
    [[nodiscard]] uint16 portOf(const QHostAddress& address) const override;
    [[nodiscard]] QString setName() const override { return QStringLiteral("TCP listener"); }

private:
    class Extra;
    friend class Extra;

    /// Listen and pin @p server; Later when the address is not usable yet.
    BindResult listenOn(QTcpServer& server, const QHostAddress& address, uint16 port, QString& error);
    void pauseAll();
    void resumeAll();
    /// QTcpServer pauses itself on a failed accept() and never resumes: we do.
    void watchAcceptErrors(QTcpServer& server);

    /// Servers of the further addresses
    std::vector<std::unique_ptr<QTcpServer>> m_extras;

    /// Filter, ban, register and announce an accepted socket (TCP or transport).
    void admitAccepted(ClientReqSocket* reqSocket);

    std::list<ClientReqSocket*> m_socketList;

    uint16 m_port = 0;
    bool m_listening = false;

    // Rate limiting
    uint16 m_openSocketsInterval = 0;
    uint16 m_processTickCount = 0;
    uint32 m_maxConnectionReached = 0;
    bool m_acceptPaused = false;   ///< at the hard limit; process() resumes
    bool m_acceptFailed = false;   ///< accept() failed (out of descriptors); process() resumes
    bool m_acceptedSinceError = false;
    bool m_acceptErrorLogged = false;   ///< once until a peer gets in
    [[nodiscard]] bool serverIsConnecting() const;

    // Statistics
    uint32 m_peakConnections = 0;
    uint32 m_totalConnectionChecks = 0;
    float  m_averageConnections = 0.0f;
    uint32 m_activeConnections = 0;
    uint32 m_nHalfOpen = 0;
    uint32 m_nComplete = 0;
    int    m_pendingConnections = 0;

    // Connection state counters [Other, Half, Complete]
    uint16 m_connectionStates[3]{0, 0, 0};

    QElapsedTimer m_elapsedTimer;
    AddressLogLimiter m_bannedLog;   ///< a banned peer retries every second
    ProxiedPeerCheck m_proxiedPeers;   ///< docker-proxy hides peer addresses
};

} // namespace eMule
