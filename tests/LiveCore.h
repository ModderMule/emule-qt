#pragma once

/// @file LiveCore.h
/// @brief Helpers for live tests that drive a scratch emulecored over its REST API.

#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRandomGenerator>
#include <QTcpServer>
#include <QTest>
#include <QUdpSocket>

#include <memory>
#include <set>

namespace eMule::testing {

/// A port free for TCP and UDP, below the ephemeral range: nobody gets it meanwhile.
inline int freePort()
{
    static std::set<int> given;
    for (int i = 0; i < 200; ++i) {
        const int port = int(QRandomGenerator::global()->bounded(20000, 32000));
        QTcpServer tcp;
        QUdpSocket udp;
        if (!given.contains(port) && tcp.listen(QHostAddress::Any, quint16(port)) && udp.bind(QHostAddress::Any, quint16(port))) {
            given.insert(port);
            return port;
        }
    }
    return 0;
}

/// POST (body given) or GET @p path of the core's REST API at 127.0.0.1:@p port.
inline QJsonObject coreApi(int port, const QByteArray& key, const QString& path, const QJsonObject& body = {},
                           int* status = nullptr)
{
    QNetworkAccessManager net;
    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/api/v1%2").arg(port).arg(path)));
    req.setRawHeader("X-Api-Key", key);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    req.setTransferTimeout(10000);
    std::unique_ptr<QNetworkReply> reply(body.isEmpty() ? net.get(req) : net.post(req, QJsonDocument(body).toJson()));
    (void)QTest::qWaitFor([&] { return reply->isFinished(); }, 15000);
    if (status)
        *status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    return QJsonDocument::fromJson(reply->readAll()).object();
}

} // namespace eMule::testing
