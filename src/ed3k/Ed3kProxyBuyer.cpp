#include "Ed3kProxyBuyer.h"

#include "Ed3kPlumbing.h"
#include "Ed3kProxyLinkFilter.h"
#include "Ed3kSession.h"
#include "Ed3kStore.h"
#include "utils/ArgStr.h"
#include "utils/Log.h"
#include "utils/OwnerOnly.h"

#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QUrl>

#include <algorithm>
#include <limits>
#include <ranges>
#include <utility>

namespace eMule::ed3k {

namespace ev = ::ed3k::event;

namespace {

constexpr std::uint64_t kPiece = Ed3kProxyPlan::kPiece;
constexpr std::uint64_t kBlock = Ed3kProxyPlan::kBlock;
constexpr int kTickMs = 5'000;
constexpr std::int64_t kSearchEveryS = 10 * 60;     ///< while too few proxies are known
constexpr std::int64_t kRetryS = 60;                ///< a stream lost
constexpr std::int64_t kLostS = 50;                 ///< the core's first try to come back (30 s) and its dial
constexpr std::int64_t kLostSearchS = 180;          ///< a proxy out of reach: it may be at another address
constexpr std::uint32_t kRecheckMin = 30 * 60;      ///< a shorter recheck is the core's: a lost connection
constexpr std::int64_t kBusyS = 30 * 60;            ///< REFUSED{BUSY} without a hint
constexpr std::int64_t kFetchFailedS = 10 * 60;     ///< REFUSED{FETCH_FAILED} without a hint (§5)
constexpr std::int64_t kLimitS = 3600;              ///< REFUSED{LIMIT}: the Check rate's hour
constexpr std::int64_t kRefusedS = 24 * 3600;       ///< the other refusals
constexpr std::int64_t kVerifyS = 90;               ///< an ALIAS proof takes this long at most
constexpr std::int64_t kVerifyEveryS = 30 * 60;     ///< §6.4 while it downloads
constexpr std::int64_t kKeepS = 7 * 24 * 3600;      ///< §8 keep: late receipts are taken that long
constexpr std::int64_t kLateEveryS = 3600;
constexpr std::int64_t kSampleWaitS = 30 * 60;      ///< a whole file waits that long for its samples
constexpr std::int64_t kOwnRetryS = 30 * 60;        ///< an own fetch failed
constexpr int kOwnFails = 3;                        ///< so often: other proxies only, for this file
constexpr std::int64_t kOwnProofS = 10 * 60;        ///< a root waits that long for the own fetch that decides on it
constexpr int kReadTries = 5;                       ///< of the state file at the start
constexpr std::size_t kOutstanding = 16;            ///< ranges of a stream (Protocol.md §12.2)
constexpr std::uint64_t kHoldsPct = 72;             ///< credit.md §5.4: of the balance, all holds
constexpr std::uint64_t kHoldMib = 20;              ///< credit.md §5.2: a hold per proxy, at least
constexpr std::uint64_t kHoldMibMax = 256;          ///< wanted: the uploader settles less often
constexpr std::int64_t kVouchS = 120;               ///< a whole, proven file waits that long for the piece that vouches for its link
constexpr std::int64_t kConflictS = 30 * 60;        ///< mirrors disagree: a third source is waited for that long
constexpr std::int64_t kChangedS = 120;             ///< a link replaced: the Checks of the others take that long
constexpr std::uint64_t kLateDay = 10ULL << 30;     ///< a late receipt: the pair limit per week (credit.md §6.3)
constexpr std::uint64_t kLateMax = 50ULL << 30;     ///< a receipt counts no more
constexpr std::int64_t kDayS = 86'400;
constexpr int kEvidenceMax = 8;

// ProxyState.State / Reason (proxy.md §4)
constexpr std::uint32_t kChecking = 1;
constexpr std::uint32_t kFetching = 2;
constexpr std::uint32_t kReady = 3;
constexpr std::uint32_t kPaused = 4;
constexpr std::uint32_t kRefused = 5;
constexpr std::uint32_t kChanged = 6;
constexpr std::uint32_t kReasonGone = 3;
constexpr std::uint32_t kReasonBusy = 7;
constexpr std::uint32_t kReasonLimit = 8;
constexpr std::uint32_t kReasonFetchFailed = 9;
constexpr std::uint32_t kReasonSize = 10;

QString endpointText(const std::optional<ffi::Address>& a)
{
    if (!a)
        return {};
    const QHostAddress ip = toQHostAddress(*a);
    const bool v6 = ip.protocol() == QAbstractSocket::IPv6Protocol;
    return v6 ? QStringLiteral("[%1]:%2").arg(ip.toString()).arg(a->port) : QStringLiteral("%1:%2").arg(ip.toString()).arg(a->port);
}

std::optional<ffi::Address> addressOf(const QString& text)
{
    QString ip = text.section(QLatin1Char(':'), 0, -2);
    ip.remove(QLatin1Char('[')).remove(QLatin1Char(']'));
    const QHostAddress a(ip);
    const ushort port = text.section(QLatin1Char(':'), -1).toUShort();
    if (a.isNull() || port == 0)
        return std::nullopt;
    const Q_IPV6ADDR x = a.toIPv6Address();   // IPv4 as ::ffff:a.b.c.d
    ffi::Address out;
    std::copy_n(x.c, 16, out.ip.begin());
    bool v4 = false;
    if (const quint32 m = a.toIPv4Address(&v4); v4)
        out = ffi::Address::v4(std::uint8_t(m >> 24), std::uint8_t(m >> 16), std::uint8_t(m >> 8), std::uint8_t(m), port);
    out.port = port;
    return out;
}

ffi::Source sourceOf(const Ed3kProxyPlan::Node& node, const QString& ep4, const QString& ep6)
{
    ffi::Source s{};
    s.id = ffi::NodeId{node};
    s.ep4 = addressOf(ep4);
    s.ep6 = addressOf(ep6);
    return s;
}

QString siteOfSource(const ffi::Source& s)
{
    return Ed3kProxyPlan::siteKey(endpointText(s.ep4 ? s.ep4 : s.ep6));
}

std::uint64_t mib(std::uint64_t bytes)
{
    return (bytes + (1ULL << 20) - 1) >> 20;
}

class SessionEngine final : public Ed3kProxyEngine {
public:
    explicit SessionEngine(Ed3kSession& s) : m_session(s) {}
    [[nodiscard]] bool running() const override { return m_session.engine() != nullptr; }
    std::optional<std::uint64_t> search(const std::string& host) override
    {
        auto* e = m_session.engine();
        const auto r = e ? e->proxySearch(m_session.now(), host) : std::unexpected(ffi::Error::State);
        return r ? std::optional(*r) : std::nullopt;
    }
    std::optional<std::uint64_t> request(const ffi::ProxyRequestInfo& q) override
    {
        auto* e = m_session.engine();
        const auto r = e ? e->proxyRequest(m_session.now(), q) : std::unexpected(ffi::Error::State);
        if (!r)
            logHosterDebug([&]() -> QString { return QStringLiteral("proxy download: request not sent (error %1)").arg(int(r.error())); });
        return r ? std::optional(*r) : std::nullopt;
    }
    bool ask(std::uint64_t stream, std::span<const ffi::Range> ranges) override
    {
        auto* e = m_session.engine();
        return e && e->blockRequest(m_session.now(), stream, ranges).has_value();
    }
    void close(std::uint64_t stream) override
    {
        if (auto* e = m_session.engine())
            (void)e->streamClose(m_session.now(), stream);
    }
    bool rooted(std::uint64_t stream, const ffi::Root& root, std::span<const ffi::Key32> cvs) override
    {
        auto* e = m_session.engine();
        return e && e->proxyRooted(m_session.now(), stream, root, cvs).has_value();
    }
    std::optional<std::uint64_t> rootHashes(const ffi::Source& s, const ffi::Root& root, std::uint64_t size) override
    {
        auto* e = m_session.engine();
        const auto r = e ? e->proxyRootHashes(m_session.now(), s, root, size) : std::unexpected(ffi::Error::State);
        return r ? std::optional(*r) : std::nullopt;
    }
    std::optional<std::uint64_t> lateReceipt(const ffi::Source& s, const ffi::Key32& linkId, std::uint64_t bytes) override
    {
        auto* e = m_session.engine();
        const auto r = e ? e->proxyLateReceipt(m_session.now(), s, linkId, bytes) : std::unexpected(ffi::Error::State);
        return r ? std::optional(*r) : std::nullopt;
    }
    void holdBytes(const ffi::Root& root, std::uint64_t bytes) override
    {
        if (auto* e = m_session.engine())
            (void)e->bidHoldBytes(m_session.now(), root, bytes);
    }
    std::optional<std::uint32_t> aliasStart(const ffi::Key32& linkId) override
    {
        auto* e = m_session.engine();
        if (!e || m_session.contactCount() == 0)
            return std::nullopt;
        const auto r = e->aliasSearchStart(m_session.now(), "url", std::span<const std::uint8_t>{linkId.data(), linkId.size()}, ED3K_REL_SAME);
        return r ? std::optional(*r) : std::nullopt;
    }
    std::optional<std::uint32_t> aliasStartHash(std::string_view scheme, std::span<const std::uint8_t> id) override
    {
        auto* e = m_session.engine();
        if (!e || m_session.contactCount() == 0)
            return std::nullopt;
        const auto r = e->aliasSearchStart(m_session.now(), scheme, id, ED3K_REL_SAME);
        return r ? std::optional(*r) : std::nullopt;
    }
    std::vector<Alias> aliasTake(std::uint32_t search) override
    {
        std::vector<Alias> out;
        auto* e = m_session.engine();
        if (!e)
            return out;
        for (int i = 0; i < 3; ++i) {
            const auto next = e->aliasSearchNext(search);
            if (!next || !*next)
                break;
            Alias a{(*next)->root, (*next)->size, {}, (*next)->sites};
            for (const ffi::Key32& k : (*next)->publishers)
                a.publishers.push_back(ffi::nodeIdOfKey(k));
            out.push_back(std::move(a));
        }
        (void)e->aliasSearchEnd(search);
        return out;
    }
    void aliasEnd(std::uint32_t search) override
    {
        if (auto* e = m_session.engine())
            (void)e->aliasSearchEnd(search);
    }
    std::optional<std::uint64_t> sources(const ffi::Root& root) override
    {
        auto* e = m_session.engine();
        const auto r = e ? e->searchSources(m_session.now(), root) : std::unexpected(ffi::Error::State);
        return r ? std::optional(*r) : std::nullopt;
    }

private:
    Ed3kSession& m_session;
};

} // namespace

std::unique_ptr<Ed3kProxyEngine> makeProxyEngine(Ed3kSession& session)
{
    return std::make_unique<SessionEngine>(session);
}

// ---------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------

Ed3kProxyBuyer::Ed3kProxyBuyer(std::unique_ptr<Ed3kProxyEngine> engine, QString stateFile, QObject* parent)
    : QObject(parent), m_engine(std::move(engine)), m_stateFile(std::move(stateFile))
{
    (void)load(kReadTries);
    m_timer.setInterval(kTickMs);
    connect(&m_timer, &QTimer::timeout, this, &Ed3kProxyBuyer::tick);
    if (!m_late.empty() || m_locked)
        m_timer.start();
}

Ed3kProxyBuyer::Ed3kProxyBuyer(Ed3kSession& session, const QString& configDir, QObject* parent)
    : Ed3kProxyBuyer(makeProxyEngine(session),
                     QDir(stateDir(configDir)).filePath(QStringLiteral("hoster/proxy-buy.json")), parent)
{
    connect(&session, &Ed3kSession::eventPolled, this,
            [this](const PolledEvent& event, bool*) { onEvent(event); }, Qt::DirectConnection);
}

Ed3kProxyBuyer::~Ed3kProxyBuyer()
{
    save();
}

void Ed3kProxyBuyer::setConfig(const Config& c)
{
    if (m_config == c)
        return;
    m_config = c;
    for (auto& [id, b] : m_buys) {
        // a lower price: the running bids are above it
        std::vector<std::uint64_t> over;
        for (const auto& [s, st] : m_streams)
            if (st.id == id)
                over.push_back(s);
        for (const std::uint64_t s : over)
            dropStream(s, true);
        if (b->phase == Phase::TooLarge)
            b->stopped = false;
        b->capUntil = 0;
    }
    tick();
}

bool Ed3kProxyBuyer::start(quint32 id, const QString& link, std::uint64_t size, const QJsonObject& saved,
                           const std::optional<ffi::Root>& claimed, const std::vector<ffi::NodeId>& publishers, bool proofOnly, std::uint32_t claimSites)
{
    stop(id);
    auto owned = std::make_unique<Buy>();
    Buy& b = *owned;
    b.id = id;
    b.proofOnly = proofOnly;
    const QString url = publicLink(link);
    const auto lid = url.isEmpty() ? std::nullopt : ffi::proxyLinkId(url.toStdString());
    m_buys[id] = std::move(owned);
    if (!lid) {
        b.stopped = true;
        setPhase(b, Phase::BadLink);
        return false;
    }
    b.plan = Ed3kProxyPlan::fromJson(saved);
    if (!b.plan.links().empty() && b.plan.links().front().id != lid->first)
        b.plan = {};   // of another link
    b.plan.addLink(lid->first);
    b.links.resize(b.plan.links().size());
    b.links[0].url = url;
    b.links[0].host = lid->second;
    for (std::size_t i = 0; i < b.links.size(); ++i)
        b.links[i].id = b.plan.links()[i].id;
    if (b.plan.size() == 0 && size > 0 && b.plan.proxies().empty())
        b.plan.setSize(size);
    b.plan.setElsewhere([this, id](std::uint32_t i) { return m_elsewhere && m_elsewhere(id, i); });
    const QJsonObject counted = saved.value(QStringLiteral("counted")).toObject();
    for (auto it = counted.begin(); it != counted.end(); ++it)
        if (const auto n = Ed3kProxyPlan::nodeFromHex(it.key()))
            b.counted[*n] = std::uint64_t(it.value().toInteger());
    // §8: the proxies of earlier days, at their last addresses
    for (const auto& [from, p] : b.plan.proxies()) {
        if (p.dropped || droppedForGood(from.node))
            continue;
        b.offers[from] = {from.node, p.floor, 0, 0, p.resumable, int(p.pieces.size()), from.link};
        b.sources[from] = sourceOf(from.node, p.ep4, p.ep6);
    }
    b.claimed = claimed;
    b.claimSites = claimSites;
    b.publishers = publishers;
    if (m_bidGuard)
        m_bidGuard(ffi::Root{b.links[0].id}, true);
    if (!m_timer.isActive())
        m_timer.start();
    if (b.claimed) {
        b.verifyUntil = now() + kVerifyS;
        proveClaim(b);
    } else {
        b.verifyAt = now() + kVerifyEveryS;
    }
    if (b.plan.whole())
        checkWhole(b);
    else
        update(b);
    return true;
}

void Ed3kProxyBuyer::stop(quint32 id)
{
    Buy* b = buy(id);
    if (!b)
        return;
    closeStreams(*b);
    cancelOwn(*b);
    if (b->alias)
        m_engine->aliasEnd(*b->alias);
    if (b->hashStream)
        m_engine->close(*b->hashStream);
    for (const Mirror& l : b->links) {
        if (l.alias)
            m_engine->aliasEnd(*l.alias);
        if (m_bidGuard && !l.url.isEmpty())
            m_bidGuard(ffi::Root{l.id}, false);
        if (l.holdMib > 0)
            m_engine->holdBytes(ffi::Root{l.id}, 0);
    }
    m_buys.erase(id);
    save();
}

void Ed3kProxyBuyer::stopAll()
{
    while (!m_buys.empty())
        stop(m_buys.begin()->first);
    m_streams.clear();
    for (Late& l : m_late)
        l.stream.reset();
    save();
}

QJsonObject Ed3kProxyBuyer::json(quint32 id) const
{
    const Buy* b = buy(id);
    if (!b)
        return {};
    QJsonObject o = b->plan.toJson();
    QJsonObject counted;
    for (const auto& [n, bytes] : b->counted)
        counted.insert(Ed3kProxyPlan::hex(n), qint64(bytes));
    if (!counted.isEmpty())
        o.insert(QStringLiteral("counted"), counted);
    return o;
}

Ed3kProxyBuyer::Info Ed3kProxyBuyer::info(quint32 id) const
{
    const Buy* b = buy(id);
    if (!b)
        return {};
    Info out;
    out.phase = b->phase;
    out.spentToday = spentToday();
    out.samplesOpen = int(b->plan.samples().size() + b->plan.ownPlanned().size());
    out.ownChecked = int(b->plan.owns().size());
    out.ownInconclusive = b->plan.ownInconclusive();
    out.disputes = int(b->plan.disputes().size());
    out.agreedChecksum = b->plan.agreedChecksum();
    out.kadOnly = b->plan.kadOnly().has_value();
    using LS = Ed3kProxyPlan::LinkState;
    for (std::uint32_t l = 1; l < b->links.size(); ++l) {
        const auto& pl = b->plan.links()[l];
        MirrorInfo m;
        m.host = QString::fromStdString(b->links[l].host);
        m.note = pl.why;
        for (const std::uint32_t i : piecesHere(id))
            m.pieces += b->plan.ownerFrom(i)->link == l ? 1 : 0;
        switch (b->plan.shown(l, b->plan.base().value_or(0))) {
        case Ed3kProxyPlan::Shown::No: break;
        case Ed3kProxyPlan::Shown::Kad: m.by = QStringLiteral("kad"); break;
        case Ed3kProxyPlan::Shown::Checksum: m.by = QStringLiteral("checksum"); break;
        case Ed3kProxyPlan::Shown::Root: m.by = QStringLiteral("root"); break;
        }
        m.state = pl.state == LS::Out      ? QStringLiteral("out")
                  : pl.state == LS::Left   ? QStringLiteral("left")
                  : !b->plan.usable(l)     ? QStringLiteral("no")
                  : b->plan.compared(l)    ? QStringLiteral("used")
                                           : QStringLiteral("waiting");
        if (!m.host.isEmpty())
            out.mirrors.push_back(m);
    }
    for (const auto& [node, p] : b->plan.proxies()) {
        ProxyInfo pi;
        pi.node = Ed3kProxyPlan::hex(node.node);
        if (node.link > 0 && node.link < b->links.size())
            pi.host = QString::fromStdString(b->links[node.link].host);
        pi.site = p.site;
        pi.floor = p.floor;
        pi.paid = p.paid;
        out.spent += p.paid;
        pi.pieces = int(p.pieces.size());
        pi.note = p.dropReason;
        pi.resumeAt = p.resumeAt;
        pi.sampled = b->plan.sampled(node);
        pi.ownSampled = b->plan.ownSampled(node);
        pi.state = p.dropped ? QStringLiteral("dropped")
                             : p.resumeAt > now() ? QStringLiteral("waiting") : QStringLiteral("idle");
        for (const auto& [s, st] : m_streams)
            if (st.id == id && st.node == node.node && st.link == node.link) {
                pi.price = st.slot ? st.price : 0;
                pi.state = st.slot ? QStringLiteral("turn") : st.lostAt > 0 ? QStringLiteral("waiting") : !st.ready ? QStringLiteral("checking")
                                   : st.ranked ? QStringLiteral("queued") : QStringLiteral("connected");
            }
        out.proxies.push_back(pi);
    }
    return out;
}

Ed3kProxyBuyer::Info Ed3kProxyBuyer::infoOf(const QJsonObject& saved)
{
    Info out;
    const Ed3kProxyPlan plan = Ed3kProxyPlan::fromJson(saved);
    out.disputes = int(plan.disputes().size());
    out.agreedChecksum = plan.agreedChecksum();
    out.kadOnly = plan.kadOnly().has_value();
    out.ownChecked = int(plan.owns().size());
    out.ownInconclusive = plan.ownInconclusive();
    for (const auto& [node, p] : plan.proxies()) {
        ProxyInfo pi;
        pi.node = Ed3kProxyPlan::hex(node.node);
        pi.site = p.site;
        pi.floor = p.floor;
        pi.paid = p.paid;
        out.spent += p.paid;
        pi.pieces = int(p.pieces.size());
        pi.state = p.dropped ? QStringLiteral("dropped") : QStringLiteral("idle");
        pi.note = p.dropReason;
        pi.resumeAt = p.resumeAt;
        pi.sampled = plan.sampled(node);
        pi.ownSampled = plan.ownSampled(node);
        out.proxies.push_back(pi);
    }
    return out;
}

void Ed3kProxyBuyer::focus(quint32 id, std::uint64_t offset)
{
    if (Buy* b = buy(id))
        b->focus = std::uint32_t(offset / kPiece);
}

bool Ed3kProxyBuyer::fetching(quint32 id, std::uint32_t piece) const
{
    const Buy* b = buy(id);
    return b && b->plan.inFlight(piece);
}

std::uint64_t Ed3kProxyBuyer::bytesHere(quint32 id) const
{
    const Buy* b = buy(id);
    return b ? b->plan.bytesHere() : 0;
}

std::vector<std::uint32_t> Ed3kProxyBuyer::piecesHere(quint32 id) const
{
    std::vector<std::uint32_t> out;
    if (const Buy* b = buy(id))
        for (std::uint32_t i = 0; i < b->plan.pieceCount(); ++i)
            if (b->plan.owner(i))
                out.push_back(i);
    return out;
}

std::uint64_t Ed3kProxyBuyer::heldFrom(quint32 id, std::uint64_t offset) const
{
    const Buy* b = buy(id);
    if (!b)
        return offset;
    std::uint64_t held = offset;
    for (auto i = std::uint32_t(offset / kPiece); i < b->plan.pieceCount() && b->plan.owner(i); ++i)
        held = std::min(b->plan.size(), std::uint64_t(i + 1) * kPiece);
    return std::max(held, offset);
}

QJsonObject Ed3kProxyBuyer::withoutPieces(const QJsonObject& saved)
{
    if (saved.isEmpty())
        return {};
    Ed3kProxyPlan plan = Ed3kProxyPlan::fromJson(saved);
    plan.reset();
    return plan.toJson();
}

std::optional<ffi::Root> Ed3kProxyBuyer::computedRoot(quint32 id) const
{
    const Buy* b = buy(id);
    const auto cvs = b ? b->plan.cvs() : std::nullopt;
    if (!cvs)
        return std::nullopt;
    const auto root = ffi::proxyRoot(b->plan.size(), std::span<const ffi::Key32>(*cvs));
    return root ? std::optional(*root) : std::nullopt;
}

void Ed3kProxyBuyer::verify(quint32 id)
{
    Buy* b = buy(id);
    if (!b || b->rootUntold)
        return;
    setPhase(*b, Phase::Verifying);
    b->verifyFinal = true;
    b->verifyUntil = now() + kVerifyS;
    if (b->alias || b->sourceLookup || b->hashStream)
        return;   // one runs: its end tells
    b->claimLink = 0;
    b->hashTried = false;
    b->alias = looksUp(*b) ? m_engine->aliasStart(b->links[0].id) : std::nullopt;
    if (!b->alias)
        proofFailed(*b);
}

void Ed3kProxyBuyer::independent(quint32 id)
{
    Buy* b = buy(id);
    if (!b)
        return;
    for (const auto& [n, p] : b->plan.proxies())
        if (!p.dropped && !p.pieces.empty())
            m_history[n.node].pieces += int(p.pieces.size());
    queueLate(*b);
    m_dirty = true;
    save();
}

bool Ed3kProxyBuyer::mismatch(quint32 id)
{
    Buy* b = buy(id);
    if (!b)
        return false;
    // §7.1: every link's pieces stand, so the links were not one file
    if (const auto o = b->plan.splitWhole(); !o.left.empty()) {
        logHosterWarning(QStringLiteral("proxy download: mirrors are not the same file, going on with one link"));
        b->wholeTold = false;
        setPhase(*b, Phase::Searching);
        apply(*b, o);
        if (Buy* still = buy(id))
            update(*still);
        return true;
    }
    std::vector<Node> from;
    for (const auto& [n, p] : b->plan.proxies())
        if (!p.dropped && !p.pieces.empty() && std::ranges::find(from, n.node) == from.end())
            from.push_back(n.node);
    // of several, nobody knows which one: none is condemned, none asked for this file again
    for (const Node& n : from) {
        if (from.size() == 1)
            blame(*b, n, QStringLiteral("the file does not match the hoster's checksum"));
        (void)b->plan.drop(n, QStringLiteral("the file does not match the hoster's checksum"));
    }
    logHosterWarning(QStringLiteral("proxy download: a file got through %1 proxy(s) does not match the hoster's checksum").arg(from.size()));
    return false;
}

void Ed3kProxyBuyer::setMirrors(quint32 id, const QStringList& urls)
{
    Buy* b = buy(id);
    if (!b || b->stopped || b->proofOnly)
        return;
    for (const QString& u : urls) {
        const QString url = publicLink(u);
        const auto lid = url.isEmpty() ? std::nullopt : ffi::proxyLinkId(url.toStdString());
        if (!lid)
            continue;
        const std::uint32_t l = b->plan.addLink(lid->first);
        if (l == 0)
            continue;
        if (b->links.size() <= l)
            b->links.resize(l + 1);
        Mirror& m = b->links[l];
        if (!m.url.isEmpty())
            continue;
        m.url = url;
        m.host = lid->second;
        m.id = lid->first;
        if (m_bidGuard)
            m_bidGuard(ffi::Root{m.id}, true);
    }
    if (!b->wholeTold)
        update(*b);
}

void Ed3kProxyBuyer::ownCheck(quint32 id, const QString& url, std::uint64_t size, const QString& type, const QString& value)
{
    Buy* b = buy(id);
    const auto l = b ? linkAt(*b, url) : std::nullopt;
    if (!l)
        return;
    // §6.3 CHANGED: the same size and checksum still, so the file was not replaced
    if (b->changedClaim == *l) {
        const auto& was = b->plan.links()[*l];
        if (type == was.checkType && value.compare(was.checkValue, Qt::CaseInsensitive) == 0 && (size == 0 || was.size == 0 || size == was.size)) {
            b->changedClaim.reset();
            logHosterWarning(QStringLiteral("proxy download: a proxy told that the file was replaced at its hoster, which still tells the same checksum"));
        } else {
            linkChanged(id, *l);
            return;
        }
    }
    const auto o = b->plan.setCheck(*l, size, type, value, now());
    if (!b->wholeTold)
        apply(*b, o);
    if (!(b = buy(id)))
        return;
    // §7.1 CHANGED: the others still tell the checksum both had
    if (b->changedLink && *l != *b->changedLink && b->plan.sameChecksum(*l, *b->changedLink)
        && b->plan.links()[*l].checkTo >= b->changedUntil - kChangedS) {
        b->changedLink.reset();
        emit progressed(id);
    }
    // hoster.md §4.1: no record of the link: one of its checksum
    if (*l == 0 && !b->hashTried && !b->root && !b->claimed && !b->hint && !b->alias && b->verifyUntil == 0 && !b->wholeTold
        && searchByHash(*b))
        b->verifyUntil = now() + kVerifyS;
    if (!b->wholeTold)
        update(*b);
}

QList<std::pair<QString, QString>> Ed3kProxyBuyer::checksums(quint32 id) const
{
    QList<std::pair<QString, QString>> out;
    const Buy* b = buy(id);
    if (!b)
        return out;
    for (std::uint32_t l = 0; l < b->links.size(); ++l) {
        const auto& pl = b->plan.links()[l];
        if (pl.state != Ed3kProxyPlan::LinkState::Out && Ed3kProxyPlan::strongHash(pl.checkType, pl.checkValue)
            && (l == 0 || std::ranges::any_of(piecesHere(id), [&](std::uint32_t i) { return b->plan.ownerFrom(i)->link == l; })))
            out.append({pl.checkType, pl.checkValue});
    }
    return out;
}

void Ed3kProxyBuyer::ownFetched(quint32 id, std::uint32_t piece, const Key& cv, std::uint32_t day, bool proves, bool fromLink, const QString& url)
{
    Buy* b = buy(id);
    if (!b || b->ownPiece != piece)
        return;
    b->ownPiece.reset();
    b->ownFails = 0;
    // a mirror of the download: it tells about that link
    const auto at = url.isEmpty() ? std::nullopt : linkAt(*b, url);
    // the root is proven, so this piece tells about the link only, never about a proxy
    if (std::exchange(b->vouching, false)) {
        if ((fromLink || at) && piece < b->cvs.size() && b->cvs[piece] == cv) {
            b->vouched.insert(at.value_or(0));
        } else {
            b->vouchOff = true;
            logHosterDebug([] { return QStringLiteral("proxy download: an own piece does not fit the proven root, the link is not published"); });
        }
        if (b->rootUntold)
            return tellRoot(*b);
        if (!b->wholeTold)
            update(*b);
        return;
    }
    const auto o = b->plan.own(piece, {cv, day, proves || at, fromLink || at, at.value_or(0), now()});
    if (const int n = b->plan.ownInconclusive(); n > 0)
        logHosterDebug([n]() -> QString {
            return QStringLiteral("proxy download: %1 piece(s) differ from a later own fetch, the hoster may have replaced the file").arg(n);
        });
    // held back by §6.4: the own piece says whether the record or the proxy is false
    if (const std::vector<Key> held = std::exchange(b->heldCvs, {}); !held.empty()) {
        if (!b->proofOnly)
            apply(*b, o);
        proven(*b, held);
        return;
    }
    if (!b->wholeTold)
        apply(*b, o);
    emit progressed(id);
    if (Buy* still = buy(id))
        judgeHint(*still);
    if (Buy* still = buy(id); still && !still->wholeTold)
        update(*still);
}

void Ed3kProxyBuyer::ownFailed(quint32 id)
{
    Buy* b = buy(id);
    if (!b || !b->ownPiece)
        return;
    b->ownPiece.reset();
    ++b->ownFails;
    b->ownRetryAt = now() + kOwnRetryS;
    b->vouching = false;
    if (b->rootUntold)
        return tellRoot(*b);
    b->plan.clearOwnPlanned();   // a proxy of another site instead
    if (const std::vector<Key> held = std::exchange(b->heldCvs, {}); !held.empty()) {
        proofFailed(*b);
        return;
    }
    if (!b->wholeTold)
        update(*b);
}

bool Ed3kProxyBuyer::ownVouched(quint32 id) const
{
    const Buy* b = buy(id);
    // was: any own piece that fits the root, also one fetched before it was proven
    return b && b->root && b->vouched.contains(0);
}

QStringList Ed3kProxyBuyer::ownVouchedMirrors(quint32 id) const
{
    QStringList out;
    if (const Buy* b = buy(id); b && b->root)
        for (const std::uint32_t l : b->vouched)
            if (l > 0 && l < b->links.size())
                out << b->links[l].url;
    return out;
}

void Ed3kProxyBuyer::lookHost(const QString& url)
{
    const auto lid = url.isEmpty() ? std::nullopt : ffi::proxyLinkId(url.toStdString());
    if (!lid || !m_engine->running())
        return;
    const std::string& host = lid->second;
    if (const auto it = m_hostFound.find(host); it != m_hostFound.end() && now() - it->second.at < kSearchEveryS)
        return;   // running or fresh
    std::erase_if(m_hostLookups, [&host](const auto& l) { return l.second == host; });   // never answered
    const auto lookup = m_engine->search(host);
    if (!lookup)
        return;
    m_hostLookups[*lookup] = host;
    m_hostFound[host] = {{}, now(), true};
}

std::optional<int> Ed3kProxyBuyer::hostProxies(const QString& url) const
{
    const auto lid = url.isEmpty() ? std::nullopt : ffi::proxyLinkId(url.toStdString());
    if (!lid)
        return std::nullopt;
    const auto it = m_hostFound.find(lid->second);
    if (it == m_hostFound.end() || it->second.running || now() - it->second.at >= kSearchEveryS)
        return std::nullopt;
    return int(std::ranges::count_if(it->second.offers, [this](const auto& o) { return !droppedForGood(o.node.bytes); }));
}

std::uint64_t Ed3kProxyBuyer::spentToday() const
{
    return m_day == QDateTime::fromSecsSinceEpoch(now()).date().toString(Qt::ISODate) ? m_spent : 0;
}

bool Ed3kProxyBuyer::droppedForGood(const Node& n) const
{
    const auto it = m_history.find(n);
    return it != m_history.end() && it->second.dropped;
}

void Ed3kProxyBuyer::onEvent(const ffi::Event& event)
{
    if (m_buys.empty() && m_late.empty() && m_hostLookups.empty())
        return;
    if (const auto* f = std::get_if<ev::ProxyFound>(&event)) {
        // lookHost(): kept for a download soon after, no download now
        if (const auto h = m_hostLookups.find(f->lookup); h != m_hostLookups.end()) {
            m_hostFound[h->second] = {f->proxies, now(), false};
            const QString host = QString::fromStdString(h->second);
            m_hostLookups.erase(h);
            const int n = int(std::ranges::count_if(f->proxies, [this](const auto& o) { return !droppedForGood(o.node.bytes); }));
            logHosterDebug([&]() -> QString { return QStringLiteral("%1: %2 proxy(s) in Kad").arg(host).arg(n); });
            emit hostProxiesFound(host, n);
            return;
        }
        for (auto& [id, b] : m_buys) {
            const auto at = std::ranges::find_if(b->links, [f](const Mirror& l) { return l.lookup == f->lookup; });
            if (at == b->links.end())
                continue;
            at->lookup.reset();
            const auto link = std::uint32_t(at - b->links.begin());
            m_hostFound[at->host] = {f->proxies, now(), false};
            takeOffers(*b, link, f->proxies);
            logHosterDebug([&, n = f->proxies.size()]() -> QString { return QStringLiteral("proxy download: %1 proxy(s) found").arg(n); });
            update(*b);
            return;
        }
    } else if (const auto* pst = std::get_if<ev::ProxyStatus>(&event)) {
        onStatus(pst->stream, *pst);
    } else if (const auto* cm = std::get_if<ev::ProxyCommit>(&event)) {
        const auto it = m_streams.find(cm->stream);
        Buy* b = it == m_streams.end() ? nullptr : buy(it->second.id);
        if (!b)
            return;
        Ed3kProxyPlan::Commit k;
        k.index = cm->commit.index;
        k.day = cm->commit.day;
        k.cv = cm->commit.cv;
        k.blocks = cm->commit.blocks;
        k.sig = QByteArray(reinterpret_cast<const char*>(cm->commit.sig.data()), qsizetype(cm->commit.sig.size()));
        const From from{it->second.node, it->second.link};
        const bool known = b->plan.compared(from.link);
        k.at = now();
        apply(*b, b->plan.commit(from, k));
        // its first piece fits the proven root: verified from here on (proxy.md §6.3: need both root and cvs)
        if (b->root && !b->cvs.empty() && !known && m_streams.contains(cm->stream) && b->plan.compared(from.link))
            (void)m_engine->rooted(cm->stream, *b->root, std::span<const ffi::Key32>(b->cvs));
        emit progressed(b->id);
    } else if (const auto* blk = std::get_if<ev::ProxyBlock>(&event)) {
        onBlock(blk->stream, *blk);
    } else if (const auto* bad = std::get_if<ev::ProxyBad>(&event)) {
        const auto it = m_streams.find(bad->stream);
        if (Buy* b = it == m_streams.end() ? nullptr : buy(it->second.id)) {
            const Node n = it->second.node;
            blame(*b, n, QStringLiteral("a block or commitment failed"));
            apply(*b, b->plan.drop(n, QStringLiteral("a block or commitment failed")));
            update(*b);
        }
    } else if (const auto* q = std::get_if<ev::QueueRank>(&event)) {
        const auto it = m_streams.find(q->stream);
        if (it == m_streams.end())
            return;
        Stream& st = it->second;
        st.rank = q->rank;
        st.ranked = q->rank != std::numeric_limits<std::uint32_t>::max();
        st.slot = q->rank == 0;
        if (!st.ranked && q->recheck > 0 && q->recheck < kRecheckMin) {
            st.ready = false;   // its state is told anew
            if (st.lostAt == 0)
                st.lostAt = now();
            if (Buy* b = buy(st.id))
                b->lost.insert({st.node, st.link});
        } else {
            st.lostAt = 0;
        }
        if (!st.slot) {
            // turn over: what was asked is void
            st.out.clear();
            st.queue.clear();
            st.left.clear();
            st.writes.clear();
            if (Buy* b = buy(st.id))
                b->plan.release({st.node, st.link});
        }
        if (Buy* b = buy(st.id)) {
            fill(q->stream);
            update(*b);
        }
    } else if (const auto* rv = std::get_if<ev::RangesVoid>(&event)) {
        const auto it = m_streams.find(rv->stream);
        if (it == m_streams.end())
            return;
        Stream& st = it->second;
        for (const auto off : rv->offsets)
            if (st.out.erase(off) > 0)
                st.left.erase(std::uint32_t(off / kPiece));
        // a piece it cannot fetch: free for the others, asked here again by the next fill
        st.queue.clear();
        st.left.clear();
        st.writes.clear();
        if (Buy* b = buy(st.id)) {
            b->plan.release({st.node, st.link});
            update(*b);
        }
    } else if (const auto* sc = std::get_if<ev::StreamClosed>(&event)) {
        for (auto& [id, b] : m_buys)
            if (b->hashStream == sc->stream) {
                b->hashStream.reset();
                nextHashSource(*b);
                return;
            }
        for (Late& l : m_late)
            if (l.stream == sc->stream)
                l.stream.reset();
        const auto it = m_streams.find(sc->stream);
        if (it == m_streams.end())
            return;
        const quint32 id = it->second.id;
        const From n{it->second.node, it->second.link};
        dropStream(sc->stream, false);
        if (Buy* b = buy(id)) {
            auto& p = b->plan.proxy(n);
            if (sc->why == ffi::Closed::Lost || sc->why == ffi::Closed::Unreachable) {
                b->lost.insert(n);
                if (n.link < b->links.size())
                    b->links[n.link].searchAt = std::min(b->links[n.link].searchAt, now() + kLostSearchS);
            }
            if (sc->why == ffi::Closed::Fault || sc->why == ffi::Closed::BadBlock || sc->why == ffi::Closed::Protocol)
                p.resumeAt = std::max(p.resumeAt, now() + kBusyS);
            else
                p.resumeAt = std::max(p.resumeAt, now() + kRetryS);
            update(*b);
        }
    } else if (const auto* o = std::get_if<ev::CreditOffer>(&event)) {
        if (const auto it = m_streams.find(o->stream); it != m_streams.end() && o->price)
            it->second.price = *o->price;
    } else if (const auto* cs = std::get_if<ev::CreditSigned>(&event)) {
        onSigned(*cs);
    } else if (const auto* af = std::get_if<ev::AliasFound>(&event)) {
        for (auto& [id, b] : m_buys) {
            // §7.1: the record of one of the links
            if (const auto at = std::ranges::find_if(b->links, [af](const Mirror& l) { return l.alias == af->search; }); at != b->links.end()) {
                at->alias.reset();
                const Ed3kProxyEngine::Alias* best = nullptr;
                const auto found = m_engine->aliasTake(af->search);
                for (const auto& c : found)
                    if ((b->plan.size() == 0 || c.size == b->plan.size()) && (!best || c.sites > best->sites))
                        best = &c;
                if (best)
                    b->plan.setKad(std::uint32_t(at - b->links.begin()), best->root.bytes, best->sites);
                if (best && !b->wholeTold)
                    update(*b);
                return;
            }
            if (b->alias != af->search)
                continue;
            b->alias.reset();
            std::set<Node> ours;
            for (const auto& [n, p] : b->plan.proxies())
                ours.insert(n.node);
            const auto want = computedRoot(id);
            for (const auto& c : m_engine->aliasTake(af->search)) {
                // §6.3: by a publisher that is no proxy of this download, of this size
                const bool other = std::ranges::any_of(c.publishers, [&ours](const ffi::NodeId& n) { return !ours.contains(n.bytes); });
                if (!other || (b->plan.size() > 0 && c.size != b->plan.size()) || (want && *want != c.root))
                    continue;
                b->claimed = c.root;
                b->publishers = c.publishers;
                // a record of the checksum isn't one of the link (§6.3): an own piece decides
                b->claimSites = b->hashTried ? 0 : c.sites;
                break;
            }
            if (b->claimed)
                proveClaim(*b);
            else if (!searchByHash(*b))
                proofFailed(*b);
            return;
        }
    } else if (const auto* kf = std::get_if<ev::KadFound>(&event)) {
        for (auto& [id, b] : m_buys) {
            if (b->sourceLookup != kf->lookup)
                continue;
            b->sourceLookup.reset();
            std::set<QString> sites;
            std::set<Node> ours;
            for (const auto& [n, p] : b->plan.proxies()) {
                ours.insert(n.node);
                sites.insert(p.site);
            }
            b->hashSources.clear();
            for (const ffi::Source& s : kf->sources) {
                const QString site = siteOfSource(s);
                if (!site.isEmpty() && !sites.contains(site) && !ours.contains(s.id.bytes))
                    b->hashSources.push_back(s);
            }
            nextHashSource(*b);
            return;
        }
    } else if (const auto* h = std::get_if<ev::ProxyRootHashes>(&event)) {
        for (auto& [id, b] : m_buys)
            if (b->hashStream == h->stream) {
                b->hashStream.reset();
                if (b->claimed && *b->claimed == h->root && (b->plan.size() == 0 || b->plan.size() == h->size)
                    && h->size <= Ed3kProxyPlan::kMaxSize) {
                    if (b->plan.size() == 0) {
                        b->plan.setSize(h->size);
                        emit sized(id, h->size, {});
                    }
                    proven(*b, h->pieceCvs);
                } else {
                    proofFailed(*b);
                }
                return;
            }
    } else if (const auto* lr = std::get_if<ev::ProxyLateReceipt>(&event)) {
        for (auto it = m_late.begin(); it != m_late.end(); ++it)
            if (it->stream == lr->stream) {
                it->stream.reset();
                if (lr->ok) {
                    m_late.erase(it);
                    m_dirty = true;
                    save();
                }
                return;
            }
    }
}

void Ed3kProxyBuyer::tick()
{
    if (!m_engine->running())
        return;
    std::vector<quint32> ids;
    for (const auto& [id, b] : m_buys)
        ids.push_back(id);
    const std::int64_t t = now();
    for (const quint32 id : ids) {
        Buy* b = buy(id);
        if (b && b->rootUntold && b->verifyUntil <= t) {
            cancelOwn(*b);
            tellRoot(*b);
        } else if (b && b->verifyUntil > 0 && b->verifyUntil <= t) {
            if (b->alias)
                m_engine->aliasEnd(*b->alias);
            if (b->hashStream)
                m_engine->close(*b->hashStream);
            b->alias.reset();
            b->hashStream.reset();
            b->sourceLookup.reset();
            proofFailed(*b);
        }
        // CHANGED: no Check came that tells otherwise
        if ((b = buy(id)) && b->changedClaim && b->changedClaimUntil <= t)
            linkChanged(id, *b->changedClaim);
        b = buy(id);
        // §6.4: a record may come while it downloads
        if (b && !b->root && !b->wholeTold && !b->stopped && b->verifyUntil == 0 && b->verifyAt > 0 && b->verifyAt <= t
            && !b->plan.proxies().empty()) {
            b->verifyAt = t + kVerifyEveryS;
            b->hashTried = false;
            b->alias = looksUp(*b) ? m_engine->aliasStart(b->links[0].id) : std::nullopt;
            if (b->alias)
                b->verifyUntil = t + kVerifyS;
        }
        if (b && !b->wholeTold)
            update(*b);
    }
    if (m_locked)
        (void)load(1);
    sendLate();
    if (m_dirty)
        save();
    if (m_buys.empty() && m_late.empty() && !m_locked)
        m_timer.stop();
}

QString Ed3kProxyBuyer::publicLink(const QString& link)
{
    QUrl u(link.trimmed());
    if (!u.isValid() || u.host().isEmpty()
        || (u.scheme() != QLatin1StringView("http") && u.scheme() != QLatin1StringView("https")))
        return {};
    // the fragment stays: hosters keep the file's key there (hoster.md §4)
    u.setUserInfo({});
    return u.toString(QUrl::FullyEncoded);
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kProxyBuyer::setPhase(Buy& b, Phase p, const QString& arg, std::int64_t until)
{
    if (b.phase == p && b.arg == arg && b.until == until)
        return;
    b.phase = p;
    b.arg = arg;
    b.until = until;
    emit phaseChanged(b.id, int(p), arg, until);
}

void Ed3kProxyBuyer::update(Buy& b)
{
    if (b.stopped || b.wholeTold || b.proofOnly)
        return;
    const Wallet w = m_wallet ? m_wallet() : Wallet{};
    const auto refuse = [this, &b](Phase p, const QString& arg) {
        closeStreams(b);
        setPhase(b, p, arg);
    };
    if (w.hiding)
        return refuse(Phase::Hiding, {});
    if (!w.configured)
        return refuse(Phase::NoCredits, QStringLiteral("off"));
    b.ledgerDown = w.ledgerDown && !unbroken(b);
    if (b.ledgerDown)
        return pauseForLedger(b);
    if (!w.balance)
        return refuse(Phase::NoCredits, QStringLiteral("unread"));
    if (w.overdrawn)
        return refuse(Phase::NoCredits, QStringLiteral("balance"));
    if (m_config.dayCap > 0 && b.capUntil > now() && spentToday() + m_config.maxPrice * 4 > m_config.dayCap) {
        if (inFlightCost(b) == 0)
            closeStreams(b);
        return setPhase(b, Phase::SpendCap, {}, b.capUntil);
    }
    tendMirrors(b);
    if (b.stopped || b.wholeTold)
        return;
    renewLost(b);
    setHold(b);
    connectProxies(b);
    if (b.stopped)
        return;
    std::vector<std::uint64_t> slots_;   // Qt's "slots" macro
    for (const auto& [s, st] : m_streams)
        if (st.id == b.id && st.slot)
            slots_.push_back(s);
    sample(b);
    if (b.stopped)
        return;
    for (const std::uint64_t s : slots_)
        fill(s);
    if (b.wholeTold || b.stopped)
        return;
    // §6.3: nothing to compare with. Another proxy or the root may still come
    const bool may = ownCan(b) && (b.ownPiece || !b.plan.ownPlanned().empty()
        || std::ranges::none_of(m_streams, [&b](const auto& s) { return s.second.id == b.id; })
        || std::ranges::any_of(m_streams, [&](const auto& s) {
               return s.second.id == b.id && (probe(b, {s.second.node, s.second.link}) || !s.second.left.empty());
           }));
    if (capped(b) && !may && !searching(b) && !b.claimed && b.verifyUntil == 0
        && std::ranges::none_of(m_streams, [&b](const auto& s) { return s.second.id == b.id && !s.second.ready; })) {
        closeStreams(b);
        b.stopped = true;
        return setPhase(b, Phase::TooLarge, QString::number(m_config.rootlessCap));
    }
    checkWhole(b);
    if (b.wholeTold)
        return;
    // the phase the streams show
    int turns = 0;
    std::uint32_t rank = 0;
    bool any = false;
    std::int64_t back = 0;   // when a lost one is tried again
    for (const auto& [s, st] : m_streams) {
        if (st.id != b.id)
            continue;
        if (st.lostAt > 0) {
            back = back == 0 ? st.lostAt + kLostS : std::min(back, st.lostAt + kLostS);
            continue;
        }
        any = any || !b.lost.contains({st.node, st.link});
        if (st.slot)
            ++turns;
        else if (st.ready && st.ranked)
            rank = rank == 0 ? st.rank : std::min(rank, st.rank);
    }
    if (!b.plan.disputes().empty() && b.plan.whole() && turns == 0)
        return setPhase(b, Phase::Disputed);
    if (m_config.dayCap > 0 && b.capUntil > now() && inFlightCost(b) == 0)
        return setPhase(b, Phase::SpendCap, {}, b.capUntil);
    if (turns > 0)
        return setPhase(b, Phase::Downloading, QString::number(turns));
    if (rank > 0)
        return setPhase(b, Phase::Queued, QString::number(rank));
    if (any)
        return setPhase(b, Phase::Checking);
    std::int64_t soonest = 0;
    std::uint64_t lowest = 0;
    bool over = false;
    bool away = true;   // what is waited for is out of reach
    for (const auto& [n, o] : b.offers) {
        const auto* p = b.plan.find(n);
        if ((p && p->dropped) || !b.plan.usable(n.link))
            continue;
        if (o.floor > m_config.maxPrice) {
            over = true;
            lowest = lowest == 0 ? o.floor : std::min(lowest, o.floor);
        } else if (p && p->resumeAt > now()) {
            soonest = soonest == 0 ? p->resumeAt : std::min(soonest, p->resumeAt);
            away = away && b.lost.contains(n);
        }
    }
    if (soonest > 0 && !away)
        return setPhase(b, Phase::Paused, {}, soonest);
    if (soonest > 0 || back > 0 || std::ranges::any_of(m_streams, [&b](const auto& s) { return s.second.id == b.id; })) {
        soonest = soonest == 0 ? back : back == 0 ? soonest : std::min(soonest, back);
        return setPhase(b, Phase::Unreachable, {}, soonest);
    }
    if (affordable() <= 0)
        return setPhase(b, Phase::NoCredits, QStringLiteral("balance"));
    if (searching(b))
        return setPhase(b, Phase::Searching);
    if (over)
        return setPhase(b, Phase::OverPrice, QString::number(lowest), b.links[0].searchAt);
    setPhase(b, Phase::NoProxies, {}, b.links[0].searchAt);
}

bool Ed3kProxyBuyer::searching(const Buy& b) const
{
    for (std::uint32_t l = 0; l < b.links.size(); ++l)
        if (b.links[l].lookup && (l == 0 || b.plan.usable(l)))
            return true;
    return false;
}

std::optional<std::uint32_t> Ed3kProxyBuyer::linkAt(const Buy& b, const QString& url) const
{
    const QString pub = publicLink(url);
    const auto lid = pub.isEmpty() ? std::nullopt : ffi::proxyLinkId(pub.toStdString());
    return lid ? b.plan.linkOf(lid->first) : std::nullopt;
}

std::function<std::uint32_t(std::uint32_t)> Ed3kProxyBuyer::random() const
{
    return [this](std::uint32_t n) { return n == 0 ? 0U : m_random ? m_random(n) : QRandomGenerator::global()->bounded(n); };
}

void Ed3kProxyBuyer::linkChanged(quint32 id, std::uint32_t link)
{
    Buy* b = buy(id);
    if (!b)
        return;
    const std::int64_t t = now();
    b->changedClaim.reset();
    // §7.1: one link of several: it leaves; its pieces stay under a root, or if another link's Check
    // still tells the checksum both had
    if (const bool others = b->plan.mixed() || b->plan.base().value_or(link) != link;
        others || (b->root && b->links.size() > 1)) {
        const bool paired = std::ranges::any_of(std::views::iota(0U, std::uint32_t(b->links.size())), [&](std::uint32_t l) {
            return l != link && b->plan.shown(l, link) == Ed3kProxyPlan::Shown::Checksum;
        });
        const bool ask = !b->root && paired && m_recheck;
        apply(*b, b->plan.leave(link, b->root || ask, QStringLiteral("replaced at its hoster")));
        if (ask && (b = buy(id))) {
            b->changedLink = link;
            b->changedUntil = t + kChangedS;
            m_recheck(id);
        }
        if ((b = buy(id)))
            update(*b);
        return;
    }
    // §8: the hoster replaced the file, earlier pieces are another one's; never bought again by itself
    closeStreams(*b);
    QList<quint32> lost;
    for (std::uint32_t i = 0; i < b->plan.pieceCount(); ++i)
        if (b->plan.owner(i))
            lost << i;
    b->plan.reset();
    b->stopped = true;
    emit piecesLost(b->id, lost);
    emit progressed(b->id);
    setPhase(*b, Phase::Changed);
}

void Ed3kProxyBuyer::tendMirrors(Buy& b)
{
    if (b.links.size() < 2)
        return;
    const std::int64_t t = now();
    // CHANGED: no Check of another link came in time
    if (b.changedLink && b.changedUntil <= t) {
        const std::uint32_t l = *std::exchange(b.changedLink, std::nullopt);
        apply(b, b.plan.leave(l, false, QStringLiteral("replaced at its hoster")));
    }
    // a mirror no checksum shows: the records of the links
    const std::uint32_t base = b.plan.base().value_or(0);
    bool wanted = false;
    for (std::uint32_t l = 0; l < b.links.size(); ++l)
        wanted = wanted || (l != base && !b.links[l].url.isEmpty() && b.plan.links()[l].state == Ed3kProxyPlan::LinkState::Active
                            && b.plan.shown(l, base) < Ed3kProxyPlan::Shown::Checksum);
    for (Mirror& l : b.links)
        if (wanted && !l.url.isEmpty() && !l.alias && l.aliasAt <= t) {
            l.aliasAt = t + kVerifyEveryS;
            l.alias = looksUp(b) ? m_engine->aliasStart(l.id) : std::nullopt;
        }
    // "sample first", whatever the sample setting says
    b.plan.planMirrors(random(), connected(b));
    // what links disagree on: a third source of one of them, else they are no mirrors
    const auto conflicts = b.plan.linkConflicts();
    if (conflicts.empty()) {
        b.conflictAt = 0;
        return;
    }
    if (b.conflictAt == 0)
        b.conflictAt = t;
    const auto with = connected(b);
    for (const std::uint32_t i : conflicts) {
        const bool own = ownCan(b) && (b.ownPiece || !b.plan.owns().contains(i));
        if (t < b.conflictAt + kConflictS && (own || b.plan.thirdSource(i, with)))
            continue;
        logHosterWarning(QStringLiteral("proxy download: links of %1 do not have the same file, going on with one")
                             .arg(QString::fromStdString(b.links[0].host)));
        apply(b, b.plan.splitAt(i));
        b.conflictAt = 0;
        return;
    }
}

void Ed3kProxyBuyer::pauseForLedger(Buy& b)
{
    if (inFlightCost(b) == 0)
        closeStreams(b);
    checkWhole(b);
    if (!b.wholeTold && !b.stopped)
        setPhase(b, Phase::LedgerDown);
}

bool Ed3kProxyBuyer::unbroken(const Buy& b) const
{
    return std::ranges::any_of(m_streams, [&b](const auto& s) {
        const auto* p = s.second.id == b.id && s.second.slot ? b.plan.find({s.second.node, s.second.link}) : nullptr;
        return p && !p->resumable;
    });
}

void Ed3kProxyBuyer::searchProxies(Buy& b)
{
    // Kad only (user ruling): a proxy must advertise its premium hosters there (PROXY record, §9);
    // connected peers with the PROXY bit are not asked
    for (std::uint32_t i = 0; i < b.links.size(); ++i) {
        Mirror& l = b.links[i];
        if (l.lookup || l.searchAt > now() || l.url.isEmpty() || !b.plan.usable(i))
            continue;
        l.searchAt = now() + kSearchEveryS;
        // the link's first search: a lookup of the links window or another download lately answers it
        // (a later one, e.g. a proxy out of reach, asks Kad anew)
        const bool first = std::ranges::none_of(b.offers, [i](const auto& o) { return o.first.link == i; });
        if (const auto f = m_hostFound.find(l.host); first && f != m_hostFound.end() && !f->second.running
            && !f->second.offers.empty() && now() - f->second.at < kSearchEveryS) {
            l.searchAt = f->second.at + kSearchEveryS;
            takeOffers(b, i, f->second.offers);
            logHosterDebug([&, n = f->second.offers.size()]() -> QString { return QStringLiteral("proxy download: %1 proxy(s) known from a lookup").arg(n); });
            // as a lookup's answer: on the next turn, not inside this update
            QTimer::singleShot(0, this, [this, id = b.id] {
                if (Buy* x = buy(id))
                    update(*x);
            });
            continue;
        }
        l.lookup = m_engine->search(l.host);
    }
}

void Ed3kProxyBuyer::takeOffers(Buy& b, std::uint32_t link, const std::vector<ffi::ProxyOfferInfo>& proxies)
{
    for (const auto& o : proxies) {
        const From n{o.node.bytes, link};
        if (droppedForGood(n.node) || b.plan.droppedNode(n.node))
            continue;
        const auto h = m_history.find(n.node);
        b.offers[n] = {n.node,        o.ad.floor, o.ad.maxSize, o.ad.quota, o.ad.resumable,
                       h == m_history.end() ? 0 : h->second.pieces, link};
        b.sources[n] = o.source;
    }
}

void Ed3kProxyBuyer::connectProxies(Buy& b)
{
    if (!m_engine->running())
        return;
    int open = 0;
    bool nonResumable = false;
    std::set<Node> busy;
    for (const auto& [s, st] : m_streams)
        if (st.id == b.id) {
            ++open;
            busy.insert(st.node);
            if (const auto* p = b.plan.find({st.node, st.link}))
                nonResumable = nonResumable || !p->resumable;
        }
    // a single not resumable proxy fetches the whole file alone (§8)
    if (nonResumable)
        return;
    // all pieces here: only disputes or samples keep it open
    std::vector<Ed3kProxyPlan::Offer> offers;
    for (const auto& [n, o] : b.offers) {
        const auto* p = b.plan.find(n);
        // one stream per node: a proxy of two links serves one at a time (§7.1)
        if (busy.contains(n.node) || droppedForGood(n.node) || b.plan.droppedNode(n.node) || !b.plan.usable(n.link)
            || n.link >= b.links.size() || b.links[n.link].url.isEmpty() || (p && (p->dropped || p->resumeAt > now())))
            continue;
        offers.push_back(o);
    }
    offers = Ed3kProxyPlan::rank(std::move(offers), m_config.maxPrice, b.plan.size());
    // links compared already, then those checksums show, then Kad's word
    const std::uint32_t base = b.plan.base().value_or(0);
    const auto tier = [&b, base](const Ed3kProxyPlan::Offer& o) {
        return o.link == base || b.plan.compared(o.link) ? 0 : b.plan.shown(o.link, base) == Ed3kProxyPlan::Shown::Kad ? 2 : 1;
    };
    std::ranges::stable_sort(offers, [&tier](const auto& x, const auto& y) { return tier(x) < tier(y); });
    for (const auto& o : offers) {
        if (busy.contains(o.node))
            continue;
        const From from{o.node, o.link};
        if (open >= m_config.maxProxies || affordable() <= 0)
            break;
        // beside others only resumable ones; not resumable: alone, with nothing of others here
        if (!o.resumable && (open > 0 || b.plan.bytesHere() > b.plan.bytesOf(from)))
            continue;
        ffi::ProxyRequestInfo r;
        r.source = b.sources[from];
        // proxy.md §4, §10.3: strip userinfo and normalize default http/https port
        {
            QUrl clean(b.links[o.link].url, QUrl::StrictMode);
            if (clean.isValid()) {
                clean.setUserInfo({});
                const QString sch = clean.scheme().toLower();
                if ((sch == QLatin1String("http") && clean.port() == 80)
                    || (sch == QLatin1String("https") && clean.port() == 443))
                    clean.setPort(-1);
                r.link = clean.toString(QUrl::FullyEncoded).toStdString();
            } else {
                r.link = b.links[o.link].url.toStdString();
            }
        }
        r.linkId = b.links[o.link].id;
        if (b.plan.size() > 0)
            r.size = b.plan.size();
        r.share = false;
        r.maxPrice = m_config.maxPrice;
        Ed3kProxyPlan::Proxy& p = b.plan.proxy(from);
        p.floor = o.floor;
        p.resumable = o.resumable;
        if (r.source.ep4)
            p.ep4 = endpointText(r.source.ep4);
        if (r.source.ep6)
            p.ep6 = endpointText(r.source.ep6);
        p.site = Ed3kProxyPlan::siteKey(p.ep4.isEmpty() ? p.ep6 : p.ep4);
        if (!p.pieces.empty())
            r.have = ffi::Have::pieces(b.plan.haveBits(from));
        for (const auto& [i, c] : p.commits)
            if (!c.blocks.empty()) {
                ffi::ProxyCommitInfo ci;
                ci.index = c.index;
                ci.day = c.day;
                ci.cv = c.cv;
                ci.blocks = c.blocks;
                const auto* raw = reinterpret_cast<const std::byte*>(c.sig.constData());
                ci.sig.assign(raw, raw + c.sig.size());
                r.commits.push_back(std::move(ci));
            }
        const auto s = m_engine->request(r);
        if (!s) {
            p.resumeAt = now() + kRetryS;
            continue;
        }
        Stream st;
        st.id = b.id;
        st.node = o.node;
        st.link = o.link;
        m_streams[*s] = std::move(st);
        busy.insert(o.node);
        ++open;
        logHoster(QStringLiteral("proxy download: asking a proxy for a file of %1 (at most %2 credits per MiB)")
                      .arg(QString::fromStdString(b.links[o.link].host), QString::number(double(m_config.maxPrice) / 1e6)));
        if (!o.resumable)
            break;
    }
    if (open < m_config.maxProxies)
        searchProxies(b);
}

void Ed3kProxyBuyer::fill(std::uint64_t stream)
{
    const auto it = m_streams.find(stream);
    Buy* b = it == m_streams.end() ? nullptr : buy(it->second.id);
    if (!b || b->stopped || !it->second.slot || !it->second.ready || b->plan.size() == 0)
        return;
    Stream& st = it->second;
    const From from{st.node, st.link};
    const bool one = capped(*b);
    if (one && !probe(*b, from))
        return;   // §6.3; update() tells
    const std::uint64_t size = b->plan.size();
    while (!b->ledgerDown && st.queue.empty() && st.out.size() <= kOutstanding / 2 && !(one && !st.left.empty())) {
        // the day's cap covers what is asked and not paid yet, and this piece
        const std::uint64_t price = st.price > 0 ? st.price : m_config.maxPrice;
        if (m_config.dayCap > 0 && spentToday() + pendingCost() + price * 4 > m_config.dayCap) {
            b->capUntil = nextDay();
            break;
        }
        const auto i = b->plan.next(from, b->focus);
        if (!i)
            break;
        st.left[*i] = b->plan.pieceLen(*i);
        if (b->plan.wantsBytes(from, *i))
            st.writes.insert(*i);
        const std::uint64_t start = std::uint64_t(*i) * kPiece;
        for (std::uint64_t off = start; off < start + b->plan.pieceLen(*i); off += kBlock)
            st.queue.push_back({off, std::uint32_t(std::min(kBlock, size - off))});
    }
    while (!st.queue.empty() && st.out.size() < kOutstanding) {
        std::vector<ffi::Range> ranges;
        const std::size_t n = std::min(st.queue.size(), kOutstanding - st.out.size());
        ranges.assign(st.queue.begin(), st.queue.begin() + std::ptrdiff_t(n));
        if (!m_engine->ask(stream, ranges))
            return;   // no slot any more: the next rank tells
        for (const auto& r : ranges)
            st.out.insert(r.offset);
        st.queue.erase(st.queue.begin(), st.queue.begin() + std::ptrdiff_t(n));
    }
}

void Ed3kProxyBuyer::closeStreams(Buy& b)
{
    std::vector<std::uint64_t> mine;
    for (const auto& [s, st] : m_streams)
        if (st.id == b.id)
            mine.push_back(s);
    for (const std::uint64_t s : mine)
        dropStream(s, true);
}

void Ed3kProxyBuyer::renewLost(Buy& b)
{
    std::vector<std::uint64_t> old;
    for (const auto& [s, st] : m_streams)
        if (st.id == b.id && st.lostAt > 0 && st.lostAt + kLostS <= now())
            old.push_back(s);
    for (const std::uint64_t s : old)
        dropStream(s, true);   // connectProxies() asks it again
}

void Ed3kProxyBuyer::dropStream(std::uint64_t stream, bool close)
{
    const auto it = m_streams.find(stream);
    if (it == m_streams.end())
        return;
    const quint32 id = it->second.id;
    const From n{it->second.node, it->second.link};
    m_streams.erase(it);
    if (Buy* b = buy(id))
        b->plan.release(n);
    if (close)
        m_engine->close(stream);
}

void Ed3kProxyBuyer::apply(Buy& b, const Ed3kProxyPlan::Outcome& o)
{
    for (const Node& n : o.dropped) {
        QString why;
        for (const auto& [from, p] : b.plan.proxies())
            if (from.node == n && !p.dropReason.isEmpty())
                why = p.dropReason;
        blame(b, n, why);
        std::vector<std::uint64_t> mine;
        for (const auto& [s, st] : m_streams)
            if (st.id == b.id && st.node == n)
                mine.push_back(s);
        for (const std::uint64_t s : mine)
            dropStream(s, true);
    }
    for (const std::uint32_t l : o.left) {
        std::vector<std::uint64_t> mine;
        for (const auto& [s, st] : m_streams)
            if (st.id == b.id && st.link == l)
                mine.push_back(s);
        for (const std::uint64_t s : mine)
            dropStream(s, true);
        if (l < b.links.size())
            logHoster(QStringLiteral("proxy download: link at %1 is used no more: %2")
                          .arg(QString::fromStdString(b.links[l].host), b.plan.links()[l].why));
        emit progressed(b.id);
    }
    if (!o.lost.empty()) {
        QList<quint32> lost;
        for (const std::uint32_t i : o.lost)
            lost << i;
        emit piecesLost(b.id, lost);
        emit progressed(b.id);
    }
}

void Ed3kProxyBuyer::blame(Buy& b, const Node& n, const QString& reason)
{
    History& h = m_history[n];
    if (h.dropped)
        return;
    h.dropped = true;
    h.reason = reason;
    // signed commitments stay: anyone fetching the range from the link can check them (§6.3)
    for (const auto& [from, p] : b.plan.proxies()) {
        if (from.node != n || from.link >= b.links.size() || b.plan.links()[from.link].state == Ed3kProxyPlan::LinkState::Out)
            continue;
        for (const auto& [i, c] : p.commits) {
            if (h.evidence.size() >= kEvidenceMax)
                break;
            const ffi::Key32& id = b.links[from.link].id;
            h.evidence.append(QJsonObject{{QStringLiteral("link"), QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(id.data()), 32).toHex())},
                                          {QStringLiteral("size"), qint64(b.plan.size())},
                                          {QStringLiteral("i"), qint64(i)},
                                          {QStringLiteral("day"), qint64(c.day)},
                                          {QStringLiteral("cv"), QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(c.cv.data()), 32).toHex())},
                                          {QStringLiteral("sig"), QString::fromLatin1(c.sig.toBase64())}});
        }
    }
    m_dirty = true;
    logHosterWarning(QStringLiteral("proxy download: proxy %1 dropped: %2").arg(Ed3kProxyPlan::hex(n).left(8), reason));
}

void Ed3kProxyBuyer::checkWhole(Buy& b)
{
    if (b.wholeTold || !b.plan.whole() || !b.plan.disputes().empty() || b.changedLink || b.changedClaim)
        return;
    // §7.1: paired by Kad, so the pieces are that root's, else records or bytes are false
    if (const auto kad = b.root ? std::nullopt : b.plan.kadOnly()) {
        if (const auto root = computedRoot(b.id); root && root->bytes != *kad) {
            logHosterWarning(QStringLiteral("proxy download: the file of %1 is not the one Kad names for its links")
                                 .arg(QString::fromStdString(b.links[0].host)));
            b.plan.setKadDead();
            const auto o = b.plan.splitWhole();
            apply(b, o);
            if (!o.left.empty())
                return;
        }
    }
    if (m_config.samples && !b.root && !b.proofOnly) {
        // a last chance for samples while other sites (or the own account) are there
        sample(b);
        if (b.wholeTold || !b.plan.whole())
            return;
        if (!b.plan.samples().empty() || !b.plan.ownPlanned().empty() || b.ownPiece) {
            if (b.sampleWait == 0)
                b.sampleWait = now() + kSampleWaitS;
            if (now() < b.sampleWait)
                return;
        }
    }
    b.wholeTold = true;
    closeStreams(b);
    cancelOwn(b);
    emit progressed(b.id);
    emit whole(b.id);
}

void Ed3kProxyBuyer::onStatus(std::uint64_t stream, const ev::ProxyStatus& s)
{
    const auto it = m_streams.find(stream);
    Buy* b = it == m_streams.end() ? nullptr : buy(it->second.id);
    if (!b)
        return;
    const From n{it->second.node, it->second.link};
    Ed3kProxyPlan::Proxy& p = b->plan.proxy(n);
    const std::int64_t t = now();
    it->second.lostAt = 0;
    b->lost.erase(n);
    if (!s.checksum.empty())
        p.checksum = QString::fromStdString(s.checksum);
    if (s.root)
        p.root = s.root->bytes;   // a hint, never independent (§6.3)
    switch (s.state) {
    case kChecking:
        break;
    case kFetching:
    case kReady: {
        p.resumable = s.resumable;
        if (auto o = b->offers.find(n); o != b->offers.end()) {
            o->second.resumable = s.resumable;
            o->second.quota = s.quota;
        }
        if (!s.size)
            break;
        if (*s.size > Ed3kProxyPlan::kMaxSize) {
            p.resumeAt = t + kRefusedS;
            dropStream(stream, true);
            break;
        }
        if (b->plan.size() == 0) {
            b->plan.setSize(*s.size);
            emit sized(b->id, *s.size, QString::fromStdString(s.name));
        } else if (b->plan.size() != *s.size && takeSize(*b, n, stream, *s.size)) {
            it->second.queue.clear();
            it->second.out.clear();
            it->second.left.clear();
            it->second.writes.clear();
            emit sized(b->id, *s.size, QString::fromStdString(s.name));
        } else if (b->plan.size() != *s.size) {
            // §7: another size is another file, never mixed
            logHosterDebug([] { return QStringLiteral("proxy download: a proxy has a file of another size"); });
            p.resumeAt = t + kRefusedS;
            dropStream(stream, true);
            break;
        }
        // a not resumable one beside others: one of them goes
        if (!s.resumable) {
            const bool others = std::ranges::any_of(m_streams, [&](const auto& o) { return o.second.id == b->id && o.first != stream; });
            if (others || b->plan.bytesHere() > b->plan.bytesOf(n)) {
                p.resumeAt = t + kBusyS;
                dropStream(stream, true);
                break;
            }
        }
        it->second.ready = true;
        // a link nothing compared yet may be another file: its first commitment tells
        if (b->root && !b->cvs.empty() && b->plan.compared(n.link))
            (void)m_engine->rooted(stream, *b->root, std::span<const ffi::Key32>(b->cvs));
        fill(stream);
        break;
    }
    case kPaused:
        p.resumeAt = std::max<std::int64_t>(std::int64_t(s.resumeAt), t + kRetryS);
        dropStream(stream, true);
        emit progressed(b->id);
        break;
    case kRefused: {
        p.resumeAt = t + kRefusedS;
        if (s.reason == kReasonBusy)
            p.resumeAt = s.resumeAt > std::uint64_t(t) ? std::int64_t(s.resumeAt) : t + kBusyS;
        else if (s.reason == kReasonFetchFailed)
            p.resumeAt = s.resumeAt > std::uint64_t(t) ? std::int64_t(s.resumeAt) : t + kFetchFailedS;
        else if (s.reason == kReasonLimit)
            p.resumeAt = t + kLimitS;
        else if (const bool known = s.reason == kReasonSize && s.size && *s.size == b->plan.size();
                 known || (s.reason == kReasonSize && s.size && takeSize(*b, n, stream, *s.size))) {
            // §4: the file has that size: asked anew with it (known: another proxy told it meanwhile)
            const quint32 id = b->id;
            p.resumeAt = 0;
            logHosterDebug([] { return QStringLiteral("proxy download: the file has another size, asked anew"); });
            dropStream(stream, true);
            if (!known)
                emit sized(id, *s.size, QString::fromStdString(s.name));
            if ((b = buy(id)))
                update(*b);
            return;
        }
        logHosterDebug([&]() -> QString { return QStringLiteral("proxy download: a proxy refused (reason %1)").arg(s.reason); });
        dropStream(stream, true);
        const bool last = std::ranges::none_of(m_streams, [b](const auto& o) { return o.second.id == b->id; });
        if (s.reason == kReasonGone && last && b->plan.bytesHere() == 0 && n.link == 0 && b->links.size() == 1) {
            b->stopped = true;
            setPhase(*b, Phase::Gone);
            return;
        }
        break;
    }
    case kChanged: {
        // §6.3: a claim; where the own Check told a checksum another Check decides first
        const quint32 id = b->id;
        const auto& told = b->plan.links()[n.link];
        const bool ask = !b->changedClaim && m_recheck && b->links.size() == 1 && told.checkTo > 0
            && Ed3kProxyPlan::strongHash(told.checkType, told.checkValue);
        if (!ask && b->changedClaim != n.link) {
            linkChanged(id, n.link);
            return;
        }
        // its store is gone, so not asked again soon
        p.resumeAt = t + kDayS;
        dropStream(stream, true);
        if (ask) {
            b->changedClaim = n.link;
            b->changedClaimUntil = t + kChangedS;
            m_recheck(id);
        }
        if (!(b = buy(id)) || b->stopped)
            return;
        break;
    }
    default:
        break;
    }
    update(*b);
}

bool Ed3kProxyBuyer::takeSize(Buy& b, const From& n, std::uint64_t stream, std::uint64_t size)
{
    const std::uint64_t own = b.plan.links().empty() ? 0 : b.plan.links().front().size;
    if (size == 0 || size > Ed3kProxyPlan::kMaxSize || n.link != 0 || b.root || b.proofOnly || b.plan.bytesHere() > 0 || (own > 0 && own != size)
        || b.sizesLeft.contains(size) || std::ranges::any_of(b.plan.proxies(), [](const auto& x) { return !x.second.pieces.empty(); })
        || std::ranges::any_of(m_streams, [&](const auto& o) { return o.second.id == b.id && o.first != stream && o.second.ready; }))
        return false;
    // proxies that tell two sizes don't send it round and round
    b.sizesLeft.insert(b.plan.size());
    b.plan.reset();
    b.plan.setSize(size);
    for (Mirror& l : b.links)
        l.aliasAt = 0;
    return true;
}

void Ed3kProxyBuyer::onBlock(std::uint64_t stream, const ev::ProxyBlock& p)
{
    const auto it = m_streams.find(stream);
    Buy* b = it == m_streams.end() ? nullptr : buy(it->second.id);
    if (!b)
        return;
    Stream& st = it->second;
    const std::uint32_t i = std::uint32_t(p.offset / kPiece);
    const auto left = st.left.find(i);
    if (st.out.erase(p.offset) == 0 || left == st.left.end())
        return;
    const From n{st.node, st.link};
    const quint32 id = b->id;
    const bool write = st.writes.contains(i);
    left->second -= std::min<std::uint64_t>(left->second, p.data.size());
    const bool done = left->second == 0;
    if (write) {
        emit blockReady(id, p.offset, QByteArray(reinterpret_cast<const char*>(p.data.data()), qsizetype(p.data.size())),
                        b->root.has_value());
        b = buy(id);
        if (!b || !m_streams.contains(stream))
            return;   // the host could not write
    }
    if (done) {
        st.left.erase(i);
        st.writes.erase(i);
        b->plan.got(n, i, write);
        if (b->root)
            b->counted[n.node] += b->plan.pieceLen(i);
        emit progressed(id);
        if (!(b = buy(id)))
            return;
        fill(stream);
        update(*b);
        return;
    }
    fill(stream);
}

void Ed3kProxyBuyer::onSigned(const ev::CreditSigned& s)
{
    const Node n = s.node.bytes;
    auto& last = m_signed[{n, s.day}];
    const std::uint64_t delta = s.spent > last ? s.spent - last : 0;
    last = std::max(last, s.spent);
    if (delta == 0)
        return;
    for (const auto& [id, st] : m_streams) {
        if (st.node != n)
            continue;
        const QString today = QDateTime::fromSecsSinceEpoch(now()).date().toString(Qt::ISODate);
        if (m_day != today) {
            m_day = today;
            m_spent = 0;
            std::erase_if(m_signed, [&s](const auto& x) { return x.first.second + 2 < s.day; });
        }
        m_spent += delta;
        if (Buy* b = buy(st.id)) {
            b->plan.proxy({n, st.link}).paid += delta;
            emit progressed(b->id);
        }
        m_dirty = true;
        return;
    }
}

void Ed3kProxyBuyer::proveClaim(Buy& b)
{
    if (b.sourceLookup || b.hashStream || !b.claimed)
        return;
    b.sourceLookup = m_engine->sources(*b.claimed);
    if (!b.sourceLookup)
        proofFailed(b);
}

void Ed3kProxyBuyer::nextHashSource(Buy& b)
{
    while (!b.hashSources.empty()) {
        const ffi::Source s = b.hashSources.back();
        b.hashSources.pop_back();
        if (const auto h = m_engine->rootHashes(s, *b.claimed, b.plan.size())) {
            b.hashStream = h;
            return;
        }
    }
    proofFailed(b);
}

void Ed3kProxyBuyer::proven(Buy& b, const std::vector<ffi::Key32>& cvs)
{
    const quint32 id = b.id;
    const ffi::Root root = *b.claimed;
    b.verifyUntil = 0;
    // commitments that differ: either their proxy lied or the record is false (§6.4). With no
    // piece agreeing the record may be the false one: it is let go, nobody is blamed.
    std::size_t agree = 0;
    std::size_t differ = 0;
    for (const auto& [n, p] : b.plan.proxies())
        for (const auto& [i, c] : p.commits)
            if (!p.dropped && i < cvs.size())
                ++(cvs[i] == c.cv ? agree : differ);
    // an own fetch from the hoster tells which of the two is false
    const auto own = b.plan.ownAgrees(cvs, b.claimLink);
    const bool unsure = differ > 0 && (agree == 0 || b.wholeTold);
    if (cvs.size() == b.plan.pieceCount() && unsure && !own && !b.ownPiece && ownCan(b)) {
        for (const auto& [n, p] : b.plan.proxies())
            for (const auto& [i, c] : p.commits)
                if (!b.ownPiece && !p.dropped && cvs[i] != c.cv && m_own->fetch(id, i, b.plan.size()))
                    b.ownPiece = i;
        if (b.ownPiece) {
            b.heldCvs = cvs;
            b.verifyUntil = now() + kOwnProofS;
            return;
        }
    }
    const bool bad = b.wholeTold && b.proofOnly && differ > 0;   // done already: nothing is fetched again
    if (bad && own == true)
        for (const auto& [n, p] : b.plan.proxies())
            if (!p.dropped && std::ranges::any_of(p.commits, [&cvs](const auto& c) { return c.first < cvs.size() && cvs[c.first] != c.second.cv; }))
                blame(b, n.node, QStringLiteral("commitment differs from the verified root"));
    if (cvs.size() != b.plan.pieceCount() || bad || own == false || (unsure && own != true)) {
        logHosterDebug([] { return QStringLiteral("proxy download: an ALIAS root does not match the commitments, not used"); });
        proofFailed(b);
        return;
    }
    // §6.3: three publisher sites, or an own piece from the link, picked after the proxies committed theirs
    if (b.claimSites < Ed3kProxyPlan::kAliasSites && !b.plan.ownFits(cvs)) {
        std::vector<std::uint32_t> can;
        for (const auto& [n, p] : b.plan.proxies())
            for (const auto& [i, c] : p.commits)
                if (!p.dropped && i < cvs.size() && cvs[i] == c.cv && !b.plan.owns().contains(i))
                    can.push_back(i);
        if (!can.empty() && !b.ownPiece && ownCan(b)) {
            const std::uint32_t i = can[random()(std::uint32_t(can.size()))];
            if (m_own->fetch(id, i, b.plan.size())) {
                b.ownPiece = i;
                b.heldCvs = cvs;
                b.verifyUntil = now() + kOwnProofS;
                return;
            }
        }
        logHosterDebug([] { return QStringLiteral("proxy download: an ALIAS root of too few publisher sites, a hint only"); });
        b.hint = root;
        b.hintCvs = cvs;
        proofFailed(b);
        return;
    }
    b.hint.reset();
    b.hintCvs.clear();
    b.root = root;
    b.cvs = cvs;
    b.plan.clearSamples();
    logHoster(QStringLiteral("proxy download: the file of %1 is known in ed3k, its pieces are verified").arg(QString::fromStdString(b.links[0].host)));
    if (differ > 0 && b.wholeTold) {
        b.wholeTold = false;   // its false pieces are fetched again
        setPhase(b, Phase::Searching);
    }
    apply(b, b.plan.applyVerified(cvs));
    queueLate(b);   // what came before; later bytes count in the receipts (§6.1)
    std::vector<std::uint64_t> mine;
    for (const auto& [s, st] : m_streams)
        if (st.id == id && st.ready && b.plan.compared(st.link))
            mine.push_back(s);
    if (!b.cvs.empty()) {
        for (const std::uint64_t s : mine)
            (void)m_engine->rooted(s, root, std::span<const ffi::Key32>(b.cvs));
    }
    b.verifyFinal = false;
    // whole: the host is done once told, so the link's piece comes first
    if ((b.wholeTold || b.proofOnly) && vouch(b)) {
        b.rootUntold = true;
        b.verifyUntil = now() + kVouchS;
        return;
    }
    tellRoot(b);
}

void Ed3kProxyBuyer::tellRoot(Buy& b)
{
    const quint32 id = b.id;
    const ffi::Root root = *b.root;
    b.rootUntold = false;
    b.verifyUntil = 0;
    emit verified(id, QByteArray(reinterpret_cast<const char*>(root.bytes.data()), 32));
    if (Buy* still = buy(id); still && !still->wholeTold)
        update(*still);
}

void Ed3kProxyBuyer::judgeHint(Buy& b)
{
    if (b.root || !b.hint || b.claimed || b.ownPiece || !b.plan.ownFits(b.hintCvs))
        return;
    b.claimed = std::exchange(b.hint, std::nullopt);
    b.claimSites = 0;
    proven(b, std::exchange(b.hintCvs, {}));
}

bool Ed3kProxyBuyer::searchByHash(Buy& b)
{
    if (b.hashTried || b.plan.links().empty())
        return false;
    b.hashTried = true;
    const auto& l = b.plan.links().front();
    const auto id = Ed3kProxyLinkFilter::checksumId(l.checkType + QLatin1Char(':') + l.checkValue.toLower());
    if (!id)
        return false;
    b.alias = looksUp(b) ? m_engine->aliasStartHash(id->first, id->second) : std::nullopt;
    return b.alias.has_value();
}

void Ed3kProxyBuyer::proofFailed(Buy& b)
{
    const quint32 id = b.id;
    b.verifyUntil = 0;
    const bool tell = b.verifyFinal || b.claimed;
    b.claimed.reset();
    b.publishers.clear();
    b.hashSources.clear();
    if (!std::exchange(b.heldCvs, {}).empty())
        cancelOwn(b);
    b.verifyFinal = false;
    b.verifyAt = now() + kVerifyEveryS;
    if (tell)
        emit unverified(id);
    if (Buy* still = buy(id); still && !still->wholeTold)
        update(*still);
}

void Ed3kProxyBuyer::sample(Buy& b)
{
    // a root verifies every block: nothing to compare
    if (!m_config.samples || b.root || b.proofOnly) {
        b.plan.clearOwnPlanned();
        if (b.heldCvs.empty() && !(b.vouching && m_config.samples))
            cancelOwn(b);
        if (b.root && !b.proofOnly)
            (void)vouch(b);
        // samples off while the link's piece was fetched: told now, not after kVouchS
        if (b.rootUntold && !b.vouching)
            b.verifyUntil = now();   // tick()
        return;
    }
    b.plan.planSamples(random(), connected(b), ownCan(b), std::uint32_t(now() / 86'400));
    fetchOwn(b);
}

void Ed3kProxyBuyer::fetchOwn(Buy& b)
{
    if (b.ownPiece || !ownCan(b) || b.plan.size() == 0)
        return;
    const auto i = b.plan.ownNext();
    if (!i)
        return;
    b.ownPiece = i;
    if (m_own->fetch(b.id, *i, b.plan.size()))
        return;
    b.ownPiece.reset();
    ++b.ownFails;
    b.ownRetryAt = now() + kOwnRetryS;
    b.plan.clearOwnPlanned();
}

bool Ed3kProxyBuyer::vouch(Buy& b)
{
    if (b.vouching)
        return true;
    if (!b.root || b.cvs.empty() || b.vouchOff || !b.vouched.empty())
        return false;
    cancelOwn(b);   // one picked before the root tells nothing here
    if (!ownCan(b))
        return false;
    // any piece, held or not: a false file must not know which one
    const std::uint32_t i = random()(std::uint32_t(b.cvs.size()));
    b.ownPiece = i;
    b.vouching = true;
    if (m_own->fetch(b.id, i, b.plan.size()))
        return true;
    b.ownPiece.reset();
    b.vouching = false;
    ++b.ownFails;
    b.ownRetryAt = now() + kOwnRetryS;
    return false;
}

void Ed3kProxyBuyer::cancelOwn(Buy& b)
{
    b.vouching = false;
    if (std::exchange(b.ownPiece, std::nullopt) && m_own)
        m_own->cancel(b.id);
}

bool Ed3kProxyBuyer::ownCan(const Buy& b) const
{
    // a running one counts: its stream is the own account's
    return m_own && m_config.samples && b.ownFails < kOwnFails && b.ownRetryAt <= now() && (b.ownPiece || m_own->can(b.id));
}

void Ed3kProxyBuyer::queueLate(Buy& b)
{
    // proxy.md §7.1: one late receipt per proxy over all mirrors, using the most recently
    // fetched mirror's link_id
    std::map<Ed3kProxyPlan::Node, std::pair<std::int64_t, const Ed3kProxyPlan::Proxy*>> latest;
    for (const auto& [n, p] : b.plan.proxies()) {
        if (b.plan.bytesOf(n) == 0)
            continue;
        std::int64_t newest = std::numeric_limits<std::int64_t>::min();
        for (const auto& [idx, c] : p.commits)
            newest = std::max(newest, c.at);
        auto it = latest.find(n.node);
        if (it == latest.end() || newest > it->second.first)
            latest[n.node] = {newest, &p};
    }
    for (const auto& [node, chosen] : latest) {
        const std::uint64_t bytes = b.plan.bytesFrom(node);
        auto& counted = b.counted[node];
        if (bytes <= counted)
            continue;
        queueLate(b, *chosen.second, bytes - counted);
        counted = bytes;
        m_dirty = true;
    }
    emit progressed(b.id);
    sendLate();
    save();
}

void Ed3kProxyBuyer::queueLate(const Buy& b, const Ed3kProxyPlan::Proxy& p, std::uint64_t bytes)
{
    const std::int64_t t = now();
    constexpr int days = int(kKeepS / kDayS);
    // more than fits into the days goes in larger receipts
    std::uint64_t perDay = kLateDay;
    if (bytes > perDay * std::uint64_t(days))
        perDay = std::min(kLateMax, (bytes + std::uint64_t(days) - 1) / std::uint64_t(days));
    for (int d = 0; d < days && bytes > 0; ++d) {
        std::uint64_t used = 0;
        for (const Late& l : m_late)
            if (l.node == p.node && std::max<std::int64_t>(0, (l.nextTry - t) / kDayS) == d)
                used += l.bytes;
        const std::uint64_t part = std::min(bytes, used >= perDay ? 0 : perDay - used);
        if (part == 0)
            continue;
        Late l;
        l.node = p.node;
        l.ep4 = p.ep4;
        l.ep6 = p.ep6;
        l.linkId = b.plan.links()[p.link].id;
        l.bytes = part;
        l.until = t + kKeepS;
        l.nextTry = d == 0 ? 0 : t + d * kDayS;
        bytes -= part;
        m_late.push_back(std::move(l));
    }
}

void Ed3kProxyBuyer::sendLate()
{
    const std::int64_t t = now();
    if (const auto n = std::erase_if(m_late, [t](const Late& l) { return l.until <= t; }); n > 0)
        m_dirty = true;
    if (!m_engine->running())
        return;
    const Wallet w = m_wallet ? m_wallet() : Wallet{};
    if (!w.configured || w.hiding)
        return;
    for (Late& l : m_late) {
        if (l.stream || l.nextTry > t)
            continue;
        // one stream per node: not beside a download there
        if (std::ranges::any_of(m_streams, [&l](const auto& s) { return s.second.node == l.node; })
            || std::ranges::any_of(m_late, [&l](const Late& o) { return o.stream && o.node == l.node; }))
            continue;
        l.nextTry = t + kLateEveryS;
        l.stream = m_engine->lateReceipt(sourceOf(l.node, l.ep4, l.ep6), l.linkId, l.bytes);
    }
}

bool Ed3kProxyBuyer::capped(const Buy& b) const
{
    return m_config.rootlessCap > 0 && b.plan.size() > m_config.rootlessCap && !b.root && sole(b);
}

bool Ed3kProxyBuyer::probe(const Buy& b, const From& node) const
{
    // the next once the own account compared the last (one too old to count compared nothing)
    const auto* p = b.plan.find(node);
    return ownCan(b) && (!p || (p->resumable && p->pieces.size() < 3
        && std::ranges::all_of(p->pieces, [&b](std::uint32_t i) { return b.plan.owns().contains(i); })));
}

bool Ed3kProxyBuyer::sole(const Buy& b) const
{
    // §6.3 "nothing to compare with" does not hold once the own account, a site of its own, agreed with
    // each proxy on a piece it could not know would be checked: as good as a second proxy's sample
    if (m_config.samples) {
        int with = 0;
        bool all = true;
        for (const auto& [n, p] : b.plan.proxies())
            if (!p.dropped && !p.pieces.empty()) {
                ++with;
                all = all && b.plan.ownSampled(n);
            }
        if (with > 0 && all)
            return false;
    }
    // another site to compare with: connected, or pieces from it
    std::set<QString> sites;
    for (const auto& [n, p] : b.plan.proxies()) {
        const bool here = std::ranges::any_of(m_streams, [&](const auto& s) { return s.second.id == b.id && s.second.node == n.node && s.second.link == n.link; });
        if (!p.dropped && p.resumable && !p.site.isEmpty() && (here || !p.pieces.empty()))
            sites.insert(p.site);
    }
    return sites.size() < 2 || !m_config.samples;
}

std::uint64_t Ed3kProxyBuyer::inFlightCost(const Buy& b) const
{
    std::uint64_t cost = 0;
    for (const auto& [s, st] : m_streams)
        if (st.id == b.id)
            for (const auto& [i, left] : st.left)
                cost += mib(left) * (st.price > 0 ? st.price : m_config.maxPrice);
    return cost;
}

std::uint64_t Ed3kProxyBuyer::pendingCost() const
{
    std::uint64_t cost = 0;
    for (const auto& [id, b] : m_buys)
        cost += inFlightCost(*b);
    return cost;
}

int Ed3kProxyBuyer::affordable() const
{
    const Wallet w = m_wallet ? m_wallet() : Wallet{};
    if (!w.configured || !w.balance || m_config.maxPrice == 0)
        return 0;
    // holds sum within 72 % of the balance (credit.md §5.4: 90 % of 80 %)
    std::map<Node, std::uint64_t> held;
    for (const auto& [s, st] : m_streams) {
        const Buy* b = buy(st.id);
        auto& mibs = held[st.node];
        mibs = std::max({mibs, kHoldMib, b && st.link < b->links.size() ? b->links[st.link].holdMib : 0});
    }
    const std::uint64_t budget = *w.balance / 100 * kHoldsPct / m_config.maxPrice;   // MiB
    std::uint64_t used = 0;
    for (const auto& [n, m] : held)
        used += m;
    return used >= budget ? 0 : int(std::min<std::uint64_t>((budget - used) / kHoldMib, 64));
}

void Ed3kProxyBuyer::setHold(Buy& b)
{
    const Wallet w = m_wallet ? m_wallet() : Wallet{};
    std::uint64_t want = kHoldMibMax;
    const std::uint64_t here = b.plan.bytesHere();
    if (b.plan.size() > 0)
        want = std::min(want, mib(b.plan.size() - std::min(b.plan.size(), here)));
    if (w.balance && m_config.maxPrice > 0) {
        // an even share for every proxy there may be
        const std::uint64_t shares = std::max<std::uint64_t>(1, m_buys.size() * std::uint64_t(std::max(1, m_config.maxProxies)));
        want = std::min(want, *w.balance / 100 * kHoldsPct / m_config.maxPrice / shares);
    }
    want = std::max(want, kHoldMib);
    for (std::uint32_t i = 0; i < b.links.size(); ++i) {
        Mirror& l = b.links[i];
        if (want == l.holdMib || l.url.isEmpty() || (i > 0 && !b.plan.usable(i)))
            continue;
        // the rest falls with every piece: lowered in steps
        if (want < l.holdMib && l.holdMib - want < 16 && want > kHoldMib)
            continue;
        l.holdMib = want;
        m_engine->holdBytes(ffi::Root{l.id}, want << 20);
    }
}

std::set<Ed3kProxyBuyer::From> Ed3kProxyBuyer::connected(const Buy& b) const
{
    std::set<From> out;
    for (const auto& [s, st] : m_streams)
        if (st.id == b.id && st.ready)
            out.insert({st.node, st.link});
    return out;
}

Ed3kProxyBuyer::Buy* Ed3kProxyBuyer::buy(quint32 id)
{
    const auto it = m_buys.find(id);
    return it == m_buys.end() ? nullptr : it->second.get();
}

const Ed3kProxyBuyer::Buy* Ed3kProxyBuyer::buy(quint32 id) const
{
    const auto it = m_buys.find(id);
    return it == m_buys.end() ? nullptr : it->second.get();
}

std::int64_t Ed3kProxyBuyer::now() const
{
    return m_clock ? m_clock() : QDateTime::currentSecsSinceEpoch();
}

std::int64_t Ed3kProxyBuyer::nextDay() const
{
    return QDateTime::fromSecsSinceEpoch(now()).date().addDays(1).startOfDay().toSecsSinceEpoch();
}

bool Ed3kProxyBuyer::load(int tries)
{
    if (m_stateFile.isEmpty())
        return true;
    QByteArray data;
    const StateFile found = readStateFile(m_stateFile, data, tries);
    m_locked = found == StateFile::Locked;
    if (m_locked) {
        logHosterDebug([this]() -> QString { return QStringLiteral("proxy download: %1 is in use, read later").arg(m_stateFile); });
        return false;
    }
    // read late: added to what came meanwhile
    const QJsonObject o = QJsonDocument::fromJson(data).object();
    if (const QString day = o.value(QStringLiteral("day")).toString(); m_day.isEmpty() || m_day == day) {
        m_day = day;
        m_spent += std::uint64_t(std::max<qint64>(0, o.value(QStringLiteral("spent")).toInteger()));
    }
    for (const QJsonValue& v : o.value(QStringLiteral("signed")).toArray()) {
        const QJsonArray a = v.toArray();
        if (const auto n = Ed3kProxyPlan::nodeFromHex(a.at(0).toString()))
        {
            auto& last = m_signed[{*n, std::uint32_t(a.at(1).toInteger())}];
            last = std::max(last, std::uint64_t(a.at(2).toInteger()));
        }
    }
    const QJsonObject hist = o.value(QStringLiteral("proxies")).toObject();
    for (auto it = hist.begin(); it != hist.end(); ++it)
        if (const auto n = Ed3kProxyPlan::nodeFromHex(it.key())) {
            const QJsonObject h = it.value().toObject();
            auto& have = m_history[*n];
            have.pieces += int(h.value(QStringLiteral("pieces")).toInteger());
            if (!have.dropped && h.contains(QStringLiteral("dropped"))) {
                have.dropped = true;
                have.reason = h.value(QStringLiteral("dropped")).toString();
            }
            if (have.evidence.isEmpty())
                have.evidence = h.value(QStringLiteral("evidence")).toArray();
        }
    for (const QJsonValue& v : o.value(QStringLiteral("late")).toArray()) {
        const QJsonObject lo = v.toObject();
        const auto n = Ed3kProxyPlan::nodeFromHex(lo.value(QStringLiteral("node")).toString());
        const QByteArray link = QByteArray::fromHex(lo.value(QStringLiteral("link")).toString().toLatin1());
        if (!n || link.size() != 32)
            continue;
        Late l;
        l.node = *n;
        l.ep4 = lo.value(QStringLiteral("ep4")).toString();
        l.ep6 = lo.value(QStringLiteral("ep6")).toString();
        std::copy_n(reinterpret_cast<const std::uint8_t*>(link.constData()), 32, l.linkId.begin());
        l.bytes = std::uint64_t(std::max<qint64>(0, lo.value(QStringLiteral("bytes")).toInteger()));
        l.until = lo.value(QStringLiteral("until")).toInteger();
        l.nextTry = lo.value(QStringLiteral("at")).toInteger();
        m_late.push_back(std::move(l));
    }
    return true;
}

void Ed3kProxyBuyer::save()
{
    if (m_stateFile.isEmpty() || !m_dirty)
        return;
    if (m_locked && !load(1))
        return;   // never over what was saved before
    QJsonArray signedOut;
    for (const auto& [k, spent] : m_signed)
        signedOut.append(QJsonArray{Ed3kProxyPlan::hex(k.first), qint64(k.second), qint64(spent)});
    QJsonObject hist;
    for (const auto& [n, h] : m_history) {
        QJsonObject ho{{QStringLiteral("pieces"), h.pieces}};
        if (h.dropped)
            ho.insert(QStringLiteral("dropped"), h.reason);
        if (!h.evidence.isEmpty())
            ho.insert(QStringLiteral("evidence"), h.evidence);
        hist.insert(Ed3kProxyPlan::hex(n), ho);
    }
    QJsonArray late;
    for (const Late& l : m_late)
        late.append(QJsonObject{{QStringLiteral("node"), Ed3kProxyPlan::hex(l.node)},
                                {QStringLiteral("ep4"), l.ep4},
                                {QStringLiteral("ep6"), l.ep6},
                                {QStringLiteral("link"), QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(l.linkId.data()), 32).toHex())},
                                {QStringLiteral("bytes"), qint64(l.bytes)},
                                {QStringLiteral("at"), qint64(l.nextTry)},
                                {QStringLiteral("until"), qint64(l.until)}});
    const QJsonObject o{{QStringLiteral("day"), m_day},
                        {QStringLiteral("spent"), qint64(m_spent)},
                        {QStringLiteral("signed"), signedOut},
                        {QStringLiteral("proxies"), hist},
                        {QStringLiteral("late"), late}};
    QDir().mkpath(QFileInfo(m_stateFile).path());
    QString error;
    if (writeOwnerOnly(m_stateFile, QJsonDocument(o).toJson(QJsonDocument::Compact), &error))
        m_dirty = false;
    else
        logHosterWarning(QStringLiteral("proxy download: cannot write %1: %2").arg(m_stateFile, error));
}

} // namespace eMule::ed3k
