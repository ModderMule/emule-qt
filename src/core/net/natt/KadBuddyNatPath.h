#pragma once
/// @file KadBuddyNatPath.h
/// @brief NAT rendezvous through a Kad serving buddy (compatibility target's dialect).
///
/// Requester -> target's buddy, OP_REASKCALLBACKUDP:
///   <buddy id 16><zero 16><OP_RENDEZVOUS><our hash 16><opts | 0x20><file hash 16>
///   <our ip4 wire order><our udp port 2><transport hint 1>           (73 bytes, zeros = unknown)
///   [<type 1><len 1><value len>]...                                  extension block (#265)
/// The block follows the full 73 bytes so stock parsers stop before it. An unknown type is
/// skipped by its length; a length past the end voids the whole block. The same block, one
/// table of types, follows the 35 bytes of a served node's refresh and the 56 of a hint (#347):
///   0x01 requester's IPv6 UDP endpoint     envelope
///   0x02 served node's IPv6 UDP endpoint   refresh, then hint
///   0x03 empty: reads a block after a hint envelope
/// The buddy relays it as a stock OP_REASKCALLBACKTCP with the requester's endpoint as it
/// saw it; a buddy that speaks the dialect also sends the requester a 56-byte
/// OP_NATT_ENDPOINT_HINT and an OP_HOLEPUNCH. The target unwraps the zero file hash and
/// punches back. Any stock buddy relays the envelope unchanged.
/// The hint names the served client's outside UDP endpoint: the source of its latest
/// Kad packet to us (FINDBUDDY_REQ, then its refreshes), the hello's Kad port only when
/// none is known. A refresh that moves the port within kRehintMs of a hint sends another.

#include "net/natt/NatPath.h"

#include <QByteArray>
#include <QSet>

#include <array>
#include <vector>

namespace eMule {

class UpDownClient;

namespace natt {

class KadBuddyNatPath final : public NatPath {
public:
    static constexpr int    kInitialPunches   = 6;
    static constexpr uint64 kRepeatMs         = 5000;
    static constexpr uint32 kMaxRequests      = 3;
    static constexpr uint32 kEnvelopeSize     = 16 + 16 + 1 + 16 + 1 + 16;   // 66
    static constexpr uint32 kEnvelopeTailSize = 4 + 2 + 1;                   // 73 with it
    static constexpr uint32 kRendezvousMin    = 16 + 1 + 16;                 // after the opcode
    static constexpr uint32 kRendezvousFull   = kRendezvousMin + kEnvelopeTailSize; // block starts here
    static constexpr uint8  kExtUdp6          = 0x01;    // <ipv6 16><udp port 2>
    static constexpr uint8  kExtServedUdp6    = 0x02;    // the same, the served node's
    static constexpr uint8  kExtReadsHintBlock = 0x03;   // empty
    static constexpr uint8  kExtUdp6Size      = 16 + 2;
    // a hint goes over UDP to an address nobody verified: keep it small (aMule)
    static constexpr uint32 kMaxServedBlock   = 128;
    static constexpr uint32 kHintSize         = 56;
    static constexpr uint8  kHintVersion      = 1;
    static constexpr uint64 kRehintMs         = 3000;   ///< refresh after a hint re-hints

    /// The served client a hint describes.
    struct ServedPeer {
        Hash16 hash{};
        Endpoint udp;           ///< its outside IPv4 UDP endpoint (seen, else Kad port)
        uint8 connectOptions = 0;
        QByteArray block;       ///< servedBlock() of its latest refresh

        [[nodiscard]] static ServedPeer fromClient(const UpDownClient& client);
    };

    using NatPath::NatPath;

    [[nodiscard]] PathKind kind() const override { return PathKind::KadBuddy; }
    [[nodiscard]] bool canServe(const PeerInfo& peer) const override;
    bool request(Attempt& attempt) override;
    void repeat(Attempt& attempt) override;
    bool handlePeerPacket(uint8 opcode, const uint8* data, uint32 size, const Endpoint& from) override;
    void tick() override;

    /// Buddy role: we relayed @p data (an OP_REASKCALLBACKUDP payload) for @p served.
    void onBuddyRelay(const Endpoint& requester, const uint8* data, uint32 size, const ServedPeer& served);
    /// Buddy role: we do not relay @p data (an OP_REASKCALLBACKUDP payload); a rendezvous
    /// envelope gets OP_NATT_FRAME_FAILED naming its buddy ID.
    void onRelayRefused(const Endpoint& requester, const uint8* data, uint32 size, FailReason reason);
    /// Buddy role: @p served refreshed its UDP endpoint; hints sent lately go out again
    /// when it moved or its block changed.
    void onServedRefresh(const ServedPeer& served);
    /// Target role: our buddy relayed an OP_RENDEZVOUS; @p data starts after the opcode.
    /// No shared data path, or a limit holding it back: a failure frame to the requester.
    bool onRendezvous(const Endpoint& requester, const uint8* data, uint32 size);
    /// IPv6 UDP endpoint from an extension block, null when none or the block is bad.
    [[nodiscard]] static Endpoint parseExtUdp6(const uint8* data, uint32 size, uint8 wanted = kExtUdp6);
    /// One endpoint element, empty for a null or IPv4 endpoint.
    [[nodiscard]] static QByteArray extUdp6(uint8 type, const Endpoint& udp6);
    /// Buddy role: what we keep of the block after a refresh: a checked 0x02 first, then the
    /// types we don't know as received (a new one needs no new buddy). Bad block: empty; over
    /// kMaxServedBlock: only the 0x02.
    [[nodiscard]] static QByteArray servedBlock(const uint8* data, uint32 size);

private:
    /// The rendezvous envelope of an OP_REASKCALLBACKUDP payload (zero file hash, 0xA0).
    [[nodiscard]] static bool isRendezvousEnvelope(const uint8* data, uint32 size);

    /// A hint we sent, kept kRehintMs for a refresh to correct.
    struct SentHint {
        Endpoint requester;
        Hash16 servedHash{};
        std::array<uint8, 16> buddyID{};
        Hash16 fileHash{};
        Endpoint udp;
        QByteArray block;           ///< what followed the hint
        bool readsBlock = false;    ///< requester sent 0x03
        bool hasUdp6 = false;       ///< requester named its own IPv6 endpoint (0x01)
        uint64 atMs = 0;
    };

    /// What a hint to @p reader carries of @p served, a servedBlock(). The served node's IPv6
    /// goes only to a requester that named its own.
    [[nodiscard]] static QByteArray hintBlock(const QByteArray& served, const SentHint& reader);

    void sendEnvelope(Attempt& attempt);
    void onEndpointHint(const uint8* data, uint32 size, const Endpoint& from);
    void sendHint(const SentHint& h, uint8 connectOptions);
    void pruneHints();
    /// One line per kRefusedLogMs for refused relays, not one per request (a stale source
    /// record naming us as buddy is re-asked every few s).
    void noteRefused(const Endpoint& requester, FailReason reason);

    static constexpr uint64 kRefusedLogMs = 60 * 1000;

    std::vector<SentHint> m_sentHints;
    uint64 m_refusedSinceMs = 0;
    uint32 m_refusedCount = 0;          ///< suppressed since m_refusedSinceMs
    QSet<QString> m_refusedFrom;        ///< their addresses, for the summary
};

} // namespace natt
} // namespace eMule
