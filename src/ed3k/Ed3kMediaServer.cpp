/// @file Ed3kMediaServer.cpp
/// @brief Sets served by path over HTTP (chaintube.md §5.6) — implementation.

#include "Ed3kMediaServer.h"

#include "Ed3kJoinBase.h"
#include "Ed3kNames.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"
#include "Ed3kSetManifest.h"

#include "utils/ArgStr.h"
#include "utils/Log.h"

#include <QFile>
#include <QHttpServer>
#include <QHttpServerRequest>
#include <QTcpServer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

using namespace http;

constexpr std::string_view kPrefix = "/ed3k/v1/";
/// what the type is read from
constexpr std::uint64_t kHeadLen = 16;

/// immutable, untrusted content (chaintube.md §5.6)
const QByteArray kImmutable = "Cache-Control: public, max-age=31536000, immutable\r\nX-Content-Type-Options: nosniff\r\n"
                              "Content-Security-Policy: sandbox\r\n";

std::optional<ffi::Root> rootOf(const QString& text)
{
    // base32 lower case, no padding: no other spelling is a name (§5.5)
    if (text.isEmpty() || text != text.toLower())
        return std::nullopt;
    const auto raw = fromBase32(text);
    if (!raw || raw->size() != 32)
        return std::nullopt;
    ffi::Root r;
    std::copy_n(reinterpret_cast<const std::uint8_t*>(raw->constData()), 32, r.bytes.begin());
    return r;
}

QByteArray etagLine(const ffi::Root& root)
{
    return "ETag: \"" + base32(root.bytes).toLatin1() + "\"\r\n";
}

bool constantEquals(const QByteArray& a, const QByteArray& b)
{
    if (a.size() != b.size())
        return false;
    unsigned char diff = 0;
    for (qsizetype i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

} // namespace

Ed3kMediaServer::Ed3kMediaServer(Ed3kSession& session, Ed3kNames& names, QObject* parent)
    : Ed3kHttpServe(session, names, parent)
{
    connect(&m_session, &Ed3kSession::statusChanged, this, &Ed3kMediaServer::onSessionStatus);
    // told from inside the engine's poll: answered after it
    connect(&m_names, &Ed3kNames::pinnedReady, this, &Ed3kMediaServer::onPinnedReady, Qt::QueuedConnection);
    connect(&m_names, &Ed3kNames::pinnedRefused, this, &Ed3kMediaServer::onPinnedRefused, Qt::QueuedConnection);
}

Ed3kMediaServer::~Ed3kMediaServer()
{
    close();
}

void Ed3kMediaServer::setConfig(const Ed3kMediaPrefs& config)
{
    const bool rebind = config.enabled != m_config.enabled || config.port != m_config.port || config.bind != m_config.bind;
    m_config = config;
    m_names.setMediaCacheMax(std::uint64_t(std::max(config.cacheMB, 64)) << 20);
    if (rebind) {
        close();
        onSessionStatus();
    }
}

std::uint16_t Ed3kMediaServer::port() const
{
    return m_server ? m_port : 0;
}

bool Ed3kMediaServer::originAllowed(const QStringList& sites, const QByteArray& origin)
{
    const QUrl o(QString::fromLatin1(origin.trimmed()));
    if (!o.isValid() || o.host().isEmpty() || (o.scheme() != QLatin1String("https") && o.scheme() != QLatin1String("http")))
        return false;
    const QString host = o.host().toLower();
    const QString full = o.scheme() + QLatin1String("://") + host + (o.port() > 0 ? QLatin1Char(':') + QString::number(o.port()) : QString());
    for (QString s : sites) {
        s = s.trimmed().toLower();
        while (s.endsWith(QLatin1Char('/')))
            s.chop(1);
        if (s.isEmpty())
            continue;
        if (s.contains(QLatin1String("://"))) {
            if (s == full)
                return true;
        } else if (s.startsWith(QLatin1String("*."))) {
            if (host.endsWith(s.mid(1)) && host.size() > s.size() - 1)
                return true;
        } else if (host == s) {
            return true;
        }
    }
    return false;
}

QByteArray Ed3kMediaServer::typeLines(const QByteArray& head)
{
    const auto starts = [&head](QByteArrayView sig, qsizetype at = 0) { return head.size() >= at + sig.size() && head.mid(at, sig.size()) == sig; };
    // chaintube.md §3.4: the bytes say what a file is, never its name
    const char* type = nullptr;
    if (starts("\xFF\xD8\xFF"))
        type = "image/jpeg";
    else if (starts("\x89PNG\r\n\x1A\n"))
        type = "image/png";
    else if (starts("GIF87a") || starts("GIF89a"))
        type = "image/gif";
    else if (starts("RIFF") && starts("WEBP", 8))
        type = "image/webp";
    else if (starts("ftyp", 4))
        type = "video/mp4";
    else if (starts("#EXTM3U"))   // HLS playlist: text, no script (players need its type)
        type = "application/vnd.apple.mpegurl";
    if (type)
        return "Content-Type: " + QByteArray(type) + "\r\n";
    return "Content-Type: application/octet-stream\r\nContent-Disposition: attachment\r\n";
}

// ---------------------------------------------------------------------------
// Protected
// ---------------------------------------------------------------------------

void Ed3kMediaServer::resume(std::unique_ptr<Pending> p)
{
    p->rangeFirst = 0;
    p->rangeLen = 0;
    p->pinned.reset();
    route(std::move(p));
}

bool Ed3kMediaServer::fetchMember(const ffi::Root& root, std::uint64_t size)
{
    return m_names.fetchMediaMember(root, size);
}

QByteArray Ed3kMediaServer::tooLargeText() const
{
    return "This file is too large to fetch for a player: download it in eMuleQt first.\n";
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kMediaServer::onSessionStatus()
{
    const bool want = m_config.enabled && m_session.isRunning();
    if (want && !m_server)
        listen();
    else if (!want && m_server)
        close();
}

void Ed3kMediaServer::listen()
{
    auto server = std::make_unique<QHttpServer>();
    server->setMissingHandler(this, [this](const QHttpServerRequest& req, QHttpServerResponder& resp) { onRequest(req, resp); });
    std::uint16_t port = m_config.port;
    QList<QHostAddress> bound;
    for (const QString& text : m_config.bind) {
        const QString t = text.trimmed();
        QHostAddress a;
        if (t == QLatin1String("*"))
            a = QHostAddress::Any;
        else if (t.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0)
            a = QHostAddress::LocalHost;
        else
            a = QHostAddress(t);
        if (a.isNull()) {
            logEd3kWarning(QStringLiteral("ed3k: the media server cannot listen on \"%1\": no address").arg(t));
            continue;
        }
        auto* tcp = new QTcpServer(server.get());
        if (!tcp->listen(a, port) || !server->bind(tcp)) {
            logEd3kWarning(QStringLiteral("ed3k: the media server cannot listen on %1:%2 (%3)").arg(argStr(a.toString()), argStr(port), argStr(tcp->errorString())));
            delete tcp;
            continue;
        }
        port = tcp->serverPort();   // the first one picks it when 0 (tests)
        bound << a;
    }
    if (bound.isEmpty())
        return;
    m_server = std::move(server);
    m_bound = bound;
    m_port = port;
    startTick();
    const bool loopbackOnly = std::ranges::all_of(bound, [](const QHostAddress& a) { return a.isLoopback(); });
    QStringList names;
    for (const QHostAddress& a : bound)
        names << a.toString();
    logEd3k(QStringLiteral("ed3k: media server on port %1 (%2)%3")
                .arg(argStr(port), argStr(names.join(QStringLiteral(", "))),
                     argStr(loopbackOnly ? QString() : QStringLiteral(": a public host"))));
}

void Ed3kMediaServer::close()
{
    dropAll("ed3k media server stopped\n");
    m_server.reset();
    m_bound.clear();
    m_port = 0;
}

void Ed3kMediaServer::onRequest(const QHttpServerRequest& req, QHttpServerResponder& resp)
{
    // against DNS rebinding: only the names this server has (§5.6)
    if (!hostServed(req.value("host"))) {
        answer(resp, 421, {}, kPlain);
        return;
    }
    const QByteArray origin = req.value("origin").trimmed();
    const bool originOk = !origin.isEmpty() && originAllowed(m_config.origins, origin);
    // a page of a site the operator did not name gets nothing (nor makes the node fetch)
    if (!origin.isEmpty() && !originOk) {
        answer(resp, 403, "this site is not served here\n", kPlain);
        return;
    }
    QByteArray cors;
    if (originOk)
        cors = "Access-Control-Allow-Origin: " + origin + "\r\nVary: Origin\r\n"
               "Access-Control-Expose-Headers: Content-Length, Content-Range, Accept-Ranges, ETag\r\n";
    const auto method = req.method();
    if (method == QHttpServerRequest::Method::Options) {
        if (!originOk) {
            answer(resp, 403, {}, kPlain);
            return;
        }
        QByteArray pre = cors + "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"
                                "Access-Control-Allow-Headers: Range, Authorization, If-None-Match, If-Range\r\n"
                                "Access-Control-Max-Age: 600\r\n";
        // Private Network Access: a public page reaching this node, for the operator's sites only
        if (req.value("access-control-request-private-network").trimmed().compare("true", Qt::CaseInsensitive) == 0)
            pre += "Access-Control-Allow-Private-Network: true\r\n";
        answer(resp, 204, {}, pre);
        return;
    }
    if (method != QHttpServerRequest::Method::Get && method != QHttpServerRequest::Method::Head) {
        answer(resp, 405, {}, kPlain + cors + "Allow: GET, HEAD, OPTIONS\r\n");
        return;
    }
    const QHostAddress peer = req.remoteAddress();
    const bool local = peer.isLoopback();
    const QUrlQuery query(req.url());
    if (!local && !m_config.token.isEmpty()) {
        QByteArray given = query.queryItemValue(QStringLiteral("token"), QUrl::FullyDecoded).toUtf8();
        if (const QByteArray auth = req.value("authorization").trimmed(); auth.toLower().startsWith("bearer "))
            given = auth.mid(7).trimmed();
        if (!constantEquals(given, m_config.token.toUtf8())) {
            answer(resp, 401, {}, kPlain + cors + "WWW-Authenticate: Bearer\r\n");
            return;
        }
    }
    auto p = std::make_unique<Pending>(std::move(resp));
    p->head = method == QHttpServerRequest::Method::Head;
    p->path = req.url().path(QUrl::FullyEncoded);
    p->query = req.url().query(QUrl::FullyEncoded).toLatin1();
    p->ifNoneMatch = req.value("if-none-match").trimmed();
    if (method == QHttpServerRequest::Method::Get) {
        p->range = req.value("range");
        p->ifRange = req.value("if-range").trimmed();
    }
    p->extra = cors;
    // who may make this node fetch (ed3kMediaFetch)
    switch (m_config.fetch) {
    case Ed3kMediaPrefs::kFetchAny: p->user = true; break;
    case Ed3kMediaPrefs::kFetchOrigins: p->user = originOk || (origin.isEmpty() && local); break;
    default: p->user = false; break;
    }
    p->parkedAt = nowMs();
    route(std::move(p));
}

void Ed3kMediaServer::route(std::unique_ptr<Pending> p)
{
    p->deadline = p->parkedAt + m_waitMs;
    const QByteArray path = p->path.toLatin1();
    if (!path.startsWith(QByteArray(kPrefix.data(), qsizetype(kPrefix.size())))) {
        reply(*p, 404, {}, kPlain);
        return;
    }
    const QByteArray rest = path.mid(qsizetype(kPrefix.size()));
    if (rest == "status") {
        const QByteArray json = QByteArrayLiteral("{\"v\":1,\"node\":") + (m_session.isRunning() ? "true" : "false") + "}";
        reply(*p, 200, json, "Content-Type: application/json\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n");
        return;
    }
    const QUrlQuery q(QString::fromLatin1(p->query));
    if (rest.startsWith("set/")) {
        const QByteArray after = rest.mid(4);
        const qsizetype slash = after.indexOf('/');
        const auto b3 = slash > 0 ? rootOf(QString::fromLatin1(after.left(slash))) : std::nullopt;
        const QString member = slash > 0 ? QUrl::fromPercentEncoding(after.mid(slash + 1)) : QString();
        if (!b3 || member.isEmpty()) {
            reply(*p, 404, {}, kPlain);
            return;
        }
        serveSet(std::move(p), *b3, member);
        return;
    }
    if (rest.startsWith("file/")) {
        const auto root = rootOf(QString::fromLatin1(rest.mid(5)));
        if (!root) {
            reply(*p, 404, {}, kPlain);
            return;
        }
        bool ok = false;
        std::uint64_t size = q.queryItemValue(QStringLiteral("sz")).toULongLong(&ok);
        if (!ok || size == 0) {
            // without a size only a file held (its size known here)
            const auto held = m_names.siteMember(*root);
            size = held ? std::uint64_t(held->size()) : 0;
        }
        if (size == 0) {
            reply(*p, 404, "unknown file: add sz\n", kPlain);
            return;
        }
        serveFile(std::move(p), *root, size);
        return;
    }
    reply(*p, 404, {}, kPlain);
}

void Ed3kMediaServer::serveSet(std::unique_ptr<Pending> p, const ffi::Root& b3, const QString& path)
{
    const QByteArray manifest = m_names.pinnedManifest(b3);
    if (manifest.isEmpty()) {
        // a version not held: followed pinned to b3 (key, id, size of the link; the core checks them)
        if (!m_names.pinnedPending(b3)) {
            const QUrlQuery q(QString::fromLatin1(p->query));
            const auto key = fromBase32(q.queryItemValue(QStringLiteral("key")));
            const auto id = fromBase32(q.queryItemValue(QStringLiteral("id")));
            bool ok = false;
            const std::uint64_t sz = q.queryItemValue(QStringLiteral("sz")).toULongLong(&ok);
            const auto k = key ? Ed3kNames::keyFrom(*key) : std::nullopt;
            if (!k || !id || id->isEmpty() || !ok || sz == 0) {
                reply(*p, 404, "unknown set version: add key, id and sz of its link\n", kPlain);
                return;
            }
            if (!p->user) {
                reply(*p, 403, "this set is not held here\n", kPlain);
                return;
            }
            if (!takeFollowSlot()) {
                reply(*p, 429, {}, kPlain + "Retry-After: 60\r\n");
                return;
            }
            if (!m_names.followPinned(*k, *id, b3, sz)) {
                reply(*p, 503, {}, kPlain);
                return;
            }
            logEd3kDebug(QStringLiteral("ed3k: media server fetches a set version"));
        }
        // it may have come at once (held after all)
        if (!m_names.pinnedManifest(b3).isEmpty()) {
            route(std::move(p));
            return;
        }
        p->pinned = b3;
        park(std::move(p));
        return;
    }
    // ed3k/ is no part of a set (§2.1): what a client needs besides the members
    if (path == QLatin1String("ed3k/set")) {
        const QByteArray lines = kImmutable + "Content-Type: application/octet-stream\r\nContent-Disposition: attachment\r\n" + etagLine(b3);
        if (p->ifNoneMatch == http::etagOf(lines)) {
            reply(*p, 304, {}, lines);
            return;
        }
        reply(*p, 200, manifest, lines);   // small: a Range is answered with the whole (RFC 9110 §14.2)
        return;
    }
    if (path.startsWith(QLatin1String("ed3k/"))) {
        // ToDo: hash bodies (http-source.md §3.1) once packmule builds the tree above the blocks
        reply(*p, 404, {}, kPlain);
        return;
    }
    const auto m = Ed3kSetManifest::parse(manifest);
    if (!m) {
        reply(*p, 502, {}, kPlain);
        return;
    }
    const auto it = std::ranges::find_if(m->files, [&](const Ed3kSetEntry& e) { return e.path == path; });
    if (it == m->files.end() || it->isSet || it->mount || it->isSealed()) {
        reply(*p, 404, {}, kPlain);
        return;
    }
    serveTyped(std::move(p), it->root, it->size);
}

void Ed3kMediaServer::serveFile(std::unique_ptr<Pending> p, const ffi::Root& root, std::uint64_t size)
{
    serveTyped(std::move(p), root, size);
}

void Ed3kMediaServer::serveTyped(std::unique_ptr<Pending> p, const ffi::Root& root, std::uint64_t size)
{
    const std::uint64_t n = std::min(kHeadLen, size);
    QByteArray head;
    if (n > 0) {
        const auto h = headOf(root, size, n);
        if (!h) {
            // not here: fetched first, its first block gives the type (onTick → resume)
            if (!p->user) {
                reply(*p, 403, "this file is not held here\n", kPlain);
                return;
            }
            if (size > Ed3kNames::kSiteMemberMax) {
                reply(*p, 403, tooLargeText(), kPlain);
                return;
            }
            if (!fetchMember(root, size)) {
                reply(*p, 504, {}, kPlain);
                return;
            }
            p->member = root;
            p->rangeFirst = 0;
            p->rangeLen = n;
            park(std::move(p));
            return;
        }
        head = *h;
    }
    serveMember(std::move(p), Member{root, size, 200, kImmutable + typeLines(head) + etagLine(root)}, Ed3kNames::kSiteMemberMax);
}

void Ed3kMediaServer::onPinnedReady(const QByteArray& b3)
{
    for (auto& p : take([&](const Pending& x) { return x.pinned && Ed3kNames::toBytes(x.pinned->bytes) == b3; }))
        resume(std::move(p));
}

void Ed3kMediaServer::onPinnedRefused(const QByteArray& b3, int why)
{
    Q_UNUSED(why)
    for (auto& p : take([&](const Pending& x) { return x.pinned && Ed3kNames::toBytes(x.pinned->bytes) == b3; }))
        reply(*p, 404, "no such set version\n", kPlain);
}

bool Ed3kMediaServer::takeFollowSlot()
{
    const qint64 now = nowMs();
    while (!m_follows.empty() && now - m_follows.front() >= 60'000)
        m_follows.pop_front();
    if (std::ssize(m_follows) >= std::max(m_config.followsPerMinute, 1))
        return false;
    m_follows.push_back(now);
    return true;
}

std::optional<QByteArray> Ed3kMediaServer::headOf(const ffi::Root& root, std::uint64_t size, std::uint64_t n)
{
    if (auto h = m_names.siteMemberRange(root, 0, n))
        return h;
    const QString path = Ed3kJoinBase::localCopyPath(m_session, root, size);
    if (path.isEmpty())
        return std::nullopt;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly) || std::uint64_t(f.size()) != size)
        return std::nullopt;
    QByteArray h = f.read(qint64(n));
    if (std::uint64_t(h.size()) != n)
        return std::nullopt;
    return h;
}

bool Ed3kMediaServer::hostServed(const QByteArray& hostHeader) const
{
    const QByteArray name = hostName(hostHeader);
    if (name.isEmpty())
        return false;
    if (name == "localhost")
        return true;
    for (const QString& h : m_config.hostNames)
        if (QString::fromLatin1(name) == h.trimmed().toLower())
            return true;
    const QHostAddress a(QString::fromLatin1(name));
    if (a.isNull())
        return false;
    // a wildcard listens on every address of the host: any address literal is its own
    return std::ranges::any_of(m_bound, [&](const QHostAddress& b) {
        if (b == QHostAddress::Any || b == QHostAddress::AnyIPv4 || b == QHostAddress::AnyIPv6)
            return true;
        return b.isEqual(a, QHostAddress::TolerantConversion);
    });
}

} // namespace eMule::ed3k
