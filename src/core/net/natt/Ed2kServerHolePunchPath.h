#pragma once
/// @file Ed2kServerHolePunchPath.h
/// @brief ed2k-server 0.9.84+ LowID hole punch (flag 0x20000).
///
/// TCP 0x60 <target id 4><our udp 2> -> 0x61 to both sides
/// <ip 4><tcp 2><udp 2><hash 16><role 1>[<peer id 4>], or 0x62 <target id 4><reason 1>.
/// The server reads our mapped UDP port from the 0x9F keepalive we send every 60 s
/// from the client UDP socket (it trusts it for 600 s).
///
/// Extension (server flag 0x100000, we log in with 0x100000 | 0x1000; ed2k-server#39):
/// one 0x9F with each 0x60; a target is woken by Lugdunum's 0x37, answers with 0x9F at
/// 0 / 0.5 / 1 s and punches; the 0x61 that follows is 30 bytes, <peer_crypt 1>
/// appended, and its role byte says who dials. 0x9F goes server-key obfuscated once we
/// hold the key: after the first obfuscated one the server ignores plain ones.
///
/// Foreign callback (ed2k-server#40): a 0x37 naming requester ID 0 comes from a requester
/// logged in elsewhere, on any server that announces UDP flag 0x100000. We burst 0x9F
/// (plain while we hold no valid key) so the server passes our endpoint on, punch, and
/// send no 0xA6. No 0x60 from an IPv6 session (0x62 reason 5).
///
/// Session token (ed2k-server 0.9.87, ST_NATT_TOKEN in OP_SERVERIDENT, new per login):
/// 0x9F = <user hash 16><token 16>, believed from any address and always sent plain (the
/// server key is bound to one source address, the token is not). Without one the periodic
/// 0x9F is paused while Kad sees our UDP on another IPv4 than the server sees our TCP on
/// (carrier NAT): the server then only takes 0x9F from the session's address. An IPv6
/// session with a token sends 0x9F plain to the server's IPv4 and may send 0x60.
///
/// Proof (ed2k-server 0.9.88, ST_NATT_PROOF in OP_SERVERIDENT): the token never goes on UDP,
/// 0x9F = <user hash 16><counter u32 LE><mac 16>, mac = HMAC-SHA256(token, hash | counter)[0..16].
/// The counter must rise within a login; a captured 0x9F can't be replayed.
/// A new login replaces the session and its token at once, so no 0x9F goes out while a
/// background re-login to the same server is pending, and one goes out as soon as an
/// ident brings a token.
///
/// Own endpoint (ed2k-server 0.9.88, #40): a 0x61 of 36 bytes appends <own_ip 4><own_udp_port 2>,
/// our UDP endpoint from our last accepted 0x9F. Our key IP toward that peer only (TCP and
/// UDP on different public IPv4s), never our public IP; the peer's 0xAB echo replaces it.
///
/// IPv6 (ed2k-server#69, ST_NATT_IPV6): the periodic proof 0x9F also goes to the server's
/// IPv6, at least kIPv6GapMs after an IPv4 one (shared counter: overtaking it would make the
/// IPv4 one a replay). When both sides did, the 0x61 has 54 bytes: own endpoint (zeros when
/// unknown), then <peer_ipv6 16><peer_udp6 2>; the IPv4 fields are 0 for an IPv6-only pair.
/// With peer_id 0xFFFFFFFF it is a foreign callback's wake over IPv6 (ed2k-server#70).

#include "net/natt/NatPath.h"

namespace eMule::natt {

class Ed2kServerHolePunchPath final : public NatPath {
public:
    static constexpr uint64 kKeepaliveMs = 60000;
    static constexpr uint64 kRepeatMs    = 10000;
    static constexpr uint32 kMaxRequests = 3;
    static constexpr uint32 kInfoMinSize = 25;      // pre-0.9.84 servers
    static constexpr uint32 kInfoIdSize  = 29;      // with peer_id
    static constexpr uint32 kInfoCryptSize = 30;    // extension pair: with peer_crypt
    static constexpr uint32 kInfoOwnSize   = 36;    // 0.9.88: + own_ip 4 + own_udp_port 2
    static constexpr uint32 kInfoIPv6Size  = 54;    // ed2k-server#69: + peer_ipv6 16 + peer_udp6 2
    static constexpr uint32 kForeignPeerId = 0xFFFFFFFF;   // ed2k-server#70: the requester is logged in elsewhere
    static constexpr uint64 kIPv6GapMs   = 3000;
    static constexpr uint64 kBurstStepMs = 500;     // target 0x9F at 0, 0.5 and 1 s
    static constexpr uint8  kBurstCount  = 3;
    static constexpr uint64 kInfoWaitMs  = 4000;    // server waits 3 s for our 0x9F, then sends 0x61

    using NatPath::NatPath;

    [[nodiscard]] PathKind kind() const override { return PathKind::Ed2kServer; }
    [[nodiscard]] bool canServe(const PeerInfo& peer) const override;
    bool request(Attempt& attempt) override;
    void repeat(Attempt& attempt) override;
    void tick() override;
    bool fastTick() override;
    bool handleServerTcp(uint8 opcode, const QByteArray& payload) override;

    /// 0.9.88 proof mac: first 16 bytes of HMAC-SHA256 keyed with the token over hash | counter LE.
    [[nodiscard]] static QByteArray proofMac(const std::array<uint8, 16>& token, const Hash16& hash, uint32 counter);

private:
    void sendRequest(Attempt& attempt);
    /// One 0x9F now; false when nothing could be sent. @p foreignWake: obfuscate when we can.
    bool sendKeepalive(const Server& server, bool foreignWake = false);
    /// The periodic IPv6 proof 0x9F, when one is due.
    void sendKeepaliveIPv6(const Server& server);
    /// 0x9F with the token's proof, plain to @p to.
    void sendProof(const Server& server, const Address& to);
    void onInfo(const uint8* data, uint32 size);
    /// 0x61 for a requester logged in elsewhere, which asked our server over IPv6.
    void onForeignInfo(const Hash16& hash, const Endpoint& udp, uint16 tcpPort, uint8 peerCrypt);
    void onFail(const uint8* data, uint32 size);
    void onCallbackNotice(const uint8* data, uint32 size);
    [[nodiscard]] bool extensionActive() const;
    /// Server IPv4 the 0x9F goes to: the session's, else (IPv6 session with a token) the
    /// server's other address; null = the server can hand out no IPv4 endpoint of ours.
    [[nodiscard]] Address keepaliveAddress(const Server& server) const;
    /// Server IPv6 the proof 0x9F goes to; null = not offered, or we have no public IPv6.
    [[nodiscard]] Address keepaliveAddressIPv6(const Server& server) const;
    /// IPv4 session whose TCP and UDP leave from different public addresses (Kad's view).
    [[nodiscard]] bool addressSplit() const;

    Endpoint m_session;             ///< server session the keepalive state belongs to
    uint32 m_sessionID = 0;
    uint64 m_lastKeepaliveMs = 0;
    uint64 m_lastKeepalive6Ms = 0;  ///< 0 = none this session
    bool m_sentObfuscated = false;  ///< plain 0x9F are ignored from here on
    uint32 m_proofCounter = 0;      ///< never reset: only has to rise within a login
    bool m_splitAddress = false;    ///< periodic 0x9F paused, see addressSplit()
    bool m_hadToken = false;        ///< token seen last tick: a new one sends a 0x9F at once
};

} // namespace eMule::natt
