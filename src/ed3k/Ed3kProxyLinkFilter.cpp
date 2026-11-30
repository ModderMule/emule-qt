#include "Ed3kProxyLinkFilter.h"

#include <QByteArray>
#include <QTimer>

#include <algorithm>
#include <utility>

namespace eMule::ed3k {

Ed3kProxyLinkFilter::Ed3kProxyLinkFilter(Engine engine, QObject* parent)
    : QObject(parent), m_engine(std::move(engine))
{
}

Ed3kProxyLinkFilter::~Ed3kProxyLinkFilter() = default;   // the engine may be gone already

void Ed3kProxyLinkFilter::setFilter(std::function<bool(const Key&)> refuses, std::function<bool()> any)
{
    m_refuses = std::move(refuses);
    m_any = std::move(any);
}

void Ed3kProxyLinkFilter::look(std::uint64_t ask, const Key& linkId)
{
    if (!active())
        return;
    cancel(ask);
    m_looks[ask].serial = ++m_serial;
    search(ask, "url", linkId);
}

void Ed3kProxyLinkFilter::finish(std::uint64_t ask, std::uint64_t size, const QString& checksum, int waitMs,
                                 std::function<void(bool)> done)
{
    if (!active()) {
        cancel(ask);
        return done(false);
    }
    Look& l = m_looks[ask];
    if (l.serial == 0)
        l.serial = ++m_serial;
    l.size = size;
    l.done = std::move(done);
    if (const auto id = checksumId(checksum))
        search(ask, id->first, id->second);
    const std::uint64_t serial = l.serial;
    settle(ask, waitMs <= 0);
    if (const auto it = m_looks.find(ask); it != m_looks.end() && it->second.serial == serial)
        QTimer::singleShot(waitMs, this, [this, ask, serial] {
            if (const auto at = m_looks.find(ask); at != m_looks.end() && at->second.serial == serial)
                settle(ask, true);
        });
}

void Ed3kProxyLinkFilter::cancel(std::uint64_t ask)
{
    const auto it = m_looks.find(ask);
    if (it == m_looks.end())
        return;
    for (const std::uint32_t s : it->second.searches)
        m_engine.end(s);
    m_looks.erase(it);
}

void Ed3kProxyLinkFilter::clear()
{
    while (!m_looks.empty())
        cancel(m_looks.begin()->first);
}

bool Ed3kProxyLinkFilter::found(std::uint32_t search)
{
    const auto it = std::ranges::find_if(m_looks, [search](const auto& l) { return l.second.searches.contains(search); });
    if (it == m_looks.end())
        return false;
    it->second.searches.erase(search);
    for (const Candidate& c : m_engine.take(search))
        if (m_refuses && m_refuses(c.root))
            it->second.judged.push_back(c.size);
    settle(it->first, false);
    return true;
}

std::optional<std::pair<std::string_view, std::vector<std::uint8_t>>> Ed3kProxyLinkFilter::checksumId(const QString& checksum)
{
    static constexpr std::array<std::pair<std::string_view, qsizetype>, 3> kSchemes{{{"md5", 16}, {"sha1", 20}, {"sha256", 32}}};
    const qsizetype colon = checksum.indexOf(QLatin1Char(':'));
    if (colon <= 0)
        return std::nullopt;
    const QByteArray scheme = checksum.left(colon).toLatin1();
    const QByteArray hex = checksum.mid(colon + 1).toLatin1();
    for (const auto& [name, len] : kSchemes) {
        if (scheme != QByteArrayView(name.data(), qsizetype(name.size())))
            continue;
        const QByteArray raw = QByteArray::fromHex(hex);
        if (hex.size() != 2 * len || raw.size() != len)
            return std::nullopt;
        return std::pair{name, std::vector<std::uint8_t>(raw.begin(), raw.end())};
    }
    return std::nullopt;
}

void Ed3kProxyLinkFilter::search(std::uint64_t ask, std::string_view scheme, std::span<const std::uint8_t> id)
{
    if (const auto s = m_engine.start(scheme, id))
        m_looks[ask].searches.insert(*s);
}

bool Ed3kProxyLinkFilter::refused(const Look& l)
{
    return std::ranges::any_of(l.judged, [&l](std::uint64_t size) { return size == 0 || size == l.size; });
}

void Ed3kProxyLinkFilter::settle(std::uint64_t ask, bool last)
{
    const auto it = m_looks.find(ask);
    if (it == m_looks.end() || !it->second.done)
        return;
    const bool no = refused(it->second);
    if (!no && !last && !it->second.searches.empty())
        return;
    const auto done = std::move(it->second.done);
    cancel(ask);
    done(no);
}

} // namespace eMule::ed3k
