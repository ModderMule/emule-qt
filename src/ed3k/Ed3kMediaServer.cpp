/// @file Ed3kMediaServer.cpp
/// @brief Sets served by path over HTTP (chaintube.md §5.6) — implementation.

#include "Ed3kMediaServer.h"

#include "Ed3kJoinBase.h"
#include "Ed3kMediaFiles.h"
#include "Ed3kMediaSeeds.h"
#include "Ed3kNames.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"
#include "Ed3kSetManifest.h"

#include "utils/ArgStr.h"
#include "utils/HashReads.h"
#include "utils/Log.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QHttpServer>
#include <QHttpServerRequest>
#include <QPointer>
#include <QTcpServer>
#include <QThreadPool>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <limits>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

using namespace http;

constexpr std::string_view kPrefix = "/ed3k/v1/";
/// file-set.md §2.1: a manifest is at most this large (a b3-only lookup fetches it)
constexpr std::uint64_t kSetManifestMax = 4ULL * 1024 * 1024;
/// what the type is read from
constexpr std::uint64_t kHeadLen = 16;
/// types of copies on disk remembered
constexpr std::size_t kTypesMax = 1024;
constexpr std::uint64_t kBlock = 256 * 1024;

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
    m_seeds = std::make_unique<Ed3kMediaSeeds>(m_names, QFileInfo(m_names.mediaFiles().dir()).absolutePath() + QStringLiteral("/media-seeds.tsv"));
    m_names.setMediaInUse([this] { return inUse(); });
}

Ed3kMediaServer::~Ed3kMediaServer()
{
    m_names.setMediaInUse({});
    close();
}

void Ed3kMediaServer::setConfig(const Ed3kMediaPrefs& config)
{
    const bool rebind = config.enabled != m_config.enabled || config.port != m_config.port || config.bind != m_config.bind;
    m_config = config;
    m_names.setMediaCacheMax(std::uint64_t(std::max(config.cacheMB, 64)) << 20);
    m_names.setMediaMemberMax(fetchMax());
    m_names.mediaFiles().setRetries(config.fetchRetries);
    m_seeds->setBaseUrl(config.seedUrl);
    if (rebind) {
        close();
        onSessionStatus();
    }
    m_seeds->setActive(m_config.enabled && m_config.seed && m_session.isRunning());
}

std::uint16_t Ed3kMediaServer::port() const
{
    return m_server ? m_port : 0;
}

std::optional<QByteArray> Ed3kMediaServer::canonicalAllowedOrigin(const QStringList& sites, const QByteArray& origin)
{
    if (origin.contains('\r') || origin.contains('\n') || origin.contains('@'))
        return std::nullopt;
    const QUrl o(QString::fromLatin1(origin.trimmed()), QUrl::StrictMode);
    if (!o.isValid() || o.host().isEmpty() || o.port() == 0
        || (o.scheme() != QLatin1String("https") && o.scheme() != QLatin1String("http"))
        || !o.userInfo().isEmpty() || !o.path().isEmpty() || o.hasQuery() || o.hasFragment())
        return std::nullopt;
    const QString asciiHost = o.host(QUrl::FullyEncoded).toLower();
    if (asciiHost.isEmpty())
        return std::nullopt;
    const QString hostUrl = asciiHost.contains(QLatin1Char(':'))
                                ? (QLatin1Char('[') + asciiHost + QLatin1Char(']'))
                                : asciiHost;
    const QString full = o.scheme() + QLatin1String("://") + hostUrl
                         + (o.port() > 0 ? QLatin1Char(':') + QString::number(o.port()) : QString());
    for (QString s : sites) {
        s = s.trimmed().toLower();
        while (s.endsWith(QLatin1Char('/')))
            s.chop(1);
        if (s.isEmpty())
            continue;
        if (s.contains(QLatin1String("://"))) {
            if (s.contains(QLatin1Char('@')))
                continue;
            const QUrl su(s, QUrl::StrictMode);
            if (!su.isValid() || su.host().isEmpty() || su.port() == 0
                || (su.scheme() != QLatin1String("https") && su.scheme() != QLatin1String("http"))
                || !su.userInfo().isEmpty() || !su.path().isEmpty() || su.hasQuery() || su.hasFragment())
                continue;
            const QString sHost = su.host(QUrl::FullyEncoded).toLower();
            if (sHost.isEmpty())
                continue;
            const QString sHostUrl = sHost.contains(QLatin1Char(':'))
                                         ? (QLatin1Char('[') + sHost + QLatin1Char(']'))
                                         : sHost;
            const QString sFull = su.scheme() + QLatin1String("://") + sHostUrl
                                  + (su.port() > 0 ? QLatin1Char(':') + QString::number(su.port()) : QString());
            if (sFull == full)
                return full.toLatin1();
        } else if (s.startsWith(QLatin1String("*."))) {
            const QString base = s.mid(2);
            if (base.isEmpty() || base.contains(QLatin1Char(':')) || asciiHost.contains(QLatin1Char(':')))
                continue;
            const QByteArray ace = QUrl::toAce(base);
            if (ace.isEmpty())
                continue;
            const QString suffix = QLatin1Char('.') + QString::fromLatin1(ace).toLower();
            if (asciiHost.endsWith(suffix) && asciiHost.size() > suffix.size())
                return full.toLatin1();
        } else if (s.contains(QLatin1Char(':'))) {
            QStringView v(s);
            if (v.startsWith(QLatin1Char('[')) && v.endsWith(QLatin1Char(']')))
                v = v.mid(1, v.size() - 2);
            QHostAddress ip;
            if (ip.setAddress(v.toString()) && ip.protocol() == QAbstractSocket::IPv6Protocol
                && asciiHost == ip.toString().toLower())
                return full.toLatin1();
        } else {
            const QByteArray ace = QUrl::toAce(s);
            if (!ace.isEmpty() && asciiHost == QString::fromLatin1(ace).toLower())
                return full.toLatin1();
        }
    }
    return std::nullopt;
}

bool Ed3kMediaServer::originAllowed(const QStringList& sites, const QByteArray& origin)
{
    return canonicalAllowedOrigin(sites, origin).has_value();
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

std::optional<QByteArray> Ed3kMediaServer::bodyOfBlob(std::uint64_t size, std::span<const std::byte> blob)
{
    const auto body = ffi::hashBody(blob);
    if (!body || body->empty())
        return std::nullopt;
    // http-source.md §3.1: its length follows from the size (another one is refused)
    if (size == 0)
        return std::nullopt;
    std::uint64_t count = (size - 1) / kBlock + 1;
    std::uint64_t nodes = 0;
    for (; count > 1; count = (count - 1) / 2 + 1) {
        if (nodes > std::numeric_limits<std::uint64_t>::max() - count)
            return std::nullopt;
        nodes += count;
    }
    if (nodes > std::numeric_limits<std::uint64_t>::max() / 32
        || std::uint64_t(body->size()) != nodes * 32)
        return std::nullopt;
    return QByteArray(reinterpret_cast<const char*>(body->data()), qsizetype(body->size()));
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

void Ed3kMediaServer::tooLarge(Pending& p, const ffi::Root& root, std::uint64_t size)
{
    // was: 403 tooLargeText() (fetches into RAM only)
    // fetched to disk instead: minutes, so no wait; 403 "preparing" until it is there (a player
    // gives up on a 4xx at once and says so, never caches it)
    if (!p.user) {
        reply(p, 403, "this file is not held here\n", kPlain);
        return;
    }
    auto& files = m_names.mediaFiles();
    switch (files.fetch(root, size)) {
    case Ed3kMediaFiles::Fetch::Started:
    case Ed3kMediaFiles::Fetch::Fetching:
        break;
    case Ed3kMediaFiles::Fetch::Held:   // complete a moment ago, not yet servable
    case Ed3kMediaFiles::Fetch::Failed:
        reply(p, 503, {}, kPlain + "Retry-After: 10\r\n");
        return;
    case Ed3kMediaFiles::Fetch::Busy:
        reply(p, 429, "too many large files are being fetched here\n", kPlain + "Retry-After: 120\r\n");
        return;
    case Ed3kMediaFiles::Fetch::TooLarge:
        reply(p, 403, tooLargeText(), kPlain);
        return;
    case Ed3kMediaFiles::Fetch::GaveUp:
        // no source after every retry: not "preparing" (a player would wait in vain)
        reply(p, 404, "No source has this video now: try again later.\n",
              kPlain + "Retry-After: " + QByteArray::number(Ed3kMediaFiles::kRestMs / 1000) + "\r\n");
        return;
    }
    const int done = files.progress(root).value_or(0);
    reply(p, 403, "Preparing this video: try again in a few minutes.\n",
          kPlain + "Retry-After: " + QByteArray::number(kPreparingRetrySec) + "\r\nX-Ed3k-Preparing: " + QByteArray::number(done) + "\r\n");
}

void Ed3kMediaServer::fetchRefused(Pending& p, const ffi::Root& root, std::uint64_t size)
{
    // was: 504 always. The RAM fetch is bounded (kMemberFetchRamMax, cacheMB), so a fetchMaxMB
    // above it gave 504 for good: large ones go to disk (Ed3kMediaFiles) as above fetchMaxMB
    if (size < kDiskFetchFloor) {
        reply(p, 504, {}, kPlain);
        return;
    }
    logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: media member of %1 B fetched to disk: no room in RAM").arg(size); });
    tooLarge(p, root, size);
}

QString Ed3kMediaServer::copyPath(const ffi::Root& root, std::uint64_t size) const
{
    if (QString path = Ed3kHttpServe::copyPath(root, size); !path.isEmpty())
        return path;
    return m_names.mediaFiles().held(root, size);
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
    m_seeds->setActive(want && m_config.seed);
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
    m_cancel->store(true);   // worker hashes under way stop, their results are dropped
    m_cancel = std::make_shared<std::atomic<bool>>(false);
    m_bodyMaking.clear();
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
    const auto allowedOrigin = origin.isEmpty() ? std::nullopt : canonicalAllowedOrigin(m_config.origins, origin);
    const bool originOk = allowedOrigin.has_value();
    // a page of a site the operator did not name gets nothing (nor makes the node fetch)
    if (!origin.isEmpty() && !originOk) {
        answer(resp, 403, "this site is not served here\n", kPlain);
        return;
    }
    QByteArray cors;
    if (originOk)
        cors = "Access-Control-Allow-Origin: " + *allowedOrigin + "\r\nVary: Origin\r\n"
               "Access-Control-Expose-Headers: Content-Length, Content-Range, Accept-Ranges, ETag, Retry-After, X-Ed3k-Preparing\r\n";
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
    const bool seedPath = req.url().path(QUrl::FullyEncoded).startsWith(QString::fromLatin1(kPrefix.data(), qsizetype(kPrefix.size())) + QStringLiteral("seed/"));
    const bool seedMethod = method == QHttpServerRequest::Method::Put || method == QHttpServerRequest::Method::Delete;
    if (seedPath ? !seedMethod : (method != QHttpServerRequest::Method::Get && method != QHttpServerRequest::Method::Head)) {
        answer(resp, 405, {}, kPlain + cors + (seedPath ? "Allow: PUT, DELETE\r\n" : "Allow: GET, HEAD, OPTIONS\r\n"));
        return;
    }
    const QHostAddress peer = req.remoteAddress();
    const bool local = peer.isLoopback();
    const QUrlQuery query(req.url());
    // was: the token checked of clients not on loopback only
    bool tokenOk = false;
    if (!m_config.token.isEmpty()) {
        QByteArray given = query.queryItemValue(QStringLiteral("token"), QUrl::FullyDecoded).toUtf8();
        if (const QByteArray auth = req.value("authorization").trimmed(); auth.toLower().startsWith("bearer "))
            given = auth.mid(7).trimmed();
        tokenOk = constantEquals(given, m_config.token.toUtf8());
        if (!local && !tokenOk) {
            answer(resp, 401, {}, kPlain + cors + "WWW-Authenticate: Bearer\r\n");
            return;
        }
    }
    if (seedPath) {
        // the operator's own client only: a site daemon with the token
        if (!m_config.seed) {
            answer(resp, 403, "seeding is off here\n", kPlain + cors);
            return;
        }
        if (m_config.token.isEmpty() ? !local : !tokenOk) {
            answer(resp, 401, {}, kPlain + cors + "WWW-Authenticate: Bearer\r\n");
            return;
        }
        const QByteArray path = req.url().path(QUrl::FullyEncoded).toLatin1();
        onSeedRequest(resp, method, path.mid(qsizetype(kPrefix.size()) + 5), query, cors);
        return;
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
    // a token holder is the operator's own client (a site daemon proxying to this node)
    case Ed3kMediaPrefs::kFetchOrigins: p->user = originOk || (origin.isEmpty() && local) || tokenOk; break;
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
        // chaintube.md §5.6: `/ed3k/v1/file/<root>.hashes` serves the block-hash body
        QByteArray id = rest.mid(5);
        const bool hashes = id.endsWith(".hashes");
        if (hashes)
            id.chop(7);
        const auto root = rootOf(QString::fromLatin1(id));
        if (!root) {
            reply(*p, 404, {}, kPlain);
            return;
        }
        bool ok = false;
        std::uint64_t size = q.queryItemValue(QStringLiteral("sz")).toULongLong(&ok);
        if (!ok || size == 0) {
            // without a size only a file held (its size known here)
            if (waitForKept(p, *root))
                return;
            const auto held = m_names.siteMember(*root);
            size = held ? std::uint64_t(held->size()) : 0;
        }
        if (size == 0) {
            reply(*p, 404, "unknown file: add sz\n", kPlain);
            return;
        }
        if (hashes)
            serveHashBody(std::move(p), *root, size);
        else
            serveFile(std::move(p), *root, size);
        return;
    }
    reply(*p, 404, {}, kPlain);
}

void Ed3kMediaServer::serveSet(std::unique_ptr<Pending> p, const ffi::Root& b3, const QString& path)
{
    const QByteArray manifest = m_names.pinnedManifest(b3);
    if (manifest.isEmpty()) {
        // a version not held: fetched by b3 (key, id, size of the link, checked)
        if (!m_names.pinnedPending(b3)) {
            const QUrlQuery q(QString::fromLatin1(p->query));
            const auto key = fromBase32(q.queryItemValue(QStringLiteral("key")));
            const auto id = fromBase32(q.queryItemValue(QStringLiteral("id")));
            bool ok = false;
            const std::uint64_t sz = q.queryItemValue(QStringLiteral("sz")).toULongLong(&ok);
            auto k = key ? Ed3kNames::keyFrom(*key) : std::nullopt;
            QByteArray setId = id.value_or(QByteArray());
            if (!ok || sz == 0 || sz > kSetManifestMax) {
                reply(*p, 404, "unknown set version: add sz (and key, id) of its link\n", kPlain);
                return;
            }
            if (!p->user) {
                reply(*p, 403, "this set is not held here\n", kPlain);
                return;
            }
            bool counted = false;
            if (!k || setId.isEmpty()) {
                // was: 404 without key and id. A b3-only lookup: the manifest is a file by its
                // root (§3.2 step 2); its key and id say whose version
                if (waitForKept(p, b3))
                    return;
                const auto file = m_names.siteMember(b3);
                const auto m = file ? Ed3kSetManifest::parse(*file) : std::nullopt;
                if (!file) {
                    if (!takeFollowSlot()) {
                        reply(*p, 429, {}, kPlain + "Retry-After: 60\r\n");
                        return;
                    }
                    if (!fetchMember(b3, sz)) {
                        reply(*p, 503, {}, kPlain);
                        return;
                    }
                    p->member = b3;   // onMemberReady → resume → here again
                    park(std::move(p));
                    return;
                }
                if (!m || m->id.isEmpty() || !(k = Ed3kNames::keyFrom(m->key))) {
                    reply(*p, 404, "no set version of this root\n", kPlain);
                    return;
                }
                setId = m->id;
                counted = true;   // its slot taken when the manifest was fetched
            }
            if (!counted && !takeFollowSlot()) {
                reply(*p, 429, {}, kPlain + "Retry-After: 60\r\n");
                return;
            }
            if (!m_names.fetchPinned(*k, setId, b3, sz)) {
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
    const auto m = Ed3kSetManifest::parse(manifest);
    if (!m) {
        reply(*p, 502, {}, kPlain);
        return;
    }
    if (path.startsWith(QLatin1String("ed3k/"))) {
        // was: ToDo: hash bodies (http-source.md §3.1) once packmule builds the tree above the blocks
        // (done: ed3k_hash_body) — of a member of this version only
        const auto root = rootOf(path.mid(5));
        const auto it = !root ? m->files.end() : std::ranges::find_if(m->files, [&](const Ed3kSetEntry& e) {
            return e.root == *root && !e.isSet && !e.mount && !e.isSealed();
        });
        if (it == m->files.end()) {
            reply(*p, 404, {}, kPlain);
            return;
        }
        serveHashBody(std::move(p), it->root, it->size);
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
    if (waitForKept(p, root))
        return;
    // a copy on disk whose type is known: its first bytes are not read for every range
    const QString disk = p->noDisk || n == 0 ? QString() : copyPath(root, size);
    if (p->noDisk)
        m_types.erase(root);
    const auto known = disk.isEmpty() ? m_types.end() : m_types.find(root);
    const bool inCache = m_names.siteCache().hasMember(root) || m_names.mediaCache().hasMember(root);
    if (!disk.isEmpty() && known == m_types.end() && !inCache && !m_names.siteMemberRange(root, 0, n)) {
        openOnDisk(std::move(p), disk, size, 0, n, [this, root](std::unique_ptr<Pending> p, std::shared_ptr<QFile> file, QByteArray data) {
            if (file) {
                if (m_types.size() >= kTypesMax)
                    m_types.clear();
                m_types[root] = typeLines(data);
            } else {
                p->noDisk = true;
            }
            resume(std::move(p));
        });
        return;
    }
    QByteArray type;
    if (known != m_types.end()) {
        type = known->second;
    } else if (n == 0) {
        type = typeLines({});
    } else {
        const auto h = headOf(root, n);
        if (!h) {
            // not here: fetched first, its first block gives the type (onTick → resume)
            if (!p->user) {
                reply(*p, 403, "this file is not held here\n", kPlain);
                return;
            }
            if (size > fetchMax()) {
                // was: reply(*p, 403, tooLargeText(), kPlain);
                tooLarge(*p, root, size);
                return;
            }
            if (!fetchMember(root, size)) {
                // was: reply(*p, 504, {}, kPlain);
                fetchRefused(*p, root, size);
                return;
            }
            p->member = root;
            p->rangeFirst = 0;
            p->rangeLen = n;
            park(std::move(p));
            return;
        }
        type = typeLines(*h);
    }
    m_names.mediaFiles().touch(root);
    serveMember(std::move(p), Member{root, size, 200, kImmutable + type + etagLine(root)}, fetchMax());
}

void Ed3kMediaServer::serveHashBody(std::unique_ptr<Pending> p, const ffi::Root& root, std::uint64_t size)
{
    p->hashWait.reset();
    if (size <= kBlock) {
        reply(*p, 404, "a file of one block has no hash body\n", kPlain);
        return;
    }
    // ed3k/ files are never shown in place (§5.6); its own ETag: not the member's bytes
    const QByteArray lines = kImmutable + "Content-Type: application/octet-stream\r\nContent-Disposition: attachment\r\n"
                             "ETag: \"" + base32(root.bytes).toLatin1() + ".hashes\"\r\n";
    if (p->ifNoneMatch == http::etagOf(lines)) {
        reply(*p, 304, {}, lines);
        return;
    }
    if (const QByteArray* body = keptBody(root)) {
        serveBytes(*p, *body, lines);
        return;
    }
    if (!m_bodyMaking.contains(root) && !makeBody(root, size)) {
        // nothing held to make it from: the member is fetched first (as a member is)
        if (!p->user) {
            reply(*p, 403, "this file is not held here\n", kPlain);
            return;
        }
        if (size > fetchMax()) {
            // was: reply(*p, 403, tooLargeText(), kPlain);
            tooLarge(*p, root, size);
            return;
        }
        if (!fetchMember(root, size)) {
            // was: reply(*p, 504, {}, kPlain);
            fetchRefused(*p, root, size);
            return;
        }
        p->member = root;
        p->rangeFirst = 0;
        p->rangeLen = 0;
        park(std::move(p));
        return;
    }
    if (const QByteArray* body = keptBody(root)) {   // made at once (values in RAM)
        serveBytes(*p, *body, lines);
        return;
    }
    if (!m_bodyMaking.contains(root)) {
        reply(*p, 503, "the block hashes are unreadable here\n", kPlain);
        return;
    }
    p->hashWait = root;
    park(std::move(p));
}

bool Ed3kMediaServer::makeBody(const ffi::Root& root, std::uint64_t size)
{
    m_bodyMaking.insert(root);
    // the block values a join stores (a shared file): nothing hashed
    QPointer<Ed3kMediaServer> self(this);
    const bool stored = Ed3kJoinBase::storedHashes(m_session, root, [self, root, size](std::optional<std::span<const std::byte>> blob) {
        if (!self)
            return;
        auto body = blob ? bodyOfBlob(size, *blob) : std::nullopt;
        if (!body && self->m_bodyMaking.contains(root) && self->hashHeld(root, size))
            return;   // unreadable: hashed from the file instead
        self->onBodyMade(root, std::move(body));
    });
    if (stored || hashHeld(root, size))
        return true;
    m_bodyMaking.erase(root);
    return false;
}

bool Ed3kMediaServer::hashHeld(const ffi::Root& root, std::uint64_t size)
{
    if (const QString path = copyPath(root, size); !path.isEmpty()) {
        hashOnWorker(root, size, path, {});
        return true;
    }
    if (const auto held = m_names.siteMember(root); held && std::uint64_t(held->size()) == size) {
        hashOnWorker(root, size, {}, *held);
        return true;
    }
    return false;
}

void Ed3kMediaServer::hashOnWorker(const ffi::Root& root, std::uint64_t size, const QString& path, const QByteArray& data)
{
    QPointer<Ed3kMediaServer> self(this);
    // a big file takes seconds: never on the main thread
    auto* pool = path.isEmpty() ? HashReads::pool() : HashReads::drivePool(path, HashReads::Use::Check);
    pool->start([self, cancel = m_cancel, root, size, path, data] {
        std::optional<QByteArray> body;
        if (!path.isEmpty()) {
            // the copy is hashed anew: its root must still be this one
            if (auto h = Ed3kJoinBase::hashFileBlob(path, *cancel); h && std::get<0>(*h) == root && std::get<1>(*h) == size)
                body = bodyOfBlob(size, std::get<2>(*h));
        } else {
            ffi::Hasher h;
            if (h.update({reinterpret_cast<const std::byte*>(data.constData()), std::size_t(data.size())}))
                if (auto done = h.finish(); done && done->root == root && done->size == size)
                    body = bodyOfBlob(size, done->hashes.bytes());
        }
        if (cancel->load() || !self)
            return;
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, root, body = std::move(body)] {
                if (self)
                    self->onBodyMade(root, body);
            },
            Qt::QueuedConnection);
    });
}

void Ed3kMediaServer::onBodyMade(const ffi::Root& root, std::optional<QByteArray> body)
{
    if (!m_bodyMaking.erase(root))
        return;   // the server closed meanwhile
    if (body) {
        m_bodyBytes += std::uint64_t(body->size());
        m_bodies.emplace_back(root, std::move(*body));
        while (m_bodyBytes > kBodyCacheMax && m_bodies.size() > 1) {
            m_bodyBytes -= std::min<std::uint64_t>(m_bodyBytes, std::uint64_t(m_bodies.front().second.size()));
            m_bodies.pop_front();
        }
    } else {
        logEd3kDebug(QStringLiteral("ed3k: media server: no hash body of %1").arg(base32(root.bytes)));
    }
    const bool made = keptBody(root) != nullptr;
    for (auto& p : take([&](const Pending& x) { return x.hashWait && *x.hashWait == root; })) {
        if (made)
            resume(std::move(p));
        else
            reply(*p, 503, "the block hashes are unreadable here\n", kPlain);
    }
}

const QByteArray* Ed3kMediaServer::keptBody(const ffi::Root& root)
{
    const auto it = std::ranges::find_if(m_bodies, [&](const auto& b) { return b.first == root; });
    if (it == m_bodies.end())
        return nullptr;
    m_bodies.splice(m_bodies.end(), m_bodies, it);   // the newest now
    return &m_bodies.back().second;
}

std::uint64_t Ed3kMediaServer::fetchMax() const
{
    return std::uint64_t(std::max(m_config.fetchMaxMB, 1)) << 20;
}

void Ed3kMediaServer::onPinnedReady(const QByteArray& b3)
{
    for (auto& p : take([&](const Pending& x) { return x.pinned && Ed3kNames::toBytes(x.pinned->bytes) == b3; }))
        resume(std::move(p));
}

void Ed3kMediaServer::onPinnedRefused(const QByteArray& b3)
{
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

std::optional<QByteArray> Ed3kMediaServer::headOf(const ffi::Root& root, std::uint64_t n)
{
    if (auto h = m_names.siteMemberRange(root, 0, n))
        return h;
    // was: the copy on disk read here, on the main thread (done: serveTyped, openOnDisk)
    return std::nullopt;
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

void Ed3kMediaServer::onSeedRequest(QHttpServerResponder& resp, QHttpServerRequest::Method method, const QByteArray& rest,
                                    const QUrlQuery& query, const QByteArray& cors)
{
    const auto b3 = rootOf(QString::fromLatin1(rest));
    if (!b3) {
        answer(resp, 404, {}, kPlain + cors);
        return;
    }
    if (method == QHttpServerRequest::Method::Delete) {
        (void)m_seeds->remove(*b3);
        answer(resp, 204, {}, kPlain + cors);
        return;
    }
    bool ok = false;
    const std::uint64_t sz = query.queryItemValue(QStringLiteral("sz")).toULongLong(&ok);
    const QByteArray json = "Content-Type: application/json\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n";
    if (!query.hasQueryItem(QStringLiteral("key")) && !query.hasQueryItem(QStringLiteral("id"))) {
        // a single file (an `ed3k:file` attachment, in no set): its root and size alone
        // sz required: a lookup by root alone would need a new Kad record naming the size;
        // decided against it to keep the protocol lean
        if (!ok || sz == 0) {
            answer(resp, 404, "add sz of the file\n", kPlain + cors);
            return;
        }
        m_seeds->addFile(*b3, sz);
        answer(resp, 202, "{\"seeding\":true}", json + cors);
        return;
    }
    const auto key = fromBase32(query.queryItemValue(QStringLiteral("key")));
    const auto id = fromBase32(query.queryItemValue(QStringLiteral("id")));
    const auto k = key ? Ed3kNames::keyFrom(*key) : std::nullopt;
    if (!k || !id || id->isEmpty() || !ok || sz == 0 || sz > kSetManifestMax) {
        answer(resp, 404, "add key, id and sz of the set's link\n", kPlain + cors);
        return;
    }
    m_seeds->add(*k, *id, *b3, sz);
    answer(resp, 202, "{\"seeding\":true}", json + cors);
}

Ed3kNames::MediaInUse Ed3kMediaServer::inUse() const
{
    Ed3kNames::MediaInUse use;
    use.manifests = m_seeds->manifests();
    for (const auto& p : m_pending) {
        if (p->pinned)
            use.manifests.insert(*p->pinned);
        if (p->member)
            use.members.insert(*p->member);
        if (p->hashWait)
            use.members.insert(*p->hashWait);
    }
    return use;
}

} // namespace eMule::ed3k
