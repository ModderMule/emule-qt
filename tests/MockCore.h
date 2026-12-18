#pragma once

/// @file MockCore.h
/// @brief A core on loopback for tests of the GUI's IpcClient.

#include "IpcConnection.h"
#include "IpcMessage.h"

#include <QCborArray>
#include <QObject>
#include <QTcpServer>
#include <QTcpSocket>

#include <algorithm>
#include <functional>
#include <memory>

namespace eMule::testing {

using Ipc::IpcConnection;
using Ipc::IpcMessage;
using Ipc::IpcMsgType;

/// A core as the GUI sees it: a port, a handshake, replies and pushes — each of
/// which a test can switch off to build the busy state it is about.
class MockCore : public QObject {
public:
    bool answerHandshake = true;
    QString refuseWith;          ///< non-empty: turn the handshake down with this text
    bool loading = false;
    QString loadStage;
    qint64 pid = 0;              ///< 0: an older core, which sends no pid
    bool answerPing = true;
    bool answerRequests = true;  ///< everything but Handshake/Subscribe/Ping
    std::function<void(const IpcMessage&)> onRequest;
    std::function<IpcMessage(const IpcMessage&)> syncLogs;   ///< the SyncLogs reply; unset: no lines

    MockCore()
    {
        connect(&m_server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* socket = m_server.nextPendingConnection()) {
                ++connections;
                m_conn = std::make_unique<IpcConnection>(socket);
                connect(m_conn.get(), &IpcConnection::messageReceived, this,
                        &MockCore::onMessage);
            }
        });
    }

    [[nodiscard]] bool listen() { return m_server.listen(QHostAddress::LocalHost, 0); }
    [[nodiscard]] quint16 port() const { return m_server.serverPort(); }

    void push(const IpcMessage& msg)
    {
        if (m_conn)
            m_conn->sendMessage(msg);
    }

    void reply(const IpcMessage& request, const QCborValue& data = {})
    {
        push(IpcMessage::makeResult(request.seqId(), true, data));
    }

    void dropClient()
    {
        if (m_conn)
            m_conn->abort();
    }

    [[nodiscard]] int count(IpcMsgType type) const
    {
        return static_cast<int>(std::count_if(received.cbegin(), received.cend(),
            [type](const IpcMessage& msg) { return msg.type() == type; }));
    }

    [[nodiscard]] IpcMessage last(IpcMsgType type) const
    {
        for (auto it = received.crbegin(); it != received.crend(); ++it) {
            if (it->type() == type)
                return *it;
        }
        return {};
    }

    QList<IpcMessage> received;
    int connections = 0;

private:
    void onMessage(const IpcMessage& msg)
    {
        received.append(msg);
        switch (msg.type()) {
        case IpcMsgType::Handshake: {
            if (!refuseWith.isEmpty()) {
                push(IpcMessage::makeError(msg.seqId(), 401, refuseWith));
                return;
            }
            if (!answerHandshake)
                return;
            IpcMessage ok(IpcMsgType::HandshakeOk, msg.seqId());
            ok.append(QStringLiteral("1.0"));
            ok.append(QStringLiteral("mock core"));
            ok.append(QStringLiteral("session-1"));
            ok.append(loading);
            ok.append(loadStage);
            if (pid != 0)
                ok.append(pid);
            push(ok);
            return;
        }
        case IpcMsgType::Subscribe:
            return;
        case IpcMsgType::Ping:
            if (answerPing)
                reply(msg);
            return;
        case IpcMsgType::SyncLogs:
            push(syncLogs ? syncLogs(msg) : IpcMessage::makeResult(msg.seqId(), true, QCborArray{}));
            return;
        case IpcMsgType::GetServerMessages:
            reply(msg, QCborArray{});
            return;
        default:
            break;
        }
        if (onRequest)
            onRequest(msg);
        else if (answerRequests)
            reply(msg);
    }

    QTcpServer m_server;
    std::unique_ptr<IpcConnection> m_conn;
};

} // namespace eMule::testing
