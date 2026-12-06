/// @file Ed3kSiteServer.cpp
/// @brief The local website server (name.md §6.2, §6.3) — implementation.

#include "Ed3kSiteServer.h"

#include "Ed3kJoinBase.h"
#include "Ed3kSession.h"
#include "Ed3kSetManifest.h"
#include "Ed3kSets.h"

#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QDateTime>
#include <QFile>
#include <QHttpHeaders>
#include <QHttpServer>
#include <QHttpServerRequest>
#include <QTcpServer>
#include <QUrl>

#include <algorithm>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

// A request answered later: a set's manifest, a member or a name is coming.
struct Ed3kSiteServer::Pending {
    explicit Pending(QHttpServerResponder&& r) : responder(std::move(r)) {}

    QHttpServerResponder responder;
    qint64 deadline = 0;   ///< ms since the epoch
    bool head = false;
    bool user = false;
    QString path;          ///< percent-encoded, from "/"
    QByteArray ifNoneMatch;
    QByteArray range;     ///< Range of a GET (RFC 9110 §14.2), If-Range with it
    QByteArray ifRange;
    // a set's origin
    ffi::Key32 key{};
    QByteArray id;
    QByteArray manifest;   ///< once there: waiting for a member
    std::optional<ffi::Root> member;
    /// a range parked for its blocks: offset, length (0: the whole member)
    std::uint64_t rangeFirst = 0;
    std::uint64_t rangeLen = 0;
    // a readable host
    std::optional<std::uint64_t> resolve;
    // a set not held: waiting for its manifest (siteSetStatus), since parkedAt (ms)
    bool setWait = false;
    qint64 parkedAt = 0;
    // a held site followed anew: waits for its head check (name.md §6.1, batch 15 #16)
    bool headWait = false;
    // a GET without Range streamed as its blocks verify (§6.3, batch 13 #12): chunked
    bool stream = false;
    bool started = false;     ///< the status line and headers are out
    int status = 200;
    QByteArray headerLines;
    std::uint64_t size = 0;
    std::uint64_t sent = 0;   ///< bytes out, in file order
};

namespace {

QByteArray methodName(QHttpServerRequest::Method m)
{
    using M = QHttpServerRequest::Method;
    switch (m) {
    case M::Get: return "GET";
    case M::Head: return "HEAD";
    case M::Post: return "POST";
    case M::Put: return "PUT";
    case M::Delete: return "DELETE";
    case M::Options: return "OPTIONS";
    case M::Patch: return "PATCH";
    case M::Connect: return "CONNECT";
    case M::Trace: return "TRACE";
    default: return "UNKNOWN";
    }
}

/// The port of a Host header; 0: none or not a number.
std::uint16_t hostPort(const QByteArray& host)
{
    const qsizetype bracket = host.lastIndexOf(']');
    const qsizetype colon = host.lastIndexOf(':');
    if (colon < 0 || colon < bracket)
        return 0;
    bool ok = false;
    const uint p = host.mid(colon + 1).toUInt(&ok);
    return ok && p > 0 && p <= 65535 ? std::uint16_t(p) : 0;
}

std::string_view viewOf(const QByteArray& b)
{
    return {b.constData(), std::size_t(b.size())};
}

QByteArray etagOf(const QByteArray& headerLines)
{
    for (const QByteArray& line : headerLines.split('\n')) {
        const QByteArray l = line.trimmed();
        if (l.toLower().startsWith("etag:"))
            return l.mid(5).trimmed();
    }
    return {};
}

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

qint64 nowS()
{
    return QDateTime::currentSecsSinceEpoch();
}

QString fetchKey(const ::ed3k::Key32& key, const QByteArray& id)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(key.data()), qsizetype(key.size())).toHex() + '/' + id.toHex());
}

/// what a stream sends at once at most: one block (each verified under the root)
constexpr std::uint64_t kStreamBlock = 256 * 1024;

const QByteArray kPlain = "Content-Type: text/plain; charset=utf-8\r\nX-Content-Type-Options: nosniff\r\nCache-Control: no-store\r\n";

/// What a Range header asks of a member of @p size bytes (RFC 9110 §14.1.2, §14.2).
struct RangeAsk {
    enum Kind { Whole, One, Unsatisfiable } kind = Whole;
    std::uint64_t first = 0;
    std::uint64_t last = 0;   ///< inclusive
};

/// One byte range only: several are answered with the whole member (a server MAY ignore
/// Range, §14.2; no multipart/byteranges here). Not "bytes=" or not parsing: ignored too.
RangeAsk parseRange(const QByteArray& header, std::uint64_t size)
{
    const QByteArray h = header.trimmed();
    if (h.isEmpty() || !h.toLower().startsWith("bytes=") || size == 0)
        return {};
    const QByteArray set = h.mid(6).trimmed();
    if (set.contains(','))
        return {};
    const qsizetype dash = set.indexOf('-');
    if (dash < 0)
        return {};
    const QByteArray a = set.left(dash).trimmed();
    const QByteArray b = set.mid(dash + 1).trimmed();
    bool okA = false;
    bool okB = false;
    const auto digits = [](const QByteArray& t) { return !t.isEmpty() && std::ranges::all_of(t, [](char c) { return c >= '0' && c <= '9'; }); };
    if (a.isEmpty()) {
        // suffix: the last n bytes; 0 is unsatisfiable
        const std::uint64_t n = digits(b) ? b.toULongLong(&okB) : 0;
        if (!okB)
            return {};
        if (n == 0)
            return {RangeAsk::Unsatisfiable};
        return {RangeAsk::One, size - std::min(n, size), size - 1};
    }
    const std::uint64_t first = digits(a) ? a.toULongLong(&okA) : 0;
    if (!okA)
        return {};
    std::uint64_t last = size - 1;
    if (!b.isEmpty()) {
        last = digits(b) ? b.toULongLong(&okB) : 0;
        if (!okB || last < first)
            return {};   // invalid: ignored (§14.1.1)
        last = std::min(last, size - 1);
    }
    if (first >= size)
        return {RangeAsk::Unsatisfiable};
    return {RangeAsk::One, first, last};
}

/// Bytes [first, first + len) of a file, read only: the body of a member on disk. Not
/// sequential: QHttpServerResponder sends Content-Length and reads it in steps as the
/// socket drains (a large file never whole in memory).
class FileWindow final : public QIODevice {
public:
    FileWindow(std::unique_ptr<QFile> file, std::uint64_t first, std::uint64_t len) : m_f(file.release()), m_first(first), m_len(len)
    {
        m_f->setParent(this);   // owned as a child
        QIODevice::open(QIODevice::ReadOnly);
    }
    [[nodiscard]] bool isSequential() const override { return false; }
    [[nodiscard]] qint64 size() const override { return qint64(m_len); }
    bool seek(qint64 pos) override { return pos >= 0 && std::uint64_t(pos) <= m_len && QIODevice::seek(pos); }

protected:
    qint64 readData(char* data, qint64 maxSize) override
    {
        const std::uint64_t at = std::uint64_t(pos());
        if (at >= m_len)
            return 0;
        const qint64 n = qint64(std::min<std::uint64_t>(std::uint64_t(maxSize), m_len - at));
        if (!m_f->seek(qint64(m_first + at)))
            return -1;
        return m_f->read(data, n);
    }
    qint64 writeData(const char*, qint64) override { return -1; }

private:
    QFile* m_f = nullptr;
    std::uint64_t m_first = 0;
    std::uint64_t m_len = 0;
};

} // namespace

Ed3kSiteServer::Ed3kSiteServer(Ed3kSession& session, Ed3kNames& names, QObject* parent)
    : QObject(parent)
    , m_session(session)
    , m_names(names)
{
    connect(&m_session, &Ed3kSession::statusChanged, this, &Ed3kSiteServer::onSessionStatus);
    connect(&m_names, &Ed3kNames::siteChanged, this, &Ed3kSiteServer::onSiteChanged);
    connect(&m_names, &Ed3kNames::siteHeadChecked, this, &Ed3kSiteServer::onHeadChecked, Qt::QueuedConnection);
    connect(&m_names, &Ed3kNames::siteMemberReady, this, &Ed3kSiteServer::onMemberReady);
    connect(&m_names, &Ed3kNames::resolved, this, &Ed3kSiteServer::onResolved);
    connect(&m_names, &Ed3kNames::failed, this, &Ed3kSiteServer::onFailed);
    // told from inside the engine's poll: answered after it
    connect(&m_names, &Ed3kNames::siteMemberBlock, this, &Ed3kSiteServer::onMemberBlock, Qt::QueuedConnection);
    connect(&m_names, &Ed3kNames::siteMemberBad, this, &Ed3kSiteServer::onMemberBad, Qt::QueuedConnection);
    m_tick.setInterval(500);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kSiteServer::onTick);
    onSessionStatus();
}

Ed3kSiteServer::~Ed3kSiteServer()
{
    close();
}

void Ed3kSiteServer::setPort(std::uint16_t port)
{
    if (port == m_wantPort)
        return;
    m_wantPort = port;
    if (m_server) {
        close();
        listen();
    }
}

std::uint16_t Ed3kSiteServer::port() const
{
    return m_server ? m_port : 0;
}

QString Ed3kSiteServer::originUrl(const ffi::Key32& key, const QByteArray& id, const QString& path) const
{
    if (!isListening() || id.isEmpty())
        return {};
    const auto host = ffi::siteOrigin(key, std::span(reinterpret_cast<const std::uint8_t*>(id.constData()), std::size_t(id.size())));
    if (!host)
        return {};
    QString p = path;
    if (!p.startsWith(QLatin1Char('/')))
        p.prepend(QLatin1Char('/'));
    return QStringLiteral("http://%1:%2%3")
        .arg(argStr(QString::fromStdString(*host)),
             argStr(m_port),
             QString::fromLatin1(QUrl::toPercentEncoding(p, "/")));
}

void Ed3kSiteServer::setFetchingSince(const ffi::Key32& key, const QByteArray& id, qint64 secs)
{
    m_fetching[fetchKey(key, id)] = secs;
}

std::vector<Ed3kSiteServer::Post> Ed3kSiteServer::posts() const
{
    return m_posts;
}

std::optional<Ed3kSiteServer::Post> Ed3kSiteServer::takePost(quint64 id)
{
    const auto it = std::ranges::find_if(m_posts, [&](const Post& p) { return p.id == id; });
    if (it == m_posts.end())
        return std::nullopt;
    Post p = std::move(*it);
    m_posts.erase(it);
    return p;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kSiteServer::onSessionStatus()
{
    // the port serves websites while the node runs, and nothing else (§6.2)
    if (m_session.isRunning() && !m_server)
        listen();
    else if (!m_session.isRunning() && m_server)
        close();
}

void Ed3kSiteServer::listen()
{
    auto server = std::make_unique<QHttpServer>();
    server->setMissingHandler(this, [this](const QHttpServerRequest& req, QHttpServerResponder& resp) { onRequest(req, resp); });
    // 127.0.0.1 and ::1 only, one port (§6.2)
    auto* v4 = new QTcpServer(server.get());
    if (!v4->listen(QHostAddress::LocalHost, m_wantPort) || !server->bind(v4)) {
        logEd3kWarning(QStringLiteral("ed3k: the website server cannot listen on 127.0.0.1:%1 (%2)").arg(m_wantPort).arg(v4->errorString()));
        return;
    }
    const std::uint16_t port = v4->serverPort();
    auto* v6 = new QTcpServer(server.get());
    if (!v6->listen(QHostAddress::LocalHostIPv6, port) || !server->bind(v6)) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: the website server has no [::1]:%1 (%2)").arg(port).arg(v6->errorString()); });
        delete v6;
    }
    m_server = std::move(server);
    m_port = port;
    m_tick.start();
    logEd3k(QStringLiteral("ed3k: websites on http://localhost:%1 (loopback only)").arg(port));
}

void Ed3kSiteServer::close()
{
    m_tick.stop();
    for (auto& p : m_pending)
        if (!p->started)   // a stream under way is cut (destroyed below)
            answer(p->responder, 503, "ed3k stopped\n", kPlain, p->head);
    m_pending.clear();
    m_server.reset();
    m_port = 0;
}

void Ed3kSiteServer::onRequest(const QHttpServerRequest& req, QHttpServerResponder& resp)
{
    // hosts of the port that are no website (live streams)
    if (m_hostHandler && m_hostHandler(req, resp))
        return;
    const QByteArray hostHeader = req.value("host");
    const auto host = ffi::siteHost(viewOf(hostHeader));
    const std::uint32_t kind = host ? host->kind : ED3K_SITE_HOST_OTHER;
    // §6.2: a Host this server serves on this port, else 421 (DNS rebinding reaches nothing)
    const bool served = kind != ED3K_SITE_HOST_OTHER && hostPort(hostHeader) == m_port;
    const QByteArray method = methodName(req.method());
    const QByteArray fetchSite = req.value("sec-fetch-site");
    const auto gate = ffi::siteGate(served, kind, viewOf(method), viewOf(fetchSite), viewOf(req.value("sec-fetch-mode")),
                                    viewOf(req.value("sec-fetch-user")));
    if (!gate || gate->status != 0) {
        if (served && fetchSite.isEmpty() && !m_toldFetchSite) {
            m_toldFetchSite = true;
            logEd3kWarning(QStringLiteral("ed3k: websites need a browser that sends Sec-Fetch-Site; this one does not (name.md §6.2)"));
        }
        answer(resp, gate ? gate->status : 421, {}, kPlain);
        return;
    }
    // was: ToDo: visitor parts (§6.6); until then every POST is a set without open (405)
    // (done: servePost; a name's host has no parts: 405)
    if (req.method() == QHttpServerRequest::Method::Post) {
        if (kind != ED3K_SITE_HOST_SET)
            answer(resp, 405, {}, kPlain);
        else
            servePost(req, resp, host->key, QByteArray(host->text.data(), qsizetype(host->text.size())));
        return;
    }
    auto p = std::make_unique<Pending>(std::move(resp));
    p->head = req.method() == QHttpServerRequest::Method::Head;
    p->user = gate->user;
    p->path = req.url().path(QUrl::FullyEncoded);
    if (p->path.isEmpty())
        p->path = QStringLiteral("/");
    p->ifNoneMatch = req.value("if-none-match").trimmed();
    // Range only on GET (RFC 9110 §14.2)
    if (req.method() == QHttpServerRequest::Method::Get) {
        p->range = req.value("range");
        p->ifRange = req.value("if-range").trimmed();
    }
    p->deadline = nowMs() + m_waitMs;

    if (kind == ED3K_SITE_HOST_NAME || kind == ED3K_SITE_HOST_WEB) {
        // resolving happens only for the user (§6.2, §5.3)
        if (!p->user) {
            answer(p->responder, 403, {}, kPlain, p->head);
            return;
        }
        const auto id = m_names.resolve(QString::fromUtf8(host->text.data(), qsizetype(host->text.size())));
        if (!id) {
            answer(p->responder, 404, "no such name\n", kPlain, p->head);
            return;
        }
        p->resolve = *id;
        park(std::move(p));
        return;
    }
    p->key = host->key;
    p->id = QByteArray(host->text.data(), qsizetype(host->text.size()));
    m_names.siteShown(p->key, p->id);   // §6.1: followed while shown (or held)
    const QByteArray manifest = m_names.siteManifest(p->key, p->id);
    if (!manifest.isEmpty()) {
        // one kept from an earlier run: followed for the user, for a newer version (§6.2)
        // if (p->user && !m_names.siteFollowed(p->key, p->id))
        //     (void)m_names.followSite(p->key, p->id);
        // §6.1 (#16): MUST follow while shown, so on any request; a held site not followed has
        // its head checked before a member is served (60 s, then 504)
        if (!m_names.siteFollowed(p->key, p->id))
            (void)m_names.followSite(p->key, p->id);
        if (m_names.siteHeadPending(p->key, p->id)) {
            p->headWait = true;
            park(std::move(p));
            return;
        }
        servePage(std::move(p), manifest);
        return;
    }
    // a set not held is fetched only for the user (§6.2)
    // was: followed for the user, else 404 (503 when the follow failed); now siteSetStatus
    // (§6.3, batch 11 ruling #9): wait for the manifest, 504 after 60 s, 503 when not fetched
    // if (p->user)
    //     (void)m_names.followSite(p->key, p->id);
    if (p->user && m_names.followSite(p->key, p->id))
        m_fetching.try_emplace(fetchKey(p->key, p->id), nowS());
    p->parkedAt = nowMs();
    waitForSet(std::move(p));
}

void Ed3kSiteServer::servePage(std::unique_ptr<Pending> p, const QByteArray& manifest)
{
    const QByteArray path = p->path.toLatin1();
    const auto mspan = std::span(reinterpret_cast<const std::uint8_t*>(manifest.constData()), std::size_t(manifest.size()));
    // §6.5: below Open.dir the visitors' parts
    if (const auto where = ffi::sitePartPath(mspan, viewOf(path)); where && where->kind != ED3K_SITE_PART_OWNER) {
        servePart(std::move(p), manifest, *where);
        return;
    }
    const auto page = ffi::sitePage(mspan, viewOf(path), true);
    if (!page) {
        // §6.1: a set that is no website is shown as a set, for download
        // was: ToDo: offer the set for download in the GUI (file-set.md §2.3) (done: setOffered →
        // the GUI asks, Ed3kSets follows; only for the user's own request)
        if (p->user && page.error() == ffi::Error::NotFound)
            emit setOffered(Ed3kSets::setLink(p->key, p->id));
        answer(p->responder, page.error() == ffi::Error::NotFound ? 404 : 502, "not a website\n", kPlain, p->head);
        return;
    }
    serveMember(std::move(p), manifest, *page, Ed3kNames::kSiteMemberMax);
}

void Ed3kSiteServer::serveMember(std::unique_ptr<Pending> p, const QByteArray& manifest, const ffi::SitePage& pg, std::uint64_t fetchMax)
{
    const ffi::SitePage* page = &pg;
    const QByteArray headers = QByteArray::fromStdString(page->headers);
    if (!page->member) {
        answer(p->responder, page->status, {}, headers, p->head);
        return;
    }
    const QByteArray etag = etagOf(headers);
    if (page->status == 200 && !etag.isEmpty() && p->ifNoneMatch == etag) {
        answer(p->responder, 304, {}, headers, true);
        return;
    }
    // was: ToDo: Range requests from verified blocks (§6.3); the whole member for now
    // (done: one range, 206/416, from the blocks verified so far; see parseRange)
    const QByteArray member = headers + "Accept-Ranges: bytes\r\n";
    // If-Range (§13.1.5): the range only while the ETag is the same (no dates: no Last-Modified)
    const bool rangeOk = page->status == 200 && !p->range.isEmpty() && (p->ifRange.isEmpty() || p->ifRange == etag);
    const RangeAsk ask = rangeOk ? parseRange(p->range, page->size) : RangeAsk{};
    if (ask.kind == RangeAsk::Unsatisfiable) {
        answer(p->responder, 416, {}, kPlain + "Content-Range: bytes */" + QByteArray::number(qulonglong(page->size)) + "\r\n", p->head);
        return;
    }
    if (ask.kind == RangeAsk::One) {
        const std::uint64_t len = ask.last - ask.first + 1;
        if (const auto bytes = m_names.siteMemberRange(page->root, ask.first, len)) {
            const QByteArray cr = "Content-Range: bytes " + QByteArray::number(qulonglong(ask.first)) + '-'
                                  + QByteArray::number(qulonglong(ask.last)) + '/' + QByteArray::number(qulonglong(page->size)) + "\r\n";
            answer(p->responder, 206, *bytes, member + cr, p->head);
            return;
        }
        p->rangeFirst = ask.first;
        p->rangeLen = len;
    } else if (const auto bytes = m_names.siteMember(page->root)) {
        // answer(p->responder, page->status, *bytes, headers, p->head);
        answer(p->responder, page->status, *bytes, member, p->head);
        return;
    }
    // a whole copy here (shared: the user downloaded that part, the user's own file, a folder
    // scan; verified when hashed): read from disk, never fetched
    // was: ToDo: a part file above 1 MiB the user downloaded is served from the site cache
    // only (done: localCopyPath, serveFromDisk)
    if (serveFromDisk(*p, *page, member, ask.kind == RangeAsk::One ? std::optional{std::pair{ask.first, ask.last}} : std::nullopt))
        return;
    // §6.5: a part file above the size fetched without the user: the user downloads it first
    if (page->size > fetchMax) {
        answer(p->responder, 403, "This file of a visitor is large: download that part in eMuleQt first.\n", kPlain, p->head);
        return;
    }
    // only verified bytes are sent: the member is fetched first (§6.3)
    if (!m_names.fetchSiteMember(page->root, page->size)) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: website member of %1 B not fetched").arg(page->size); });
        answer(p->responder, 504, {}, kPlain, p->head);
        return;
    }
    // a range waits for its blocks, the whole member for all (onTick, onMemberReady; 504 after 60 s)
    p->manifest = manifest;
    p->member = page->root;
    // was: ToDo: a GET without Range waits for the whole member (done: streamed in file order
    // as the blocks verify, chunked; 504 when no first byte within 60 s, cut on a bad block)
    if (ask.kind != RangeAsk::One && !p->head) {
        p->stream = true;
        p->status = page->status;
        p->headerLines = member;
        p->size = page->size;
        if (pumpStream(*p))
            return;
    }
    park(std::move(p));
}

void Ed3kSiteServer::servePart(std::unique_ptr<Pending> p, const QByteArray& manifest, const ffi::SitePartPath& where)
{
    const auto owner = std::span(reinterpret_cast<const std::uint8_t*>(manifest.constData()), std::size_t(manifest.size()));
    std::vector<Ed3kNames::SitePart> parts = m_names.siteParts(p->key, p->id);
    if (m_authorHidden)
        std::erase_if(parts, [&](const Ed3kNames::SitePart& x) { return m_authorHidden(x.author); });
    switch (where.kind) {
    case ED3K_SITE_PART_LISTING: {
        std::vector<ffi::SiteListedPart> listed;
        listed.reserve(parts.size());
        std::vector<std::string> names;
        names.reserve(parts.size());
        for (const auto& x : parts) {
            names.push_back(x.name.toStdString());
            listed.push_back({x.author, x.issuer, names.back(), x.seq,
                              std::span(reinterpret_cast<const std::uint8_t*>(x.file.constData()), std::size_t(x.file.size()))});
        }
        const auto l = ffi::siteListing(owner, m_names.sitePartsChecked(p->key, p->id), listed);
        if (!l) {
            answer(p->responder, 502, {}, kPlain, p->head);
            return;
        }
        answer(p->responder, 200, QByteArray::fromStdString(l->json), QByteArray::fromStdString(l->headers), p->head);
        return;
    }
    case ED3K_SITE_PART_FILE: {
        const auto it = std::ranges::find_if(parts, [&](const auto& x) { return ffi::nodeIdOfKey(x.author) == where.author; });
        if (it == parts.end()) {
            answer(p->responder, 404, {}, kPlain, p->head);
            return;
        }
        const auto page = ffi::sitePartPage(std::span(reinterpret_cast<const std::uint8_t*>(it->file.constData()), std::size_t(it->file.size())),
                                            where.inner);
        if (!page) {
            answer(p->responder, 502, {}, kPlain, p->head);
            return;
        }
        serveMember(std::move(p), manifest, *page, ED3K_SITE_PART_FETCH_MAX);
        return;
    }
    case ED3K_SITE_PART_DIR:
        answer(p->responder, 404, {}, kPlain, p->head);   // a GET there: nothing; a POST goes there
        return;
    default:
        answer(p->responder, where.status ? where.status : 404, {}, kPlain, p->head);
        return;
    }
}

void Ed3kSiteServer::servePost(const QHttpServerRequest& req, QHttpServerResponder& resp, const ffi::Key32& key, const QByteArray& id)
{
    const QByteArray manifest = m_names.siteManifest(key, id);
    const auto owner = std::span(reinterpret_cast<const std::uint8_t*>(manifest.constData()), std::size_t(manifest.size()));
    const QByteArray path = req.url().path(QUrl::FullyEncoded).toLatin1();
    // the path first: a set not held, without open parts, or another path: 405 (§6.6)
    const auto where = manifest.isEmpty() ? ffi::Result<ffi::SitePartPath>(std::unexpected(ffi::Error::NotFound))
                                          : ffi::sitePartPath(owner, viewOf(path));
    if (!where || where->kind != ED3K_SITE_PART_DIR) {
        answer(resp, 405, {}, kPlain);
        return;
    }
    m_names.siteShown(key, id);
    const qint64 now = nowMs();
    std::erase_if(m_posts, [&](const Post& x) { return now - x.at > kPostKeepMs; });
    if (std::ranges::any_of(m_posts, [&](const Post& x) { return x.key == key && x.setId == id; })) {
        answer(resp, 429, "A post to this site waits for an answer in eMuleQt.\n", kPlain);
        return;
    }
    const QByteArray body = req.body();
    const auto read = ffi::sitePostRead(viewOf(req.value("content-type")), std::as_bytes(std::span(body.constData(), std::size_t(body.size()))));
    if (!read) {
        answer(resp, read.error() == ffi::Error::TooLarge ? 413 : 400, {}, kPlain);
        return;
    }
    if (read->files.empty()) {
        answer(resp, 400, "nothing posted\n", kPlain);
        return;
    }
    if (!m_postAuthor) {
        answer(resp, 503, {}, kPlain);
        return;
    }
    const Ed3kOwnSets::PostAuthor a = m_postAuthor(key, id);
    if (!a.canPost) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: a post to a website refused (%1)").arg(a.why); });
        answer(resp, 403, "This post cannot be published here: " + a.why.toUtf8() + "\n", kPlain);
        return;
    }
    // the posted files over the version held (a posted path replaces the file there)
    std::map<QString, std::uint64_t> files = a.files;
    Post post;
    for (const auto& [name, data] : read->files) {
        const QString filePath = QString::fromStdString(name);
        files[filePath] = std::uint64_t(data.size());
        post.files.emplace_back(filePath, QByteArray(reinterpret_cast<const char*>(data.data()), qsizetype(data.size())));
    }
    std::uint64_t total = 0;
    for (const auto& [filePath, size] : files)
        total += size;
    // a new author has no change of its own: any key not named stands for it
    const ffi::Key32 author = a.key.value_or(ffi::Key32{});
    const auto limits = ffi::sitePartLimits(owner, author, a.issuer, a.nextSeq);
    if (!limits) {
        answer(resp, 403,
               limits.error() == ffi::Error::Denied && !a.issuer ? "This site takes posts of certified authors only.\n"
                                                                  : "Your posts are not shown on this site.\n",
               kPlain);
        return;
    }
    if (total > limits->first || files.size() > limits->second) {
        answer(resp, 413, {}, kPlain);
        return;
    }
    post.id = m_nextPost++;
    post.key = key;
    post.setId = id;
    if (const auto m = Ed3kSetManifest::parse(manifest))
        post.title = m->title;
    post.authorKey = a.keyText;
    post.certName = a.certName;
    post.at = now;
    // _next: a path of this site only (§6.6); else 202
    const QByteArray next = QByteArray::fromStdString(read->next);
    const bool nextOk = next.startsWith('/') && !next.startsWith("//") && !next.contains('\r') && !next.contains('\n') && !next.contains('\\');
    const QString base = originUrl(key, id);
    m_posts.push_back(std::move(post));
    logEd3k(QStringLiteral("ed3k: a website posted %1 file(s): waiting for the user's yes").arg(read->files.size()));
    emit postWaiting(m_posts.back().id);
    if (nextOk && !base.isEmpty()) {
        const QByteArray location = base.toLatin1().chopped(1) + next;
        answer(resp, 303, {}, kPlain + "Location: " + location + "\r\n");
        return;
    }
    answer(resp, 202, {}, kPlain);
}

void Ed3kSiteServer::onSiteChanged(const QByteArray& key, const QByteArray& id)
{
    const auto k = Ed3kNames::keyFrom(key);
    if (!k)
        return;
    const QByteArray manifest = m_names.siteManifest(*k, id);
    if (manifest.isEmpty())
        return;
    m_fetching.erase(fetchKey(*k, id));
    for (auto& p : take([&](const Pending& x) { return !x.resolve && x.manifest.isEmpty() && x.key == *k && x.id == id; })) {
        p->headWait = false;   // a newer manifest after a head check (§6.1)
        servePage(std::move(p), manifest);
    }
}

void Ed3kSiteServer::onHeadChecked(const QByteArray& key, const QByteArray& id, bool newer)
{
    if (newer)
        return;   // its manifest comes: onSiteChanged serves them
    const auto k = Ed3kNames::keyFrom(key);
    if (!k)
        return;
    const QByteArray manifest = m_names.siteManifest(*k, id);
    for (auto& p : take([&](const Pending& x) { return x.headWait && x.key == *k && x.id == id; })) {
        p->headWait = false;
        if (manifest.isEmpty())
            answer(p->responder, 503, {}, kPlain, p->head);
        else
            servePage(std::move(p), manifest);
    }
}

void Ed3kSiteServer::onMemberReady(const QByteArray& root)
{
    pumpStreams(root);   // the rest of a stream from the member held now
    // for (auto& p : take([&](const Pending& x) { return x.member && Ed3kNames::toBytes(x.member->bytes) == root; })) {
    for (auto& p : take([&](const Pending& x) { return !x.stream && x.member && Ed3kNames::toBytes(x.member->bytes) == root; })) {
        const QByteArray manifest = p->manifest;
        p->member.reset();
        servePage(std::move(p), manifest);   // the member is held now
    }
}

void Ed3kSiteServer::onMemberBlock(const QByteArray& root)
{
    pumpStreams(root);
}

void Ed3kSiteServer::onMemberBad(const QByteArray& root)
{
    // a stream under way is cut: its client must not take what comes as the member (batch 13
    // #12); one not started yet waits on (the core asks again; 504 after 60 s)
    for (auto& p : take([&](const Pending& x) { return x.stream && x.started && x.member && Ed3kNames::toBytes(x.member->bytes) == root; })) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: a website member had a bad block: its stream is cut at %1 of %2 B").arg(p->sent).arg(p->size); });
        cut(std::move(p));
    }
}

void Ed3kSiteServer::onResolved(const Ed3kNames::Resolved& r)
{
    for (auto& p : take([&](const Pending& x) { return x.resolve == r.id; })) {
        // §4.4, §5.3: ask the user before the first open; the GUI opens it then
        if (r.confirm || r.how.how == ED3K_NAME_HOW_DNS_UNVERIFIED) {
            emit confirmNeeded(r);
            answer(p->responder, 403, "Confirm this name in eMuleQt first.\n", kPlain, p->head);
            continue;
        }
        const auto set = Ed3kNames::firstSet(r.links);
        if (!set) {
            answer(p->responder, 404, "this name leads to no website\n", kPlain, p->head);
            continue;
        }
        (void)m_names.open(r.id);
        (void)m_names.followSite(set->key, set->id);
        // a 302 and nothing else under a readable host (§6.2)
        const QString path = p->path == QLatin1String("/") ? set->path : p->path;
        const QByteArray location = originUrl(set->key, set->id, QUrl::fromPercentEncoding(path.toLatin1())).toLatin1();
        answer(p->responder, 302, {}, kPlain + "Location: " + location + "\r\n", p->head);
    }
}

void Ed3kSiteServer::onFailed(quint64 id, const QString& name, int why, const QList<QByteArray>& ties)
{
    Q_UNUSED(name) Q_UNUSED(why) Q_UNUSED(ties)
    for (auto& p : take([&](const Pending& x) { return x.resolve == id; }))
        answer(p->responder, 404, "no such name\n", kPlain, p->head);
}

void Ed3kSiteServer::onTick()
{
    // a range whose blocks came in meanwhile (§6.3: sent as blocks pass under the root)
    for (auto& p : take([&](const Pending& x) {
             return x.member && x.rangeLen > 0 && m_names.siteMemberRange(*x.member, x.rangeFirst, x.rangeLen).has_value();
         })) {
        const QByteArray manifest = p->manifest;
        p->member.reset();
        servePage(std::move(p), manifest);
    }
    // streams: what came meanwhile (the events of blocks come too, this misses none)
    for (auto it = m_pending.begin(); it != m_pending.end();)
        it = (*it)->stream && pumpStream(**it) ? m_pending.erase(it) : std::next(it);
    const qint64 now = nowMs();
    for (auto& p : take([&](const Pending& x) { return x.deadline <= now; })) {
        // a stream with no block for the whole wait is cut; no first byte: 504 (§6.3)
        if (p->started)
            cut(std::move(p));
        // a set's manifest: asked again (504 once the core or the local wait says so)
        else if (p->setWait && p->manifest.isEmpty())
            waitForSet(std::move(p));
        else
            answer(p->responder, 504, {}, kPlain, p->head);
    }
}

void Ed3kSiteServer::waitForSet(std::unique_ptr<Pending> p)
{
    std::optional<std::uint64_t> since;
    if (const auto it = m_fetching.find(fetchKey(p->key, p->id)); it != m_fetching.end() && m_names.siteFollowed(p->key, p->id))
        since = std::uint64_t(std::max<qint64>(0, it->second));
    const auto st = ffi::siteSetStatus(false, since, std::uint64_t(std::max<qint64>(0, nowS())));
    if (!st || st->status != 0) {
        answer(p->responder, st ? st->status : 503, {}, kPlain, p->head);
        return;
    }
    // up to waitS, and no longer than this server waits for anything (tests shorten it)
    const qint64 now = nowMs();
    const qint64 left = std::min<qint64>(qint64(st->waitS) * 1000, p->parkedAt + m_waitMs - now);
    if (left <= 0) {
        answer(p->responder, 504, {}, kPlain, p->head);
        return;
    }
    p->setWait = true;
    p->deadline = now + left;
    park(std::move(p));
}

bool Ed3kSiteServer::pumpStream(Pending& p)
{
    if (!p.member)
        return false;
    // verified blocks only, in file order (§6.3)
    while (p.sent < p.size) {
        const std::uint64_t len = std::min(kStreamBlock, p.size - p.sent);
        const auto bytes = m_names.siteMemberRange(*p.member, p.sent, len);
        if (!bytes)
            break;
        if (!p.started) {
            p.responder.writeBeginChunked(headersOf(p.headerLines), static_cast<QHttpServerResponder::StatusCode>(p.status));
            p.started = true;
        }
        p.responder.writeChunk(*bytes);
        p.sent += len;
        p.deadline = nowMs() + m_waitMs;   // from now on: the wait for the next block
    }
    if (!p.started || p.sent < p.size)
        return false;
    p.responder.writeEndChunked({});
    return true;
}

void Ed3kSiteServer::pumpStreams(const QByteArray& root)
{
    for (auto it = m_pending.begin(); it != m_pending.end();) {
        Pending& p = **it;
        const bool ours = p.stream && p.member && Ed3kNames::toBytes(p.member->bytes) == root;
        it = ours && pumpStream(p) ? m_pending.erase(it) : std::next(it);
    }
}

void Ed3kSiteServer::cut(std::unique_ptr<Pending> p)
{
    // no last chunk: the responder goes unfinished, QHttpServer closes the connection; the
    // client sees the body end early (tested: tst_Ed3kNames aBadBlockCutsTheStream)
    p.reset();
}

void Ed3kSiteServer::park(std::unique_ptr<Pending> p)
{
    m_pending.push_back(std::move(p));
}

std::vector<std::unique_ptr<Ed3kSiteServer::Pending>> Ed3kSiteServer::take(const std::function<bool(const Pending&)>& match)
{
    std::vector<std::unique_ptr<Pending>> out;
    for (auto it = m_pending.begin(); it != m_pending.end();) {
        if (match(**it)) {
            out.push_back(std::move(*it));
            it = m_pending.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

void Ed3kSiteServer::answer(QHttpServerResponder& r, int status, const QByteArray& body, const QByteArray& headerLines, bool head)
{
    // QHttpHeaders h; for (line : headerLines.split('\n')) h.append(name, value);   (moved to headersOf)
    const QHttpHeaders h = headersOf(headerLines);
    const auto code = static_cast<QHttpServerResponder::StatusCode>(status);
    // never a CORS header (§6.2); HEAD: the headers alone
    if (head || status == 304 || body.isEmpty())
        r.write(h, code);
    else
        r.write(body, h, code);
}

bool Ed3kSiteServer::serveFromDisk(Pending& p, const ffi::SitePage& page, const QByteArray& headerLines,
                                   const std::optional<std::pair<std::uint64_t, std::uint64_t>>& range)
{
    const QString path = Ed3kJoinBase::localCopyPath(m_session, page.root, page.size);
    if (path.isEmpty())
        return false;
    auto file = std::make_unique<QFile>(path);
    // gone or changed since it was hashed: fetched as if not here
    if (!file->open(QIODevice::ReadOnly) || std::uint64_t(file->size()) != page.size)
        return false;
    const std::uint64_t first = range ? range->first : 0;
    const std::uint64_t len = range ? range->second - range->first + 1 : page.size;
    QByteArray lines = headerLines;
    int status = page.status;
    if (range) {
        status = 206;
        lines += "Content-Range: bytes " + QByteArray::number(qulonglong(first)) + '-' + QByteArray::number(qulonglong(range->second)) + '/'
                 + QByteArray::number(qulonglong(page.size)) + "\r\n";
    }
    logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: website member of %1 B from disk").arg(page.size); });
    const auto code = static_cast<QHttpServerResponder::StatusCode>(status);
    if (p.head || len == 0) {
        p.responder.write(headersOf(lines + "Content-Length: " + QByteArray::number(qulonglong(len)) + "\r\n"), code);
        return true;
    }
    p.responder.write(new FileWindow(std::move(file), first, len), headersOf(lines), code);
    return true;
}

QHttpHeaders Ed3kSiteServer::headersOf(const QByteArray& headerLines)
{
    QHttpHeaders h;
    for (const QByteArray& line : headerLines.split('\n')) {
        const QByteArray l = line.trimmed();
        const qsizetype colon = l.indexOf(':');
        if (colon > 0)
            h.append(QByteArrayView(l.left(colon).trimmed()), QByteArrayView(l.mid(colon + 1).trimmed()));
    }
    return h;
}

} // namespace eMule::ed3k
