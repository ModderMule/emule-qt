#include "pch.h"
/// @file ProxiedPeerCheck.cpp
/// @brief Spots inbound peers that all arrive from our own default gateway.

#include "net/ProxiedPeerCheck.h"
#include "net/DefaultGateway.h"

#include <algorithm>

namespace eMule {

ProxiedPeerCheck::ProxiedPeerCheck(GatewayLookup gateways)
    : m_gateways(std::move(gateways))
{
    if (!m_gateways) {
        m_gateways = [] {
            std::vector<Address> out;
            for (const GatewayCandidate& c : allDefaultGateways(Address::Family::IPv4))
                out.push_back(c.address);
            return out;
        };
    }
}

bool ProxiedPeerCheck::notePeer(const Address& peer)
{
    // v6 peers never pass docker-proxy's v4 bridge; they only prove nothing
    if (m_done || !peer.isIPv4())
        return false;
    if (m_first.isNull())
        m_first = peer;
    else if (peer != m_first) {
        m_done = true;   // real peer addresses come through
        return false;
    }
    if (++m_count < kThreshold)
        return false;

    m_done = true;
    if (!m_first.isLan())
        return false;
    const std::vector<Address> gateways = m_gateways();
    return std::ranges::find(gateways, m_first) != gateways.end();
}

} // namespace eMule
