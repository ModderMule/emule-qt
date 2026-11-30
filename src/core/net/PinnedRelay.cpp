#include "pch.h"
/// @file PinnedRelay.cpp
/// @brief Loopback SOCKS5 relay: gives Qt's HTTP stack the bound interface.

#include "net/PinnedRelay.h"
#include "net/IPv6SourcePin.h"
#include "net/InterfacePin.h"
#include "net/ProxySettings.h"
#include "utils/ArgStr.h"
#include "utils/Log.h"

#include <QRandomGenerator>
#include <QTcpSocket>
#include <QTimer>

#include <array>
#include <utility>
#include <vector>

namespace eMule {

namespace {

constexpr qint64 kBufferLimit = 256 * 1024;
constexpr int kHandshakeMs = 10'000;
constexpr int kNextAddressMs = 5'000;    // more addresses to try
constexpr int kLastAddressMs = 30'000;

// SOCKS5 replies (RFC 1928 §6); Qt maps them to its socket errors
enum class Reply : char {
    Ok = 0, Failure = 1, NotAllowed = 2, NetworkUnreachable = 3, HostUnreachable = 4,
    Refused = 5, BadCommand = 7, BadAddress = 8
};

[[nodiscard]] QString randomToken()
{
    std::array<quint32, 6> raw{};
    QRandomGenerator::system()->fillRange(raw.data(), qsizetype(raw.size()));
    return QString::fromLatin1(
        QByteArray(reinterpret_cast<const char*>(raw.data()), sizeof(raw)).toHex());
}

/// One relayed connection; a child of the relay, deletes itself when done.
class RelayLink : public QObject {
public:
    RelayLink(QTcpSocket* local, HostResolver& resolver, QByteArray user, QByteArray password,
              QObject* parent)
        : QObject(parent)
        , m_resolver(resolver)
        , m_local(local)
        , m_user(std::move(user))
        , m_password(std::move(password))
    {
        m_local->setParent(this);
        m_local->setReadBufferSize(kBufferLimit);
        m_timer.setSingleShot(true);
        connect(&m_timer, &QTimer::timeout, this, &RelayLink::onTimeout);
        connect(m_local, &QTcpSocket::readyRead, this, &RelayLink::onLocalReadable);
        connect(m_local, &QTcpSocket::bytesWritten, this, &RelayLink::pumpToLocal);
        connect(m_local, &QTcpSocket::disconnected, this, &RelayLink::finish);
        m_timer.start(kHandshakeMs);
    }

private:
    enum class Stage { Greeting, Auth, Request, Resolving, Connecting, Piping, Closing };

    void onLocalReadable();
    bool readGreeting();
    bool readAuth();
    bool readRequest();
    void dialNext();
    void onConnected();
    void onRemoteError();
    void onTimeout();
    [[nodiscard]] bool prepare(QTcpSocket& socket, const Address& to, Reply& why) const;
    void pumpToLocal();
    void pumpToRemote();
    void refuse(Reply why);
    void closeLocal();
    void sendReply(Reply code);
    void dropRemote();
    void finish();

    HostResolver& m_resolver;
    QTcpSocket* m_local;
    QTcpSocket* m_remote = nullptr;
    QTimer m_timer;
    QByteArray m_user;
    QByteArray m_password;
    QByteArray m_in;
    Stage m_stage = Stage::Greeting;
    std::vector<Address> m_addresses;
    std::size_t m_next = 0;
    quint16 m_port = 0;
    Reply m_why = Reply::HostUnreachable;
    bool m_remoteClosed = false;
};

void RelayLink::onLocalReadable()
{
    if (m_stage == Stage::Piping) {
        pumpToRemote();
        return;
    }
    if (m_stage > Stage::Request)
        return;   // stays in the socket until piping
    m_in += m_local->readAll();
    while ((m_stage == Stage::Greeting && readGreeting()) || (m_stage == Stage::Auth && readAuth())
           || (m_stage == Stage::Request && readRequest())) {}
}

// The readers: true when a message was consumed and the next stage may go on.
bool RelayLink::readGreeting()
{
    if (m_in.size() < 2 || m_in.size() < 2 + quint8(m_in.at(1)))
        return false;
    const qsizetype len = 2 + quint8(m_in.at(1));
    const bool ok = m_in.at(0) == 5 && m_in.mid(2, len - 2).contains('\x02');
    m_in.remove(0, len);
    m_local->write(QByteArray(1, '\x05') + QByteArray(1, ok ? '\x02' : '\xFF'));
    if (!ok) {
        closeLocal();
        return false;
    }
    m_stage = Stage::Auth;
    return true;
}

bool RelayLink::readAuth()
{
    if (m_in.size() < 2)
        return false;
    const qsizetype userLen = quint8(m_in.at(1));
    if (m_in.size() < 3 + userLen)
        return false;
    const qsizetype passLen = quint8(m_in.at(2 + userLen));
    if (m_in.size() < 3 + userLen + passLen)
        return false;
    const bool ok = m_in.mid(2, userLen) == m_user && m_in.mid(3 + userLen, passLen) == m_password;
    m_in.remove(0, 3 + userLen + passLen);
    m_local->write(QByteArray(1, '\x01') + QByteArray(1, ok ? '\x00' : '\x01'));
    if (!ok) {
        closeLocal();
        return false;
    }
    m_stage = Stage::Request;
    return true;
}

bool RelayLink::readRequest()
{
    if (m_in.size() < 5)
        return false;
    const char type = m_in.at(3);
    qsizetype at = 4;
    qsizetype len = 0;
    if (type == 1) {
        len = 4;
    } else if (type == 4) {
        len = 16;
    } else if (type == 3) {
        len = quint8(m_in.at(4));
        at = 5;
    } else {
        refuse(Reply::BadAddress);
        return false;
    }
    if (m_in.size() < at + len + 2)
        return false;
    const QByteArray host = m_in.mid(at, len);
    m_port = quint16((quint8(m_in.at(at + len)) << 8) | quint8(m_in.at(at + len + 1)));
    if (m_in.at(1) != 1) {   // CONNECT
        refuse(Reply::BadCommand);
        return false;
    }
    m_in.remove(0, at + len + 2);
    m_stage = Stage::Resolving;
    m_timer.stop();

    QString name;
    if (type == 3) {
        name = QString::fromUtf8(host);
    } else if (type == 1) {
        name = QStringLiteral("%1.%2.%3.%4").arg(quint8(host[0])).arg(quint8(host[1]))
                   .arg(quint8(host[2])).arg(quint8(host[3]));
    } else {
        name = QHostAddress(reinterpret_cast<const quint8*>(host.constData())).toString();
    }
    // no IPv6 on the interface: its IPv4 first, not a timeout on each AAAA
    const BindAddress::Resolution r = BindAddress::current();
    const bool v4First = r.state == BindAddress::State::Bound && !r.hasGlobalIPv6;
    const int token = m_resolver.resolve(
        name, v4First ? HostResolver::Preference::PreferIPv4 : HostResolver::Preference::Any, this,
        [this](const HostResolver::Result& res) {
            if (m_stage != Stage::Resolving)
                return;
            m_addresses = res.addresses;
            m_stage = Stage::Connecting;
            dialNext();
        });
    if (token == 0)
        refuse(Reply::BadAddress);
    return false;
}

void RelayLink::dialNext()
{
    while (m_next < m_addresses.size()) {
        const Address to = m_addresses[m_next++];
        dropRemote();
        m_remote = new QTcpSocket(this);
        m_remote->setProxy(QNetworkProxy::NoProxy);
        m_remote->setReadBufferSize(kBufferLimit);
        if (!prepare(*m_remote, to, m_why))
            continue;
        connect(m_remote, &QTcpSocket::connected, this, &RelayLink::onConnected);
        connect(m_remote, &QTcpSocket::errorOccurred, this, &RelayLink::onRemoteError);
        m_timer.start(m_next < m_addresses.size() ? kNextAddressMs : kLastAddressMs);
        m_remote->connectToHost(to.toQHostAddress(), m_port);
        return;
    }
    refuse(m_why);
}

void RelayLink::onConnected()
{
    // Darwin can report connected() with no peer before a refusal
    if (m_stage != Stage::Connecting || m_remote->peerPort() == 0)
        return;
    m_timer.stop();
    m_stage = Stage::Piping;
    connect(m_remote, &QTcpSocket::readyRead, this, &RelayLink::pumpToLocal);
    connect(m_remote, &QTcpSocket::bytesWritten, this, &RelayLink::pumpToRemote);
    connect(m_remote, &QTcpSocket::disconnected, this, [this] {
        m_remoteClosed = true;
        pumpToLocal();
    });
    sendReply(Reply::Ok);
    if (!m_in.isEmpty())
        m_remote->write(std::exchange(m_in, {}));
    pumpToRemote();
    pumpToLocal();
}

void RelayLink::onRemoteError()
{
    if (m_stage == Stage::Piping) {
        m_remoteClosed = true;
        pumpToLocal();
        return;
    }
    if (m_stage != Stage::Connecting)
        return;
    switch (m_remote->error()) {
    case QAbstractSocket::ConnectionRefusedError:
        m_why = Reply::Refused;
        break;
    case QAbstractSocket::NetworkError:
        m_why = Reply::NetworkUnreachable;
        break;
    default:
        m_why = Reply::HostUnreachable;
        break;
    }
    m_timer.stop();
    // queued: not from inside the socket's own connect / error signal
    QMetaObject::invokeMethod(this, [this] {
        if (m_stage == Stage::Connecting)
            dialNext();
    }, Qt::QueuedConnection);
}

void RelayLink::onTimeout()
{
    if (m_stage != Stage::Connecting) {
        finish();   // handshake never came, or the last bytes never left
        return;
    }
    m_why = Reply::HostUnreachable;
    dialNext();
}

bool RelayLink::prepare(QTcpSocket& socket, const Address& to, Reply& why) const
{
    if (bypassesProxy(to.toQHostAddress().toString()))
        return true;
    const auto from = BindAddress::sourceFor(to);
    if (!from) {
        why = BindAddress::outboundAllowed() ? Reply::NetworkUnreachable : Reply::NotAllowed;
        return false;
    }
    QHostAddress source = *from;
    if (source == QHostAddress(QHostAddress::AnyIPv6)) {
        // a whole interface still sends IPv6 from the stable address
        if (const Address pinned = IPv6SourcePin::sourceFor(to); !pinned.isNull())
            source = pinned.toQHostAddress();
    }
    if (socket.bind(source, 0) && InterfacePin::pin(socket.socketDescriptor()))
        return true;
    why = Reply::NotAllowed;
    return false;
}

void RelayLink::pumpToLocal()
{
    if (m_stage != Stage::Piping)
        return;
    // only what the reader has room for: the bounded buffers stop the server
    while (m_remote->bytesAvailable() > 0 && m_local->bytesToWrite() < kBufferLimit)
        m_local->write(m_remote->read(64 * 1024));
    if (m_remoteClosed && m_remote->bytesAvailable() == 0)
        closeLocal();
}

void RelayLink::pumpToRemote()
{
    if (m_stage != Stage::Piping || m_remoteClosed)
        return;
    while (m_local->bytesAvailable() > 0 && m_remote->bytesToWrite() < kBufferLimit)
        m_remote->write(m_local->read(64 * 1024));
}

void RelayLink::refuse(Reply why)
{
    sendReply(why);
    closeLocal();
}

void RelayLink::closeLocal()
{
    if (m_stage == Stage::Closing)
        return;
    m_stage = Stage::Closing;
    m_timer.start(kLastAddressMs);
    m_local->disconnectFromHost();   // sends what is queued first, then finish()
}

void RelayLink::sendReply(Reply code)
{
    m_local->write(QByteArray(1, '\x05') + QByteArray(1, char(code))
                   + QByteArray("\x00\x01\x00\x00\x00\x00\x00\x00", 8));
}

void RelayLink::dropRemote()
{
    if (!m_remote)
        return;
    m_remote->disconnect(this);
    m_remote->abort();
    m_remote->deleteLater();
    m_remote = nullptr;
}

void RelayLink::finish()
{
    m_stage = Stage::Closing;
    m_timer.stop();
    m_local->disconnect(this);
    m_local->abort();
    dropRemote();
    deleteLater();
}

} // namespace

PinnedRelay::PinnedRelay(QObject* parent)
    : QObject(parent)
{
    m_server.setProxy(QNetworkProxy::NoProxy);
    connect(&m_server, &QTcpServer::newConnection, this, &PinnedRelay::onNewConnection);
}

PinnedRelay::~PinnedRelay()
{
    // the links use m_resolver: gone before it
    for (const QPointer<QObject>& link : std::exchange(m_links, {}))
        delete link.data();
}

QNetworkProxy PinnedRelay::proxy()
{
    const BindAddress::Resolution now = BindAddress::current();
    if (m_user.isEmpty() || !BindAddress::sameBinding(now, m_binding))
        rotate(now);
    // loopback by name: port 0 on the wildcard can collide with another loopback bind
    if (!m_server.isListening() && !m_server.listen(QHostAddress::LocalHost, 0))
        logWarning(QStringLiteral("HTTP relay: cannot listen: %1").arg(m_server.errorString()));
    // not listening: a dead port, never the default route
    const quint16 port = m_server.isListening() ? m_server.serverPort() : 1;
    return {QNetworkProxy::Socks5Proxy, QStringLiteral("127.0.0.1"), port, m_user, m_password};
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void PinnedRelay::rotate(const BindAddress::Resolution& binding)
{
    m_binding = binding;
    m_user = randomToken();
    m_password = randomToken();
    m_resolver.clearCache();
    // queued: a caller may be inside one of their signals
    for (const QPointer<QObject>& link : std::exchange(m_links, {}))
        if (link)
            link->deleteLater();
}

void PinnedRelay::onNewConnection()
{
    m_links.removeIf([](const QPointer<QObject>& link) { return link.isNull(); });
    while (QTcpSocket* local = m_server.nextPendingConnection())
        m_links.append(new RelayLink(local, m_resolver, m_user.toUtf8(), m_password.toUtf8(), this));
}

} // namespace eMule
