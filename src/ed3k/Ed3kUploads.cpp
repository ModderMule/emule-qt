/// @file Ed3kUploads.cpp
/// @brief The ed3k upload queue as the GUI shows it — implementation.

#include "Ed3kUploads.h"

#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"

#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QDateTime>

#include <algorithm>
#include <iterator>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

Ed3kUploads::Ed3kUploads(Ed3kSession& session, QObject* parent)
    : QObject(parent)
    , m_session(session)
{
    // observe only: the joins and the queue policy answer these events
    // was: ToDo: the anonymous node's uploads (hops.md §1; keyedEventPolled, no queueList of that
    // node in the FFI): eventPolled has the node key's only, so they are not shown yet
    // (done: keyedEventPolled for KeyKind::Anon, queueList(Anon) in listed())
    // was: connect(&m_session, &Ed3kSession::eventPolled, this, &Ed3kUploads::onEventPolled, Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::eventPolled, this,
            [this](const ffi::Event& ev, bool* handled) { onEventPolled(ev, ffi::KeyKind::Node, handled); },
            Qt::DirectConnection);
    connect(this, &Ed3kUploads::changed, this, [this] { m_peerAtClock.invalidate(); });
    connect(&m_session, &Ed3kSession::keyedEventPolled, this,
            [this](const ffi::Event& ev, ffi::KeyKind key, bool* handled) {
                if (key == ffi::KeyKind::Anon)
                    onEventPolled(ev, key, handled);
            },
            Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::statusChanged, this, &Ed3kUploads::onSessionStatus);
    // hiding stopped: the anonymous node's queue is gone
    connect(&m_session.hide(), &Ed3kHide::stopped, this, [this] {
        if (std::erase_if(m_rows, [](const auto& r) { return r.first.first == ffi::KeyKind::Anon; }) > 0)
            emit changed();
    });
}

Ed3kUploads::~Ed3kUploads() = default;

bool Ed3kUploads::hasNodeStarting(const std::array<std::uint8_t, 12>& prefix) const
{
    // map order: the first node not below the prefix is the only candidate
    ::ed3k::NodeId low{};
    std::copy(prefix.begin(), prefix.end(), low.bytes.begin());
    const auto it = m_rows.lower_bound({ffi::KeyKind::Node, low});
    return it != m_rows.end() && it->first.first == ffi::KeyKind::Node
        && std::equal(prefix.begin(), prefix.end(), it->first.second.bytes.begin());
}

bool Ed3kUploads::hasPlaceAtNodeStarting(const std::array<std::uint8_t, 12>& prefix) const
{
    return std::ranges::any_of(m_places, [&](const auto& p) {
        return p.second.second && std::equal(prefix.begin(), prefix.end(), p.second.first.bytes.begin());
    });
}

bool Ed3kUploads::hasPeerAt(const QHostAddress& address, const ffi::Root& root) const
{
    if (address.isNull())
        return false;
    // the upload purge asks once per eD2K waiter: one queueList per second
    if (!m_peerAtClock.isValid() || m_peerAtClock.hasExpired(1000)) {
        m_peerAt.clear();
        if (auto* eng = m_session.engine())
            if (auto list = eng->queueList(ffi::KeyKind::Node))
                for (const auto& q : *list)
                    if (q.endpoint)
                        m_peerAt.emplace_back(toQHostAddress(*q.endpoint), q.root);
        m_peerAtClock.start();
    }
    return std::ranges::any_of(m_peerAt, [&](const auto& e) {
        return e.second == root && e.first.isEqual(address, QHostAddress::TolerantConversion);
    });
}

std::pair<std::uint64_t, std::uint64_t> Ed3kUploads::peerBytes(ffi::KeyKind key, const ffi::NodeId& node) const
{
    const auto b = m_session.peerBytes(key, node);
    return {b.up, b.down};
}

std::uint64_t Ed3kUploads::peerFileDown(ffi::KeyKind key, const ffi::NodeId& node, const ffi::Root& root) const
{
    return m_session.peerFileDown(key, node, root);
}

std::uint64_t Ed3kUploads::downRate(ffi::KeyKind key, const ffi::NodeId& node) const
{
    return m_session.downRate(key, node);
}

std::vector<Ed3kUploads::Row> Ed3kUploads::uploading() const
{
    std::vector<Row> out;
    if (auto rows = listed()) {
        std::ranges::copy_if(*rows, std::back_inserter(out), [](const Row& r) { return r.holding; });
    } else {
        for (const auto& [node, row] : m_rows)
            if (row.holding)
                out.push_back(row);
    }
    std::ranges::sort(out, {}, &Row::since);
    // was: no speed, the Uploading list's column stayed empty for ed3k rows
    for (Row& r : out)
        r.rate = sampleUpRate(r);
    return out;
}

std::vector<Ed3kUploads::Row> Ed3kUploads::waiting() const
{
    std::vector<Row> out;
    if (auto rows = listed()) {
        // the engine's rank (its score: waiting time × the file's priority)
        std::ranges::copy_if(*rows, std::back_inserter(out), [](const Row& r) { return !r.holding; });
        std::ranges::stable_sort(out, [](const Row& a, const Row& b) {
            return a.place != b.place ? (a.place == 0 ? false : b.place == 0 || a.place < b.place) : a.since < b.since;
        });
        return out;
    }
    for (const auto& [node, row] : m_rows)
        if (!row.holding)
            out.push_back(row);
    std::ranges::sort(out, {}, &Row::since);
    int place = 0;
    for (Row& r : out)
        r.place = ++place;
    return out;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

std::optional<std::vector<Ed3kUploads::Row>> Ed3kUploads::listed() const
{
    auto* eng = m_session.engine();
    if (!eng)
        return std::nullopt;
    std::vector<Row> out;
    if (!appendListed(ffi::KeyKind::Node, out))
        return std::nullopt;
    // hops.md §1: the anonymous node's queue while it runs
    if (m_session.hide().hiding())
        appendListed(ffi::KeyKind::Anon, out);
    return out;
}

bool Ed3kUploads::appendListed(ffi::KeyKind key, std::vector<Row>& out) const
{
    auto* eng = m_session.engine();
    if (!eng)
        return false;
    auto list = eng->queueList(key);
    if (!list)
        return false;
    const qint64 nowWall = nowMs();
    const std::uint64_t nowMono = m_session.now().monoUs;
    out.reserve(out.size() + list->size());
    for (const auto& q : *list) {
        Row row;
        if (const auto it = m_rows.find({key, q.node}); it != m_rows.end() && it->second.root == q.root)
            row = it->second;   // name, LAN, due
        row.node = q.node;
        row.key = key;
        if (row.root != q.root || (row.fileName.isEmpty() && (m_names || m_proxies))) {
            row.root = q.root;
            nameRow(row);
        }
        row.holding = q.slot;
        row.bytes = q.bytes;
        row.nextOffset = q.nextOffset;
        row.sent = q.sent;
        row.connected = q.connected;
        row.noCredits = q.shortOfCredits;
        row.place = q.slot ? 0 : int(std::min<std::uint32_t>(q.rank, INT32_MAX));
        // its Hello (§5.5); empty before one
        if (!q.agent.empty())
            row.agent = QString::fromStdString(q.agent);
        if (!q.nick.empty())
            row.nick = QString::fromStdString(q.nick);
        row.caps = q.caps;
        // monotonic µs → ms since the epoch
        const std::uint64_t ago = nowMono > q.waitingSinceUs ? (nowMono - q.waitingSinceUs) / 1000 : 0;
        row.since = nowWall - qint64(std::min<std::uint64_t>(ago, std::uint64_t(nowWall)));
        // an anonymous downloader has no address to show (hops.md §1)
        if (q.endpoint && key == ffi::KeyKind::Node) {
            row.address = toQHostAddress(*q.endpoint).toString();
            row.port = q.endpoint->port;
        } else {
            row.address.clear();
            row.port = 0;
        }
        out.push_back(std::move(row));
    }
    return true;
}

void Ed3kUploads::onEventPolled(const ffi::Event& ev, ffi::KeyKind key, bool* handled)
{
    Q_UNUSED(handled)   // never set: others answer these
    namespace e = ffi::event;
    if (key == ffi::KeyKind::Node)
        notePlace(ev);
    if (const auto* r = std::get_if<e::FileRequested>(&ev)) {
        auto [it, added] = m_rows.try_emplace({key, r->node});
        Row& row = it->second;
        if (added) {
            row.node = r->node;
            row.key = key;
            row.since = nowMs();
        }
        if (added || row.root != r->root) {
            row.root = r->root;
            row.have.clear();
            row.haveKnown = false;
            nameRow(row);
        }
        row.lan = r->lan;
        // absent: unchanged; a new stream's first without it: not told
        if (r->have) {
            row.have = QByteArray(reinterpret_cast<const char*>(r->have->data()), qsizetype(r->have->size()));
            row.haveKnown = true;
        } else if (r->first) {
            row.have.clear();
            row.haveKnown = false;
        }
    } else if (const auto* o = std::get_if<e::SlotOfferResult>(&ev)) {
        const auto it = m_rows.find({key, o->node});
        if (it == m_rows.end() || !o->ok)
            return;   // a failed offer: still waiting
        if (!it->second.holding) {
            it->second.holding = true;
            it->second.since = nowMs();
            it->second.bytes = 0;
        }
    } else if (const auto* u = std::get_if<e::SlotUsed>(&ev)) {
        auto [it, added] = m_rows.try_emplace({key, u->node});
        Row& row = it->second;
        if (added) {
            row.node = u->node;   // a slot of a request not seen (a restart of this view)
            row.key = key;
        }
        if (!row.holding || added) {
            row.holding = true;
            row.since = nowMs();
        }
        const std::uint64_t more = u->bytes >= row.bytes ? u->bytes - row.bytes : u->bytes;   // less: a new turn
        const ffi::Root root = row.root;
        row.bytes = u->bytes;
        row.due = u->due;
        if (more > 0)
            emit sent(root, u->node, more);
    } else if (const auto* se = std::get_if<e::SlotEnded>(&ev)) {
        m_session.addPeerBytes(key, se->node, se->bytes, 0);
        const auto it = m_rows.find({key, se->node});
        if (it == m_rows.end())
            return;
        const ffi::Root root = it->second.root;
        const std::uint64_t told = it->second.bytes;
        m_rows.erase(it);
        if (se->bytes > told)
            emit sent(root, se->node, se->bytes - told);
        emit turnEnded(root, se->bytes);
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: upload slot of %1 ended (why %2, %3 B)")
                         .arg(QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(se->node.bytes.data()), 4).toHex()),
                              argStr(int(se->why)),
                              argStr(se->bytes)); });
    } else if (const auto* q = std::get_if<e::QueueEntryEnded>(&ev)) {
        const auto it = m_rows.find({key, q->node});
        if (it == m_rows.end() || it->second.holding)
            return;   // a holder's end comes as SlotEnded
        m_rows.erase(it);
    } else {
        return;
    }
    emit changed();
}

void Ed3kUploads::onSessionStatus()
{
    if (m_session.isRunning())
        return;
    m_places.clear();
    if (m_rows.empty())
        return;
    m_rows.clear();
    emit changed();
}

void Ed3kUploads::notePlace(const ffi::Event& ev)
{
    namespace e = ffi::event;
    if (const auto* s = std::get_if<e::FileStatus>(&ev)) {
        // the first one: the uploader has the file, an entry or a slot came with it
        if (s->usable)
            m_places.insert_or_assign(s->stream, std::pair{s->node, true});
        else
            m_places.erase(s->stream);
    } else if (const auto* q = std::get_if<e::QueueRank>(&ev)) {
        if (const auto it = m_places.find(q->stream); it != m_places.end())
            it->second.second = q->rank != UINT32_MAX;
    } else if (const auto* c = std::get_if<e::StreamClosed>(&ev)) {
        m_places.erase(c->stream);
    }
}

qint64 Ed3kUploads::nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

std::uint64_t Ed3kUploads::sampleUpRate(const Row& row) const
{
    constexpr qint64 kWindowMs = 10000;
    constexpr qint64 kStepMs = 250;      // calls closer than this add no sample
    constexpr qint64 kForgetMs = 30000;  // holders not asked for this long are dropped
    if (!m_upClock.isValid())
        m_upClock.start();
    const qint64 now = m_upClock.elapsed();
    std::erase_if(m_upSamples, [now](const auto& kv) { return now - kv.second.asked > kForgetMs; });

    UpSamples& s = m_upSamples[{row.key, row.node}];
    s.asked = now;
    if (!s.at.empty() && row.bytes < s.at.back().second)
        s.at.clear();   // a new turn
    if (s.at.empty() || now - s.at.back().first >= kStepMs)
        s.at.emplace_back(now, row.bytes);
    while (s.at.size() > 2 && now - s.at.front().first > kWindowMs)
        s.at.pop_front();
    const qint64 span = s.at.back().first - s.at.front().first;
    if (span < 500)
        return 0;
    return (s.at.back().second - s.at.front().second) * 1000 / std::uint64_t(span);
}

void Ed3kUploads::nameRow(Row& row) const
{
    row.fileName.clear();
    row.fileSize = 0;
    if (m_names)
        if (const auto named = m_names(row.root)) {
            row.fileName = named->first;
            row.fileSize = named->second;
        }
    const auto proxied = m_proxies ? m_proxies(row.root) : std::nullopt;
    row.proxy = proxied.has_value();
    if (proxied && row.fileName.isEmpty()) {
        row.fileName = proxied->first;
        row.fileSize = proxied->second;
    }
}

} // namespace eMule::ed3k
