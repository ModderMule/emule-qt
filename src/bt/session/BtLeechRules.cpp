#include "session/BtLeechRules.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace eMule::bt {

namespace {

[[nodiscard]] bool isMappedV4(const BtPeerAddress& a)
{
    return std::all_of(a.begin(), a.begin() + 10, [](quint8 b) { return b == 0; }) && a[10] == 0xff && a[11] == 0xff;
}

/// Azureus-style peer ID prefixes, compared without case
constexpr const char* kLeecherIds[] = {
    "-hp", "-xm", "-dt",   // traffic burners ("hp/torrent", ...)
    "-sd", "-xf", "-qd",   // Thunder, Xfplay, QQDownload
    "-bn", "-dl", "-ts",   // Baidu Netdisk, offline downloaders, TorrentStorm
    "-fg", "-tt", "-nx",   // FlashGet, TuoTu, Net Transport
};

struct ClientRule {
    const char16_t* text;
    bool prefix;   ///< else anywhere in the name
};
constexpr ClientRule kLeecherNames[] = {
    {u"hp/torrent", true},
    {u"hp ", true},
    {u"dt/torrent", true},
    {u"dt ", true},
    {u"xm/torrent", true},
    {u"xm ", true},
    {u"taipei-torrent", true},
    {u"rain 0.0.0", false},
    {u"cacao_torrent", false},
    {u"gopeed dev", true},
    {u"gopeed bt-", true},
    {u"xfplay", true},
    {u"stellarplayer", false},
    {u"flashget", false},
    {u"tudou", false},
    {u"torrentstorm", false},
    {u"qqdownload", false},
    {u"qbittorrent/3.3.15", true},   // the version the burners claim
    {u"github.com/thank423/trafficconsume", true},
};

} // namespace

BtPeerAddress mappedV4(quint32 ip)
{
    BtPeerAddress a{};
    a[10] = a[11] = 0xff;
    for (int i = 0; i < 4; ++i)
        a[static_cast<std::size_t>(12 + i)] = static_cast<quint8>(ip >> (24 - 8 * i));
    return a;
}

BtPeerAddress peerNet(BtPeerAddress a)
{
    if (!isMappedV4(a))
        std::fill(a.begin() + 7, a.end(), quint8{0});
    return a;
}

bool isLocalPeer(const BtPeerAddress& a)
{
    if (isMappedV4(a))
        return a[12] == 127 || a[12] == 10 || (a[12] == 172 && (a[13] & 0xf0) == 16)
               || (a[12] == 192 && a[13] == 168) || (a[12] == 169 && a[13] == 254);
    if (std::all_of(a.begin(), a.end() - 1, [](quint8 b) { return b == 0; }))
        return a[15] == 1;
    return (a[0] & 0xfe) == 0xfc || (a[0] == 0xfe && (a[1] & 0xc0) == 0x80);
}

BtAddressSet::BtAddressSet(const std::vector<BtIpRange4>& v4, const std::vector<BtIpRange6>& v6)
{
    m_ranges.reserve(v4.size() + v6.size());
    for (const BtIpRange4& r : v4)
        if (r.first <= r.last)
            m_ranges.push_back({mappedV4(r.first), mappedV4(r.last)});
    for (const BtIpRange6& r : v6)
        if (r.first <= r.last)
            m_ranges.push_back(r);
    std::ranges::sort(m_ranges, {}, &BtIpRange6::first);
    // overlaps joined: the lookup reads one range only
    std::size_t out = 0;
    for (std::size_t i = 1; i < m_ranges.size(); ++i) {
        if (m_ranges[i].first <= m_ranges[out].last)
            m_ranges[out].last = std::max(m_ranges[out].last, m_ranges[i].last);
        else
            m_ranges[++out] = m_ranges[i];
    }
    if (!m_ranges.empty())
        m_ranges.resize(out + 1);
}

bool BtAddressSet::contains(const BtPeerAddress& a) const
{
    const auto it = std::ranges::upper_bound(m_ranges, a, {}, &BtIpRange6::first);
    return it != m_ranges.begin() && a <= std::prev(it)->last;
}

QString leecherClient(QByteArrayView peerId, QStringView client, bool seeding)
{
    const QByteArray id = peerId.toByteArray().toLower();
    for (const char* prefix : kLeecherIds)
        if (id.startsWith(prefix))
            return QString::fromLatin1(prefix);
    if (id.contains("-rn0.0.0") || id.contains("cacao"))
        return QStringLiteral("peer ID");
    for (const ClientRule& r : kLeecherNames) {
        const QStringView text(r.text);
        if (r.prefix ? client.startsWith(text, Qt::CaseInsensitive) : client.contains(text, Qt::CaseInsensitive))
            return text.trimmed().toString();
    }
    if (id.startsWith("-xl") || client.startsWith(u"xunlei", Qt::CaseInsensitive)) {
        const bool sharing = id.startsWith("-xl0019") || id.startsWith("-xl0020") || client.contains(u"0.0.1.9")
                             || client.contains(u"0.0.2.0") || client.contains(u"0019") || client.contains(u"0020");
        if (!sharing || seeding)
            return QStringLiteral("xunlei");
    }
    return {};
}

BtProgressLedger::BtProgressLedger(qint64 totalSize, qint64 pieceLength, BtLeechLimits limits)
    : m_total(totalSize)
    , m_piece(std::max<qint64>(1, pieceLength))
    , m_limits(limits)
{
}

std::optional<BtProgressLedger::Finding> BtProgressLedger::update(const BtPeerAddress& net, quint64 conn, qint64 sent,
                                                                  std::optional<qint64> have, qint64 nowMs)
{
    if (m_total < m_limits.minTorrentSize)
        return std::nullopt;   // over before the progress is told
    auto it = m_records.find(net);
    if (it == m_records.end()) {
        if (sent <= 0)
            return std::nullopt;   // nothing taken: nothing to remember
        prune(nowMs);
        it = m_records.try_emplace(net).first;
    }
    Record& r = it->second;
    r.lastSeen = nowMs;
    r.sent += std::max<qint64>(0, sent);
    auto live = std::ranges::find(r.live, conn, &Live::conn);
    if (live == r.live.end()) {
        r.live.push_back({.conn = conn});
        live = std::prev(r.live.end());
        r.peak = std::max(r.peak, r.live.size());
    }
    live->sent += std::max<qint64>(0, sent);
    if (have)
        setHave(r, *live, std::min(*have, m_total), nowMs);
    const auto finding = judge(r, nowMs);
    if (finding)
        m_records.erase(it);   // counted anew after the ban
    return finding;
}

void BtProgressLedger::closed(const BtPeerAddress& net, quint64 conn, qint64 nowMs)
{
    const auto it = m_records.find(net);
    if (it == m_records.end())
        return;
    Record& r = it->second;
    const auto live = std::ranges::find(r.live, conn, &Live::conn);
    if (live == r.live.end())
        return;
    const auto have = live->have;
    const bool below = live->belowSince >= 0;
    r.live.erase(live);
    r.lastSeen = nowMs;
    if (!have)
        return;
    // others still here: it was another user behind the same address
    if (r.live.empty()) {
        r.departed = below ? std::max(r.departed, *have) : *have;   // left before it was clear which
    } else {
        r.retired += *have;
        if (below)
            r.retired += std::exchange(r.departed, 0);
    }
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void BtProgressLedger::setHave(Record& r, Live& live, qint64 have, qint64 nowMs) const
{
    // 7 %: pieces that failed their hash are dropped again
    const qint64 slack = std::max(m_total * 7 / 100, 2 * m_piece);
    if (live.have) {
        if (have < *live.have - slack) {
            ++r.rewinds;
            r.retired += *live.have;
        }
    }
    if (r.live.size() > 1) {
        if (live.belowSince >= 0)   // one more came: users behind one address, what each told adds up
            r.retired += std::exchange(r.departed, 0);
        live.belowSince = -1;
    } else if (!live.have || live.belowSince >= 0) {
        // started over, or another user of the address. Not at the first look: many clients
        // tell what they have piece by piece after the handshake
        const bool below = have < r.departed - slack;
        if (below && live.belowSince < 0)
            live.belowSince = nowMs;
        // certain after a while, or when it took much meanwhile; past the old progress, when
        // what it tells is what it took here. One that took nothing may only tell slowly
        const bool anew = below ? (live.sent > 0 && nowMs - live.belowSince >= m_limits.graceMs) || live.sent >= slack
                                : live.belowSince >= 0 && live.sent >= have / 2;
        if (anew) {
            ++r.rewinds;
            r.retired += std::exchange(r.departed, 0);   // its progress adds up from here
        }
        if (anew || !below)
            live.belowSince = -1;
    }
    live.have = have;
}

std::optional<BtProgressLedger::Finding> BtProgressLedger::judge(Record& r, qint64 nowMs) const
{
    qint64 here = 0;
    for (const Live& l : r.live)
        here += l.have.value_or(0);
    const qint64 reported = r.retired + std::max(r.departed, here);
    // unfinished pieces are not reported: 10 %, 8 pieces at least
    const qint64 slack = std::max(m_total / 10, 8 * m_piece);

    if (r.sent > m_total * 3 / 2 * static_cast<qint64>(std::max<std::size_t>(1, r.peak)) + slack)
        return Finding{Cheat::Excess, r.sent, reported};
    if (r.rewinds >= 2 && r.sent > slack)
        return Finding{Cheat::Rewind, r.sent, reported};

    // big torrents: 1 GiB taken and next to nothing reported is enough
    const bool coldStart = r.sent >= std::max<qint64>(qint64{1} << 30, 32 * m_piece) && reported < r.sent / 10;
    if (r.sent - reported <= slack && !coldStart) {
        r.suspectSince = -1;
        return std::nullopt;
    }
    if (r.suspectSince < 0)
        r.suspectSince = nowMs;   // a "have" may be on its way
    if (nowMs - r.suspectSince < m_limits.graceMs)
        return std::nullopt;
    return Finding{Cheat::Gap, r.sent, reported};
}

void BtProgressLedger::prune(qint64 nowMs)
{
    constexpr std::size_t kMaxRecords = 4096;
    constexpr qint64 kForgetMs = 24 * 3600 * 1000;
    if (m_records.size() < kMaxRecords)
        return;
    std::erase_if(m_records, [&](const auto& e) { return e.second.live.empty() && nowMs - e.second.lastSeen > kForgetMs; });
    if (m_records.size() < kMaxRecords)
        return;
    // still full: the one gone the longest
    auto oldest = m_records.end();
    for (auto it = m_records.begin(); it != m_records.end(); ++it)
        if (it->second.live.empty() && (oldest == m_records.end() || it->second.lastSeen < oldest->second.lastSeen))
            oldest = it;
    if (oldest != m_records.end())
        m_records.erase(oldest);
}

} // namespace eMule::bt
