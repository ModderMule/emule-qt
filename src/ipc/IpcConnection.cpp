/// @file IpcConnection.cpp
/// @brief Framed CBOR-over-TCP connection — implementation.

#include "IpcConnection.h"

#include <QCborValue>
#include <QPointer>
#include <QSslSocket>
#include <QScopeGuard>
#include <QThread>
#include <QtEndian>

#include <algorithm>
#include <utility>

namespace eMule::Ipc {

namespace {
/// An empty read buffer larger than this gives its memory back.
constexpr qsizetype kKeepReadBuffer = 256 * 1024;
} // namespace

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

IpcConnection::IpcConnection(QTcpSocket* socket, QObject* parent)
    : QObject(parent)
    , m_socket(socket)
{
    m_socket->setParent(this);

    connect(m_socket, &QTcpSocket::readyRead, this, &IpcConnection::onReadyRead);
    connect(m_socket, &QTcpSocket::disconnected, this, &IpcConnection::onDisconnected);
    connect(m_socket, &QAbstractSocket::errorOccurred, this, &IpcConnection::onErrorOccurred);
    connect(m_socket, &QIODevice::bytesWritten, this, &IpcConnection::onBytesWritten);

    m_stallTimer.setInterval(1000);
    connect(&m_stallTimer, &QTimer::timeout, this, &IpcConnection::onStallCheck);
}

IpcConnection::~IpcConnection() = default;

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

IpcConnection::SendResult IpcConnection::sendMessage(const IpcMessage& msg)
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState)
        return SendResult::Closed;

    // A peer this far behind is not reading at all. Queueing more only grows our
    // memory and the pile it has to chew through; a reconnect resyncs it from zero.
    if (m_hardWriteLimit > 0 && m_socket->bytesToWrite() > m_hardWriteLimit) {
        emit protocolError(QStringLiteral("Write backlog of %1 bytes — peer is not reading")
                               .arg(m_socket->bytesToWrite()));
        abort();
        return SendResult::Overflow;
    }

    const QByteArray cborBytes = msg.toArray().toCborValue().toCbor();
    // was: above MaxPayloadSize not sent, and a list of 17000 downloads showed empty
    if (cborBytes.size() > MaxMessageSize)
        return SendResult::TooLarge;
    if (cborBytes.size() <= qsizetype(MaxPayloadSize)) {
        m_socket->write(encodeFrame(cborBytes));
    } else {
        for (qsizetype at = 0; at < cborBytes.size(); at += MessagePartSize) {
            const bool last = at + MessagePartSize >= cborBytes.size();
            IpcMessage part(IpcMsgType::MessagePart, msg.seqId());
            part.append(last);
            part.append(QCborValue(cborBytes.mid(at, MessagePartSize)));
            m_socket->write(part.toFrame());
        }
    }
    m_socket->flush();
    return SendResult::Sent;
}

IpcConnection::SendResult IpcConnection::sendPush(const IpcMessage& msg)
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState)
        return SendResult::Closed;

    const quint64 key = snapshotPushKey(msg);
    if (key != 0) {
        // Whatever was held under this key is older than msg either way
        std::erase_if(m_held, [key](const auto& held) { return held.first == key; });
        if (m_softWriteLimit > 0 && m_socket->bytesToWrite() > m_softWriteLimit) {
            m_held.emplace_back(key, msg);
            return SendResult::Held;
        }
    }
    return sendMessage(msg);
}

void IpcConnection::setWriteLimits(qint64 soft, qint64 hard)
{
    m_softWriteLimit = soft;
    m_hardWriteLimit = hard;
}

qint64 IpcConnection::pendingWriteBytes() const
{
    return m_socket ? m_socket->bytesToWrite() : 0;
}

bool IpcConnection::hasPendingInput() const
{
    return !m_queue.empty() || hasCompleteFrame()
        || (!m_inputClosed && m_socket && m_socket->bytesAvailable() > 0);
}

void IpcConnection::abort()
{
    m_held.clear();
    // Nothing queued is delivered either, so disconnected() is not held back
    m_inputClosed = true;
    m_queue.clear();
    m_queuedKeys.clear();
    m_readBuffer.clear();
    m_parts.clear();
    if (m_socket)
        m_socket->abort();
}

bool IpcConnection::isConnected() const
{
    return m_socket && m_socket->state() == QAbstractSocket::ConnectedState;
}

void IpcConnection::close()
{
    if (m_socket)
        m_socket->disconnectFromHost();
}

QTcpSocket* IpcConnection::socket() const
{
    return m_socket;
}

bool IpcConnection::isEncrypted() const
{
    const auto* ssl = qobject_cast<const QSslSocket*>(m_socket);
    return ssl && ssl->isEncrypted();
}

// ---------------------------------------------------------------------------
// Private slots
// ---------------------------------------------------------------------------

void IpcConnection::onReadyRead()
{
    if (m_inputClosed) {
        m_socket->readAll();
        return;
    }
    m_readBuffer.append(m_socket->readAll());
    if (m_inputLimit > 0 && m_readBuffer.size() > m_inputLimit) {
        closeInput(QStringLiteral("Input buffer limit exceeded (%1 bytes)").arg(m_readBuffer.size()));
        return;
    }

    const QPointer<IpcConnection> self(this);
    emit activity();
    if (!self)
        return;

    // Re-entrancy. Handlers of messageReceived open modal dialogs, and dispatching
    // from inside such a nested event loop would run handlers inside handlers.
    // Appending is safe; drain() picks the bytes up when the outer pass resumes.
    // (Qt normally keeps a nested readyRead from this socket back by itself.)
    if (m_dispatching) {
        if (!m_blockedReported && QThread::currentThread()->loopLevel() > m_dispatchLoopLevel) {
            m_blockedReported = true;
            emit dispatchBlocked();
        }
        return;
    }

    drain();
}

void IpcConnection::onBytesWritten()
{
    if (!m_held.empty() && m_socket->bytesToWrite() <= m_softWriteLimit / 2)
        flushHeld();
}

void IpcConnection::drain()
{
    m_drainQueued = false;
    if (m_dispatching || !m_socket)
        return;

    m_dispatching = true;
    m_dispatchLoopLevel = QThread::currentThread()->loopLevel();
    m_blockedReported = false;
    m_stallTimer.start();
    const QPointer<IpcConnection> self(this);
    const auto clearDispatching = qScopeGuard([self] {
        if (self) {
            self->m_dispatching = false;
            self->m_stallTimer.stop();
        }
    });

    // What a handler's nested event loop left in the socket on an earlier pass
    if (!m_inputClosed && m_socket->bytesAvailable() > 0) {
        m_readBuffer.append(m_socket->readAll());
        if (m_inputLimit > 0 && m_readBuffer.size() > m_inputLimit) {
            closeInput(QStringLiteral("Input buffer limit exceeded (%1 bytes)").arg(m_readBuffer.size()));
            return;
        }
    }

    // One pass gets m_budgetMs, then the event loop gets a turn: input and paint
    // must not wait for a backlog to clear. Decoding takes at most half of it, so
    // a deep buffer cannot starve the dispatch below.
    QElapsedTimer clock;
    clock.start();
    decodeFrames(clock, m_budgetMs / 2);
    if (!self)
        return;

    bool first = true;
    while (!m_queue.empty()) {
        // At least one per pass, however slow the clock says we are
        if (!first && m_budgetMs > 0 && clock.elapsed() >= m_budgetMs)
            break;

        Queued entry = std::move(m_queue.front());
        m_queue.pop_front();
        const qint64 seq = m_queueBase++;
        if (!entry.live)
            continue;
        if (entry.key != 0 && m_queuedKeys.value(entry.key, -1) == seq)
            m_queuedKeys.remove(entry.key);
        first = false;

        if (entry.msg.isValid())
            emit messageReceived(entry.msg);
        else
            emit protocolError(QStringLiteral("Invalid IPC message received"));

        // A handler is allowed to tear this connection down — Shutdown does.
        if (!self)
            return;
    }

    // Left over for the next turn: what the budget cut off, and what arrived
    // during a handler's nested event loop — no readyRead announced those bytes,
    // so without this they would wait for whatever the peer sends next.
    if (hasPendingInput())
        scheduleDrain();
    else if (m_disconnectPending)
        reportDisconnect();
}

void IpcConnection::onStallCheck()
{
    // Reached only through an event loop running inside a handler
    if (!m_dispatching || m_blockedReported || !hasPendingInput())
        return;
    m_blockedReported = true;
    emit dispatchBlocked();
}

void IpcConnection::onDisconnected()
{
    reportDisconnect();
}

void IpcConnection::onErrorOccurred(QAbstractSocket::SocketError error)
{
    Q_UNUSED(error)
    reportDisconnect();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void IpcConnection::decodeFrames(const QElapsedTimer& clock, int budgetMs)
{
    if (m_inputClosed)
        return;

    for (;;) {
        if (budgetMs > 0 && !m_queue.empty() && clock.elapsed() >= budgetMs)
            break;

        // Check for oversized frame in progress before waiting for more bytes
        if (m_readBuffer.size() >= FrameHeaderSize) {
            const auto payloadLen = qFromBigEndian<uint32_t>(
                reinterpret_cast<const uint8_t*>(m_readBuffer.constData()));
            if (payloadLen > MaxPayloadSize || (m_inputLimit > 0 && qint64(payloadLen) > m_inputLimit)) {
                closeInput(QStringLiteral("Oversized frame: %1 bytes").arg(payloadLen));
                return;
            }
        }

        // TLS (when used) sits below the socket: frames are plain here
        auto outcome = decodeFrame(m_readBuffer);
        if (outcome.status == FrameDecodeStatus::Incomplete)
            break;
        if (outcome.status == FrameDecodeStatus::ProtocolError) {
            closeInput(outcome.error.isEmpty() ? QStringLiteral("Invalid IPC frame") : outcome.error);
            return;
        }

        m_readBuffer.remove(0, outcome.result.bytesConsumed);
        IpcMessage msg(std::move(outcome.result.message));
        if (msg.type() == IpcMsgType::MessagePart) {
            if (!takePart(msg))
                return;
        } else if (!m_parts.isEmpty()) {
            closeInput(QStringLiteral("IPC message part missing"));
            return;
        } else {
            enqueue(std::move(msg));
        }
        if (m_maxQueuedMessages > 0 && static_cast<int>(m_queue.size()) > m_maxQueuedMessages) {
            closeInput(QStringLiteral("Incoming message queue limit exceeded (%1)").arg(m_queue.size()));
            return;
        }
    }
    // remove() keeps the memory: the largest answer ever stayed held
    if (m_readBuffer.isEmpty() && m_readBuffer.capacity() > kKeepReadBuffer)
        m_readBuffer = QByteArray();
}

bool IpcConnection::takePart(const IpcMessage& part)
{
    const QByteArray bytes = part.field(1).toByteArray();
    const qint64 limit = m_inputLimit > 0 ? std::min(m_inputLimit, MaxMessageSize) : MaxMessageSize;
    if (bytes.isEmpty() || m_parts.size() + bytes.size() > limit) {
        closeInput(QStringLiteral("Invalid IPC message part (%1 bytes)").arg(m_parts.size() + bytes.size()));
        return false;
    }
    m_parts.append(bytes);
    if (!part.fieldBool(0))
        return true;

    const QByteArray whole = std::exchange(m_parts, {});
    QCborParserError error{};
    const QCborValue value = QCborValue::fromCbor(whole, &error);
    if (error.error != QCborError::NoError || !value.isArray()) {
        closeInput(QStringLiteral("Invalid IPC message in parts"));
        return false;
    }
    enqueue(IpcMessage(value.toArray()));
    return true;
}

void IpcConnection::closeInput(const QString& reason)
{
    // What was decoded ahead of the bad frame still counts; nothing after it does
    m_inputClosed = true;
    m_readBuffer.clear();
    m_parts.clear();
    const QPointer<IpcConnection> self(this);
    emit protocolError(reason);
    if (self)
        close();
}

void IpcConnection::reportDisconnect()
{
    if (m_disconnectEmitted)
        return;

    // What the peer sent before it closed is still owed to the handlers, and a
    // listener told "gone" now would drop it. drain() comes back here when through.
    if (hasPendingInput()) {
        m_disconnectPending = true;
        scheduleDrain();
        return;
    }
    m_disconnectPending = false;
    m_disconnectEmitted = true;
    emit disconnected();
}

void IpcConnection::enqueue(IpcMessage msg)
{
    const qint64 seq = m_queueBase + static_cast<qint64>(m_queue.size());
    const quint64 key = m_coalesceIncoming && msg.isValid() ? snapshotPushKey(msg) : 0;
    if (key != 0) {
        // The older one reports a state this one replaces. It keeps its slot as a
        // dead entry so the newer is delivered in its own place in the stream.
        if (const auto it = m_queuedKeys.constFind(key); it != m_queuedKeys.constEnd()) {
            m_queue[static_cast<std::size_t>(*it - m_queueBase)].live = false;
            ++m_coalesced;
        }
        m_queuedKeys.insert(key, seq);
    }
    m_queue.push_back({std::move(msg), key, true});
}

bool IpcConnection::hasCompleteFrame() const
{
    if (m_readBuffer.size() < FrameHeaderSize)
        return false;
    const auto payloadLen = qFromBigEndian<uint32_t>(
        reinterpret_cast<const uint8_t*>(m_readBuffer.constData()));
    return payloadLen <= MaxPayloadSize
        && m_readBuffer.size() - FrameHeaderSize >= static_cast<qsizetype>(payloadLen);
}

void IpcConnection::scheduleDrain()
{
    if (m_drainQueued)
        return;
    m_drainQueued = true;
    QMetaObject::invokeMethod(this, &IpcConnection::drain, Qt::QueuedConnection);
}

void IpcConnection::flushHeld()
{
    // Taken first: a send can overflow and abort(), which clears m_held
    const auto held = std::exchange(m_held, {});
    for (const auto& [key, msg] : held) {
        if (sendMessage(msg) != SendResult::Sent)
            return;
    }
}

} // namespace eMule::Ipc
