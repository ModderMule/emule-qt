#include "nntp/NntpSocket.h"
#include "net/InterfacePin.h"

#include "nntp/NntpCommand.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QElapsedTimer>
#include <QMutex>
#include <QScopeGuard>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <utility>

namespace eMule::usenet {

namespace {

/// NntpSocket::totalWireBytesRead(). Sockets live on the worker threads and the
/// reader is the queue's tick on the daemon thread, hence atomic; relaxed, since
/// nothing is ordered against it.
std::atomic<qint64> g_wireBytesRead{0};
std::atomic<bool> g_skipBoundInterface{false};   ///< usenetDirect

/// Open authenticated connections, for statistics. Written by the worker
/// threads on connect and close only, so a mutex costs nothing that matters.
/// Never destroyed: a socket may still close during static destruction.
struct OpenConnections {
    QMutex mutex;
    QHash<QString, int> byAccount;
    int total = 0;
};

OpenConnections& openConnections()
{
    static auto* registry = new OpenConnections;
    return *registry;
}

/// Refill granularity for the read budget. Ten slices a second is fine-grained
/// enough that a limited connection does not arrive in visible bursts, and
/// coarse enough not to add a wakeup floor — macOS budgets ~150 wakeups/s per
/// process, and the upload throttler's 1 ms poll once spent 843 of them.
constexpr int kRefillIntervalMs = 100;

/// How much unused credit the budget may carry, in refill ticks.
///
/// A socket spends most of a high-latency link's time waiting: a command round
/// trip to a provider across an ocean is ~200 ms, i.e. two whole ticks during
/// which there is nothing to read. Assigning the budget each tick throws that
/// credit away, so the connection can never average the rate it was given — the
/// limiter silently delivers a fraction of its own setting. Accumulating repays
/// the wait; the cap stops a long idle from turning into an unbounded burst.
constexpr int kBurstTicks = 10;

/// Read-buffer cap for a limited socket, per layer: one burst's worth, rounded
/// up to 16 KiB steps so small rate shifts don't re-apply it. Without it the
/// buffers take whole articles at link speed and the wire sees bursts then
/// silence. Bounded, a full buffer closes the TCP window and the provider sends
/// at the limited rate. 64 KiB floor: 16 KiB measured live at 40 % of the limit,
/// the TCP window stuck near zero over a 220 ms round trip.
/// 0 = unbounded when unlimited.
[[nodiscard]] qint64 readBufferCap(qint64 bytesPerSecond)
{
    if (bytesPerSecond <= 0)
        return 0;
    constexpr qint64 kStep = 16 * 1024;
    const qint64 burst = bytesPerSecond * kRefillIntervalMs / 1000 * kBurstTicks;
    return std::clamp<qint64>((burst + kStep - 1) / kStep * kStep, 64 * 1024, 1024 * 1024);
}

/// NNTP status codes this class acts on. Everything else is passed to the
/// running command or reported as a protocol error.
[[maybe_unused]] constexpr int kGreetingPostingOk    = 200;
[[maybe_unused]] constexpr int kGreetingPostingNo    = 201;
constexpr int kClosing              = 205;
constexpr int kTlsProceed           = 382;
constexpr int kServiceUnavailable   = 400;
[[maybe_unused]] constexpr int kAuthAccepted         = 281;
constexpr int kAuthRequired         = 480;
constexpr int kAuthPasswordRequired = 381;
constexpr int kAuthRejected         = 481;
constexpr int kAuthOutOfSequence    = 482;
constexpr int kCommandUnavailable   = 502;

/// Whether a refusal names the account's connection limit. Providers disagree on
/// the code (400/502 at the greeting, 502 or 481 at AUTHINFO) but not on the
/// words, so the text decides, as in SABnzbd. A wrong password says neither.
/// Any 2xx. NZBGet accepts the whole class at the greeting and for AUTHINFO,
/// and some servers do answer 250 where the RFC says 281.
constexpr bool isSuccess(int code)
{
    return code >= 200 && code < 300;
}

bool saysTooManyConnections(const QString& text)
{
    return text.contains(QLatin1String("connection"), Qt::CaseInsensitive)
        || text.contains(QLatin1String("too many"), Qt::CaseInsensitive);
}

/// AUTHINFO refusal: the connection limit, or the credentials.
NntpError authRefusal(const QString& text)
{
    return saysTooManyConnections(text) ? NntpError::TooManyConnections
                                        : NntpError::AuthFailed;
}

/// Maximum length of a single NNTP line (RFC 3977 is 512 bytes for commands /
/// responses; 64 KiB leaves wide headroom for non-conformant servers while
/// bounding memory).
constexpr qsizetype kMaxNntpLineBytes = 64 * 1024;

bool hasForbiddenLineChars(QByteArrayView line)
{
    for (const char c : line) {
        if (c == '\r' || c == '\n' || c == '\0')
            return true;
    }
    return false;
}

bool hasForbiddenCredentialChars(const QString& s)
{
    for (const QChar c : s) {
        if (c == u'\r' || c == u'\n' || c == u'\0')
            return true;
    }
    return false;
}

} // namespace

NntpSocket::NntpSocket(QObject* parent)
    : QObject(parent)
{
}

NntpSocket::~NntpSocket()
{
    // The socket is a child, so Qt would delete it anyway — but a queued
    // readyRead against a half-destroyed NntpSocket is a crash, so cut the
    // signals first.
    if (m_socket)
        m_socket->disconnect(this);
    markClosed();
}

void NntpSocket::connectToServer(const NewsServer& server)
{
    if (m_state != State::Disconnected) {
        logUsenetWarning(QStringLiteral("NNTP: already connected to %1, ignoring connect to %2")
                       .arg(m_server.displayName(), server.displayName()));
        return;
    }
    if (!server.isValid()) {
        fail(NntpError::ConnectFailed, QStringLiteral("Server has no host name"));
        return;
    }

    m_server = server;
    m_failed = false;
    m_transportUp = false;
    m_in.clear();
    m_inPos = 0;
    m_selectedGroup.clear();
    m_kernelBufferCap = 0;   // a new OS socket starts at the default

    if (!m_socket) {
        m_socket = new QSslSocket(this);
        connect(m_socket, &QSslSocket::connected,     this, [this] {
            m_transportUp = true;
            applyBufferCaps();   // SO_RCVBUF needs the OS socket
            // No Nagle: a pipelined BODY would wait for the ACK of the one ahead,
            // which delayed ACK (Linux) holds until the answer comes
            m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        });
        connect(m_socket, &QSslSocket::readyRead,     this, &NntpSocket::onReadyRead);
        connect(m_socket, &QSslSocket::errorOccurred, this, &NntpSocket::onSocketError);
        connect(m_socket, &QSslSocket::sslErrors,     this, &NntpSocket::onSslErrors);
        connect(m_socket, &QSslSocket::encrypted,     this, &NntpSocket::onEncrypted);
        connect(m_socket, &QSslSocket::disconnected,  this, &NntpSocket::onSocketDisconnected);
    }
    if (!m_responseTimer) {
        m_responseTimer = new QTimer(this);
        m_responseTimer->setSingleShot(true);
        connect(m_responseTimer, &QTimer::timeout, this, &NntpSocket::onResponseTimeout);
    }

    // Every connect, not only the first: a reused NntpSocket may have been given
    // a different route since.
    m_socket->setProxy(m_proxy);
    applyBufferCaps();
    applyTlsConfiguration();

    m_state = State::Connecting;
    logUsenetDebug([&]() -> QString { return QStringLiteral("NNTP: connecting to %1:%2%3%4")
                .arg(argStr(m_server.host),
                     argStr(m_server.port),
                     argStr(m_server.tlsMode == TlsMode::None ? QString{}
                                                       : QStringLiteral(" (TLS)")),
                     argStr(m_proxy.type() == QNetworkProxy::NoProxy
                         ? QString{}
                         : QStringLiteral(" via proxy %1:%2")
                               .arg(argStr(m_proxy.hostName()), argStr(m_proxy.port())))); });

    // Implicit TLS negotiates before the greeting; STARTTLS and cleartext both
    // start as plain TCP. This is the explicit form of what SmtpClient decides
    // from `port == 465` — NNTP uses 563 and 443, and STARTTLS runs on 119.
    // Bound to an interface: leave through it or not at all. Reported as the local
    // route failing, which parks the queue and never blames the provider.
    // usenetDirect: default route, like hoster downloads (a VPN can be much slower).
    // NNTP only on purpose: the switch removes the VPN bandwidth bottleneck; indexer
    // and RSS requests are small, so they stay on the bound interface.
    if (!g_skipBoundInterface.load(std::memory_order_relaxed)
        && !InterfacePin::prepareOutgoing(*m_socket, m_proxy.type() != QNetworkProxy::NoProxy)) {
        fail(NntpError::ProxyFailed,
             QStringLiteral("the selected network interface is not available"));
        return;
    }

    if (m_server.tlsMode == TlsMode::Implicit)
        m_socket->connectToHostEncrypted(m_server.host, m_server.port);
    else
        m_socket->connectToHost(m_server.host, m_server.port);

    m_state = State::Greeting;
    armResponseTimer();
}

void NntpSocket::sendCommand(NntpCommand* command)
{
    if (!command)
        return;

    const QByteArray requestLine = command->requestLine();
    if (requestLine.isEmpty() || hasForbiddenLineChars(requestLine)) {
        logUsenetWarning(QStringLiteral("NNTP: %1 refusing invalid command line")
                       .arg(m_server.displayName()));
        rejectCommandAsync(command, NntpError::ProtocolError,
                           QStringLiteral("Invalid NNTP command"));
        return;
    }

    // Re-authenticating after a 480: goes out with the replayed ones, in order.
    if (!m_replay.isEmpty()) {
        m_replay.append(command);
        return;
    }

    // Pipelined (RFC 3977 §3.5): written now, answered in order after the
    // running command. Keeps the wire busy while the current body drains.
    if (m_state == State::CommandStatus || m_state == State::CommandBody) {
        m_pipeline.append(command);
        sendLine(requestLine);
        return;
    }

    if (m_state != State::Ready) {
        logUsenetWarning(QStringLiteral("NNTP: %1 not ready, dropping command")
                       .arg(m_server.displayName()));
        rejectCommandAsync(command, NntpError::ProtocolError,
                           QStringLiteral("Connection not ready"));
        return;
    }

    if (m_idleTimer)
        m_idleTimer->stop();

    m_command = command;
    m_state = State::CommandStatus;
    m_bodyBytes = 0;
    sendLine(requestLine);
    if (m_state == State::Disconnected)
        return;
    m_latencyClock.start();   // only a command on an idle line times the server
    armResponseTimer();
}

void NntpSocket::forgetCommand(const NntpCommand* command)
{
    if (command)
        m_deferredFailed.removeAll(const_cast<NntpCommand*>(command));
}

void NntpSocket::close()
{
    if (!m_socket || m_state == State::Disconnected)
        return;

    disarmTimers();

    if (m_state == State::Ready) {
        m_state = State::QuitSent;
        sendLine(QByteArrayLiteral("QUIT"));
        armResponseTimer();
    } else {
        abort();
    }
}

void NntpSocket::abort()
{
    // No callbacks: the owner is tearing this connection down on purpose.
    m_command = nullptr;
    m_pipeline.clear();
    m_replay.clear();
    m_deferredFailed.clear();
    disarmTimers();
    enterDisconnected();
    if (m_socket)
        m_socket->abort();
}

bool NntpSocket::isConnected() const
{
    return m_socket && m_socket->state() == QAbstractSocket::ConnectedState;
}

void NntpSocket::setReadRateLimit(qint64 bytesPerSecond)
{
    bytesPerSecond = std::max<qint64>(0, bytesPerSecond);

    // Re-applied on every lease, every release and every bandwidth-split tick,
    // nearly always with the figure already in force. Resetting the budget each
    // time gave a drained socket a free refill per call — measured live, the
    // engine ran ~12 % over its cap — and threw away credit banked while waiting
    // on a round trip, which is the whole point of kBurstTicks.
    if (bytesPerSecond == m_readRateLimit)
        return;
    m_readRateLimit = bytesPerSecond;
    if (m_socket)
        applyBufferCaps();

    if (m_readRateLimit == 0) {
        if (m_refillTimer)
            m_refillTimer->stop();
        m_readBudget = 0;
        // Whatever the socket is already holding was never going to arrive on
        // its own — readyRead does not fire again for bytes already buffered.
        drain();
        return;
    }

    if (!m_refillTimer) {
        m_refillTimer = new QTimer(this);
        connect(m_refillTimer, &QTimer::timeout, this, &NntpSocket::onReadBudgetRefill);
    }

    const qint64 perTick = m_readRateLimit * kRefillIntervalMs / 1000;
    if (m_refillTimer->isActive()) {
        // A new figure on a limited socket: keep what it has banked, or owes,
        // within the new burst cap. The running timer carries on at the new rate.
        m_readBudget = std::min(m_readBudget, perTick * kBurstTicks);
    } else {
        m_readBudget = perTick;
        m_refillTimer->start(kRefillIntervalMs);
    }
}

qint64 NntpSocket::bufferedBytes() const
{
    return (m_socket ? m_socket->bytesAvailable() : 0) + (m_in.size() - m_inPos);
}

qint64 NntpSocket::readBufferCapBytes() const
{
    return readBufferCap(m_readRateLimit);
}

void NntpSocket::setSkipBoundInterface(bool skip)
{
    g_skipBoundInterface.store(skip, std::memory_order_relaxed);
}

bool NntpSocket::skipBoundInterface()
{
    return g_skipBoundInterface.load(std::memory_order_relaxed);
}

qint64 NntpSocket::totalWireBytesRead()
{
    return g_wireBytesRead.load(std::memory_order_relaxed);
}

QHash<QString, int> NntpSocket::openConnectionsByAccount()
{
    auto& reg = openConnections();
    QMutexLocker lock(&reg.mutex);
    return reg.byAccount;
}

int NntpSocket::openConnectionCount()
{
    auto& reg = openConnections();
    QMutexLocker lock(&reg.mutex);
    return reg.total;
}

qint64 NntpSocket::takeBytesRead()
{
    const qint64 spent = m_bytesRead;
    m_bytesRead = 0;
    return spent;
}

void NntpSocket::setResponseTimeout(int ms)
{
    m_responseTimeoutMs = ms;
}

void NntpSocket::setIdleTimeout(int ms)
{
    m_idleTimeoutMs = ms;
    if (m_idleTimeoutMs <= 0 && m_idleTimer)
        m_idleTimer->stop();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void NntpSocket::onReadyRead()
{
    drain();
}

void NntpSocket::onSocketError()
{
    // Qt reports a clean remote close as RemoteHostClosedError. During QUIT
    // that is the expected end of the conversation, not a failure.
    if (m_state == State::QuitSent || m_state == State::Disconnected)
        return;

    const QAbstractSocket::SocketError code = m_socket->error();
    bool proxyFault = false;
    switch (code) {
    // The proxy's own refusal, named as such: the queue waits for a proxy and
    // must never back a provider off, or book an article missing, over one.
    case QAbstractSocket::ProxyAuthenticationRequiredError:
    case QAbstractSocket::ProxyConnectionRefusedError:
    case QAbstractSocket::ProxyConnectionClosedError:
    case QAbstractSocket::ProxyConnectionTimeoutError:
    case QAbstractSocket::ProxyNotFoundError:
    case QAbstractSocket::ProxyProtocolError:
        proxyFault = true;
        break;
    // Darwin 27 answers the retry-connect of a refused socket with EISCONN, so
    // Qt's SOCKS engine "reaches" a dead proxy and fails later with a plain
    // NetworkError/RemoteHostClosed. Before the tunnel is up, that's the proxy.
    case QAbstractSocket::NetworkError:
    case QAbstractSocket::RemoteHostClosedError:
        proxyFault = m_proxy.type() != QNetworkProxy::NoProxy && !m_transportUp;
        break;
    default:
        break;
    }
    if (proxyFault) {
        fail(NntpError::ProxyFailed, QStringLiteral("proxy %1:%2: %3")
                                         .arg(argStr(m_proxy.hostName()),
                                              argStr(m_proxy.port()),
                                              argStr(m_socket->errorString())));
        return;
    }

    const auto err = code == QAbstractSocket::SslHandshakeFailedError ? NntpError::TlsFailed
                   : code == QAbstractSocket::RemoteHostClosedError   ? NntpError::Disconnected
                                                                      : NntpError::ConnectFailed;
    fail(err, m_socket->errorString());
}

void NntpSocket::onSslErrors(const QList<QSslError>& errors)
{
    switch (m_server.certVerification) {
    case CertVerification::None:
        // The user asked for this explicitly. Say so once rather than silently.
        logUsenetWarning(QStringLiteral("NNTP: %1 — ignoring %2 certificate error(s), "
                                  "verification is disabled for this server")
                       .arg(argStr(m_server.displayName()),
                            argStr(errors.size())));
        m_socket->ignoreSslErrors();
        return;

    case CertVerification::Minimal: {
        // Chain must validate; a hostname mismatch is tolerated. Providers
        // routinely front many brands with one certificate.
        QList<QSslError> ignorable;
        for (const auto& e : errors) {
            if (e.error() == QSslError::HostNameMismatch)
                ignorable.append(e);
        }
        if (ignorable.size() == errors.size()) {
            m_socket->ignoreSslErrors(ignorable);
            return;
        }
        break;
    }

    case CertVerification::Strict:
        break;
    }

    QStringList texts;
    texts.reserve(errors.size());
    for (const auto& e : errors)
        texts.append(e.errorString());
    fail(NntpError::TlsFailed, texts.join(QStringLiteral("; ")));
}

void NntpSocket::onEncrypted()
{
    if (m_state != State::TlsUpgrading)
        return;

    // RFC 4642: after a successful upgrade the session resets to its initial
    // state, so send MODE READER before authentication/commands, matching the
    // implicit-TLS and cleartext paths.
    m_state = State::ModeReaderSent;
    sendLine(QByteArrayLiteral("MODE READER"));
    if (m_state != State::Disconnected)
        armResponseTimer();
}

void NntpSocket::onSocketDisconnected()
{
    const bool wasQuit = m_state == State::QuitSent;
    disarmTimers();

    if (!wasQuit && m_state != State::Disconnected && !m_failed)
        fail(NntpError::Disconnected, QStringLiteral("Server closed the connection"));

    enterDisconnected();
    emit disconnected();
}

void NntpSocket::onResponseTimeout()
{
    fail(NntpError::Timeout,
         QStringLiteral("No response from %1 within %2 s")
             .arg(argStr(m_server.displayName()),
                  argStr(m_responseTimeoutMs / 1000)));
}

void NntpSocket::onIdleTimeout()
{
    if (m_state == State::Ready) {
        logUsenetDebug([&]() -> QString { return QStringLiteral("NNTP: %1 idle for %2 s, closing")
                           .arg(argStr(m_server.displayName()), argStr(m_idleTimeoutMs / 1000)); });
        close();
    }
}

void NntpSocket::onReadBudgetRefill()
{
    const qint64 perTick = m_readRateLimit * kRefillIntervalMs / 1000;
    m_readBudget = std::min(m_readBudget + perTick, perTick * kBurstTicks);
    drain();
}

void NntpSocket::applyTlsConfiguration()
{
    auto conf = m_socket->sslConfiguration();
    conf.setPeerVerifyMode(m_server.certVerification == CertVerification::None
                               ? QSslSocket::VerifyNone
                               : QSslSocket::VerifyPeer);
    m_socket->setSslConfiguration(conf);
    m_socket->setPeerVerifyName(m_server.host);
}

void NntpSocket::sendLine(QByteArrayView line)
{
    if (!m_socket)
        return;
    if (line.isEmpty() || hasForbiddenLineChars(line)) {
        fail(NntpError::ProtocolError,
             QStringLiteral("Refused to send invalid NNTP command line"));
        return;
    }
    QByteArray out;
    out.reserve(line.size() + 2);
    out.append(line);
    out.append("\r\n", 2);
    m_socket->write(out);
}

void NntpSocket::drain()
{
    if (!m_socket)
        return;
    // A handler can reach drain() again (setReadRateLimit on a lease or release).
    // The outer loop is still holding views into m_in and carries on reading
    // anyway, so the nested call has nothing to add.
    if (m_draining)
        return;
    m_draining = true;

    // Published once per call rather than per line: one atomic add per read
    // burst instead of one per ~128-byte yEnc line.
    qint64 drained = 0;
    bool bodyConsumed = false;
    // Last: a bodyProgress() slot may pipeline another command.
    const auto progress = qScopeGuard([this, &drained, &bodyConsumed] {
        m_draining = false;
        // Once per read, not per line: QTimer::start() per line was ~800k timer
        // re-registrations a second at full speed.
        if (bodyConsumed && m_state == State::CommandBody)
            armResponseTimer();
        if (drained > 0 && m_command && m_state != State::Disconnected)
            emit bodyProgress();
    });
    const auto publish = qScopeGuard(
        [&drained] { g_wireBytesRead.fetch_add(drained, std::memory_order_relaxed); });

    qsizetype pos = m_inPos;
    const auto keepPos = qScopeGuard([this, &pos] { m_inPos = pos; });

    while (m_state != State::Disconnected && m_state != State::TlsUpgrading) {
        if (pos < m_in.size()) {
            const QByteArrayView unread(m_in.constData() + pos, m_in.size() - pos);

            // Block path: the command takes the raw, still dot-stuffed bytes and
            // says where its body ended. What follows is the next pipelined
            // status line, parsed below on this same pass.
            if (m_state == State::CommandBody && m_command && m_command->wantsRawBody()) {
                bool ended = false;
                const qsizetype used = m_command->onBodyData(unread, ended);
                pos += used;
                m_bodyBytes += used;
                bodyConsumed = bodyConsumed || used > 0;
                if (ended) {
                    finishCommand();
                    continue;
                }
                // Not ended means it took everything (partial lines it buffers
                // itself), so all that is left to do is read more.
            } else if (const qsizetype nl = unread.indexOf('\n'); nl >= 0) {
                if (nl > kMaxNntpLineBytes) {
                    fail(NntpError::ProtocolError,
                         QStringLiteral("NNTP response line exceeded maximum length"));
                    break;
                }
                QByteArrayView line = unread.first(nl);
                pos += nl + 1;
                m_inPos = pos;
                // Strip CR. Everything downstream works on the bare line.
                while (line.endsWith('\r'))
                    line.chop(1);

                if (m_state == State::CommandBody) {
                    m_bodyBytes += line.size() + 2;
                    bodyConsumed = true;
                    handleBodyLine(line);
                } else {
                    handleStatusLine(line);
                }
                if (m_state == State::TlsUpgrading || m_state == State::Disconnected) {
                    pos = m_inPos;
                    break;
                }
                continue;
            } else if (unread.size() > kMaxNntpLineBytes) {
                fail(NntpError::ProtocolError,
                     QStringLiteral("NNTP response line exceeded maximum length"));
                break;
            }
        }

        // Only here, with no views into m_in outstanding, may it move.
        if (pos > 0) {
            m_in.remove(0, pos);
            pos = 0;
            m_inPos = 0;
        }

        // Take everything we may: only a read that empties Qt's buffer makes
        // QSslSocket decrypt more. A limit of 0 means unlimited. Cap single
        // chunks to 256 KiB so a peer cannot force a huge allocation before
        // the line-length guard fires; the loop continues while data remains.
        const qint64 available = m_socket->bytesAvailable();
        if (available <= 0)
            break;
        constexpr qint64 kMaxChunkBytes = 256 * 1024;
        qint64 want = std::min(available, kMaxChunkBytes);
        if (m_readRateLimit > 0) {
            // Out of budget. The refill timer calls back into drain(), so the
            // buffered remainder is not stranded waiting for a readyRead that
            // will never come for bytes already delivered.
            if (m_readBudget <= 0)
                break;
            want = std::min(want, m_readBudget);
        }
        const qsizetype old = m_in.size();
        m_in.resize(old + want);
        const qint64 got = m_socket->read(m_in.data() + old, want);
        m_in.resize(old + std::max<qint64>(0, got));
        if (got <= 0)
            break;
        if (m_readRateLimit > 0)
            m_readBudget -= got;
        m_bytesRead += got;   // the wire count
        drained += got;
    }
}

void NntpSocket::handleStatusLine(QByteArrayView raw)
{
    const QString line = QString::fromLatin1(raw);
    const auto isAsciiDigit = [](char c) { return c >= '0' && c <= '9'; };
    const bool codeOk = raw.size() >= 3
        && isAsciiDigit(raw[0]) && isAsciiDigit(raw[1]) && isAsciiDigit(raw[2])
        && (raw.size() == 3 || raw[3] == ' ' || raw[3] == '-');
    if (!codeOk) {
        fail(NntpError::ProtocolError,
             QStringLiteral("Unparseable response: %1").arg(line));
        return;
    }
    const int code = (raw[0] - '0') * 100 + (raw[1] - '0') * 10 + (raw[2] - '0');
    const QString text = line.mid(4).trimmed();

    if (m_responseTimer)
        m_responseTimer->stop();

    switch (m_state) {
    case State::Greeting:
        // 200 posting allowed, 201 posting prohibited — both fine for reading,
        // as is any other 2xx a server cares to greet with.
        // 400 and 502 at the greeting mean "too many connections" (the pool
        // stops growing) or "account blocked" (the whole server backs off),
        // never a fault of the article.
        if (isSuccess(code)) {
            if (m_server.tlsMode == TlsMode::StartTls) {
                m_state = State::StartTlsSent;
                sendLine(QByteArrayLiteral("STARTTLS"));
                armResponseTimer();
            } else {
                m_state = State::ModeReaderSent;
                sendLine(QByteArrayLiteral("MODE READER"));
                armResponseTimer();
            }
        } else if (code == kServiceUnavailable || code == kCommandUnavailable) {
            fail(saysTooManyConnections(text) ? NntpError::TooManyConnections
                                              : NntpError::ServerUnavailable,
                 line);
        } else {
            fail(NntpError::ProtocolError, QStringLiteral("Unexpected greeting: %1").arg(line));
        }
        break;

    case State::StartTlsSent:
        if (code == kTlsProceed) {
            // CVE-2011-0411: any trailing plaintext bytes already buffered after
            // 382 could be injected into the post-TLS command stream.
            if (m_inPos < m_in.size() || (m_socket && m_socket->bytesAvailable() > 0)) {
                fail(NntpError::TlsFailed,
                     QStringLiteral("Unexpected plaintext data buffered after STARTTLS 382"));
                break;
            }
            m_in.clear();
            m_inPos = 0;
            m_state = State::TlsUpgrading;
            // onEncrypted() picks the sequence back up. Nothing may be written
            // between here and the handshake completing.
            m_socket->startClientEncryption();
            if (m_state != State::Disconnected)
                armResponseTimer();
        } else {
            fail(NntpError::TlsFailed, QStringLiteral("STARTTLS refused: %1").arg(line));
        }
        break;

    case State::ModeReaderSent:
        // 200/201 is the answer; 500 means the server has no reader/transit
        // distinction, and 480 that it wants AUTHINFO first — all fine, the
        // command is a courtesy (NZBGet never sends it). Only 400 is a refusal:
        // the server is closing on us.
        if (code == kServiceUnavailable) {
            fail(saysTooManyConnections(text) ? NntpError::TooManyConnections
                                              : NntpError::ServerUnavailable,
                 line);
        } else {
            beginAuthOrReady();
        }
        break;

    case State::AuthUserSent:
        if (code == kAuthPasswordRequired) {
            if (hasForbiddenCredentialChars(m_server.pass)) {
                fail(NntpError::AuthFailed,
                     QStringLiteral("Password contains invalid control characters"));
                break;
            }
            m_state = State::AuthPassSent;
            const QByteArray passLine = QByteArrayLiteral("AUTHINFO PASS ") + m_server.pass.toUtf8();
            sendLine(passLine);
            if (m_state != State::Disconnected)
                armResponseTimer();
        } else if (isSuccess(code)) {
            // Some providers authenticate on the user name alone.
            authAccepted();
        } else {
            fail(authRefusal(text), line);
        }
        break;

    case State::AuthPassSent:
        if (isSuccess(code))
            authAccepted();
        else if (code == kAuthRejected || code == kAuthOutOfSequence || code == kCommandUnavailable)
            fail(authRefusal(text), line);
        else
            fail(NntpError::ProtocolError, QStringLiteral("AUTHINFO PASS: %1").arg(line));
        break;

    case State::CommandStatus: {
        // Answers to commands pipelined behind one that drew a 480: sent before
        // we knew, so each gets the same refusal. Anything else and the stream
        // is no longer what we think it is.
        if (m_discardReplies > 0) {
            if (code != kAuthRequired) {
                fail(NntpError::ProtocolError,
                     QStringLiteral("Unexpected response while re-authenticating: %1").arg(line));
            } else if (--m_discardReplies == 0) {
                beginAuthOrReady();
            } else {
                armResponseTimer();
            }
            break;
        }

        NntpCommand* cmd = m_command;
        if (cmd && code == kAuthRequired) {
            // Authenticate on demand and ask again, as NZBGet's Request() does.
            // Without credentials, or when the replay is refused too, it is an
            // account problem and says so.
            if (m_server.user.isEmpty() || m_replayGuard > 0) {
                fail(NntpError::AuthFailed, line);
                break;
            }
            m_replay.append(cmd);
            m_replay += std::exchange(m_pipeline, {});
            m_discardReplies = int(m_replay.size()) - 1;
            m_command = nullptr;
            m_latencyClock.invalidate();
            if (m_discardReplies == 0)
                beginAuthOrReady();
            else
                armResponseTimer();
            break;
        }
        if (!cmd) {
            fail(NntpError::ProtocolError, QStringLiteral("Unsolicited response: %1").arg(line));
            break;
        }
        if (m_latencyClock.isValid()) {
            const qint64 ms = m_latencyClock.elapsed();
            m_latencyClock.invalidate();
            m_latencyMs = m_latencySampled ? (m_latencyMs * 3 + ms) / 4 : ms;
            m_latencySampled = true;
        }
        cmd->onStatus(code, text);
        if (!cmd->failed() && cmd->hasBodyFor(code)) {
            m_bodyBytes = 0;
            m_state = State::CommandBody;
            armResponseTimer();
        } else {
            finishCommand();
        }
        break;
    }

    case State::QuitSent:
        // 205 is the polite answer; anything else still means we are done.
        Q_UNUSED(kClosing);
        enterDisconnected();
        m_socket->disconnectFromHost();
        break;

    case State::Ready:
        // Nothing was asked for. A server volunteering a line here is broken,
        // and continuing would desynchronise every later response.
        fail(NntpError::ProtocolError, QStringLiteral("Unsolicited response: %1").arg(line));
        break;

    case State::Disconnected:
    case State::Connecting:
    case State::TlsUpgrading:
    case State::CommandBody:   // body lines go to handleBodyLine
        break;
    }
}

void NntpSocket::handleBodyLine(QByteArrayView raw)
{
    // A lone "." ends the block. "..", and any other leading-dot line, is a
    // stuffed line whose first dot the server added (RFC 3977 §3.1.1).
    if (raw == ".") {
        finishCommand();
        return;
    }

    if (m_command) {
        QByteArrayView line{raw};
        if (line.startsWith('.'))
            line = line.sliced(1);
        m_command->onBodyLine(line);
    }
}

void NntpSocket::beginAuthOrReady()
{
    if (m_server.user.isEmpty()) {
        enterReady();
        return;
    }
    if (hasForbiddenCredentialChars(m_server.user) || hasForbiddenCredentialChars(m_server.pass)) {
        fail(NntpError::AuthFailed,
             QStringLiteral("Credentials contain invalid control characters"));
        return;
    }
    m_state = State::AuthUserSent;
    const QByteArray line = QByteArrayLiteral("AUTHINFO USER ") + m_server.user.toUtf8();
    sendLine(line);
    if (m_state != State::Disconnected)
        armResponseTimer();
}

void NntpSocket::authAccepted()
{
    if (m_replay.isEmpty())
        enterReady();
    else
        replayCommands();
}

void NntpSocket::replayCommands()
{
    // Not enterReady(): the connection was ready all along as far as its owner
    // knows, and a second ready() would start whatever waits on the first.
    QList<NntpCommand*> commands = std::exchange(m_replay, {});
    m_replayGuard = int(commands.size());
    m_command = commands.takeFirst();
    m_pipeline = std::move(commands);
    m_state = State::CommandStatus;
    m_bodyBytes = 0;

    sendLine(m_command->requestLine());
    if (m_state == State::Disconnected)
        return;
    for (NntpCommand* queued : std::as_const(m_pipeline)) {
        sendLine(queued->requestLine());
        if (m_state == State::Disconnected)
            return;
    }
    armResponseTimer();
}

void NntpSocket::enterReady()
{
    m_state = State::Ready;
    markOpen();
    if (m_responseTimer)
        m_responseTimer->stop();

    if (m_idleTimeoutMs > 0) {
        if (!m_idleTimer) {
            m_idleTimer = new QTimer(this);
            m_idleTimer->setSingleShot(true);
            connect(m_idleTimer, &QTimer::timeout, this, &NntpSocket::onIdleTimeout);
        }
        m_idleTimer->start(m_idleTimeoutMs);
    }

    logUsenetDebug([&]() -> QString { return QStringLiteral("NNTP: %1 ready").arg(m_server.displayName()); });
    emit ready();
}

void NntpSocket::finishCommand()
{
    NntpCommand* cmd = m_command;
    m_command = nullptr;
    m_bodyBytes = 0;
    m_latencyClock.invalidate();
    if (m_replayGuard > 0)
        --m_replayGuard;
    if (!m_pipeline.isEmpty()) {
        // Next answer is already on its way, maybe already buffered: drain()
        // carries on parsing it as this command's status.
        m_command = m_pipeline.takeFirst();
        m_state = State::CommandStatus;
        armResponseTimer();
    } else {
        m_state = State::Ready;
        if (m_responseTimer)
            m_responseTimer->stop();
        if (m_idleTimer && m_idleTimeoutMs > 0)
            m_idleTimer->start(m_idleTimeoutMs);
    }

    if (cmd) {
        cmd->onComplete();
        emit commandFinished(cmd);
    }
}

void NntpSocket::rejectCommandAsync(NntpCommand* command, NntpError error, QString text)
{
    command->fail(error, std::move(text));
    command->onComplete();
    m_deferredFailed.append(command);
    QMetaObject::invokeMethod(
        this,
        [this, command] {
            if (!m_deferredFailed.removeOne(command))
                return;
            emit commandFinished(command);
        },
        Qt::QueuedConnection);
}

void NntpSocket::fail(NntpError error, const QString& text)
{
    if (m_failed)
        return;
    m_failed = true;

    disarmTimers();

    // A command in flight learns why it died before the socket goes away, so
    // the scheduler sees the real reason rather than a generic disconnect.
    // Pipelined ones too, in order.
    QList<NntpCommand*> dying = std::exchange(m_pipeline, {});
    if (NntpCommand* cmd = std::exchange(m_command, nullptr))
        dying.prepend(cmd);
    dying += std::exchange(m_replay, {});   // parked for a re-authentication
    for (NntpCommand* cmd : std::as_const(dying)) {
        cmd->fail(error, text);
        cmd->onComplete();
        emit commandFinished(cmd);
    }

    logUsenetWarning(QStringLiteral("NNTP: %1 — %2: %3")
                   .arg(m_server.displayName(), describeNntpError(error), text));

    const bool wasConnected = m_state != State::Disconnected;
    enterDisconnected();
    emit failed(error, text);

    if (m_socket && wasConnected)
        m_socket->abort();
}

void NntpSocket::armResponseTimer()
{
    if (m_responseTimer && m_responseTimeoutMs > 0)
        m_responseTimer->start(m_responseTimeoutMs);
}

void NntpSocket::disarmTimers()
{
    if (m_responseTimer)
        m_responseTimer->stop();
    if (m_idleTimer)
        m_idleTimer->stop();
    if (m_refillTimer)
        m_refillTimer->stop();
}

void NntpSocket::enterDisconnected()
{
    m_state = State::Disconnected;
    m_selectedGroup.clear();
    m_discardReplies = 0;
    m_replayGuard = 0;
    markClosed();
}

void NntpSocket::markOpen()
{
    if (m_counted)
        return;
    m_counted = true;
    m_countedAccount = m_server.accountId;

    auto& reg = openConnections();
    QMutexLocker lock(&reg.mutex);
    ++reg.byAccount[m_countedAccount];
    ++reg.total;
}

void NntpSocket::markClosed()
{
    if (!m_counted)
        return;
    m_counted = false;

    auto& reg = openConnections();
    QMutexLocker lock(&reg.mutex);
    if (auto it = reg.byAccount.find(m_countedAccount); it != reg.byAccount.end()
        && --it.value() <= 0)
        reg.byAccount.erase(it);
    --reg.total;
}

void NntpSocket::applyBufferCaps()
{
    // Both layers. Qt's cap alone leaves the kernel's auto-tuned receive buffer
    // (MBs on macOS/Linux/Windows) to take whole articles at link speed: every
    // connection bursts at once, then all go quiet while the bucket drains them.
    // SO_RCVBUF via Qt maps to setsockopt on every OS; Linux doubles the value.
    const qint64 cap = readBufferCap(m_readRateLimit);
    m_socket->setReadBufferSize(cap);
    if (m_socket->state() != QAbstractSocket::ConnectedState || cap == m_kernelBufferCap)
        return;
    // Shrinking the kernel buffer shrinks the TCP window under a sender, and
    // rates shift on every sibling lease. Only grow, or shrink when 2x too big.
    const bool grow = m_kernelBufferCap == 0 || cap == 0 || cap > m_kernelBufferCap;
    if (!grow && cap * 2 > m_kernelBufferCap)
        return;
    if (cap > 0) {
        m_socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, int(cap));
    } else {
        // Auto-tuning can't be switched back on; a large fixed buffer is next best.
        m_socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption,
                                  4 * 1024 * 1024);
    }
    m_kernelBufferCap = cap;
}

} // namespace eMule::usenet
