#include "Ed3kProxyPlan.h"

#include <QHostAddress>
#include <QJsonArray>

#include <algorithm>
#include <functional>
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

Ed3kProxyPlan::Proxy& Ed3kProxyPlan::proxy(const From& from)
{
    Proxy& p = m_proxies[from];
    p.node = from.node;
    p.link = from.link;
    return p;
}

const Ed3kProxyPlan::Proxy* Ed3kProxyPlan::find(const From& from) const
{
    const auto it = m_proxies.find(from);
    return it == m_proxies.end() ? nullptr : &it->second;
}

bool Ed3kProxyPlan::droppedNode(const Node& node) const
{
    return std::ranges::any_of(m_proxies, [&node](const auto& p) { return p.first.node == node && p.second.dropped; });
}

int Ed3kProxyPlan::usable() const
{
    return int(std::ranges::count_if(m_proxies, [this](const auto& p) { return live(p.second); }));
}

std::uint32_t Ed3kProxyPlan::addLink(const Key& id)
{
    if (const auto at = linkOf(id))
        return *at;
    m_links.push_back({});
    m_links.back().id = id;
    return std::uint32_t(m_links.size() - 1);
}

std::optional<std::uint32_t> Ed3kProxyPlan::linkOf(const Key& id) const
{
    const auto it = std::ranges::find(m_links, id, &Link::id);
    return it == m_links.end() ? std::nullopt : std::optional(std::uint32_t(it - m_links.begin()));
}

Ed3kProxyPlan::Outcome Ed3kProxyPlan::setCheck(std::uint32_t link, std::uint64_t size, const QString& type, const QString& value,
                                               std::int64_t at)
{
    Outcome o;
    // one that left keeps the checksum it had
    if (link >= m_links.size() || m_links[link].state != LinkState::Active)
        return o;
    Link& l = m_links[link];
    l.size = size;
    if (!type.isEmpty() && !value.isEmpty()) {
        // the value held from the first Check to the last one that told it
        if (l.checkType == type && l.checkValue.compare(value, Qt::CaseInsensitive) == 0) {
            l.checkFrom = std::min(l.checkFrom, at);
            l.checkTo = std::max(l.checkTo, at);
        } else {
            l.checkType = type;
            l.checkValue = value;
            l.checkFrom = l.checkTo = at;
        }
    }
    // §7.1: differing checksums of one type are no mirrors, whatever else agrees
    const auto b = base();
    if (!b || out(*b))
        return o;
    for (std::uint32_t i = 0; i < m_links.size(); ++i)
        if (i != *b && m_links[i].state == LinkState::Active && owned(i) > 0 && otherChecksum(i, *b))
            leaveInto(i, LinkState::Out, QStringLiteral("another checksum at its hoster"), o);
    return o;
}

void Ed3kProxyPlan::setKad(std::uint32_t link, const Key& root, std::uint32_t sites)
{
    if (link < m_links.size()) {
        m_links[link].kadRoot = root;
        m_links[link].kadSites = sites;
    }
}

Ed3kProxyPlan::Shown Ed3kProxyPlan::shown(std::uint32_t a, std::uint32_t b) const
{
    if (a >= m_links.size() || b >= m_links.size() || out(a) || out(b) || otherChecksum(a, b))
        return Shown::No;
    if (a == b || (verified(a) && verified(b)))
        return Shown::Root;
    const Link& x = m_links[a];
    const Link& y = m_links[b];
    if (x.size > 0 && y.size > 0 && x.size != y.size)
        return Shown::No;
    if (sameChecksum(a, b))
        return Shown::Checksum;
    if (!m_kadDead && x.kadRoot && y.kadRoot && *x.kadRoot == *y.kadRoot && x.kadSites >= kAliasSites && y.kadSites >= kAliasSites)
        return Shown::Kad;
    return Shown::No;
}

bool Ed3kProxyPlan::usable(std::uint32_t link) const
{
    if (m_links.empty())
        return link == 0;
    if (link >= m_links.size() || m_links[link].state != LinkState::Active
        || (m_links[link].size > 0 && m_size > 0 && m_links[link].size != m_size && link != 0))
        return false;
    const auto b = base();
    if (!b)
        return link == 0 || shown(link, 0) != Shown::No;
    if (link == *b || trial(link) || compared(link))
        return true;
    for (std::uint32_t i = 0; i < m_links.size(); ++i)
        if ((i == *b || owned(i) > 0) && i != link && shown(link, i) != Shown::No)
            return true;
    return false;
}

bool Ed3kProxyPlan::compared(std::uint32_t link) const
{
    const auto b = base();
    if (!b || link == *b || verified(link))
        return true;
    for (std::uint32_t i = 0; i < m_links.size(); ++i)
        if (i != link && !out(i) && (i == *b || owned(i) > 0) && commitsEqual(i, link))
            return true;
    return false;
}

std::optional<std::uint32_t> Ed3kProxyPlan::base() const
{
    std::map<std::uint32_t, std::size_t> n;
    for (const auto& [i, f] : m_owner)
        ++n[f.link];
    if (n.empty())
        for (const auto& [i, fs] : m_flight)
            for (const From& f : fs)
                ++n[f.link];
    std::optional<std::uint32_t> best;
    for (const auto& [l, c] : n)
        if (!best || c > n[*best])
            best = l;
    return best;
}

std::optional<Ed3kProxyPlan::Key> Ed3kProxyPlan::kadOnly() const
{
    const auto b = base();
    if (!b || !mixed())
        return std::nullopt;
    for (std::uint32_t i = 0; i < m_links.size(); ++i) {
        if (i == *b || owned(i) == 0)
            continue;
        Shown best = Shown::No;
        for (std::uint32_t k = 0; k < m_links.size(); ++k)
            if (k != i && owned(k) > 0)
                best = std::max(best, shown(i, k));
        if (best <= Shown::Kad && m_links[i].kadRoot)
            return m_links[i].kadRoot;
    }
    return std::nullopt;
}

void Ed3kProxyPlan::planMirrors(const std::function<std::uint32_t(std::uint32_t)>& random, const std::set<From>& connected)
{
    if (m_links.size() < 2 || !m_known.empty())
        return;   // a root verifies the first piece
    staleSamples(connected);
    const auto b = base();
    if (!b)
        return;
    for (std::uint32_t l = 0; l < m_links.size(); ++l) {
        if (l == *b || !usable(l) || compared(l)
            || std::ranges::any_of(m_samples, [l](const auto& s) { return s.first.link == l; })
            || std::ranges::any_of(m_proxies, [l](const auto& p) { return p.first.link == l && !p.second.dropped && !p.second.commits.empty(); }))
            continue;
        std::vector<From> checkers;
        for (const From& f : connected)
            if (const Proxy* p = find(f); f.link == l && p && !p->dropped && p->resumable)
                checkers.push_back(f);
        if (checkers.empty())
            continue;
        const From c = checkers[random(std::uint32_t(checkers.size()))];
        std::vector<std::uint32_t> can;
        for (const auto& [i, o] : m_owner)
            if (const Proxy* p = find(o); o.link != l && o.node != c.node && p && p->commits.contains(i))
                can.push_back(i);
        if (!can.empty())
            m_samples.insert({c, can[random(std::uint32_t(can.size()))]});
    }
}

std::set<std::uint32_t> Ed3kProxyPlan::linkConflicts() const
{
    std::set<std::uint32_t> found;
    for (const std::uint32_t i : m_disputes) {
        std::map<std::uint32_t, std::set<Key>> byLink;
        std::set<Key> all;
        for (const auto& [f, p] : m_proxies)
            if (const auto c = p.commits.find(i); c != p.commits.end() && live(p)) {
                byLink[f.link].insert(c->second.cv);
                all.insert(c->second.cv);
            }
        if (all.size() > 1 && std::ranges::all_of(byLink, [](const auto& l) { return l.second.size() == 1; }))
            found.insert(i);
    }
    return found;
}

bool Ed3kProxyPlan::thirdSource(std::uint32_t index, const std::set<From>& connected) const
{
    std::set<std::uint32_t> parties;
    for (const auto& [f, p] : m_proxies)
        if (live(p) && p.commits.contains(index))
            parties.insert(f.link);
    return std::ranges::any_of(connected, [&](const From& f) {
        const Proxy* p = find(f);
        return p && live(*p) && p->resumable && parties.contains(f.link) && !p->commits.contains(index);
    });
}

Ed3kProxyPlan::Outcome Ed3kProxyPlan::splitAt(std::uint32_t index)
{
    Outcome o;
    std::map<std::uint32_t, Key> said;
    for (const auto& [f, p] : m_proxies)
        if (const auto c = p.commits.find(index); c != p.commits.end() && live(p))
            said[f.link] = c->second.cv;
    if (said.size() < 2)
        return o;
    // the judged one, else one a checksum will prove, else the one with more pieces
    const auto own = m_own.find(index);
    const auto score = [&](std::uint32_t l) {
        const bool judged = own != m_own.end() && proves(own->second, l) && own->second.cv == said.at(l);
        const bool strong = l < m_links.size() && strongHash(m_links[l].checkType, m_links[l].checkValue);
        return std::tuple(judged, strong, owned(l));
    };
    std::uint32_t keep = said.begin()->first;
    for (const auto& [l, cv] : said)
        if (score(l) > score(keep))
            keep = l;
    for (const auto& [l, cv] : said)
        if (cv != said.at(keep))
            leaveInto(l, LinkState::Out, QStringLiteral("other bytes than the other links"), o);
    // a link only compared with one that went
    for (std::uint32_t l = 0; l < m_links.size(); ++l)
        if (l != keep && !out(l) && owned(l) > 0 && !said.contains(l) && shown(l, keep) < Shown::Checksum && !commitsEqual(l, keep))
            leaveInto(l, LinkState::Out, QStringLiteral("not compared with the link kept"), o);
    return o;
}

Ed3kProxyPlan::Outcome Ed3kProxyPlan::splitWhole()
{
    Outcome o;
    if (!mixed())
        return o;
    // a link's pieces stand when another source of the same link sent them too
    for (const auto& [i, f] : m_owner) {
        const Proxy* p = find(f);
        if (!p || !live(*p))
            continue;
        const bool own = std::ranges::any_of(m_own, [&](const auto& x) {
            const auto c = p->commits.find(x.first);
            return proves(x.second, f.link) && c != p->commits.end() && c->second.cv == x.second.cv;
        });
        const bool other = std::ranges::any_of(p->commits, [&](const auto& c) {
            return std::ranges::any_of(m_proxies, [&](const auto& q) {
                const auto qc = q.second.commits.find(c.first);
                return q.first.link == f.link && live(q.second) && otherSite(*p, q.second) && qc != q.second.commits.end()
                    && qc->second.cv == c.second.cv;
            });
        });
        if (!own && !other)
            return o;
    }
    const std::uint32_t keep = base().value_or(0);
    for (std::uint32_t l = 0; l < m_links.size(); ++l)
        if (l != keep && !out(l) && (owned(l) > 0 || m_links[l].state == LinkState::Active))
            leaveInto(l, LinkState::Out, QStringLiteral("the files are not the same"), o);
    return o;
}

Ed3kProxyPlan::Outcome Ed3kProxyPlan::leave(std::uint32_t link, bool keep, const QString& why)
{
    Outcome o;
    if (link < m_links.size())
        leaveInto(link, keep ? LinkState::Left : LinkState::Out, why, o);
    return o;
}

bool Ed3kProxyPlan::mixed() const
{
    return !m_owner.empty() && std::ranges::any_of(m_owner, [this](const auto& o) { return o.second.link != m_owner.begin()->second.link; });
}

std::optional<std::uint32_t> Ed3kProxyPlan::next(const From& from, std::uint32_t focus)
{
    const Proxy* p = find(from);
    const std::uint32_t count = pieceCount();
    if (!p || p->dropped || count == 0 || !usable(from.link))
        return std::nullopt;
    const auto missing = [this](std::uint32_t i) {
        return !m_owner.contains(i) && !inFlight(i) && !(m_elsewhere && m_elsewhere(i));
    };
    const auto take = [this, &from](std::uint32_t i) {
        m_flight[i].insert(from);
        return std::optional(i);
    };
    if (!p->resumable) {
        // whole from this one proxy in order: nothing of another's may be on disk
        if (std::ranges::any_of(m_owner, [&from](const auto& o) { return o.second != from; })
            || std::ranges::any_of(m_flight, [&from](const auto& f) { return f.second.size() > f.second.count(from); }))
            return std::nullopt;
        for (std::uint32_t i = 0; i < count; ++i)
            if (!p->pieces.contains(i) && !m_flight.contains(i))
                return take(i);
        return std::nullopt;
    }
    // a sample only after pieces of its own: it looks like any other ask
    const auto asked = [this, &from](std::uint32_t i) {
        const auto f = m_flight.find(i);
        return f != m_flight.end() && f->second.contains(from);
    };
    // §7.1: of a link not compared yet that sample alone
    const bool known = compared(from.link);
    if (!p->pieces.empty() || whole() || !known)
        for (const auto& [checker, i] : m_samples)
            if (checker == from && !asked(i))
                return take(i);
    for (const std::uint32_t i : m_disputes) {
        const bool party = known || std::ranges::any_of(m_proxies, [&](const auto& x) {
            return x.first.link == from.link && live(x.second) && x.second.commits.contains(i);
        });
        // one the own account fetches now costs nothing
        if (party && !m_ownPlanned.contains(i) && !p->commits.contains(i) && !asked(i))
            return take(i);
    }
    if (!known && !trial(from.link))
        return std::nullopt;
    const std::uint32_t first = std::min(focus, count - 1);
    for (std::uint32_t k = 0; k < count; ++k)
        if (const std::uint32_t i = (first + k) % count; missing(i))
            return take(i);
    return std::nullopt;
}

void Ed3kProxyPlan::release(const From& from)
{
    for (auto it = m_flight.begin(); it != m_flight.end();) {
        it->second.erase(from);
        it = it->second.empty() ? m_flight.erase(it) : std::next(it);
    }
}

bool Ed3kProxyPlan::inFlight(std::uint32_t index) const
{
    return m_flight.contains(index);
}

bool Ed3kProxyPlan::wantsBytes(const From& from, std::uint32_t index) const
{
    if (m_owner.contains(index) || (m_elsewhere && m_elsewhere(index)))
        return false;
    const auto f = m_flight.find(index);
    return f != m_flight.end() && f->second.size() == 1 && f->second.contains(from);
}

Ed3kProxyPlan::Outcome Ed3kProxyPlan::commit(const From& from, const Commit& c)
{
    Outcome out;
    Proxy& p = proxy(from);
    if (const auto it = p.commits.find(c.index); it != p.commits.end()) {
        if (it->second.cv != c.cv) {
            dropInto(from.node, QStringLiteral("two commitments for one piece"), out);
            return out;
        }
        if (it->second.blocks.empty())
            it->second.blocks = c.blocks;
        return out;
    }
    // the first piece of a link nothing shows yet, under a proven root: another file, nobody lied
    const bool first = from.link > 0 && !m_known.empty() && m_links.size() > from.link && !verified(from.link)
        && std::ranges::none_of(m_proxies, [&from](const auto& x) { return x.first.link == from.link && !x.second.commits.empty(); });
    p.commits[c.index] = c;
    if (first && c.index < m_known.size() && m_known[c.index] != c.cv) {
        leaveInto(from.link, LinkState::Out, QStringLiteral("another file than the root's"), out);
        return out;
    }
    settle(c.index, out);
    return out;
}

void Ed3kProxyPlan::got(const From& from, std::uint32_t index, bool written)
{
    Proxy& p = proxy(from);
    p.pieces.insert(index);
    if (const auto it = p.commits.find(index); it != p.commits.end())
        it->second.blocks.clear();   // only checks blocks to come
    if (written && !m_owner.contains(index))
        m_owner[index] = from;
    m_samples.erase({from, index});
    if (const auto f = m_flight.find(index); f != m_flight.end()) {
        f->second.erase(from);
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

void Ed3kProxyPlan::planSamples(const std::function<std::uint32_t(std::uint32_t)>& random, const std::set<From>& connected,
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
    staleSamples(connected);
    for (const auto& [from, p] : m_proxies) {
        if (!live(p) || !p.resumable)
            continue;
        std::vector<std::uint32_t> free;
        std::uint32_t checked = 0;
        for (const auto& [i, o] : m_owner) {
            if (o != from || !p.commits.contains(i))
                continue;
            bool seen = m_ownPlanned.contains(i) || std::ranges::any_of(m_samples, [i](const auto& s) { return s.second == i; });
            // an inconclusive own fetch compared nothing
            if (const auto f = m_own.find(i); f != m_own.end())
                seen = seen || f->second.cv == p.commits.at(i).cv;
            for (const auto& [on, op] : m_proxies)
                seen = seen || (live(op) && op.commits.contains(i) && otherSite(p, op));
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
                // one just got can be decided whatever its day (§6.3)
                if (std::max(std::int64_t(p.commits.at(i).day), p.commits.at(i).at / 86'400) + 1 >= today)
                    fresh.push_back(i);
            const auto& pool = fresh.empty() ? can : fresh;
            if (pool.empty())
                break;
            const std::uint32_t i = pool[random(std::uint32_t(pool.size()))];
            m_ownPlanned.insert(i);
            std::erase(free, i);
            ++checked;
        }
        std::vector<From> checkers;
        for (const auto& [on, op] : m_proxies)
            if (live(op) && op.resumable && connected.contains(on) && otherSite(p, op) && usable(on.link) && compared(on.link))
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
        if (const auto c = p.commits.find(index); c != p.commits.end() && live(p) && proves(o, n.link) && c->second.cv != o.cv
            && c->second.day == o.day + 1)
            liars.push_back(n.node);
    for (const Node& n : liars)
        dropInto(n, QLatin1StringView(kOwnDiffers), out);
    settle(index, out);
    return out;
}

bool Ed3kProxyPlan::ownSampled(const From& from) const
{
    const Proxy* p = find(from);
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
            if (const auto c = p.commits.find(i); live(p) && c != p.commits.end() && c->second.cv != o.cv)
                ++n;
    return n;
}

std::optional<bool> Ed3kProxyPlan::ownAgrees(const std::vector<Key>& cvs, std::uint32_t link) const
{
    std::optional<bool> out;
    for (const auto& [i, o] : m_own) {
        if (i >= cvs.size() || !proves(o, link))
            continue;
        if (cvs[i] != o.cv)
            return false;
        out = true;
    }
    return out;
}

bool Ed3kProxyPlan::ownFits(const std::vector<Key>& cvs) const
{
    return std::ranges::any_of(m_own, [&](const auto& o) {
        return o.second.link && proves(o.second, 0) && o.first < cvs.size() && cvs[o.first] == o.second.cv && std::ranges::any_of(m_proxies, [&](const auto& p) {
                   return live(p.second) && p.second.commits.contains(o.first);
               });
    });
}

bool Ed3kProxyPlan::sampled(const From& from) const
{
    const Proxy* p = find(from);
    if (!p)
        return false;
    if (ownSampled(from))
        return true;
    for (const auto& [i, c] : p->commits)
        for (const auto& [on, op] : m_proxies)
            if (const auto oc = op.commits.find(i);
                live(op) && oc != op.commits.end() && oc->second.cv == c.cv && otherSite(*p, op))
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
    return it == m_owner.end() ? std::nullopt : std::optional(it->second.node);
}

std::optional<Ed3kProxyPlan::From> Ed3kProxyPlan::ownerFrom(std::uint32_t index) const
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
    m_known = cvs;
    std::set<std::uint32_t> agree;
    std::set<std::uint32_t> differ;
    for (const auto& [from, p] : m_proxies)
        if (live(p))
            for (const auto& [i, c] : p.commits)
                if (i < cvs.size())
                    (cvs[i] == c.cv ? agree : differ).insert(from.link);
    // a mirror that agrees nowhere while another link does is another file: nobody lied
    for (const std::uint32_t l : differ)
        if (!agree.contains(l) && !agree.empty() && l < m_links.size())
            leaveInto(l, LinkState::Out, QStringLiteral("another file than the root's"), out);
    std::vector<Node> liars;
    for (const auto& [from, p] : m_proxies)
        if (live(p) && std::ranges::any_of(p.commits, [&cvs](const auto& c) {
                return c.first < cvs.size() && cvs[c.first] != c.second.cv;
            }))
            liars.push_back(from.node);
    for (const Node& n : liars)
        dropInto(n, QStringLiteral("commitment differs from the verified root"), out);
    m_disputes.clear();
    return out;
}

std::uint64_t Ed3kProxyPlan::bytesFrom(const Node& node) const
{
    std::uint64_t n = 0;
    for (const auto& [from, p] : m_proxies)
        if (from.node == node)
            n += bytesOf(from);
    return n;
}

std::uint64_t Ed3kProxyPlan::bytesOf(const From& from) const
{
    const Proxy* p = find(from);
    std::uint64_t n = 0;
    if (p && live(*p))
        for (const std::uint32_t i : p->pieces)
            n += pieceLen(i);
    return n;
}

QString Ed3kProxyPlan::agreedChecksum() const
{
    for (const auto& [a, pa] : m_proxies)
        for (const auto& [b, pb] : m_proxies)
            if (a < b && live(pa) && live(pb) && !pa.checksum.isEmpty()
                && pa.checksum.compare(pb.checksum, Qt::CaseInsensitive) == 0 && otherSite(pa, pb))
                return pa.checksum;
    return {};
}

std::vector<std::uint8_t> Ed3kProxyPlan::haveBits(const From& from) const
{
    std::vector<std::uint8_t> bits((pieceCount() + 7) / 8, 0);
    if (const Proxy* p = find(from))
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
    m_known.clear();
    m_kadDead = false;
    m_size = 0;
    for (Link& l : m_links) {
        const Key id = l.id;
        l = {};
        l.id = id;
    }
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
    for (const auto& [from, p] : m_proxies) {
        QJsonArray pieces;
        for (const std::uint32_t i : p.pieces)
            pieces.append(qint64(i));
        QJsonArray commits;
        for (const auto& [i, c] : p.commits) {
            QJsonObject co{{QStringLiteral("i"), qint64(i)},
                           {QStringLiteral("day"), qint64(c.day)},
                           {QStringLiteral("cv"), hexOf(c.cv)},
                           {QStringLiteral("sig"), QString::fromLatin1(c.sig.toBase64())}};
            if (c.at > 0)
                co.insert(QStringLiteral("at"), qint64(c.at));
            if (!c.blocks.empty()) {
                QByteArray raw;
                for (const Key& b : c.blocks)
                    raw.append(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
                co.insert(QStringLiteral("b"), QString::fromLatin1(raw.toBase64()));
            }
            commits.append(co);
        }
        QJsonObject o{{QStringLiteral("node"), hexOf(from.node)},
                      {QStringLiteral("floor"), qint64(p.floor)},
                      {QStringLiteral("resumable"), p.resumable},
                      {QStringLiteral("pieces"), pieces},
                      {QStringLiteral("commits"), commits},
                      {QStringLiteral("paid"), qint64(p.paid)}};
        if (from.link > 0)
            o.insert(QStringLiteral("link"), qint64(from.link));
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
        owners.append(n.link > 0 ? QJsonArray{qint64(i), hexOf(n.node), qint64(n.link)} : QJsonArray{qint64(i), hexOf(n.node)});
    QJsonObject out{{QStringLiteral("size"), qint64(m_size)},
                    {QStringLiteral("proxies"), proxies},
                    {QStringLiteral("owners"), owners}};
    if (!m_own.empty()) {
        QJsonArray own;
        for (const auto& [i, o] : m_own)
            own.append(QJsonObject{{QStringLiteral("i"), qint64(i)},
                                   {QStringLiteral("time"), qint64(o.time)},
                                   {QStringLiteral("day"), qint64(o.day)},
                                   {QStringLiteral("cv"), hexOf(o.cv)},
                                   {QStringLiteral("proves"), o.proves},
                                   {QStringLiteral("link"), o.link},
                                   {QStringLiteral("at"), qint64(o.at)}});
        out.insert(QStringLiteral("own"), own);
    }
    QJsonArray links;
    for (const Link& l : m_links) {
        QJsonObject lo{{QStringLiteral("id"), hexOf(l.id)}};
        if (l.state != LinkState::Active) {
            lo.insert(QStringLiteral("state"), int(l.state));
            lo.insert(QStringLiteral("why"), l.why);
        }
        if (l.size > 0)
            lo.insert(QStringLiteral("size"), qint64(l.size));
        if (!l.checkValue.isEmpty())
            lo.insert(QStringLiteral("check"), QJsonArray{l.checkType, l.checkValue, qint64(l.checkFrom), qint64(l.checkTo)});
        if (l.kadRoot)
            lo.insert(QStringLiteral("kad"), QJsonArray{hexOf(*l.kadRoot), qint64(l.kadSites)});
        links.append(lo);
    }
    if (!links.isEmpty())
        out.insert(QStringLiteral("links"), links);
    if (m_kadDead)
        out.insert(QStringLiteral("kadDead"), true);
    return out;
}

Ed3kProxyPlan Ed3kProxyPlan::fromJson(const QJsonObject& o)
{
    Ed3kProxyPlan plan;
    plan.setSize(std::uint64_t(std::max<qint64>(0, o.value(QStringLiteral("size")).toInteger())));
    const std::uint32_t count = plan.pieceCount();
    for (const QJsonValue& v : o.value(QStringLiteral("links")).toArray()) {
        const QJsonObject lo = v.toObject();
        Link l;
        l.id = arrayOf<32>(lo.value(QStringLiteral("id")).toString()).value_or(Key{});
        l.state = LinkState(std::clamp(lo.value(QStringLiteral("state")).toInt(), 0, int(LinkState::Out)));
        l.why = lo.value(QStringLiteral("why")).toString();
        l.size = std::uint64_t(std::max<qint64>(0, lo.value(QStringLiteral("size")).toInteger()));
        const QJsonArray check = lo.value(QStringLiteral("check")).toArray();
        l.checkType = check.at(0).toString();
        l.checkValue = check.at(1).toString();
        l.checkFrom = check.at(2).toInteger();
        l.checkTo = check.at(3).toInteger();
        const QJsonArray kad = lo.value(QStringLiteral("kad")).toArray();
        l.kadRoot = arrayOf<32>(kad.at(0).toString());
        l.kadSites = std::uint32_t(std::clamp<qint64>(kad.at(1).toInteger(), 0, 255));
        plan.m_links.push_back(std::move(l));
    }
    plan.m_kadDead = o.value(QStringLiteral("kadDead")).toBool();
    for (const QJsonValue& v : o.value(QStringLiteral("proxies")).toArray()) {
        const QJsonObject po = v.toObject();
        const auto node = nodeFromHex(po.value(QStringLiteral("node")).toString());
        const auto link = std::uint32_t(std::max<qint64>(0, po.value(QStringLiteral("link")).toInteger()));
        if (!node || (link > 0 && link >= plan.m_links.size()))
            continue;
        Proxy& p = plan.proxy({*node, link});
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
            c.at = co.value(QStringLiteral("at")).toInteger();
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
        const auto link = std::uint32_t(std::max<qint64>(0, a.at(2).toInteger()));
        const Proxy* p = node ? plan.find({*node, link}) : nullptr;
        if (p && plan.live(*p) && i >= 0 && p->pieces.contains(std::uint32_t(i)))
            plan.m_owner[std::uint32_t(i)] = {*node, link};
    }
    for (const QJsonValue& v : o.value(QStringLiteral("own")).toArray()) {
        const QJsonObject oo = v.toObject();
        const auto cv = arrayOf<32>(oo.value(QStringLiteral("cv")).toString());
        const qint64 i = oo.value(QStringLiteral("i")).toInteger(-1);
        if (cv && i >= 0 && i < qint64(count))
            plan.m_own[std::uint32_t(i)] = {*cv, std::uint32_t(oo.value(QStringLiteral("day")).toInteger()),
                                            oo.value(QStringLiteral("proves")).toBool(), oo.value(QStringLiteral("link")).toBool(),
                                            std::uint32_t(std::max<qint64>(0, oo.value(QStringLiteral("at")).toInteger())),
                                            oo.value(QStringLiteral("time")).toInteger()};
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

bool Ed3kProxyPlan::strongHash(const QString& type, const QString& value)
{
    // ≥ 128 bits in hex, and no CRC
    return !type.isEmpty() && !type.startsWith(u"crc", Qt::CaseInsensitive) && !type.startsWith(u"adler", Qt::CaseInsensitive)
        && value.trimmed().size() >= 32;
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
            if (const auto c = p.commits.find(index); c != p.commits.end() && live(p) && refutes(o->second, n.link, c->second))
                liars.push_back(n.node);
        for (const Node& n : liars)
            dropInto(n, QLatin1StringView(kOwnDiffers), out);
    }
    // value → the proxies that committed it; the sites behind it
    std::map<Key, std::vector<const Proxy*>> votes;
    for (const auto& [n, p] : m_proxies)
        if (const auto c = p.commits.find(index); c != p.commits.end() && live(p))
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
    bool stands = false;
    for (const auto& [cv, v] : votes)
        if (cv != winner)
            for (const Proxy* p : v) {
                // §7.1: only a source of its own link blames a proxy, else the links differ
                if (std::ranges::any_of(votes[winner], [&](const Proxy* w) { return w->link == p->link && otherSite(*w, *p); }))
                    liars.push_back(p->node);
                else
                    stands = true;
            }
    if (stands)
        m_disputes.insert(index);
    for (const Node& n : liars)
        dropInto(n, QStringLiteral("other bytes than two proxies of other sites"), out);
}

void Ed3kProxyPlan::dropInto(const Node& node, const QString& reason, Outcome& out)
{
    // on every link
    bool any = false;
    for (auto& [from, p] : m_proxies)
        if (from.node == node && !p.dropped) {
            any = p.dropped = true;
            p.dropReason = reason;
            release(from);
        }
    if (!any)
        return;
    out.dropped.push_back(node);
    loseOwned([&node](const From& f) { return f.node == node; }, out);
    std::erase_if(m_samples, [&node](const auto& s) { return s.first.node == node; });
    // a dispute it was part of may be over
    const auto open = m_disputes;
    for (const std::uint32_t i : open)
        settle(i, out);
}

void Ed3kProxyPlan::leaveInto(std::uint32_t link, LinkState state, const QString& why, Outcome& out)
{
    if (link >= m_links.size() || m_links[link].state == LinkState::Out || m_links[link].state == state)
        return;
    m_links[link].state = state;
    m_links[link].why = why;
    std::vector<From> mine;
    for (const auto& [from, p] : m_proxies)
        if (from.link == link)
            mine.push_back(from);
    for (const From& f : mine)
        release(f);
    std::erase_if(m_samples, [link](const auto& s) { return s.first.link == link; });
    if (state == LinkState::Out) {
        loseOwned([link](const From& f) { return f.link == link; }, out);
        // bought again elsewhere, perhaps at one that stays
        for (auto& [from, p] : m_proxies)
            if (from.link == link)
                p.pieces.clear();
    }
    out.left.push_back(link);
    const auto open = m_disputes;
    for (const std::uint32_t i : open)
        settle(i, out);
}

void Ed3kProxyPlan::loseOwned(const std::function<bool(const From&)>& which, Outcome& out)
{
    for (auto it = m_owner.begin(); it != m_owner.end();) {
        if (!which(it->second)) {
            ++it;
            continue;
        }
        out.lost.push_back(it->first);
        it = m_owner.erase(it);
    }
}

void Ed3kProxyPlan::staleSamples(const std::set<From>& connected)
{
    std::erase_if(m_samples, [&](const auto& s) {
        const Proxy* c = find(s.first);
        return !c || !live(*c) || !connected.contains(s.first);
    });
}

bool Ed3kProxyPlan::live(const Proxy& p) const
{
    return !p.dropped && !out(p.link);
}

bool Ed3kProxyPlan::out(std::uint32_t link) const
{
    return link < m_links.size() && m_links[link].state == LinkState::Out;
}

bool Ed3kProxyPlan::verified(std::uint32_t link) const
{
    return !m_known.empty() && std::ranges::any_of(m_proxies, [&](const auto& p) {
        return p.first.link == link && live(p.second) && std::ranges::any_of(p.second.commits, [&](const auto& c) {
                   return c.first < m_known.size() && m_known[c.first] == c.second.cv;
               });
    });
}

std::size_t Ed3kProxyPlan::owned(std::uint32_t link) const
{
    return std::size_t(std::ranges::count_if(m_owner, [link](const auto& o) { return o.second.link == link; }));
}

bool Ed3kProxyPlan::trial(std::uint32_t link) const
{
    return !m_known.empty() && link < m_links.size() && m_links[link].state == LinkState::Active
        && std::ranges::none_of(m_proxies, [link](const auto& p) { return p.first.link == link && !p.second.commits.empty(); })
        && std::ranges::none_of(m_flight, [link](const auto& f) {
               return std::ranges::any_of(f.second, [link](const From& x) { return x.link == link; });
           });
}

bool Ed3kProxyPlan::commitsEqual(std::uint32_t a, std::uint32_t b) const
{
    // a piece got from both
    for (const auto& [from, p] : m_proxies) {
        if (from.link != b || !live(p))
            continue;
        for (const std::uint32_t i : p.pieces)
            for (const auto& [of, op] : m_proxies)
                if (const auto c = op.commits.find(i); of.link == a && live(op) && of.node != from.node && op.pieces.contains(i)
                    && c != op.commits.end() && p.commits.contains(i) && c->second.cv == p.commits.at(i).cv)
                    return true;
    }
    return false;
}

bool Ed3kProxyPlan::sameChecksum(std::uint32_t a, std::uint32_t b) const
{
    if (a == b)
        return true;
    if (a >= m_links.size() || b >= m_links.size())
        return false;
    const Link& x = m_links[a];
    const Link& y = m_links[b];
    return x.checkType == y.checkType && strongHash(x.checkType, x.checkValue) && x.checkValue.compare(y.checkValue, Qt::CaseInsensitive) == 0
        && x.checkFrom <= y.checkTo + kChecksApartS && y.checkFrom <= x.checkTo + kChecksApartS;
}

bool Ed3kProxyPlan::otherChecksum(std::uint32_t a, std::uint32_t b) const
{
    if (a == b || a >= m_links.size() || b >= m_links.size())
        return false;
    const Link& x = m_links[a];
    const Link& y = m_links[b];
    return !x.checkValue.isEmpty() && x.checkType == y.checkType && !y.checkValue.isEmpty()
        && x.checkValue.compare(y.checkValue, Qt::CaseInsensitive) != 0;
}

bool Ed3kProxyPlan::proves(const Own& o, std::uint32_t link) const
{
    return (o.proves || o.link) && sameChecksum(o.at, link);
}

bool Ed3kProxyPlan::refutes(const Own& o, std::uint32_t link, const Commit& c) const
{
    if (!proves(o, link) || o.cv == c.cv)
        return false;
    // §6.3: a fetch on the commitment's day or the next counts; a later one is inconclusive
    if (o.day >= c.day && o.day <= c.day + 1)
        return true;
    // a store piece's day is the proxy's claim: for this node its own fetch within 24 h of the piece
    // decides, unless the proxy told the file was replaced
    return o.time > 0 && c.at > 0 && o.time >= c.at && o.time - c.at <= kOwnDecidesS
        && (link >= m_links.size() || m_links[link].state == LinkState::Active);
}

bool Ed3kProxyPlan::otherSite(const Proxy& a, const Proxy& b) const
{
    // unknown addresses never count as another site
    return a.node != b.node && !a.site.isEmpty() && !b.site.isEmpty() && a.site != b.site;
}

} // namespace eMule::ed3k
