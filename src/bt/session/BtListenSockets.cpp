#include "session/BtListenSockets.h"

#include <QHostAddress>

#include <algorithm>

namespace eMule::bt {

bool BtListenSockets::opened(const QString& address, quint16 port, bool tcp)
{
    const bool known = std::ranges::any_of(m_sockets, [&](const BtListenEndpoint& e) {
        return e.address == address && e.port == port;
    });
    // a new port: the old sockets of this address are closed
    m_sockets.removeIf([&](const BtListenEndpoint& e) {
        return e.address == address && (e.port != port || e.tcp == tcp);
    });
    m_sockets.append({address, port, tcp});
    return !known;
}

void BtListenSockets::failed(const QString& address, bool tcpOnly)
{
    m_sockets.removeIf([&](const BtListenEndpoint& e) { return e.address == address && (e.tcp || !tcpOnly); });
}

void BtListenSockets::keepOnly(const QStringList& local)
{
    QList<QHostAddress> keep;
    for (const QString& a : local)
        keep.append(QHostAddress(a));
    m_sockets.removeIf([&keep](const BtListenEndpoint& e) {
        const QHostAddress a(e.address);
        if (a == QHostAddress(QHostAddress::AnyIPv4) || a == QHostAddress(QHostAddress::AnyIPv6))
            return false;
        // scope ids are written differently (index or name): compare without
        return std::ranges::none_of(keep, [&a](const QHostAddress& k) {
            return k.isEqual(a, QHostAddress::TolerantConversion)
                   || (k.protocol() == QAbstractSocket::IPv6Protocol && a.protocol() == QAbstractSocket::IPv6Protocol
                       && std::ranges::equal(k.toIPv6Address().c, a.toIPv6Address().c));
        });
    });
}

quint16 BtListenSockets::tcpPort(quint16 wanted) const
{
    const auto rank = [wanted](const BtListenEndpoint& e) {
        return (isRoutable(e.address) ? 4 : 0) + (e.address.contains(QLatin1Char(':')) ? 0 : 2) + (e.port == wanted ? 1 : 0);
    };
    quint16 port = 0;
    int best = -1;
    for (const BtListenEndpoint& e : m_sockets)
        if (e.tcp && rank(e) > best) {
            best = rank(e);
            port = e.port;
        }
    return port;
}

bool BtListenSockets::isRoutable(const QString& address)
{
    const QHostAddress a(address);
    return !a.isLoopback() && !a.isLinkLocal();
}

} // namespace eMule::bt
