/// @file Ed3kHttpServe.cpp
/// @brief Verified ed3k bytes over local HTTP — what the site and media servers share.

#include "Ed3kHttpServe.h"

#include "Ed3kJoinBase.h"
#include "Ed3kNames.h"
#include "Ed3kSession.h"

#include "utils/Log.h"
#include "utils/PrefetchFileDevice.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QIODevice>
#include <QPointer>
#include <QThreadPool>

#include <algorithm>
#include <set>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace http {

const QByteArray kPlain = "Content-Type: text/plain; charset=utf-8\r\nX-Content-Type-Options: nosniff\r\nCache-Control: no-store\r\n";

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

QByteArray hostName(const QByteArray& host)
{
    QByteArray h = host.trimmed().toLower();
    if (h.startsWith('[')) {
        const qsizetype end = h.indexOf(']');
        return end > 0 ? h.mid(1, end - 1) : QByteArray();
    }
    // one colon: host:port; more: a bare IPv6 address (no port)
    if (h.count(':') == 1)
        h.truncate(h.indexOf(':'));
    return h;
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

QHttpHeaders headersOf(const QByteArray& headerLines)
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

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

void answer(QHttpServerResponder& r, int status, const QByteArray& body, const QByteArray& headerLines, bool head)
{
    const QHttpHeaders h = headersOf(headerLines);
    const auto code = static_cast<QHttpServerResponder::StatusCode>(status);
    if (head || status == 304 || body.isEmpty())
        r.write(h, code);
    else
        r.write(body, h, code);
}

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

} // namespace http

namespace {

using namespace http;

/// what a stream sends at once at most: one block (each verified under the root)
constexpr std::uint64_t kStreamBlock = 256 * 1024;

QByteArray contentRange(std::uint64_t first, std::uint64_t last, std::uint64_t size)
{
    return "Content-Range: bytes " + QByteArray::number(qulonglong(first)) + '-' + QByteArray::number(qulonglong(last)) + '/'
           + QByteArray::number(qulonglong(size)) + "\r\n";
}

} // namespace

Ed3kHttpServe::Ed3kHttpServe(Ed3kSession& session, Ed3kNames& names, QObject* parent)
    : QObject(parent)
    , m_session(session)
    , m_names(names)
{
    connect(&m_names, &Ed3kNames::siteMemberReady, this, &Ed3kHttpServe::onMemberReady);
    // told from inside the engine's poll: answered after it
    connect(&m_names, &Ed3kNames::siteMemberBlock, this, &Ed3kHttpServe::onMemberBlock, Qt::QueuedConnection);
    connect(&m_names, &Ed3kNames::siteMemberBad, this, &Ed3kHttpServe::onMemberBad, Qt::QueuedConnection);
    m_tick.setInterval(500);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kHttpServe::onTick);
}

Ed3kHttpServe::~Ed3kHttpServe() = default;

void Ed3kHttpServe::serveBytes(Pending& p, const QByteArray& body, const QByteArray& headerLines)
{
    const QByteArray headers = headerLines + p.extra;
    const QByteArray etag = etagOf(headerLines);
    if (!etag.isEmpty() && p.ifNoneMatch == etag) {
        answer(p.responder, 304, {}, headers, true);
        return;
    }
    const QByteArray lines = headers + "Accept-Ranges: bytes\r\n";
    const auto size = std::uint64_t(body.size());
    const bool rangeOk = !p.range.isEmpty() && (p.ifRange.isEmpty() || p.ifRange == etag);
    const RangeAsk ask = rangeOk ? parseRange(p.range, size) : RangeAsk{};
    if (ask.kind == RangeAsk::Unsatisfiable) {
        reply(p, 416, {}, kPlain + "Content-Range: bytes */" + QByteArray::number(qulonglong(size)) + "\r\n");
        return;
    }
    if (ask.kind == RangeAsk::One) {
        answer(p.responder, 206, body.mid(qsizetype(ask.first), qsizetype(ask.last - ask.first + 1)),
               lines + contentRange(ask.first, ask.last, size), p.head);
        return;
    }
    answer(p.responder, 200, body, lines, p.head);
}

void Ed3kHttpServe::serveMember(std::unique_ptr<Pending> p, const Member& m, std::uint64_t fetchMax)
{
    p->rangeFirst = 0;   // a wait before (a range, the first bytes) is over
    p->rangeLen = 0;
    const QByteArray headers = m.headers + p->extra;
    const QByteArray etag = etagOf(m.headers);
    if (m.status == 200 && !etag.isEmpty() && p->ifNoneMatch == etag) {
        answer(p->responder, 304, {}, headers, true);
        return;
    }
    const QByteArray member = headers + "Accept-Ranges: bytes\r\n";
    // If-Range (§13.1.5): the range only while the ETag is the same (no dates: no Last-Modified)
    const bool rangeOk = m.status == 200 && !p->range.isEmpty() && (p->ifRange.isEmpty() || p->ifRange == etag);
    const RangeAsk ask = rangeOk ? parseRange(p->range, m.size) : RangeAsk{};
    if (ask.kind == RangeAsk::Unsatisfiable) {
        reply(*p, 416, {}, kPlain + "Content-Range: bytes */" + QByteArray::number(qulonglong(m.size)) + "\r\n");
        return;
    }
    if (waitForKept(p, m.root))
        return;
    if (ask.kind == RangeAsk::One) {
        const std::uint64_t len = ask.last - ask.first + 1;
        if (const auto bytes = m_names.siteMemberRange(m.root, ask.first, len)) {
            answer(p->responder, 206, *bytes, member + contentRange(ask.first, ask.last, m.size), p->head);
            return;
        }
        p->rangeFirst = ask.first;
        p->rangeLen = len;
    } else if (const auto bytes = m_names.siteMember(m.root)) {
        answer(p->responder, m.status, *bytes, member, p->head);
        return;
    }
    // a whole copy here (shared, verified when hashed): read from disk, never fetched
    if (serveFromDisk(p, m, member, ask.kind == RangeAsk::One ? std::optional{std::pair{ask.first, ask.last}} : std::nullopt))
        return;
    if (m.size > fetchMax) {
        // was: reply(*p, 403, tooLargeText(), kPlain);
        tooLarge(*p, m.root, m.size);
        return;
    }
    // only verified bytes are sent: the member is fetched first (§6.3)
    if (!fetchMember(m.root, m.size)) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: HTTP member of %1 B not fetched").arg(m.size); });
        // was: reply(*p, 504, {}, kPlain);
        fetchRefused(*p, m.root, m.size);
        return;
    }
    // a range waits for its blocks, the whole member for all (onTick, onMemberReady; 504 after the wait)
    p->member = m.root;
    // a GET without Range: streamed in file order as the blocks verify, chunked
    if (ask.kind != RangeAsk::One && !p->head) {
        p->stream = true;
        p->status = m.status;
        p->headerLines = member;
        p->size = m.size;
        if (pumpStream(*p))
            return;
    }
    park(std::move(p));
}

void Ed3kHttpServe::expired(std::unique_ptr<Pending> p)
{
    reply(*p, 504, {}, kPlain);
}

bool Ed3kHttpServe::fetchMember(const ffi::Root& root, std::uint64_t size)
{
    return m_names.fetchSiteMember(root, size);
}

QByteArray Ed3kHttpServe::tooLargeText() const
{
    return "too large to fetch here\n";
}

void Ed3kHttpServe::tooLarge(Pending& p, const ffi::Root& root, std::uint64_t size)
{
    Q_UNUSED(root) Q_UNUSED(size)
    reply(p, 403, tooLargeText(), kPlain);
}

void Ed3kHttpServe::fetchRefused(Pending& p, const ffi::Root& root, std::uint64_t size)
{
    Q_UNUSED(root) Q_UNUSED(size)
    reply(p, 504, {}, kPlain);
}

QString Ed3kHttpServe::copyPath(const ffi::Root& root, std::uint64_t size) const
{
    return Ed3kJoinBase::localCopyPath(m_session, root, size);
}

bool Ed3kHttpServe::waitForKept(std::unique_ptr<Pending>& p, const ffi::Root& root)
{
    if (!m_names.preloadSiteMember(root))
        return false;
    p->member = root;   // onMemberReady → resume
    park(std::move(p));
    return true;
}

void Ed3kHttpServe::openOnDisk(std::unique_ptr<Pending> p, const QString& path, std::uint64_t size, std::uint64_t first, std::uint64_t want,
                               Opened then)
{
    const quint64 id = ++m_openId;
    m_opening.emplace(id, Opening{std::move(p), std::move(then)});
    m_session.readPool(path).start([self = QPointer<Ed3kHttpServe>(this), id, path, size, first, want] {
        auto file = std::make_shared<QFile>(path);
        QByteArray data;
        bool ok = file->open(QIODevice::ReadOnly) && std::uint64_t(file->size()) == size && file->seek(qint64(first));
        if (ok && want > 0) {
            data = file->read(qint64(want));
            ok = std::uint64_t(data.size()) == want;
        }
        file->moveToThread(nullptr);   // read by any pool thread next
        if (!ok)
            file.reset();
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, id, file = std::move(file), data = std::move(data)]() mutable {
                if (!self)
                    return;
                const auto it = self->m_opening.find(id);
                if (it == self->m_opening.end())
                    return;   // stopped meanwhile
                Opening o = std::move(it->second);
                self->m_opening.erase(it);
                o.then(std::move(o.p), std::move(file), std::move(data));
            },
            Qt::QueuedConnection);
    });
}

void Ed3kHttpServe::reply(Pending& p, int status, const QByteArray& body, const QByteArray& headerLines)
{
    answer(p.responder, status, body, headerLines + p.extra, p.head);
}

void Ed3kHttpServe::park(std::unique_ptr<Pending> p)
{
    m_pending.push_back(std::move(p));
}

std::vector<std::unique_ptr<Ed3kHttpServe::Pending>> Ed3kHttpServe::take(const std::function<bool(const Pending&)>& match)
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

void Ed3kHttpServe::cut(std::unique_ptr<Pending> p)
{
    // no last chunk: the responder goes unfinished, QHttpServer closes the connection; the
    // client sees the body end early (tested: tst_Ed3kNames aBadBlockCutsTheStream)
    p.reset();
}

void Ed3kHttpServe::dropAll(const QByteArray& why)
{
    m_tick.stop();
    for (auto& p : m_pending)
        if (!p->started)   // a stream under way is cut (destroyed below)
            reply(*p, 503, why, kPlain);
    m_pending.clear();
    for (auto& [id, o] : m_opening)
        reply(*o.p, 503, why, kPlain);
    m_opening.clear();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kHttpServe::onTick()
{
    // a range whose blocks came in meanwhile (§6.3: sent as blocks pass under the root)
    for (auto& p : take([&](const Pending& x) {
             return x.member && x.rangeLen > 0 && m_names.siteMemberRange(*x.member, x.rangeFirst, x.rangeLen).has_value();
         })) {
        p->member.reset();
        resume(std::move(p));
    }
    // streams: what came meanwhile (the events of blocks come too, this misses none)
    for (auto it = m_pending.begin(); it != m_pending.end();)
        it = (*it)->stream && pumpStream(**it) ? m_pending.erase(it) : std::next(it);
    const qint64 now = nowMs();
    std::set<ffi::Root> waitedFor;
    for (auto& p : take([&](const Pending& x) { return x.deadline <= now; })) {
        if (p->member)
            waitedFor.insert(*p->member);
        // a stream with no block for the whole wait is cut; no first byte: the subclass says
        if (p->started)
            cut(std::move(p));
        else
            expired(std::move(p));
    }
    // a member fetch into memory nobody waits for any more ends (RAM, M12)
    for (const ffi::Root& root : waitedFor)
        if (std::ranges::none_of(m_pending, [&](const auto& x) { return x->member == root; }))
            m_names.dropMemberFetch(root);
}

void Ed3kHttpServe::onMemberReady(const QByteArray& root)
{
    pumpStreams(root);   // the rest of a stream from the member held now
    for (auto& p : take([&](const Pending& x) { return !x.stream && x.member && Ed3kNames::toBytes(x.member->bytes) == root; })) {
        p->member.reset();
        resume(std::move(p));   // the member is held now
    }
}

void Ed3kHttpServe::onMemberBlock(const QByteArray& root)
{
    pumpStreams(root);
}

void Ed3kHttpServe::onMemberBad(const QByteArray& root)
{
    // a stream under way is cut: its client must not take what comes as the member (batch 13
    // #12); one not started yet waits on (the core asks again; 504 after the wait)
    for (auto& p : take([&](const Pending& x) { return x.stream && x.started && x.member && Ed3kNames::toBytes(x.member->bytes) == root; })) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: an HTTP member had a bad block: its stream is cut at %1 of %2 B").arg(p->sent).arg(p->size); });
        cut(std::move(p));
    }
}

bool Ed3kHttpServe::pumpStream(Pending& p)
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

void Ed3kHttpServe::pumpStreams(const QByteArray& root)
{
    for (auto it = m_pending.begin(); it != m_pending.end();) {
        Pending& p = **it;
        const bool ours = p.stream && p.member && Ed3kNames::toBytes(p.member->bytes) == root;
        it = ours && pumpStream(p) ? m_pending.erase(it) : std::next(it);
    }
}

bool Ed3kHttpServe::serveFromDisk(std::unique_ptr<Pending>& p, const Member& m, const QByteArray& headerLines,
                                  const std::optional<std::pair<std::uint64_t, std::uint64_t>>& range)
{
    if (p->noDisk)
        return false;
    const QString path = copyPath(m.root, m.size);
    if (path.isEmpty())
        return false;
    const std::uint64_t first = range ? range->first : 0;
    const std::uint64_t len = range ? range->second - range->first + 1 : m.size;
    QByteArray lines = headerLines;
    int status = m.status;
    if (range) {
        status = 206;
        lines += contentRange(first, range->second, m.size);
    }
    const std::uint64_t ahead = p->head ? 0 : std::min<std::uint64_t>(len, std::uint64_t(PrefetchFileDevice::kChunk));
    // was: QFile open, stat and every read here, on the main thread
    openOnDisk(std::move(p), path, m.size, first, ahead,
               [this, path, len, lines, status, size = m.size](std::unique_ptr<Pending> p, std::shared_ptr<QFile> file, QByteArray data) {
        if (!file) {
            // gone or changed since it was hashed: fetched as if not here
            p->noDisk = true;
            resume(std::move(p));
            return;
        }
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: HTTP member of %1 B from disk").arg(size); });
        const auto code = static_cast<QHttpServerResponder::StatusCode>(status);
        if (p->head || len == 0) {
            p->responder.write(headersOf(lines + "Content-Length: " + QByteArray::number(qulonglong(len)) + "\r\n"), code);
            return;
        }
        auto* device = new PrefetchFileDevice(std::move(file), qint64(len), std::move(data), m_session.readPool(path), this);
        device->open(QIODevice::ReadOnly);
        p->responder.write(device, headersOf(lines), code);
        // Qt unparents what it takes; a client gone before: not taken, it leaked with its file
        if (device->parent() == this)
            device->deleteLater();
    });
    return true;
}

} // namespace eMule::ed3k
