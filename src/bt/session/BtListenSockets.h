#pragma once

/// @file BtListenSockets.h
/// @brief The session's open listen sockets, from libtorrent's listen alerts. One socket per
///        local address; on a busy port libtorrent takes the next free one for that address
///        only, so the port can differ per address (#340).

#include "BtTypes.h"

namespace eMule::bt {

class BtListenSockets {
public:
    /// listen_succeeded_alert. True: the address has a new port (its TCP and UDP alerts
    /// count once).
    bool opened(const QString& address, quint16 port, bool tcp);
    /// listen_failed_alert: no socket on @p address; @p tcpOnly = only its accept died.
    void failed(const QString& address, bool tcpOnly);
    void clear() { m_sockets.clear(); }
    /// Keeps the addresses of @p local: libtorrent says nothing when an address goes away.
    /// Wildcards stay.
    void keepOnly(const QStringList& local);

    [[nodiscard]] bool isEmpty() const { return m_sockets.isEmpty(); }
    [[nodiscard]] const QList<BtListenEndpoint>& sockets() const { return m_sockets; }
    /// The TCP port peers come in on: IPv4 first (the one routers forward), @p wanted over
    /// another, loopback and link-local last. 0 = no TCP socket.
    [[nodiscard]] quint16 tcpPort(quint16 wanted) const;

    /// Reachable from another network: not loopback, not link-local.
    [[nodiscard]] static bool isRoutable(const QString& address);

private:
    QList<BtListenEndpoint> m_sockets;
};

} // namespace eMule::bt
