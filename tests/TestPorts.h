#pragma once

/// @file TestPorts.h
/// @brief A port that is really free, for tests that listen on all interfaces, close a
///        port and use it again, or need one nothing listens on.
///
/// Port 0 won't do there: macOS hands a wildcard socket a port another program holds on
/// 127.0.0.1, and a closed one goes to whoever asks next. Port 0 on a loopback address
/// that stays open is fine.

#include "net/ListenConflict.h"

#include <QDir>
#include <QHostAddress>
#include <QLockFile>
#include <QRandomGenerator>
#include <QTcpServer>
#include <QUdpSocket>

#include <memory>
#include <vector>

namespace eMule::testing {

/// Nobody holds @p port, TCP or UDP, on any local address.
inline bool portIsFree(quint16 port)
{
    const QHostAddress any(QHostAddress::Any);
    if (!heldLocalAddresses(any, port).isEmpty() || ipv4WildcardHeld(port, QAbstractSocket::TcpSocket)
        || ipv4WildcardHeld(port, QAbstractSocket::UdpSocket))
        return false;
    for (const auto loopback : {QHostAddress::LocalHost, QHostAddress::LocalHostIPv6}) {
        QUdpSocket udp;   // other errors: no IPv6 here
        if (!udp.bind(QHostAddress(loopback), port, QAbstractSocket::DontShareAddress)
            && udp.error() == QAbstractSocket::AddressInUseError)
            return false;
    }
    QTcpServer tcp;
    QUdpSocket udp;
    return tcp.listen(any, port) && udp.bind(any, port, QAbstractSocket::DontShareAddress);
}

/// A port free for TCP and UDP on every local address; 0 if none was found. Below the
/// ephemeral range, so the OS gives it to nobody, and locked for other tests until this
/// process ends.
inline quint16 freePort()
{
    static std::vector<std::unique_ptr<QLockFile>> locks;
    const QDir dir(QDir::temp().filePath(QStringLiteral("emuleqt-test-ports")));
    if (!dir.mkpath(QStringLiteral(".")))
        return 0;
    for (int i = 0; i < 200; ++i) {
        const auto port = static_cast<quint16>(QRandomGenerator::system()->bounded(20000, 32000));
        auto lock = std::make_unique<QLockFile>(dir.filePath(QStringLiteral("%1.lock").arg(port)));
        lock->setStaleLockTime(0);   // stale only when its process is gone
        if (lock->tryLock(0) && portIsFree(port)) {
            locks.push_back(std::move(lock));
            return port;
        }
    }
    return 0;
}

} // namespace eMule::testing
