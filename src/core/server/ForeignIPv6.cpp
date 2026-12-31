#include "pch.h"
/// @file ForeignIPv6.cpp
/// @brief IPv6 offer and key of a server for a foreign NAT callback.

#include "server/ForeignIPv6.h"

#include "utils/Opcodes.h"

#include <algorithm>

namespace eMule {

ForeignIPv6::Step ForeignIPv6::step(const Address& ourIPv6, uint64 nowMs) const
{
    if (!ourIPv6.isIPv6())
        return Step::Wait;
    if (m_address.isNull())
        return !m_descAskedMs || nowMs - *m_descAskedMs >= kDescRetryMs ? Step::AskDescription : Step::Wait;
    const bool samePrefix = prefixOf(ourIPv6) == m_pingPrefix;
    if (m_key != 0 && samePrefix && nowMs - m_keyMs < kKeyMaxAgeMs)
        return Step::Ready;
    if (m_pingedMs) {
        const uint64 waited = nowMs - *m_pingedMs;
        if (waited < kPingRetryMs || (m_pings >= kMaxPings && waited < kPingPauseMs))
            return Step::Wait;
    }
    return Step::AskKey;
}

void ForeignIPv6::described(const Address& ipv6, uint32 nattIPv6)
{
    // the request goes obfuscated only, so it needs that bit too
    constexpr uint32 kNeeded = NATTIPV6_FOREIGN | NATTIPV6_OBFUSCATED;
    const bool offered = (nattIPv6 & kNeeded) == kNeeded && ipv6.isIPv6() && ipv6.isPublicIP();
    const Address now = offered ? ipv6 : Address();
    if (now == m_address)
        return;
    // the ping caps stay: naming address after address must not buy more pings
    m_address = now;
    m_challenge = 0;
    dropKey();
}

void ForeignIPv6::pingSent(uint32 challenge, const Address& ourIPv6, uint64 nowMs)
{
    if (m_pings >= kMaxPings)
        m_pings = 0;   // the pause is over
    ++m_pings;
    m_challenge = challenge;
    m_pingedMs = nowMs;
    m_pingPrefix = prefixOf(ourIPv6);
    dropKey();
}

bool ForeignIPv6::answered(uint32 key, uint16 obfuscationPort, uint64 nowMs)
{
    if (m_challenge == 0 || key == 0 || obfuscationPort == 0)
        return false;
    m_challenge = 0;
    m_pings = 0;
    m_key = key;
    m_port = obfuscationPort;
    m_keyMs = nowMs;
    return true;
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

ForeignIPv6::Prefix ForeignIPv6::prefixOf(const Address& ipv6)
{
    Prefix out{};
    if (ipv6.isIPv6())
        std::copy_n(ipv6.ipv6Bytes().begin(), out.size(), out.begin());
    return out;
}

void ForeignIPv6::dropKey()
{
    m_key = 0;
    m_port = 0;
    m_keyMs = 0;
}

} // namespace eMule
