#pragma once
/// @file NatRendezvous.h
/// @brief LowID<->LowID rendezvous hub.
///
/// Introducers tell two firewalled peers each other's public UDP endpoint:
/// ed2k-server (0x60-0x62), Lugdunum eserver (0xA6/0xA7/0x37), eNode-go PR_NAT (0xF1),
/// the peer's own server when we are logged in elsewhere (foreign callback, 0xA6 with
/// our ID 0) and a Kad serving buddy (OP_RENDEZVOUS). Once an endpoint is known the hub
/// punches the NAT (OP_HOLEPUNCH) and swaps IPv6 addresses over the opened path
/// (OP_UDPRESERVEDPROT2 / OP_NATT_FRAME_IPV6HANDOFF); the target then dials the
/// requester over plain TCP/IPv6. peerEndpointReady is the hook for a UDP transport.
///
/// Wire details: docs/protocol/natt-rendezvous.md.

#include "net/Address.h"
#include "net/natt/NatEnv.h"
#include "net/natt/NatPath.h"
#include "net/natt/NatTypes.h"
#include "utils/Types.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QTimer>
#include <QString>

#include <functional>
#include <memory>
#include <vector>

namespace eMule {

class UpDownClient;

namespace natt {

class NatRendezvous : public QObject {
    Q_OBJECT

public:
    static constexpr uint64 kAttemptTimeoutMs   = 45000;  // Lugdunum cold start alone is ~13 s
    static constexpr uint64 kPunchIntervalMs    = 1000;
    static constexpr uint64 kPunchWindowMs      = 20000;
    static constexpr uint64 kHandoffIntervalMs  = 2000;
    static constexpr uint64 kRequesterDialDelay = 5000;   // the target dials first
    // ...except after a foreign callback (ed2k-server#40): the requester dials at once,
    // the woken target only as a late fallback
    static constexpr uint64 kForeignTargetDialFallbackMs = 10000;
    // QUIC: the downloader (requester) dials once both NATs had a moment to open; with
    // an IPv6 of our own it first waits for the peer's handoff (TCP/IPv6 wins), unless
    // the server gave a punched IPv6 UDP endpoint (SYNC_IPV6): then QUIC goes first and
    // TCP/IPv6 follows kRequesterDialDelay later on both sides.
    static constexpr uint64 kQuicDialDelayMs      = 1000;
    static constexpr uint64 kQuicDialDelayV6Ms    = 2500;
    // ... the target only when nothing came (a peer that cannot dial QUIC)
    static constexpr uint64 kQuicTargetFallbackMs = 6000;
    // after a TCP/IPv6 decision: QUIC when TCP did not connect (stateful IPv6 firewall)
    static constexpr uint64 kQuicAfterTcpMs       = 7000;
    static constexpr uint64 kQuicAfterTcpTargetMs = kQuicAfterTcpMs + 5000;
    static constexpr uint64 kNoticeRetryMs      = 30 * 60 * 1000;
    static constexpr uint64 kNoticePerIpMs      = 5000;
    static constexpr uint64 kRepeatNoticeMs     = 10000;  // servers re-send a notice for a few s
    static constexpr size_t kMaxAttempts        = 32;
    static constexpr size_t kMaxHintedUdp6      = 2;      // the first, and one after a move (aMule)
    static constexpr uint8  kHandoffVersion     = 1;
    static constexpr uint8  kHandoffHasIPv6     = 0x01;
    static constexpr uint8  kHandoffAnswer      = 0x02;
    static constexpr uint8  kHandoffCaps        = 0x04;   // opts carries our NAT-T bits (0x40 QUIC)
    static constexpr uint32 kAddrEchoSize       = 6;      // OP_NATT_ADDR_ECHO <ip 4><port 2>
    static constexpr uint32 kFailureSize        = 16 + 1; // OP_NATT_FRAME_FAILED <id 16><reason 1>
    static constexpr uint64 kFailurePerIpMs     = 3000;   // one failure frame per address
    static constexpr uint64 kRetryLaterMs       = 10 * 60 * 1000;   // after a "refused" / gone buddy
    static constexpr uint64 kFailureDropLogMs   = 60 * 1000;

    /// Why acceptNotice() started no attempt.
    enum class NoticeRefusal : uint8 {
        None,       ///< accepted, or joined the running attempt
        Disabled,   ///< NAT-T off
        Endpoint,   ///< no usable peer endpoint
        Repeat,     ///< late repeat of an attempt that just ended
        Limit       ///< a limit held it back: worth a "refused for now"
    };

    explicit NatRendezvous(std::unique_ptr<NatEnv> env, QObject* parent = nullptr);
    ~NatRendezvous() override;

    NatRendezvous(const NatRendezvous&) = delete;
    NatRendezvous& operator=(const NatRendezvous&) = delete;

    /// A data path exists after a rendezvous: the QUIC NAT-T transport, or the IPv6 TCP
    /// handoff when we have a confident public IPv6.
    [[nodiscard]] static bool hasDataPath();
    /// The QUIC NAT-T transport runs (through theApp.natRendezvous): advertise it.
    [[nodiscard]] static bool quicAvailable();
    [[nodiscard]] bool hasDataPathNow() const;

    [[nodiscard]] NatEnv& env() const { return *m_env; }

    // -- Client flow ---------------------------------------------------------

    /// The peer is a LowID, a path can introduce us (HighID: only the foreign callback)
    /// and the peer did not fail before.
    [[nodiscard]] bool canStart(const PeerInfo& peer) const;
    [[nodiscard]] bool canStart(const UpDownClient& client) const;

    /// Start (or join) a requester attempt. True while one is running for the peer.
    bool start(const PeerInfo& peer);
    bool start(UpDownClient& client);

    /// Client Details view: what gates a rendezvous to the peer and the paths that serve
    /// it, in try order. Never probes a server.
    struct RouteView {
        bool enabled = false;      ///< NAT-T on
        bool firewalled = false;   ///< we are LowID; else only the foreign callback is used
        bool dataPath = false;     ///< QUIC or a confident public IPv6
        bool failed = false;       ///< hasFailed(): no new attempt for now
        uint64 retryInMs = 0;      ///< failed: time until a retry is allowed; 0: not this session
        bool active = false;       ///< an attempt runs
        std::vector<PathKind> paths;
    };
    [[nodiscard]] RouteView routeView(const PeerInfo& peer) const;
    [[nodiscard]] RouteView routeView(const UpDownClient& client) const;

    /// An attempt for the peer is running.
    [[nodiscard]] bool isActive(const PeerInfo& peer) const;

    /// The peer failed this session (or, after a "refused for now", within kRetryLaterMs);
    /// do not retry.
    [[nodiscard]] bool hasFailed(const PeerInfo& peer) const;
    /// Time left of kRetryLaterMs; 0: no such wait, or failed for the session.
    [[nodiscard]] uint64 retryInMs(const PeerInfo& peer) const;

    /// Keep a LowID source: some path could introduce us (see pathAllowed).
    [[nodiscard]] bool mayKeepLowIdSource(const PeerInfo& peer) const;
    /// Same, through theApp.natRendezvous (false when there is none).
    [[nodiscard]] static bool keepLowIdSource(const PeerInfo& peer);

    /// 1 s maintenance: repeats, punches, handoffs, dials, timeouts.
    void process();

    /// 100 ms maintenance while a path asked for it (NatPath::fastTick).
    void processFast();

    // -- Input ---------------------------------------------------------------

    /// Server TCP notice (0x37, 0x61, 0x62).
    bool handleServerTcp(uint8 opcode, const QByteArray& payload);
    /// Datagram on the client UDP socket that may come from a server (0xA7, PR_NAT).
    /// Not consumed (false) leaves it to the normal client path; @p data is untouched.
    bool handleServerDatagram(const Endpoint& from, const uint8* data, qsizetype len);
    /// OP_HOLEPUNCH / OP_NATT_ENDPOINT_HINT.
    void handlePeerPacket(uint8 opcode, const uint8* data, uint32 size, const Endpoint& from);
    /// A client datagram no key decoded: from a punched peer, answer once with
    /// OP_NATT_ADDR_ECHO (it keys with another IP of its own than we see).
    void handleUndecodable(const Endpoint& from);
    /// OP_UDPRESERVEDPROT2 frame.
    void handleFrame(uint8 frameType, const uint8* data, uint32 size, const Endpoint& from,
                     bool obfuscated);
    /// We serve a Kad buddy and just relayed an OP_REASKCALLBACKUDP for it.
    void handleBuddyRelay(const Endpoint& requester, const uint8* data, uint32 size,
                          const UpDownClient& served);
    /// We serve @p served and its repeat FINDBUDDY_REQ refreshed its UDP endpoint.
    void handleServedRefresh(const UpDownClient& served);
    /// The extension block for the refresh to our own buddy, empty when there is nothing to name.
    [[nodiscard]] QByteArray ownServedBlock() const;
    /// Our serving buddy relayed an OP_RENDEZVOUS. @p data starts after the opcode byte.
    bool handleRendezvousFromBuddy(const Endpoint& requester, const uint8* data, uint32 size);
    /// OP_DIRECTCALLBACKREQ with CONNECT_OPT_NATT_QUIC: we are the UDP-open source, the
    /// firewalled requester at @p from dials QUIC. True = accepted (no TCP dial-back).
    bool acceptDirectUdp(const uint8* peerHash, const Endpoint& from, uint16 tcpPort,
                         uint8 connectOptions);
    /// OP_DIRECTCALLBACKREQ with a NAT-T bit that a limit held back: tell the requester.
    void refuseDirectUdp(const uint8* peerHash, const Endpoint& from, uint8 connectOptions);
    /// Buddy role: an OP_REASKCALLBACKUDP we do not relay (@p reason UnknownTarget: no
    /// served node with its buddy ID; Refused: relay budget spent). A rendezvous envelope
    /// gets a failure frame.
    void handleBuddyRelayRefused(const Endpoint& requester, const uint8* data, uint32 size,
                                 FailReason reason);

    /// OP_NATT_FRAME_FAILED to the requester at @p to naming @p id (serving buddy ID, else
    /// our user hash), obfuscated for @p cryptHash when given. One per address per
    /// kFailurePerIpMs, only to an admitted address.
    void sendFailure(const Endpoint& to, const uint8* id, FailReason reason, const uint8* cryptHash);

    // -- For paths -------------------------------------------------------------

    [[nodiscard]] NatPath* path(PathKind kind) const;
    [[nodiscard]] Attempt* findAttempt(const std::function<bool(const Attempt&)>& pred) const;
    [[nodiscard]] std::vector<Attempt*> findAll(const std::function<bool(const Attempt&)>& pred) const;
    [[nodiscard]] Attempt* findForPeer(const PeerInfo& peer) const;

    /// A server or buddy named a peer that wants us (target role) or answered our own
    /// request. Applies the admission rules; returns the attempt or nullptr.
    Attempt* acceptNotice(PathKind kind, const PeerInfo& peer, const Endpoint& peerUdp,
                          uint16 peerTcpPort, NoticeRefusal* refusal = nullptr);

    /// The peer's UDP endpoint is known: start punching and the handoff.
    void endpointKnown(Attempt& attempt, const Endpoint& udp, uint16 tcpPort = 0);
    /// A second, IPv6 UDP endpoint of a punching peer (Kad rendezvous block, handoff over
    /// IPv6): punch it too and arm QUIC there. Ignored without an IPv6 of our own.
    void addPeerUdp6(Attempt& attempt, const Endpoint& udp6);
    /// Same, when the IPv4 punch got nowhere: a new punch window and QUIC dial for it.
    void switchToUdp6(Attempt& attempt, const Endpoint& udp6);
    /// Requester: the peer's buddy hinted this IPv6 UDP endpoint. Punch it, so the peer's
    /// handoff passes our firewall; at most kMaxHintedUdp6 per attempt.
    void addHintedUdp6(Attempt& attempt, const Endpoint& udp6);
    void fail(Attempt& attempt, const QString& why);
    /// A path gave up on @p attempt (PR_NAT FAILED): try the next path, else fail it.
    void failOrNext(Attempt& attempt, const QString& why);

    /// A path has sub-second work: run processFast() every 100 ms until none has.
    void wantFastTick();

    /// Peer crypt bits to apply to @p attempt; false (and the attempt failed) when one
    /// side requires obfuscation the other cannot do.
    bool applyPeerCrypt(Attempt& attempt, uint8 cryptOptions);
    /// NAT-T datagrams may go to @p addr.
    [[nodiscard]] bool udpAllowed(const Address& addr) const;

    /// Snapshot for tests and logging.
    [[nodiscard]] std::vector<const Attempt*> attempts() const;

    /// Replace a path (tests).
    void setPath(std::unique_ptr<NatPath> path);

    static QString peerKey(const PeerInfo& peer);
    /// Key of the Kad buddy route of @p peer (buddy endpoint + buddy ID).
    static QString buddyRouteKey(const PeerInfo& peer);

signals:
    /// Both mappings should be open now: the hook for a UDP transport.
    void peerEndpointReady(const eMule::natt::Hash16& peerHash, const eMule::Endpoint& udp,
                           eMule::natt::Role role);
    void attemptFinished(quint32 id, bool connected);

private:
    /// Paths in the order to try them for @p peer; see the constructor.
    /// @p probe false: no server probe (display).
    [[nodiscard]] std::vector<NatPath*> orderedPaths(const PeerInfo& peer, bool probe = true) const;
    /// Firewalled: every path. HighID: only the foreign callback. Not a Kad buddy that said
    /// it serves no such node.
    [[nodiscard]] bool pathAllowed(const NatPath& path, const PeerInfo& peer) const;
    /// Requester whose path never produced an endpoint, or a foreign callback whose endpoint
    /// never answered: move to the next untried path that can serve the peer. False when none
    /// is left. @p why goes to the log.
    bool tryNextPath(Attempt& attempt, const QString& why);
    /// Back to Requested, without what the last path's punch and dials left behind.
    static void forgetEndpoint(Attempt& attempt);
    /// Hash to obfuscate a datagram to the peer with, or nullptr for plain.
    [[nodiscard]] const uint8* peerCryptHash(const Attempt& attempt, bool plainWhenUnknown) const;
    void sendPunch(Attempt& attempt);
    void sendHandoff(Attempt& attempt, bool answer);
    /// How QUIC relates to TCP/IPv6 in an attempt.
    enum class QuicDialMode : uint8 { Only, First, AfterTcp };

    void evaluateDial(Attempt& attempt);
    /// Stamps @p map for the attempt's live key and its start key.
    static void remember(QHash<QString, uint64>& map, const Attempt& a, uint64 now);
    /// TCP/IPv6 dial; @p fallback: both roles wait kRequesterDialDelay (QUIC went first).
    void evaluateTcpDial(Attempt& attempt, bool fallback);
    void dial(Attempt& attempt);
    void evaluateQuicDial(Attempt& attempt, QuicDialMode mode);
    void dialQuic(Attempt& attempt);
    /// The peer's endpoint changed after the dial: dial again, with the delay of a first one.
    static void redialQuic(Attempt& attempt);
    void finish(Attempt& attempt, bool connected);
    void handleHolePunch(const Endpoint& from);
    void handleHandoff(const uint8* data, uint32 size, const Endpoint& from);
    void handleAddrEcho(const uint8* data, uint32 size, const Endpoint& from);
    /// OP_NATT_FRAME_FAILED: ends a waiting requester attempt it answers.
    void handleFailure(const uint8* data, uint32 size, const Endpoint& from);
    /// Live attempt in its punch window whose punched endpoint is @p from's host.
    [[nodiscard]] Attempt* punchingFrom(const Endpoint& from) const;
    void removeFinished();
    [[nodiscard]] NoticeRefusal noticeAllowed(const PeerInfo& peer, const Address& from);

    std::unique_ptr<NatEnv> m_env;
    std::vector<std::unique_ptr<NatPath>> m_paths;
    std::vector<std::unique_ptr<Attempt>> m_attempts;
    QHash<QString, uint64> m_failedPeers;       ///< requester side, per session
    QHash<QString, uint64> m_retryLater;        ///< requester side, for kRetryLaterMs
    /// requester side: buddy endpoint + ID that said "serves no such node", for kRetryLaterMs.
    /// Every source naming that route skips it (one stale record ≠ one request per file).
    QHash<QString, uint64> m_deadBuddyRoutes;
    QHash<QString, uint64> m_failureSent;       ///< failure frames sent, per address
    uint64 m_lastFailureDropLogMs = 0;
    QHash<QString, uint64> m_noticeFailed;      ///< target side, retry after kNoticeRetryMs
    QHash<QString, uint64> m_noticeByIp;        ///< rate cap for new target attempts
    QHash<QString, uint64> m_recentDone;        ///< finished attempts; late repeats ignored
    uint32 m_nextId = 1;
    QTimer m_fastTimer;
};

} // namespace natt
} // namespace eMule
