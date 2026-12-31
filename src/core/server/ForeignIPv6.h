#pragma once
/// @file ForeignIPv6.h
/// @brief A server's IPv6 way in for a foreign NAT callback (ed2k-server#70).
///
/// A server we are not logged in to names its IPv6 and what it takes there in its
/// OP_SERVER_DESC_RES. The key it wants the 0xA6 obfuscated with is bound to our /64, so it
/// is another one than the IPv4 key and has its own ping, challenge and age here. The
/// address is the server's own claim: kept apart from Server's addresses, never saved.

#include "net/Address.h"
#include "utils/Types.h"

#include <array>
#include <optional>

namespace eMule {

class ForeignIPv6 {
public:
    static constexpr uint64 kDescRetryMs = 10ull * 60 * 1000;   // between two description requests
    static constexpr uint64 kPingRetryMs = 5000;
    static constexpr uint32 kMaxPings    = 3;                   // unanswered, then a pause
    static constexpr uint64 kPingPauseMs = 10ull * 60 * 1000;
    static constexpr uint64 kKeyMaxAgeMs = 270ull * 60 * 1000;  // 4.5 h, as the stat pings

    /// What a request over IPv6 still needs.
    enum class Step : uint8 {
        Wait,             ///< an answer is out, or nothing to ask for now
        AskDescription,
        AskKey,
        Ready
    };
    [[nodiscard]] Step step(const Address& ourIPv6, uint64 nowMs) const;

    void descriptionAsked(uint64 nowMs) { m_descAskedMs = nowMs; }
    /// A description came: its ST_NATT_IPV6 bits and IPv6 (null when it named none).
    void described(const Address& ipv6, uint32 nattIPv6);

    /// A ping with @p challenge (not 0) goes out from @p ourIPv6.
    void pingSent(uint32 challenge, const Address& ourIPv6, uint64 nowMs);
    /// Challenge of the ping still out, 0 = none. It also keys the reply.
    [[nodiscard]] uint32 challenge() const { return m_challenge; }
    /// The answer to it. False (and nothing kept) without a key or a port.
    bool answered(uint32 key, uint16 obfuscationPort, uint64 nowMs);

    /// The IPv6 it offered the callback on, null = no offer.
    [[nodiscard]] const Address& address() const { return m_address; }
    /// Where the 0xA6 goes and its key; valid while step() is Ready.
    [[nodiscard]] Endpoint endpoint() const { return Endpoint(m_address, m_port); }
    [[nodiscard]] uint32 key() const { return m_key; }

private:
    using Prefix = std::array<uint8, 8>;
    [[nodiscard]] static Prefix prefixOf(const Address& ipv6);
    void dropKey();

    Address m_address;
    std::optional<uint64> m_descAskedMs;
    uint32 m_challenge = 0;
    std::optional<uint64> m_pingedMs;
    uint32 m_pings = 0;         ///< unanswered in a row
    Prefix m_pingPrefix{};      ///< our /64 of the last ping, so of the key
    uint32 m_key = 0;
    uint16 m_port = 0;
    uint64 m_keyMs = 0;
};

} // namespace eMule
