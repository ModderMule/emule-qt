#pragma once

/// @file ProxiedPeerCheck.h
/// @brief Spots inbound peers that all arrive from our own default gateway.
///
/// Docker's userland proxy (docker-proxy, used when its iptables rules are missing,
/// e.g. Synology after a DSM firewall reload) accepts each peer itself and dials
/// the container from the bridge gateway. Every peer then looks like one LAN
/// address: per-IP limits and bans, LowID callbacks and source exchange break.
/// After enough inbound peers from that one gateway address, warn once.

#include "net/Address.h"

#include <functional>
#include <vector>

namespace eMule {

class ProxiedPeerCheck {
public:
    using GatewayLookup = std::function<std::vector<Address>()>;

    static constexpr int kThreshold = 20;   ///< inbound peers before a verdict

    /// @p gateways defaults to the IPv4 default gateways of the routing table.
    explicit ProxiedPeerCheck(GatewayLookup gateways = {});

    /// Feed one accepted inbound peer. True exactly once: the warning is due.
    [[nodiscard]] bool notePeer(const Address& peer);

    [[nodiscard]] bool done() const noexcept { return m_done; }
    [[nodiscard]] const Address& suspect() const noexcept { return m_first; }

private:
    GatewayLookup m_gateways;
    Address m_first;
    int m_count = 0;
    bool m_done = false;
};

} // namespace eMule
