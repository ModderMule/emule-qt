/// @file Ed3kHttp.cpp
/// @brief Host IO HTTP client of the ed3k node — implementation.

#include "Ed3kHttp.h"

#include "net/DohResolver.h"
#include "net/InterfacePin.h"
#include "net/ProxySettings.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QHostInfo>
#include <QPointer>
#include <QSslSocket>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <limits>

namespace eMule::ed3k {

namespace {

// headers at most 64 of 8 KiB (host-io.md "Limits"); a bit of room for the status line
constexpr qsizetype kMaxHeaderBytes = 64 * 8 * 1024 + 1024;
/// One chunk size line; all trailers together
constexpr qsizetype kMaxChunkLine = 8 * 1024;

QByteArray methodName(std::uint32_t m)
{
    switch (m) {
    case ED3K_HTTP_GET:    return "GET";
    case ED3K_HTTP_POST:   return "POST";
    case ED3K_HTTP_DELETE: return "DELETE";
    case ED3K_HTTP_HEAD:   return "HEAD";
    default:               return {};
    }
}

QHostAddress toQt(const ::ed3k::Address& a)
{
    if (a.isV4())
        return QHostAddress((quint32(a.ip[12]) << 24) | (quint32(a.ip[13]) << 16) | (quint32(a.ip[14]) << 8)
                            | quint32(a.ip[15]));
    Q_IPV6ADDR v6;
    std::copy(a.ip.begin(), a.ip.end(), v6.c);
    return QHostAddress(v6);
}

::ed3k::Address fromQt(const QHostAddress& ip, std::uint16_t port)
{
    ::ed3k::Address a;
    bool v4 = false;
    const quint32 n = ip.toIPv4Address(&v4);
    if (v4)
        return ::ed3k::Address::v4(std::uint8_t(n >> 24), std::uint8_t(n >> 16), std::uint8_t(n >> 8), std::uint8_t(n),
                                   port);
    const Q_IPV6ADDR v6 = ip.toIPv6Address();
    std::copy(std::begin(v6.c), std::end(v6.c), a.ip.begin());
    a.port = port;
    return a;
}

} // namespace

struct Ed3kHttp::Request {
    ::ed3k::event::HttpRequest ev;
    QUrl url;
    bool tls = false;
    QList<QHostAddress> addrs;   ///< of the name, offered one by one
    qsizetype nextAddr = 0;
    bool literal = false;        ///< the event had addr: no other address
    bool rpc = false;            ///< a JSON-RPC call (startRpc): rpcAnswer/rpcFailed, no httpResolved
    /// ED3K_HTTP_VIA_ANON_REPORT_PROXY: the report proxy, always (no bypass, never direct)
    std::optional<QNetworkProxy> reportProxy;
    QTcpSocket* socket = nullptr;
    QTimer timer;
    bool tcpUp = false;      ///< TCP connected (TLS may still fail)
    bool connected = false;  ///< ready for the request (TLS done)
    // response
    QByteArray in;
    bool headersDone = false;
    std::uint16_t status = 0;
    QByteArray headers;
    QByteArray body;
    qint64 contentLength = -1;
    bool chunked = false;
    bool noBody = false;
    bool chunkTrailer = false;
    qsizetype trailerBytes = 0;
    qsizetype reported = 0;  ///< body bytes told to Answers::progress

    ~Request()
    {
        if (socket) {
            QObject::disconnect(socket, nullptr, nullptr, nullptr);
            socket->abort();
            socket->deleteLater();
        }
    }
};

Ed3kHttp::Ed3kHttp(Answers answers, QString userAgent, QObject* parent)
    : QObject(parent)
    , m_answers(std::move(answers))
    , m_userAgent(std::move(userAgent))
{
}

Ed3kHttp::~Ed3kHttp() = default;

void Ed3kHttp::start(const ::ed3k::event::HttpRequest& req)
{
    const std::uint64_t id = req.id;
    auto r = std::make_unique<Request>();
    r->ev = req;
    r->url = QUrl(QString::fromStdString(req.url), QUrl::StrictMode);
    const QString scheme = r->url.scheme().toLower();
    r->tls = scheme == QLatin1String("https");
    r->noBody = req.method == ED3K_HTTP_HEAD;
    if (!r->url.isValid() || r->url.host().isEmpty() || (!r->tls && scheme != QLatin1String("http"))
        || methodName(req.method).isEmpty()) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("http %1: unusable request").arg(id); });
        m_answers.failed(id);
        return;
    }
    // subscription.md §5.3: an anonymous share report goes through the report proxy alone;
    // http-source.md §3.2: so does an anonymous download's HTTP source
    if (req.via == ED3K_HTTP_VIA_ANON_REPORT_PROXY) {
        if (!m_reportProxy) {
            logEd3kDebug([&]() -> QString { return QStringLiteral("http %1: anonymous request without its proxy").arg(id); });
            m_answers.failed(id);
            return;
        }
        r->reportProxy = m_reportProxy;
    } else if (req.via != ED3K_HTTP_VIA_NORMAL) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("http %1: unknown route %2").arg(argStr(id), argStr(int(req.via))); });
        m_answers.failed(id);
        return;
    }
    begin(std::move(r));
}

void Ed3kHttp::startRpc(std::uint64_t id, const QString& url, const QByteArray& body)
{
    const auto failed = [this, id] {
        if (m_answers.rpcFailed)
            m_answers.rpcFailed(id);
    };
    if (!rpcUrlUsable(url) || std::uint64_t(body.size()) > kRpcBodyMax) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("rpc %1: unusable endpoint").arg(id); });
        failed();
        return;
    }
    auto r = std::make_unique<Request>();
    r->rpc = true;
    r->url = QUrl(url, QUrl::StrictMode);
    r->tls = r->url.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0;
    r->ev.id = id;
    r->ev.method = ED3K_HTTP_POST;
    r->ev.url = url.toStdString();
    r->ev.port = std::uint16_t(r->url.port(r->tls ? 443 : 80));
    // as mode B (packmule_udp::http rpc)
    r->ev.headers = "Content-Type: application/json\r\nAccept: application/json\r\nAccept-Encoding: identity\r\n";
    const auto* bytes = reinterpret_cast<const std::byte*>(body.constData());
    r->ev.body.assign(bytes, bytes + body.size());
    r->ev.maxLen = kRpcBodyMax;
    r->ev.timeoutS = kRpcTimeoutS;
    // a literal host: that address only
    if (const QHostAddress ip(r->url.host()); !ip.isNull())
        r->ev.addr = fromQt(ip, r->ev.port);
    begin(std::move(r));
}

bool Ed3kHttp::rpcUrlUsable(const QString& url)
{
    const QUrl u(url, QUrl::StrictMode);
    if (!u.isValid() || u.host().isEmpty() || !u.userInfo().isEmpty())
        return false;
    const QString scheme = u.scheme().toLower();
    if (scheme == QLatin1String("https"))
        return true;
    if (scheme != QLatin1String("http"))
        return false;
    // plain http only to a node on this machine (chaintube.md §4.3 "a local node")
    if (u.host().compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0)
        return true;
    const QHostAddress ip(u.host());
    return !ip.isNull() && ip.isLoopback();
}

void Ed3kHttp::cancel(std::uint64_t id)
{
    drop(id);
}

void Ed3kHttp::clear()
{
    m_requests.clear();
}

void Ed3kHttp::begin(std::unique_ptr<Request> r)
{
    const std::uint64_t id = r->ev.id;
    r->timer.setSingleShot(true);
    connect(&r->timer, &QTimer::timeout, this, [this, id] {
        logEd3kDebug([&]() -> QString { return QStringLiteral("http %1: timed out").arg(id); });
        // queued: the timer belongs to the request fail() destroys
        QMetaObject::invokeMethod(this, [this, id] { fail(id); }, Qt::QueuedConnection);
    });
    armTimer(*r, r->rpc ? kRpcTimeoutS : kConnectTimeoutS);

    Request& ref = *r;
    m_requests[id] = std::move(r);
    if (ref.ev.addr) {
        ref.literal = true;
        connectTo(ref, toQt(*ref.ev.addr), ref.ev.addr->port ? ref.ev.addr->port : ref.ev.port);
        return;
    }
    // a name: resolved here, every address offered to the core first (host-io.md)
    auto resolved = [this, id](const QList<QHostAddress>& addrs) {
        const auto it = m_requests.find(id);
        if (it == m_requests.end())
            return;
        it->second->addrs = addrs;
        resolveNext(*it->second);
    };
    // behind a proxy: DoH through it, the local resolver never sees the name
    const QString host = ref.url.host();
    if (ref.reportProxy) {
        // an anonymous report: DoH through the report proxy too, even with DoH Off
        QString doh = thePrefs.proxyDohUrl();
        if (doh.isEmpty())
            doh = defaultDohUrl();
        dohLookup(doh, host, this, std::move(resolved), 8000, ref.reportProxy);
        return;
    }
    if (const QString doh = activeDohUrl(); !doh.isEmpty() && !isLocalName(host)) {
        dohLookup(doh, host, this, std::move(resolved));
        return;
    }
    QHostInfo::lookupHost(host, this, [resolved = std::move(resolved)](const QHostInfo& info) {
        resolved(info.addresses());
    });
}

void Ed3kHttp::armTimer(Request& r, std::uint64_t phaseS)
{
    const std::uint64_t cap = r.ev.timeoutS > 0 ? r.ev.timeoutS : phaseS;
    const std::uint64_t secs = std::clamp<std::uint64_t>(r.rpc ? cap : std::min(phaseS, cap), 1, 600);
    r.timer.start(std::chrono::seconds(secs));
}

void Ed3kHttp::resolveNext(Request& r)
{
    const std::uint64_t id = r.ev.id;
    if (r.nextAddr >= r.addrs.size()) {
        fail(id);
        return;
    }
    const QHostAddress ip = r.addrs.at(r.nextAddr++);
    if (r.rpc) {
        // the user's endpoint: not the core's to check (mode B does not ask either)
        connectTo(r, ip, r.ev.port);
        return;
    }
    const bool ok = m_answers.resolved(id, fromQt(ip, r.ev.port));
    // the answer may have pumped the engine: look the request up again
    const auto it = m_requests.find(id);
    if (it == m_requests.end())
        return;
    if (!ok) {
        // Denied: the request is over, no other address of the name (IoCancel follows)
        drop(id);
        return;
    }
    connectTo(*it->second, ip, r.ev.port);
}

void Ed3kHttp::connectTo(Request& r, const QHostAddress& ip, std::uint16_t port)
{
    const std::uint64_t id = r.ev.id;
    if (r.socket) {
        QObject::disconnect(r.socket, nullptr, nullptr, nullptr);
        r.socket->abort();
        r.socket->deleteLater();
        r.socket = nullptr;
    }
    r.connected = false;
    r.tcpUp = false;
    QTcpSocket* s = nullptr;
    if (r.tls) {
        auto* ssl = new QSslSocket;
        // Host/SNI/certificate: the name of the URL; the TCP connection: the checked address
        ssl->setPeerVerifyName(r.url.host());
        connect(ssl, &QSslSocket::encrypted, this, [this, id] { onConnected(id); });
        connect(ssl, &QSslSocket::connected, this, [this, id] {
            if (const auto it = m_requests.find(id); it != m_requests.end())
                it->second->tcpUp = true;
        });
        s = ssl;
    } else {
        s = new QTcpSocket;
        connect(s, &QTcpSocket::connected, this, [this, id] { onConnected(id); });
    }
    r.socket = s;
    // the literal address goes to the proxy, never the name; a LAN address goes direct; an
    // anonymous report through its proxy only
    const QNetworkProxy proxy = r.reportProxy
                                    ? *r.reportProxy
                                    : (bypassesProxy(ip.toString()) ? QNetworkProxy(QNetworkProxy::NoProxy) : m_proxy);
    // http-source.md §3.2: refuse plain-forwarding HTTP proxies without CONNECT
    if (proxy.type() == QNetworkProxy::HttpCachingProxy) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("http %1: plain-forwarding HTTP proxy unsupported").arg(id); });
        QTimer::singleShot(0, this, [this, id] { fail(id); });
        return;
    }
    s->setProxy(proxy);
    // the bindAddress pref: leave through the selected interface or not at all (loopback stays local)
    const bool proxied = s->proxy().type() != QNetworkProxy::NoProxy;
    if (!ip.isLoopback() && !InterfacePin::prepareOutgoing(*s, proxied)) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("http %1: the selected network interface is not available").arg(id); });
        QTimer::singleShot(0, this, [this, id] { fail(id); });
        return;
    }
    if (!r.rpc)
        armTimer(r, kConnectTimeoutS);
    connect(s, &QTcpSocket::readyRead, this, [this, id] { onReadyRead(id); });
    connect(s, &QTcpSocket::errorOccurred, this, [this, id](QAbstractSocket::SocketError) { onSocketError(id); });
    connect(s, &QTcpSocket::disconnected, this, [this, id] { onDisconnected(id); });
    if (auto* ssl = qobject_cast<QSslSocket*>(s))
        ssl->connectToHostEncrypted(ip.toString(), port, r.url.host());
    else
        s->connectToHost(ip, port);
}

void Ed3kHttp::onConnected(std::uint64_t id)
{
    const auto it = m_requests.find(id);
    if (it == m_requests.end())
        return;
    Request& r = *it->second;
    r.tcpUp = true;
    r.connected = true;
    if (!r.rpc)
        armTimer(r, kHeadersTimeoutS);
    r.socket->write(requestBytes(r));
}

void Ed3kHttp::onReadyRead(std::uint64_t id)
{
    const auto it = m_requests.find(id);
    if (it == m_requests.end())
        return;
    Request& r = *it->second;
    const QByteArray chunk = r.socket->readAll();
    if (!chunk.isEmpty()) {
        r.in.append(chunk);
        if (r.headersDone && !r.rpc)
            armTimer(r, kBodyIdleTimeoutS);
    }
    if (parse(r, false))
        reportProgress(r);
}

void Ed3kHttp::onSocketError(std::uint64_t id)
{
    const auto it = m_requests.find(id);
    if (it == m_requests.end())
        return;
    Request& r = *it->second;
    if (r.connected) {
        if (r.socket->error() == QAbstractSocket::RemoteHostClosedError) {
            onDisconnected(id);
            return;
        }
        logEd3kDebug([&]() -> QString { return QStringLiteral("http %1: %2").arg(argStr(id), argStr(r.socket->errorString())); });
        fail(id);   // broken transfer
        return;
    }
    if (r.tcpUp || r.literal) {
        // TLS failure, or the one address of a literal URL: no other address (host-io.md)
        logEd3kDebug([&]() -> QString { return QStringLiteral("http %1: %2").arg(argStr(id), argStr(r.socket->errorString())); });
        fail(id);
        return;
    }
    // no TCP connection to this address: offer the next one of the name
    if (!r.rpc)
        m_answers.unreachable(id);
    const auto again = m_requests.find(id);
    if (again != m_requests.end())
        resolveNext(*again->second);
}

void Ed3kHttp::onDisconnected(std::uint64_t id)
{
    const auto it = m_requests.find(id);
    if (it == m_requests.end())
        return;
    Request& r = *it->second;
    if (!r.connected)
        return;   // errorOccurred handles it
    r.in.append(r.socket->readAll());
    if (parse(r, true))
        fail(id);   // not complete at the end: broken transfer
}

bool Ed3kHttp::parse(Request& r, bool atEnd)
{
    const std::uint64_t id = r.ev.id;
    while (!r.headersDone) {
        const qsizetype end = r.in.indexOf("\r\n\r\n");
        if (end < 0) {
            if (r.in.size() > kMaxHeaderBytes) {
                fail(id);
                return false;
            }
            return true;
        }
        if (end > kMaxHeaderBytes) {
            fail(id);
            return false;
        }
        const QByteArray block = r.in.left(end);
        r.in.remove(0, end + 4);
        const qsizetype eol = block.indexOf("\r\n");
        const QByteArray statusLine = eol < 0 ? block : block.left(eol);
        const QList<QByteArray> parts = statusLine.split(' ');
        bool ok = false;
        const int status = parts.size() >= 2 && parts.at(0).startsWith("HTTP/1.") ? parts.at(1).toInt(&ok) : 0;
        if (!ok || status < 100 || status > 999) {
            fail(id);
            return false;
        }
        if (status >= 100 && status < 200)
            continue;   // interim answer: the real one follows
        r.status = std::uint16_t(status);
        r.headers = eol < 0 ? QByteArray() : block.mid(eol + 2) + "\r\n";
        for (const QByteArray& line : r.headers.split('\n')) {
            const qsizetype colon = line.indexOf(':');
            if (colon <= 0)
                continue;
            const QByteArray name = line.left(colon).trimmed().toLower();
            const QByteArray value = line.mid(colon + 1).trimmed();
            if (name == "content-length") {
                bool clOk = false;
                const qint64 cl = value.toLongLong(&clOk);
                if (!clOk || cl < 0) {
                    fail(id);
                    return false;
                }
                if (r.contentLength >= 0 && r.contentLength != cl) {
                    fail(id);
                    return false;
                }
                r.contentLength = cl;
            } else if (name == "transfer-encoding" && value.toLower().contains("chunked"))
                r.chunked = true;
        }
        if (r.status == 204 || r.status == 304)
            r.noBody = true;
        r.headersDone = true;
        if (!r.noBody && !r.rpc)
            armTimer(r, kBodyIdleTimeoutS);
    }

    const qint64 limit = qint64(std::min<std::uint64_t>(r.ev.maxLen, std::numeric_limits<qint32>::max()));
    const auto tooLong = [&r, limit](qint64 more) {
        return more > limit - qint64(r.body.size());
    };
    if (r.noBody) {
        finish(id);
        return false;
    }
    if (r.chunked) {
        for (;;) {
            if (r.chunkTrailer) {
                // trailers end with an empty line
                const qsizetype end = r.in.indexOf("\r\n");
                r.trailerBytes += end < 0 ? 0 : end + 2;
                if (r.trailerBytes > kMaxChunkLine || (end < 0 && r.in.size() > kMaxChunkLine)) {
                    fail(id);
                    return false;
                }
                if (end < 0)
                    return true;
                const bool last = end == 0;
                r.in.remove(0, end + 2);
                if (last) {
                    finish(id);
                    return false;
                }
                continue;
            }
            const qsizetype eol = r.in.indexOf("\r\n");
            if (eol > kMaxChunkLine || (eol < 0 && r.in.size() > kMaxChunkLine)) {
                fail(id);
                return false;
            }
            if (eol < 0)
                return true;
            QByteArray sizeText = r.in.left(eol);
            if (const qsizetype semi = sizeText.indexOf(';'); semi >= 0)
                sizeText.truncate(semi);
            bool ok = false;
            const qint64 size = sizeText.trimmed().toLongLong(&ok, 16);
            if (!ok || size < 0) {
                fail(id);
                return false;
            }
            if (size == 0) {
                r.in.remove(0, eol + 2);
                r.chunkTrailer = true;
                continue;
            }
            if (tooLong(size)) {
                fail(id);
                return false;
            }
            if (r.in.size() - eol < 4 || size > qint64(r.in.size() - eol - 4))
                return true;
            if (r.in.at(eol + 2 + size) != '\r' || r.in.at(eol + 2 + size + 1) != '\n') {
                fail(id);
                return false;
            }
            r.body.append(r.in.mid(eol + 2, size));
            r.in.remove(0, eol + 2 + size + 2);
        }
    }
    if (r.contentLength >= 0) {
        const qint64 want = r.contentLength - r.body.size();
        if (tooLong(std::min<qint64>(want, r.in.size()))) {
            fail(id);
            return false;
        }
        r.body.append(r.in.left(want));
        r.in.clear();
        if (r.body.size() >= r.contentLength) {
            finish(id);
            return false;
        }
        return true;
    }
    // until the connection closes
    if (tooLong(r.in.size())) {
        fail(id);
        return false;
    }
    r.body.append(r.in);
    r.in.clear();
    if (atEnd) {
        finish(id);
        return false;
    }
    return true;
}

void Ed3kHttp::finish(std::uint64_t id)
{
    const auto it = m_requests.find(id);
    if (it == m_requests.end())
        return;
    reportProgress(*it->second);
    std::unique_ptr<Request> r = std::move(it->second);
    m_requests.erase(it);
    if (!r->rpc) {
        m_answers.answer(id, r->status, r->headers, r->body);
        return;
    }
    // JSON-RPC: only a 2xx body is an answer (mode B the same)
    if (r->status >= 200 && r->status < 300 && m_answers.rpcAnswer) {
        m_answers.rpcAnswer(id, r->body);
        return;
    }
    logEd3kDebug([&]() -> QString { return QStringLiteral("rpc %1: status %2").arg(argStr(id), argStr(r->status)); });
    if (m_answers.rpcFailed)
        m_answers.rpcFailed(id);
}

void Ed3kHttp::fail(std::uint64_t id)
{
    const auto it = m_requests.find(id);
    if (it == m_requests.end())
        return;
    reportProgress(*it->second);   // bytes of a broken transfer came in all the same
    std::unique_ptr<Request> r = std::move(it->second);
    m_requests.erase(it);
    if (!r->rpc)
        m_answers.failed(id);
    else if (m_answers.rpcFailed)
        m_answers.rpcFailed(id);
}

void Ed3kHttp::drop(std::uint64_t id)
{
    m_requests.erase(id);
}

void Ed3kHttp::reportProgress(Request& r)
{
    if (r.rpc || !m_answers.progress || (r.status != 200 && r.status != 206) || r.body.size() <= r.reported)
        return;
    const auto bytes = std::uint64_t(r.body.size() - r.reported);
    r.reported = r.body.size();
    m_answers.progress(r.ev.id, bytes);
}

QByteArray Ed3kHttp::requestBytes(const Request& r) const
{
    QByteArray target = r.url.path(QUrl::FullyEncoded).toLatin1();
    if (target.isEmpty())
        target = "/";
    if (r.url.hasQuery())
        target += '?' + r.url.query(QUrl::FullyEncoded).toLatin1();
    QByteArray host = r.url.host(QUrl::FullyEncoded).toLatin1();
    if (host.contains(':'))
        host = '[' + host + ']';
    const int defaultPort = r.tls ? 443 : 80;
    if (r.url.port(defaultPort) != defaultPort)
        host += ':' + QByteArray::number(r.url.port());

    QByteArray out = methodName(r.ev.method) + ' ' + target + " HTTP/1.1\r\n";
    out += "Host: " + host + "\r\n";
    // the core's headers exactly as given (Accept-Encoding, Range, Content-Type ...)
    out += QByteArray::fromStdString(r.ev.headers);
    if (!out.endsWith("\r\n"))
        out += "\r\n";
    out += "User-Agent: " + m_userAgent.toUtf8() + "\r\n";
    out += "Connection: close\r\n";
    if (!r.ev.body.empty() || r.ev.method == ED3K_HTTP_POST)
        out += "Content-Length: " + QByteArray::number(qint64(r.ev.body.size())) + "\r\n";
    out += "\r\n";
    out.append(reinterpret_cast<const char*>(r.ev.body.data()), qsizetype(r.ev.body.size()));
    return out;
}

} // namespace eMule::ed3k
