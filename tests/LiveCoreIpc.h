#pragma once

/// @file LiveCoreIpc.h
/// @brief A test's CBOR IPC client of a scratch emulecored: localhost handshake without token
/// (no TLS, IpcClientHandler::handleHandshake), requests answered by seqId, pushes kept.
/// Link eMule::Ipc.

#include "IpcConnection.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"

#include <QCborArray>
#include <QCborMap>
#include <QHostAddress>
#include <QTcpSocket>
#include <QTest>

#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace eMule::testing {

class CoreIpc {
public:
    /// Connects to 127.0.0.1:@p port and shakes hands; false when the core did not answer.
    bool connect(int port, int timeoutMs = 30000)
    {
        auto* socket = new QTcpSocket;
        socket->connectToHost(QHostAddress::LocalHost, quint16(port));
        if (!socket->waitForConnected(timeoutMs)) {
            delete socket;
            return false;
        }
        m_conn = std::make_unique<Ipc::IpcConnection>(socket);
        QObject::connect(m_conn.get(), &Ipc::IpcConnection::messageReceived, m_conn.get(), [this](const Ipc::IpcMessage& m) {
            if (m.seqId() != 0 && m_waiting.contains(m.seqId()))
                m_answers[m.seqId()] = m;
            else
                pushes.push_back(m);
        });
        Ipc::IpcMessage hello(Ipc::IpcMsgType::Handshake);
        hello.append(QString::fromLatin1(Ipc::ProtocolVersion)).append(QString());
        const auto ok = request(hello, timeoutMs);
        return ok && ok->type() == Ipc::IpcMsgType::HandshakeOk;
    }

    /// Sends @p msg under a fresh seqId; the answer, or nothing after @p timeoutMs.
    std::optional<Ipc::IpcMessage> request(const Ipc::IpcMessage& msg, int timeoutMs = 15000)
    {
        if (!m_conn)
            return std::nullopt;
        const int seq = ++m_seq;
        m_waiting[seq] = true;
        m_conn->sendMessage(msg.withSeqId(seq));
        (void)QTest::qWaitFor([&] { return m_answers.contains(seq) || !m_conn->isConnected(); }, timeoutMs);
        m_waiting.erase(seq);
        const auto it = m_answers.find(seq);
        if (it == m_answers.end())
            return std::nullopt;
        Ipc::IpcMessage out = it->second;
        m_answers.erase(it);
        return out;
    }

    /// A Result request ([ok, data]): data when ok, else nothing (@p error gets the reason).
    std::optional<QCborMap> call(Ipc::IpcMsgType type, const QCborArray& fields = {}, QString* error = nullptr, int timeoutMs = 15000)
    {
        Ipc::IpcMessage m(type);
        for (const auto& f : fields)
            m.append(f);
        const auto r = request(m, timeoutMs);
        if (!r) {
            if (error)
                *error = QStringLiteral("no answer");
            return std::nullopt;
        }
        if (!r->fieldBool(0)) {
            if (error)
                *error = r->field(1).isMap() ? r->fieldMap(1).value(QStringLiteral("error")).toVariant().toString() : r->field(1).toVariant().toString();
            return std::nullopt;
        }
        return r->fieldMap(1);
    }

    std::vector<Ipc::IpcMessage> pushes;   ///< seqId 0 or unasked

private:
    std::unique_ptr<Ipc::IpcConnection> m_conn;
    std::map<int, bool> m_waiting;
    std::map<int, Ipc::IpcMessage> m_answers;
    int m_seq = 0;
};

} // namespace eMule::testing
