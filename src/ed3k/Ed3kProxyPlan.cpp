#include "Ed3kProxyPlan.h"

#include <QHostAddress>
#include <QJsonArray>

#include <algorithm>
#include <tuple>

namespace eMule::ed3k {

namespace {

constexpr char kOwnDiffers[] = "other bytes than the own account got from the hoster";

template <std::size_t N>
QString hexOf(const std::array<std::uint8_t, N>& a)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(a.data()), qsizetype(N)).toHex());
}

template <std::size_t N>
std::optional<std::array<std::uint8_t, N>> arrayOf(const QString& hex)
{
    const QByteArray raw = QByteArray::fromHex(hex.toLatin1());
    if (raw.size() != qsizetype(N))
        return std::nullopt;
    std::array<std::uint8_t, N> out{};
    std::copy_n(reinterpret_cast<const std::uint8_t*>(raw.constData()), N, out.begin());
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------

std::uint64_t Ed3kProxyPlan::pieceLen(std::uint32_t index) const
{
    const std::uint64_t from = std::uint64_t(index) * kPiece;
    return from >= m_size ? 0 : std::min(kPiece, m_size - from);
}

Ed3kProxyPlan::Proxy& Ed3kProxyPlan::proxy(const Node& node)
{
    Proxy& p = m_proxies[node];
    p.node = node;
    return p;
}

const Ed3kProxyPlan::Proxy* Ed3kProxyPlan::find(const Node& node) const
{
    const auto it = m_proxies.find(node);
    return it == m_proxies.end() ? nullptr : &it->second;
}

int Ed3kProxyPlan::usable() const
{
    return int(std::ranges::count_if(m_proxies, [](const auto& p) { return !p.second.dropped; }));
}

std::optional<std::uint32_t> Ed3kProxyPlan::next(const Node& node, std::uint32_t focus)
{
    const Proxy* p = find(node);
    const std::uint32_t count = pieceCount();
    if (!p || p->dropped || count == 0)
        return std::nullopt;
    const auto missing = [this](std::uint32_t i) {
        return !m_owner.contains(i) && !inFlight(i) && !(m_elsewhere && m_elsewhere(i));
    };
    const auto take = [this, &node](std::uint32_t i) {
        m_flight[i].insert(node);
        return std::optional(i);
    };
    if (!p->resumable) {
        // whole from this one proxy in order: nothing of another's may be on disk
        if (std::ranges::any_of(m_owner, [&node](const auto& o) { return o.second != node; })
            || std::ranges::any_of(m_flight, [&node](const auto& f) { return f.second.size() > f.second.count(node); }))
            return std::nullopt;
        for (std::uint32_t i = 0; i < count; ++i)
            if (!p->pieces.contains(i) && !m_flight.contains(i))
                return take(i);
        return std::nullopt;
    }
    // a sample only after pieces of its own: it looks like any other ask
    if (!p->pieces.empty() || whole())
        for (const auto& [checker, i] : m_samples)
            if (checker == node && !(m_flight.contains(i) && m_flight[i].contains(node)))
                return take(i);
    for (const std::uint32_t i : m_disputes)
        // one the own account fetches now costs nothing
        if (!m_ownPlanned.contains(i) && !p->commits.contains(i) && !(m_flight.contains(i) && m_flight[i].contains(node)))
            return take(i);
    const std::uint32_t from = std::min(focus, count - 1);
    for (std::uint32_t k = 0; k < count; ++k)
        if (const std::uint32_t i = (from + k) % count; missing(i))
            return take(i);
    return std::nullopt;
}

void Ed3kProxyPlan::release(const Node& node)
{
    for (auto it = m_flight.begin(); it != m_flight.end();) {
        it->second.erase(node);
        it = it->second.empty() ? m_flight.erase(it) : std::next(it);
    }
}

bool Ed3kProxyPlan::inFlight(std::uint32_t index) const
{
    return m_flight.contains(index);
}

bool Ed3kProxyPlan::wantsBytes(const Node& node, std::uint32_t index) const
{
    if (m_owner.contains(index) || (m_elsewhere && m_elsewhere(index)))
        return false;
    const auto f = m_flight.find(index);
    return f != m_flight.end() && f->second.size() == 1 && f->second.contains(node);
}

Ed3kProxyPlan::Outcome Ed3kProxyPlan::commit(const Node& node, const Commit& c)
{
    Outcome out;
    Proxy& p = proxy(node);
    if (const auto it = p.commits.find(c.index); it != p.commits.end()) {
        if (it->second.cv != c.cv) {
            dropInto(node, QStringLiteral("two commitments for one piece"), out);
            return out;
        }
        if (it->second.blocks.empty())
            it->second.blocks = c.blocks;
        return out;
    }
    p.commits[c.index] = c;
    settle(c.index, out);
    return out;
}

void Ed3kProxyPlan::got(const Node& node, std::uint32_t index, bool written)
{
    Proxy& p = proxy(node);
    p.pieces.insert(index);
    if (const auto it = p.commits.find(index); it != p.commits.end())
        it->second.blocks.clear();   // only checks blocks to come
    if (written && !m_owner.contains(index))
        m_owner[index] = node;
    m_samples.erase({node, index});
    if (const auto f = m_flight.find(index); f != m_flight.end()) {
        f->second.erase(node);
        if (f->second.empty())
            m_flight.erase(f);
    }
}

Ed3kProxyPlan::Outcome Ed3kProxyPlan::drop(const Node& node, const QString& reason)
{
    Outcome out;
    dropInto(node, reason, out);
    return out;
}

void Ed3kProxyPlan::planSamples(const std::function<std::uint32_t(std::uint32_t)>& random, const std::set<Node>& connected,
                                bool own, std::uint32_t today)
{
    if (!own)
        m_ownPlanned.clear();
    // an own one whose proxy is gone, or fetched meanwhile
    std::erase_if(m_ownPlanned, [this](std::uint32_t i) { return m_own.contains(i) || !(m_owner.contains(i) || m_disputes.contains(i)); });
    if (own)
        for (const std::uint32_t i : m_disputes)
            if (!m_own.contains(i))
                m_ownPlanned.insert(i);
    // a checker gone: its samples are planned anew
    std::erase_if(m_samples, [&](const auto& s) {
        const Proxy* c = find(s.first);
        return !c || c->dropped || !connected.contains(s.first);
    });
    for (const auto& [node, p] : m_proxies) {
        if (p.dropped || !p.resumable)
            continue;
        std::vector<std::uint32_t> free;
        std::uint32_t checked = 0;
        for (const auto& [i, o] : m_owner) {
            if (o != node || !p.commits.contains(i))
                continue;
            bool seen = m_ownPlanned.contains(i) || std::ranges::any_of(m_samples, [i](const auto& s) { return s.second == i; });
            // an inconclusive own fetch compared nothing
            if (const auto f = m_own.find(i); f != m_own.end())
                seen = seen || f->second.cv == p.commits.at(i).cv;
            for (const auto& [on, op] : m_proxies)
                seen = seen || (on != node && !op.dropped && op.commits.contains(i) && otherSite(p, op));
            if (seen)
                ++checked;
            else
                free.push_back(i);
        }
        const std::uint32_t total = checked + std::uint32_t(free.size());
        const std::uint32_t want = total == 0 ? 0 : std::max(1U, (total + kSampleEvery - 1) / kSampleEvery);
        while (own && checked < want) {
            std::vector<std::uint32_t> can;
            for (const std::uint32_t i : free)
                if (!m_own.contains(i))
                    can.push_back(i);
            std::vector<std::uint32_t> fresh;
            for (const std::uint32_t i : can)
                if (p.commits.at(i).day + 1 >= today)
                    fresh.push_back(i);
            const auto& from = fresh.empty() ? can : fresh;
            if (from.empty())
                break;
            const std::uint32_t i = from[random(std::uint32_t(from.size()))];
            m_ownPlanned.insert(i);
            std::erase(free, i);
            ++checked;
        }
        std::vector<Node> checkers;
        for (const auto& [on, op] : m_proxies)
            if (on != node && !op.dropped && op.resumable && connected.contains(on) && otherSite(p, op))
                checkers.push_back(on);
        while (checked < want && !free.empty() && !checkers.empty()) {
            const auto at = free.begin() + std::ptrdiff_t(random(std::uint32_t(free.size())));
            m_samples.insert({checkers[random(std::uint32_t(checkers.size()))], *at});
            free.erase(at);
            ++checked;
        }
    }
}

std::optional<std::uint32_t> Ed3kProxyPlan::ownNext() const
{
    for (const std::uint32_t i : m_ownPlanned)
        if (m_disputes.contains(i))
            return i;
    return m_ownPlanned.empty() ? std::nullopt : std::optional(*m_ownPlanned.begin());
}

Ed3kProxyPlan::Outcome Ed3kProxyPlan::own(std::uint32_t index, const Own& o)
{
    Outcome out;
    m_ownPlanned.erase(index);
    m_own[index] = o;
    // committed before this fetch but dated a day ahead: its proxy only names a wrong day
    std::vector<Node> liars;
    for (const auto& [n, p] : m_proxies)
        if (const auto c = p.commits.find(index); c != p.commits.end() && !p.dropped && o.proves && c->second.cv != o.cv
            && c->second.day == o.day + 1)
            liars.push_back(n);
    for (const Node& n : liars)
        dropInto(n, QLatin1StringView(kOwnDiffers), out);
    settle(index, out);
    return out;
}

bool Ed3kProxyPlan::ownSampled(const Node& node) const
{
    const Proxy* p = find(node);
    return p && std::ranges::any_of(m_own, [p](const auto& o) {
        const auto c = p->commits.find(o.first);
        return c != p->commits.end() && c->second.cv == o.second.cv;
    });
}

int Ed3kProxyPlan::ownInconclusive() const
{
    int n = 0;
    for (const auto& [i, o] : m_own)
        for (const auto& [node, p] : m_proxies)
            if (const auto c = p.commits.find(i); !p.dropped && c != p.commits.end() && c->second.cv != o.cv)
                ++n;
    return n;
}

std::optional<bool> Ed3kProxyPlan::ownAgrees(const std::vector<Key>& cvs) const
{
    std::optional<bool> out;
    for (const auto& [i, o] : m_own) {
        if (i >= cvs.size() || !o.proves)
            continue;
        if (cvs[i] != o.cv)
            return false;
        out = true;
    }
    return out;
}

bool Ed3kProxyPlan::sampled(const Node& node) const
{
    const Proxy* p = find(node);
    if (!p)
        return false;
    if (ownSampled(node))
        return true;
    for (const auto& [i, c] : p->commits)
        for (const auto& [on, op] : m_proxies)
            if (const auto oc = op.commits.find(i);
                on != node && !op.dropped && oc != op.commits.end() && oc->second.cv == c.cv && otherSite(*p, op))
                return true;
    return false;
}

bool Ed3kProxyPlan::whole() const
{
    const std::uint32_t count = pieceCount();
    if (count == 0)
        return false;
    if (m_owner.size() >= count)
        return true;
    for (std::uint32_t i = 0; i < count; ++i)
        if (!m_owner.contains(i) && !(m_elsewhere && m_elsewhere(i)))
            return false;
    return true;
}

std::uint64_t Ed3kProxyPlan::bytesHere() const
{
    std::uint64_t n = 0;
    for (const auto& [i, o] : m_owner)
        n += pieceLen(i);
    return n;
}

std::optional<Ed3kProxyPlan::Node> Ed3kProxyPlan::owner(std::uint32_t index) const
{
    const auto it = m_owner.find(index);
    return it == m_owner.end() ? std::nullopt : std::optional(it->second);
}

std::optional<std::vector<Ed3kProxyPlan::Key>> Ed3kProxyPlan::cvs() const
{
    std::vector<Key> out;
    const std::uint32_t count = pieceCount();
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto o = m_owner.find(i);
        const Proxy* p = o == m_owner.end() ? nullptr : find(o->second);
        if (!p || !p->commits.contains(i))
            return std::nullopt;
        out.push_back(p->commits.at(i).cv);
    }
    return count == 0 ? std::nullopt : std::optional(out);
}

Ed3kProxyPlan::Outcome Ed3kProxyPlan::applyVerified(const std::vector<Key>& cvs)
{
    Outcome out;
    std::vector<Node> liars;
    for (const auto& [node, p] : m_proxies)
        if (!p.dropped && std::ranges::any_of(p.commits, [&cvs](const auto& c) {
                return c.first < cvs.size() && cvs[c.first] != c.second.cv;
            }))
            liars.push_back(node);
    for (const Node& n : liars)
        dropInto(n, QStringLiteral("commitment differs from the verified root"), out);
    m_disputes.clear();
    return out;
}

std::uint64_t Ed3kProxyPlan::bytesFrom(const Node& node) const
{
    const Proxy* p = find(node);
    std::uint64_t n = 0;
    if (p && !p->dropped)
        for (const std::uint32_t i : p->pieces)
            n += pieceLen(i);
    return n;
}

QString Ed3kProxyPlan::agreedChecksum() const
{
    for (const auto& [a, pa] : m_proxies)
        for (const auto& [b, pb] : m_proxies)
            if (a < b && !pa.dropped && !pb.dropped && !pa.checksum.isEmpty()
                && pa.checksum.compare(pb.checksum, Qt::CaseInsensitive) == 0 && otherSite(pa, pb))
                return pa.checksum;
    return {};
}

std::vector<std::uint8_t> Ed3kProxyPlan::haveBits(const Node& node) const
{
    std::vector<std::uint8_t> bits((pieceCount() + 7) / 8, 0);
    if (const Proxy* p = find(node))
        for (const std::uint32_t i : p->pieces)
            if (i / 8 < bits.size())
                bits[i / 8] |= std::uint8_t(1U << (i % 8));
    return bits;
}

void Ed3kProxyPlan::reset()
{
    m_owner.clear();
    m_flight.clear();
    m_samples.clear();
    m_disputes.clear();
    m_own.clear();
    m_ownPlanned.clear();
    m_size = 0;
    for (auto& [n, p] : m_proxies) {
        p.pieces.clear();
        p.commits.clear();
        p.checksum.clear();
        p.root.reset();
        p.resumeAt = 0;
    }
}

QJsonObject Ed3kProxyPlan::toJson() const
{
    QJsonArray proxies;
    for (const auto& [node, p] : m_proxies) {
        QJsonArray pieces;
        for (const std::uint32_t i : p.pieces)
            pieces.append(qint64(i));
        QJsonArray commits;
        for (const auto& [i, c] : p.commits) {
            QJsonObject co{{QStringLiteral("i"), qint64(i)},
                           {QStringLiteral("day"), qint64(c.day)},
                           {QStringLiteral("cv"), hexOf(c.cv)},
                           {QStringLiteral("sig"), QString::fromLatin1(c.sig.toBase64())}};
            if (!c.blocks.empty()) {
                QByteArray raw;
                for (const Key& b : c.blocks)
                    raw.append(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
                co.insert(QStringLiteral("b"), QString::fromLatin1(raw.toBase64()));
            }
            commits.append(co);
        }
        QJsonObject o{{QStringLiteral("node"), hexOf(node)},
                      {QStringLiteral("floor"), qint64(p.floor)},
                      {QStringLiteral("resumable"), p.resumable},
                      {QStringLiteral("pieces"), pieces},
                      {QStringLiteral("commits"), commits},
                      {QStringLiteral("paid"), qint64(p.paid)}};
        if (!p.ep4.isEmpty())
            o.insert(QStringLiteral("ep4"), p.ep4);
        if (!p.ep6.isEmpty())
            o.insert(QStringLiteral("ep6"), p.ep6);
        if (!p.checksum.isEmpty())
            o.insert(QStringLiteral("checksum"), p.checksum);
        if (p.root)
            o.insert(QStringLiteral("root"), hexOf(*p.root));
        if (p.resumeAt > 0)
            o.insert(QStringLiteral("resumeAt"), qint64(p.resumeAt));
        if (p.dropped)
            o.insert(QStringLiteral("dropped"), p.dropReason.isEmpty() ? QStringLiteral("dropped") : p.dropReason);
        proxies.append(o);
    }
    QJsonArray owners;
    for (const auto& [i, n] : m_owner)
        owners.append(QJsonArray{qint64(i), hexOf(n)});
    QJsonObject out{{QStringLiteral("size"), qint64(m_size)},
                    {QStringLiteral("proxies"), proxies},
                    {QStringLiteral("owners"), owners}};
    if (!m_own.empty()) {
        QJsonArray own;
        for (const auto& [i, o] : m_own)
            own.append(QJsonObject{{QStringLiteral("i"), qint64(i)},
                                   {QStringLiteral("day"), qint64(o.day)},
                                   {QStringLiteral("cv"), hexOf(o.cv)},
                                   {QStringLiteral("proves"), o.proves},
                                   {QStringLiteral("link"), o.link}});
        out.insert(QStringLiteral("own"), own);
    }
    return out;
}

Ed3kProxyPlan Ed3kProxyPlan::fromJson(const QJsonObject& o)
{
    Ed3kProxyPlan plan;
    plan.m_size = std::uint64_t(std::max<qint64>(0, o.value(QStringLiteral("size")).toInteger()));
    const std::uint32_t count = plan.pieceCount();
    for (const QJsonValue& v : o.value(QStringLiteral("proxies")).toArray()) {
        const QJsonObject po = v.toObject();
        const auto node = nodeFromHex(po.value(QStringLiteral("node")).toString());
        if (!node)
            continue;
        Proxy& p = plan.proxy(*node);
        p.ep4 = po.value(QStringLiteral("ep4")).toString();
        p.ep6 = po.value(QStringLiteral("ep6")).toString();
        p.site = siteKey(p.ep4.isEmpty() ? p.ep6 : p.ep4);
        p.floor = std::uint64_t(std::max<qint64>(0, po.value(QStringLiteral("floor")).toInteger()));
        p.resumable = po.value(QStringLiteral("resumable")).toBool(true);
        p.checksum = po.value(QStringLiteral("checksum")).toString();
        p.root = arrayOf<32>(po.value(QStringLiteral("root")).toString());
        p.resumeAt = po.value(QStringLiteral("resumeAt")).toInteger();
        p.paid = std::uint64_t(std::max<qint64>(0, po.value(QStringLiteral("paid")).toInteger()));
        p.dropReason = po.value(QStringLiteral("dropped")).toString();
        p.dropped = !p.dropReason.isEmpty();
        for (const QJsonValue& cv : po.value(QStringLiteral("commits")).toArray()) {
            const QJsonObject co = cv.toObject();
            const auto key = arrayOf<32>(co.value(QStringLiteral("cv")).toString());
            const qint64 i = co.value(QStringLiteral("i")).toInteger(-1);
            if (!key || i < 0 || i >= qint64(count))
                continue;
            Commit c;
            c.index = std::uint32_t(i);
            c.day = std::uint32_t(co.value(QStringLiteral("day")).toInteger());
            c.cv = *key;
            c.sig = QByteArray::fromBase64(co.value(QStringLiteral("sig")).toString().toLatin1());
            const QByteArray raw = QByteArray::fromBase64(co.value(QStringLiteral("b")).toString().toLatin1());
            for (qsizetype at = 0; at + 32 <= raw.size(); at += 32) {
                Key b{};
                std::copy_n(reinterpret_cast<const std::uint8_t*>(raw.constData() + at), 32, b.begin());
                c.blocks.push_back(b);
            }
            p.commits[c.index] = std::move(c);
        }
        for (const QJsonValue& pv : po.value(QStringLiteral("pieces")).toArray())
            if (const qint64 i = pv.toInteger(-1); i >= 0 && i < qint64(count) && p.commits.contains(std::uint32_t(i)))
                p.pieces.insert(std::uint32_t(i));
    }
    for (const QJsonValue& v : o.value(QStringLiteral("owners")).toArray()) {
        const QJsonArray a = v.toArray();
        const qint64 i = a.at(0).toInteger(-1);
        const auto node = nodeFromHex(a.at(1).toString());
        const Proxy* p = node ? plan.find(*node) : nullptr;
        if (p && !p->dropped && i >= 0 && p->pieces.contains(std::uint32_t(i)))
            plan.m_owner[std::uint32_t(i)] = *node;
    }
    for (const QJsonValue& v : o.value(QStringLiteral("own")).toArray()) {
        const QJsonObject oo = v.toObject();
        const auto cv = arrayOf<32>(oo.value(QStringLiteral("cv")).toString());
        const qint64 i = oo.value(QStringLiteral("i")).toInteger(-1);
        if (cv && i >= 0 && i < qint64(count))
            plan.m_own[std::uint32_t(i)] = {*cv, std::uint32_t(oo.value(QStringLiteral("day")).toInteger()),
                                            oo.value(QStringLiteral("proves")).toBool(), oo.value(QStringLiteral("link")).toBool()};
    }
    // disputes follow from the commitments
    Outcome none;
    for (std::uint32_t i = 0; i < count; ++i)
        plan.settle(i, none);
    return plan;
}

QString Ed3kProxyPlan::siteKey(const QString& endpoint)
{
    QString ip = endpoint.section(QLatin1Char(':'), 0, -2);
    ip.remove(QLatin1Char('[')).remove(QLatin1Char(']'));
    QHostAddress a(ip);
    if (a.isNull())
        return {};
    bool v4 = false;
    if (const quint32 m = a.toIPv4Address(&v4); v4)
        return QStringLiteral("4:%1").arg(m >> 8, 0, 16);
    const Q_IPV6ADDR x = a.toIPv6Address();
    return QStringLiteral("6:") + QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(x.c), 6).toHex());
}

QString Ed3kProxyPlan::hex(const Node& n)
{
    return hexOf(n);
}

std::optional<Ed3kProxyPlan::Node> Ed3kProxyPlan::nodeFromHex(const QString& s)
{
    return arrayOf<16>(s);
}

std::vector<Ed3kProxyPlan::Offer> Ed3kProxyPlan::rank(std::vector<Offer> offers, std::uint64_t maxPrice, std::uint64_t size)
{
    std::erase_if(offers, [&](const Offer& o) { return o.floor > maxPrice || (o.maxSize > 0 && size > o.maxSize); });
    std::ranges::stable_sort(offers, [size](const Offer& a, const Offer& b) {
        const auto key = [size](const Offer& o) {
            return std::tuple(o.resumable ? 0 : 1, o.quota >= std::max<std::uint64_t>(size, 1) ? 0 : 1,
                              -std::min(o.history, 64), o.floor, std::uint64_t(-1) - o.quota);
        };
        return key(a) < key(b);
    });
    return offers;
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kProxyPlan::settle(std::uint32_t index, Outcome& out)
{
    // §7: the own fetch of that piece decides alone
    if (const auto o = m_own.find(index); o != m_own.end()) {
        std::vector<Node> liars;
        for (const auto& [n, p] : m_proxies)
            if (const auto c = p.commits.find(index); c != p.commits.end() && !p.dropped && refutes(o->second, c->second))
                liars.push_back(n);
        for (const Node& n : liars)
            dropInto(n, QLatin1StringView(kOwnDiffers), out);
    }
    // value → the proxies that committed it; the sites behind it
    std::map<Key, std::vector<const Proxy*>> votes;
    for (const auto& [n, p] : m_proxies)
        if (const auto c = p.commits.find(index); c != p.commits.end() && !p.dropped)
            votes[c->second.cv].push_back(&p);
    if (votes.size() < 2) {
        m_disputes.erase(index);
        return;
    }
    const auto sites = [this](const std::vector<const Proxy*>& v) {
        std::vector<const Proxy*> distinct;
        for (const Proxy* p : v)
            if (std::ranges::all_of(distinct, [this, p](const Proxy* d) { return otherSite(*p, *d); }))
                distinct.push_back(p);
        return distinct.size();
    };
    std::size_t best = 0;
    std::size_t second = 0;
    Key winner{};
    for (const auto& [cv, v] : votes) {
        const std::size_t n = sites(v);
        if (n > best) {
            second = best;
            best = n;
            winner = cv;
        } else {
            second = std::max(second, n);
        }
    }
    if (best < 2 || best == second) {
        m_disputes.insert(index);   // a third one decides
        return;
    }
    m_disputes.erase(index);
    std::vector<Node> liars;
    for (const auto& [cv, v] : votes)
        if (cv != winner)
            for (const Proxy* p : v)
                liars.push_back(p->node);
    for (const Node& n : liars)
        dropInto(n, QStringLiteral("other bytes than two proxies of other sites"), out);
}

void Ed3kProxyPlan::dropInto(const Node& node, const QString& reason, Outcome& out)
{
    Proxy& p = proxy(node);
    if (p.dropped)
        return;
    p.dropped = true;
    p.dropReason = reason;
    out.dropped.push_back(node);
    release(node);
    for (auto it = m_owner.begin(); it != m_owner.end();) {
        if (it->second != node) {
            ++it;
            continue;
        }
        out.lost.push_back(it->first);
        it = m_owner.erase(it);
    }
    std::erase_if(m_samples, [&node](const auto& s) { return s.first == node; });
    // a dispute it was part of may be over
    const auto open = m_disputes;
    for (const std::uint32_t i : open)
        settle(i, out);
}

bool Ed3kProxyPlan::refutes(const Own& o, const Commit& c)
{
    // §6.3: a fetch on the commitment's day or the next counts; a later one is inconclusive
    return o.proves && o.cv != c.cv && o.day >= c.day && o.day <= c.day + 1;
}

bool Ed3kProxyPlan::otherSite(const Proxy& a, const Proxy& b) const
{
    // unknown addresses never count as another site
    return a.node != b.node && !a.site.isEmpty() && !b.site.isEmpty() && a.site != b.site;
}

} // namespace eMule::ed3k
