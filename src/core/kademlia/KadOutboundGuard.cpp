#include "pch.h"
/// @file KadOutboundGuard.cpp
/// @brief Mirror of the receivers' Kad flood allowance, per destination IP.

#include "kademlia/KadOutboundGuard.h"
#include "utils/Opcodes.h"
#include "utils/TimeUtils.h"

#include <algorithm>

namespace eMule::kad {

namespace {
constexpr int64 kBucketMax = MIN2MS(1);   // MFC: a full minute of allowance
constexpr uint64 kMetricWindow = MIN2MS(1);

int64 costOf(uint8 opcode)
{
    const uint32 n = mfcRequestsPerMinute(opcode);
    return n ? kBucketMax / n : 0;
}
} // namespace

uint32 mfcRequestsPerMinute(uint8 opcode)
{
    // MFC PacketTracking.cpp:113-149
    switch (opcode) {
    case KADEMLIA2_BOOTSTRAP_REQ:      return 2;
    case KADEMLIA2_HELLO_REQ:          return 3;
    case KADEMLIA2_REQ:                return 10;
    case KADEMLIA2_SEARCH_NOTES_REQ:
    case KADEMLIA2_SEARCH_KEY_REQ:
    case KADEMLIA2_SEARCH_SOURCE_REQ:  return 3;
    case KADEMLIA2_PUBLISH_KEY_REQ:    return 4;
    case KADEMLIA2_PUBLISH_SOURCE_REQ: return 3;
    case KADEMLIA2_PUBLISH_NOTES_REQ:  return 2;
    case KADEMLIA_FIREWALLED2_REQ:
    case KADEMLIA_FIREWALLED_REQ:
    case KADEMLIA_FINDBUDDY_REQ:       return 2;
    case KADEMLIA_CALLBACK_REQ:        return 1;
    case KADEMLIA2_PING:               return 2;
    default:                           return 0;
    }
}

uint8 floodBucketOpcode(uint8 opcode)
{
    return opcode == KADEMLIA_FIREWALLED2_REQ ? uint8{KADEMLIA_FIREWALLED_REQ} : opcode;
}

bool OutboundGuard::allows(uint32 ip, uint8 opcode, Priority prio, uint32 count, uint64 now) const
{
    opcode = floodBucketOpcode(opcode);
    const int64 cost = costOf(opcode);
    if (cost == 0 || count == 0)
        return true;
    int64 reserve = kJitterMs;
    if (prio == Priority::Background && opcode == KADEMLIA2_REQ)
        reserve += cost * kForegroundReqReserve;

    // Never sent to: the receiver's bucket starts full
    const auto it = m_ips.find(ip);
    const int64 tokens = it == m_ips.end() ? kBucketMax : tokensAt(it->second, now);
    return tokens - cost * static_cast<int64>(count) >= reserve;
}

uint32 OutboundGuard::charge(uint32 ip, uint8 opcode, uint64 now)
{
    opcode = floodBucketOpcode(opcode);
    const int64 cost = costOf(opcode);
    if (cost == 0)
        return 0;
    PerIP& per = m_ips.try_emplace(ip, PerIP{kBucketMax, now, {}}).first->second;
    // Same arithmetic as the receiver: refill, cap, charge. Ungated opcodes may go negative.
    per.tokens = tokensAt(per, now) - cost;
    per.lastSent = now;

    auto it = std::ranges::find(per.sent, opcode, &Sent::opcode);
    if (it == per.sent.end())
        it = per.sent.insert(it, Sent{opcode, {}});
    std::erase_if(it->times, [now](uint64 t) { return now - t >= kMetricWindow; });
    it->times.push_back(now);
    return static_cast<uint32>(it->times.size());
}

void OutboundGuard::cleanup(uint64 now)
{
    // Full again and no send left in the metric window: the entry says nothing new
    std::erase_if(m_ips, [now](const auto& kv) {
        return tokensAt(kv.second, now) >= kBucketMax && now - kv.second.lastSent >= kMetricWindow;
    });
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

int64 OutboundGuard::tokensAt(const PerIP& per, uint64 now)
{
    return std::min(kBucketMax, per.tokens + static_cast<int64>(now - per.lastSent));
}

} // namespace eMule::kad
