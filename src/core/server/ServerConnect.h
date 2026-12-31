#pragma once

/// @file ServerConnect.h
/// @brief ED2K server connection state machine — modern C++23 replacement for MFC CServerConnect.
///
/// Manages simultaneous connection attempts to ED2K servers, auto-reconnect
/// logic, keep-alive pings, and login packet construction. Decoupled from
/// GUI and global state via Qt signals and a configuration struct.

#include "server/Server.h"
#include "server/ServerMsgType.h"
#include "net/ServerSocket.h"
#include "net/UDPSocket.h"
#include "net/Packet.h"
#include "utils/Types.h"
#include "utils/Opcodes.h"

#include <QElapsedTimer>
#include <QObject>
#include <QTimer>

#include <array>
#include <map>
#include <memory>
#include <vector>

class tst_DownloadQueue;  // fwd-decl for the white-box unit-test friend below
class tst_KadSearch;

namespace eMule {

class ServerList;

// ---------------------------------------------------------------------------
// Retry interval (seconds) — matching original CS_RETRYCONNECTTIME
// ---------------------------------------------------------------------------

inline constexpr int kRetryConnectTimeSec = 30;
/// Not MFC: auto-connect leaves out a server that refused the login for this long
inline constexpr uint32 kBannedHoldMin = 60;
inline constexpr uint32 kFullHoldMin = 5;

// ---------------------------------------------------------------------------
// Configuration struct — replaces thePrefs coupling
// ---------------------------------------------------------------------------

/// Runtime configuration for ServerConnect, bridged from Preferences at the
/// application level.  Keeps the core class testable without a full prefs DB.
struct ServerConnectConfig {
    // -- Connection behaviour --
    bool safeServerConnect = true;       ///< Limit to 1 concurrent attempt.
    bool autoConnectStaticOnly = false;  ///< Only auto-connect to static servers.
    bool useServerPriorities = true;     ///< Sort by priority before connecting.
    bool reconnectOnDisconnect = true;   ///< Auto-reconnect on unexpected disconnect.
    bool addServersFromServer = false;   ///< Request server list after login.

    // -- Encryption --
    bool cryptLayerPreferred = false;    ///< Prefer obfuscated connections.
    bool cryptLayerRequired = false;     ///< Require obfuscation (reject plain).
    bool cryptLayerEnabled = false;      ///< Support encryption layer.

    // -- Keep-alive --
    uint32 serverKeepAliveTimeout = 0;   ///< Keep-alive interval (ms), 0 = disabled.

    // -- Login credentials --
    std::array<uint8, 16> userHash{};    ///< Our user hash for the login packet.
    QString userNick;                    ///< Display name sent to the server.
    uint16 listenPort = 4662;            ///< Our TCP listening port.

    // -- Version encoding --
    /// Pre-built CT_EMULE_VERSION tag value:
    ///   (versionMajor << 17) | (versionMinor << 10) | (versionUpdate << 7)
    uint32 emuleVersionTag = 0;

    // -- Network --
    QString bindAddress;                 ///< Explicit bind address (empty = auto).

    // -- Timeouts --
    uint32 connectionTimeout = CONSERVTIMEOUT; ///< Per-socket timeout (ms).

    // -- Smart LowID --
    bool smartLowIdCheck = true;  ///< Try another server on LowID assignment.
    bool preferIPv6OnLowID = false; ///< Redial a dual-stack server over IPv6 when IPv4 gave a LowID.

    // -- NAT traversal --
    bool natTraversal = true;     ///< LowID<->LowID rendezvous (login tag/bit).
};

// ---------------------------------------------------------------------------
// ServerConnect
// ---------------------------------------------------------------------------

/// Manages the ED2K server connection lifecycle.
///
/// Creates ServerSocket instances for connection attempts, tracks them,
/// handles login on successful TCP handshake, retry on failure, and
/// periodic keep-alive pings.  All GUI feedback is via Qt signals.
class ServerConnect : public QObject {
    Q_OBJECT

    // White-box access for the DownloadQueue unit test — it flips the connected
    // flag to exercise the global-UDP-source rotation without a live handshake.
    friend class ::tst_DownloadQueue;
    friend class ::tst_KadSearch;

public:
    /// TCP keep-alive while the server wakes us for PR_NAT (no UDP keepalives then).
    static constexpr uint64 kNatWakeKeepAliveMs = 20 * 60 * 1000;
    /// Keep-alive even when disabled: servers drop a client silent for 60 min (eNode-go).
    static constexpr uint64 kIdleKeepAliveMs = 58 * 60 * 1000;

    /// Effective keep-alive interval (ms) for the configured value; never 0.
    [[nodiscard]] static uint64 keepAliveInterval(uint64 configured, bool natWake);

    explicit ServerConnect(ServerList& serverList, QObject* parent = nullptr);
    ~ServerConnect() override;

    ServerConnect(const ServerConnect&) = delete;
    ServerConnect& operator=(const ServerConnect&) = delete;

    // -- Configuration --------------------------------------------------------

    void setConfig(const ServerConnectConfig& config);
    [[nodiscard]] const ServerConnectConfig& config() const { return m_config; }

    // -- UDP socket -----------------------------------------------------------

    void setUDPSocket(UDPSocket* socket);
    [[nodiscard]] bool isUDPSocketAvailable() const { return m_udpSocket != nullptr; }

    // -- Connection management ------------------------------------------------

    /// Auto-connect to the best available server.
    void connectToAnyServer(size_t startAt = 0, bool prioSort = true,
                            bool isAuto = true, bool noCrypt = false);

    /// Connect to a specific server. @p dialAddress picks one of a dual-stack
    /// server's addresses (the other-family retry); null = preferred family.
    /// @p nextAddresses: of a dynIP name, the ones left after @p dialAddress.
    void connectToServer(Server* server, bool multiconnect = false, bool noCrypt = false,
                         const Address& dialAddress = {}, std::vector<Address> nextAddresses = {});

    /// Abort all pending connection attempts.
    void stopConnectionTry();

    /// Disconnect from the current server.
    bool disconnect();

    /// Internet down (ConnectionChecker): no retry timer and no reconnect after a
    /// drop while held. A manual connect still goes through.
    void setOfflineHold(bool held);

    // -- Packet sending -------------------------------------------------------

    /// Send a TCP packet to the connected server (or a specific socket).
    bool sendPacket(std::unique_ptr<Packet> packet, ServerSocket* to = nullptr);

    /// Send a UDP packet to a server.
    bool sendUDPPacket(std::unique_ptr<Packet> packet, const Server& host,
                       uint16 specialPort = 0);

    /// Send raw, pre-built UDP bytes to a server unencrypted (obfuscated crypt-ping).
    bool sendRawUDPPacket(const Server& host, uint16 specialPort,
                          const uint8* data, uint32 size);
    bool sendRawUDPPacket(const Endpoint& dest, const uint8* data, uint32 size);

    // -- State queries --------------------------------------------------------

    [[nodiscard]] bool isConnecting() const    { return m_connecting; }
    [[nodiscard]] bool isConnected() const     { return m_connected; }
    [[nodiscard]] bool isSingleConnect() const { return m_singleConnecting; }
    /// Every server was tried; waiting out the pause before the next pass.
    [[nodiscard]] bool isRetryPending() const  { return m_retryTimer.isActive(); }
    [[nodiscard]] uint32 clientID() const      { return m_clientID; }
    /// When the current session got its ID (epoch ms), 0 while logged out.
    [[nodiscard]] qint64 loginAtMs() const     { return m_loginAtMs; }

    [[nodiscard]] bool isLowID() const;
    void setClientID(uint32 newid);

    /// Get the server we are currently connected to, or nullptr.
    [[nodiscard]] Server* currentServer() const;
    /// The address the live session dialed (a dual-stack server has two); null when offline.
    [[nodiscard]] Address sessionAddress() const;
    /// OP_IDCHANGE bytes 12-15 may become our public IP. The server's own address counts
    /// only when @p knownIP (Kad / server votes) already says so: see the definition.
    [[nodiscard]] static bool acceptReportedIP(uint32 reportedIP, const Address& session,
                                               const Server* server, uint32 knownIP);
    /// Connected to @p server, or a single connect to it is under way.
    [[nodiscard]] bool isConnectedOrConnectingTo(const Server* server) const;

    [[nodiscard]] uint32 localIP() const { return m_localIP; }

    /// True if IP:port matches our currently connected server.
    [[nodiscard]] bool isLocalServer(uint32 ip, uint16 port) const;

    /// True if we are attempting a connection to a server with this IP.
    [[nodiscard]] bool awaitingTestFromIP(uint32 ip) const;

    /// A background login (IPv6 handover, HighID recheck) waits for the server's answer.
    [[nodiscard]] bool isHandoverLoggingIn() const;
    /// A background login to the live session's server is out: the server may have
    /// replaced the live session (new 0x9F token) before we see the answer.
    [[nodiscard]] bool isReloginPending() const;

    // -- HighID recheck (#156) ------------------------------------------------

    /// The port looks reachable now, or the mapped port changed: get a fresh ID from
    /// the live server without going offline. eNode-go (FirewallRecheck flag): one
    /// OP_RECHECKFIREWALL; others: a background re-login to the same server. An IPv6
    /// session always re-logs in over IPv4 (only IPv4 gets a HighID), back to IPv6 on a LowID.
    /// @return false when nothing started (offline, HighID w/o port change, throttled, busy,
    ///         IPv6 session to a server without IPv4)
    bool requestHighIdRecheck(const QString& why, bool portChanged = false);
    /// A recheck was sent or a recheck re-login runs.
    [[nodiscard]] bool isRecheckPending() const;

    // -- Port opens late after a network change (#156) -------------------------

    /// Port open evidence counts this long for the smart-LowID choice.
    static constexpr qint64 kPortOpenEvidenceMs = 5 * 60 * 1000;
    /// After a network change or the start (OS firewall prompt, late port mapping), evidence
    /// rechecks a LowID even without the watch pref.
    static constexpr qint64 kNetChangeWindowMs = 10 * 60 * 1000;

    /// Interface changed or internet came back: the port (VPN forward) may open only a
    /// while later. Drops the HighID seen before: a LowID now is our port, not the
    /// server's test, so it is kept (no smart-LowID bounce) and rechecked on evidence.
    void noteNetworkChanged();
    /// Something got in from outside (inbound peer, Kad, port test). Remembered for the
    /// smart-LowID choice; with a LowID shortly after a network change or the start it rechecks.
    /// @return true when a recheck started
    bool notePortReachable(const QString& why);
    /// Port open evidence in the last kPortOpenEvidenceMs, since the last network change.
    [[nodiscard]] bool portSeenOpen() const;
    /// The TCP port the login advertises: the router's mapped port, else ours.
    [[nodiscard]] uint16 loginTcpPort() const;

    // -- OP_IPV6_UPDATE (ed2k-server#34/#60) ----------------------------------

    /// Tell the live server our IPv6 changed (OP_IPV6_UPDATE; zeros withdraw it), when it
    /// takes the opcode and holds another address than the one we would log in with now.
    /// @return true when an update was sent
    bool syncServerIPv6();
    /// An IPv6 pinhole opened for our address: if the server's probe of it failed, ask
    /// once for another dial-back by repeating the address.
    /// @return true when the repeat was sent
    bool ipv6PinholeOpened();

    /// True if the active connection uses obfuscation.
    [[nodiscard]] bool isConnectedObfuscated() const;

    // -- Periodic maintenance -------------------------------------------------

    /// Send keep-alive ping if the connection has been idle.
    void keepConnectionAlive();

    /// Check pending connection attempts for timeouts.
    void checkForTimeout();

signals:
    /// General state change (UI should refresh).
    void stateChanged();

    /// Successfully connected to a server.
    void connectedToServer(Server* server);

    /// Disconnected (either explicit or unexpected).
    void disconnectedFromServer();

    /// The live connection dropped on its own — not disconnect() (MFC CS_DISCONNECTED,
    /// ServerConnect.cpp:351-352).
    void connectionLost(const QString& serverName);

    /// The IPv4 session was replaced by an IPv6 one to the same server without going
    /// offline (serverPreferIPv6). Answers due on the old session will not come.
    void sessionHandedOver();

    /// Client ID was assigned or changed.
    void clientIDChanged(uint32 newID);

    /// A requestHighIdRecheck() ended: @p highId is the ID we have now.
    void highIdRecheckFinished(bool highId);

    /// One line destined for the GUI "Server Info" pane, already stripped of the
    /// control markers the reference consumes. Emitted once per line — the pane
    /// renders HTML, so a multi-line payload cannot be delivered as one string.
    void serverMessageReceived(eMule::ServerMsgType type, const QString& text);

    /// NAT rendezvous notice from the live session (0x37, 0x61, 0x62).
    void natServerPacket(uint8 opcode, const QByteArray& payload);

    /// Forwarded: search results received from connected server.
    void searchResultReceived(const uint8* data, uint32 size, bool moreResults);

private slots:
    void onRetryTimer();

private:
    /// The live server's copy when it takes OP_IPV6_UPDATE over an IPv4 session, else null
    /// (an IPv6 session's server keeps the address it sees us on).
    [[nodiscard]] Server* ipv6UpdateTarget() const;
    bool sendIPv6Update(const Address& addr, const QString& why);
    // -- Internal connection handlers -----------------------------------------
    void onConnectionStateChanged(ServerSocket* socket, ServerConnState newState);
    void onConnectionFailed(ServerSocket* socket, ServerConnState reason);

    void connectionEstablished(ServerSocket* sender);
    void connectionFailed(ServerSocket* sender);
    /// A failure's reason in words, for the log.
    [[nodiscard]] static QString failureText(const ServerFailure& failure);
    /// "Lost connection to …" with how long it lasted and who closed it; names our
    /// shared-files list when the server closed right after it (report 85).
    [[nodiscard]] static QString lostConnectionText(const ServerSocket& socket, const Server& server, qint64 loginAtMs);

    void tryAnotherConnectionRequest();
    void destroySocket(ServerSocket* socket);
    void initLocalIP();

    // -- Smart LowID ----------------------------------------------------------
    void onLoginReceived(ServerSocket* socket, uint32 clientID, uint32 tcpFlags,
                         uint32 serverReportedIP);
    /// High priority or the server of our last login: one more try before moving on.
    [[nodiscard]] bool isPreferredServer(const Server* entry) const;

    // -- Learned-metadata handlers (#14–#18) ----------------------------------
    /// Resolve the persistent ServerList entry backing this socket's connected
    /// server (the socket itself only mutates a throwaway copy).
    Server* resolveListEntry(ServerSocket* socket);
    /// The list entry behind a socket's Server copy — by id, then IP, then address.
    Server* listEntryFor(const Server* copy) const;
    /// The other-family address to retry a dual-stack server on after a failed TCP
    /// connect, or null (connected once, already a retry, single-family server).
    Address otherFamilyFor(const ServerSocket* socket, const Server* listServer) const;

    /// Where to dial after a failed TCP connect: the next address of the dynIP name,
    /// else the other family; null address when there is none.
    struct NextDial {
        Address address;
        std::vector<Address> rest;   ///< of the name, after address
    };
    NextDial nextDialFor(const ServerSocket* socket, const Server* listServer) const;

    /// serverPreferIPv6: may @p entry trade its IPv4 LowID session for an IPv6 one?
    bool wantsIPv6Switch(const ServerSocket* socket, const Server* entry) const;

    // -- Background handover ----------------------------------------------------
    // The live session is kept and a second one logs in beside it; the server takes
    // the session over (eNode-go: advertised IPv6 + port or same IP, ed2k-server: any).
    // A server that refuses a second session gets the live one closed first.
    //  IPv6Switch (serverPreferIPv6): IPv4 LowID -> the server's IPv6 address.
    //  HighIdRecheck (#156): same address again, the port may be open by now.

    enum class HandoverReason : uint8 { IPv6Switch, HighIdRecheck };

    /// Dial the server in m_handoverServerId for m_handoverReason. @p closeFirst drops
    /// the live session before the dial.
    void startHandover(bool closeFirst);
    /// The new session logged in: it becomes the live one.
    void finishHandover(ServerSocket* socket);
    /// The dial or login failed, or timed out.
    void failHandover(ServerSocket* socket, const QString& reason);
    /// Shared state reset; does not touch the sockets.
    void resetHandover();
    [[nodiscard]] QString handoverName() const;
    /// A recheck ended (answer, re-login, failure): stats + highIdRecheckFinished.
    void finishRecheck(bool highId);

    /// New socket with every signal wired to this object, in m_openSockets.
    ServerSocket* createServerSocket(bool manualSingleConnect);
    /// Single-connect only: redial @p listServer plain if the obfuscated try was the first.
    bool retryWithoutObfuscation(Server* listServer);
    /// One failure that is the server's own; disables it at the threshold.
    void countFailure(Server* listServer);
    void applyServerFlags(ServerSocket* socket, uint32 tcpFlags);
    void onServerIdent(ServerSocket* socket, const uint8* serverHash,
                       const QString& name, const QString& description);
    void onServerStatus(ServerSocket* socket, uint32 users, uint32 files);
    void onServerMessage(ServerSocket* socket, const QString& message);

    /// Format an ERROR/WARNING server line for the log, identifying the server.
    /// These never reach the Server Info pane — the reference diverts them to the
    /// log and status bar instead (srchybrid/ServerSocket.cpp:189-201).
    static QString serverMessageLogLine(const QString& prefix, const Server* entry,
                                        const ServerSocket* socket, const QString& body);

    /// Shared teardown for both disconnect paths — the explicit disconnect() and
    /// the socket-initiated ServerConnState::Disconnected case. Clears the client
    /// ID and our public IP, since both were the departing server's claim.
    /// MFC: CServerConnect::Disconnect() — sockets.cpp:506.
    void clearServerIdentity();
    /// The live session's ed3k index node (ST_ED3K link, empty = none): the one before it is
    /// dropped from ed3k, so only the connected server's is ever dialled (#326).
    void setIndexLink(const QString& link);

    // -- Login packet construction -------------------------------------------
    void sendLoginPacket(ServerSocket* socket);

    // -- Parked session tokens (eNode-go takeover) ----------------------------
    /// Keep the ST_NATT_TOKEN of a live session we drop: the server may not see the
    /// close (interface lost), and the next login hands it back to take that over.
    void parkSessionToken(const ServerSocket* socket);
    /// The parked token a login on @p socket may send, else null.
    [[nodiscard]] const std::array<uint8, 16>* parkedTokenFor(const ServerSocket* socket) const;

    // -- Data -----------------------------------------------------------------
    ServerList& m_serverList;
    UDPSocket* m_udpSocket = nullptr;

    /// Connection attempts keyed by start time (ms from elapsed timer).
    std::map<qint64, ServerSocket*> m_connectionAttempts;

    /// All currently open sockets.
    std::vector<ServerSocket*> m_openSockets;

    /// The socket we are actively connected through.
    ServerSocket* m_connectedSocket = nullptr;

    /// Background handover in flight (see startHandover), else null.
    ServerSocket* m_handoverSocket = nullptr;
    QTimer m_handoverTimer;
    uint32 m_handoverServerId = 0;     ///< list entry to hand over to; 0 = none
    bool m_handoverLoginSent = false;
    bool m_handoverCloseFirst = false;
    uint32 m_handoverKeepIP = 0;       ///< public IPv4 a close-first handover took offline
    /// The server closed m_connectedSocket for the handover login (eNode-go takeover):
    /// kept as the live session until that login is answered, so we never show offline.
    bool m_liveSessionClosed = false;
    HandoverReason m_handoverReason = HandoverReason::IPv6Switch;

    /// Token of a session we dropped, per list entry id; gone once that server takes a login.
    struct ParkedToken {
        std::array<uint8, 16> token{};
        bool obfuscated = false;   ///< came over an obfuscated link
        qint64 atMs = 0;           ///< m_elapsedTimer time
    };
    std::map<uint32, ParkedToken> m_parkedTokens;

    // HighID recheck (#156)
    QTimer m_recheckAnswerTimer;       ///< OP_RECHECKFIREWALL sent, no OP_IDCHANGE yet
    qint64 m_lastRecheckMs = -1;       ///< m_elapsedTimer time of the last recheck start; -1 = never
    int m_recheckLowIdResults = 0;     ///< consecutive rechecks that kept a LowID

    QTimer m_retryTimer;
    QElapsedTimer m_elapsedTimer;

    size_t m_startAutoConnectPos = 0;
    uint32 m_clientID = 0;
    qint64 m_loginAtMs = 0;
    uint32 m_localIP = 0;
    uint8 m_maxSimCons = 2;

    bool m_connecting = false;
    bool m_singleConnecting = false;
    bool m_offlineHold = false;
    bool m_connected = false;
    bool m_tryObfuscated = false;
    uint8 m_smartIdState = 0;  // 0=idle, 1=got HighID once, 2=retrying after LowID
    bool m_evidenceArmed = false;          ///< port evidence armed the smart-LowID once
    uint32 m_lastLoginServerId = 0;        ///< list entry of the last login, 0 = none
    QString m_indexLink;                   ///< setIndexLink
    uint32 m_preferredRetriedId = 0;       ///< preferred server already redialed this pass
    qint64 m_netChangedAtMs = 0;           ///< m_elapsedTimer time; the start counts as a change
    qint64 m_portOpenAtMs = -1;            ///< last port open evidence; -1 = none

    ServerConnectConfig m_config;
};

} // namespace eMule
