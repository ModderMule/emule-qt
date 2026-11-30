#pragma once

/// @file PinnedRelay.h
/// @brief Loopback SOCKS5 relay: gives Qt's HTTP stack the bound interface.
///
/// QNetworkAccessManager opens its own sockets and has no bind option, so its requests
/// followed the default route. GuardedNetworkAccessManager points them here as a proxy; the
/// outgoing leg is bound and pinned like any other socket (BindAddress.h, InterfacePin.h).
/// TLS, HTTP/2 and certificate checks stay in Qt, end to end.
///
/// Fails closed: a blocked selection refuses the CONNECT. Loopback / LAN targets
/// (bypassesProxy()) go unpinned, as their literals do without the relay.
/// Needs Qt 6.12.1: older SOCKS engines can lose the end of a large body at the server's close
/// ("Connection closed"); closing late or HTTP CONNECT does not help there.
/// One per manager, in its thread. Random credentials keep other local processes out.

#include "net/BindAddress.h"
#include "net/HostResolver.h"

#include <QNetworkProxy>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTcpServer>

namespace eMule {

class PinnedRelay : public QObject {
    Q_OBJECT

public:
    explicit PinnedRelay(QObject* parent = nullptr);
    ~PinnedRelay() override;

    /// The proxy to use now; listens on first use. A changed binding drops what was opened on
    /// the old one and gives new credentials, so Qt reuses no kept-alive connection.
    [[nodiscard]] QNetworkProxy proxy();

private:
    void rotate(const BindAddress::Resolution& binding);
    void onNewConnection();

    QTcpServer m_server;
    HostResolver m_resolver;
    BindAddress::Resolution m_binding;
    QString m_user;
    QString m_password;
    QList<QPointer<QObject>> m_links;   ///< open connections
};

} // namespace eMule
