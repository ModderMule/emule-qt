#include "add/BtAddSource.h"
#include "BtTrackerList.h"
#include "protocol/ED2KLink.h"

#include <libtorrent/error_code.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>

#include <QUrlQuery>

#include <algorithm>

namespace lt = libtorrent;

namespace eMule::bt {

namespace {

/// The decoded query items of a link after its '?'.
QList<std::pair<QString, QString>> queryOf(const QString& link)
{
    if (link.startsWith(QLatin1StringView("ed3k:"), Qt::CaseInsensitive))
        return eMule::ed3kLinkQuery(link).queryItems(QUrl::FullyDecoded);
    const qsizetype q = link.indexOf(QLatin1Char('?'));
    return q < 0 ? QList<std::pair<QString, QString>>{} : QUrlQuery(link.mid(q + 1)).queryItems(QUrl::FullyDecoded);
}

bool isEd3kFileLink(const QString& t)
{
    return t.startsWith(QLatin1StringView("ed3k:file?"), Qt::CaseInsensitive);
}

/// `bt` of an ed3k:file link: 40 or 64 hex; empty when absent or malformed.
QString btOf(const QString& link)
{
    for (const auto& [key, value] : queryOf(link)) {
        if (key != QLatin1StringView("bt"))
            continue;
        const bool hex = std::ranges::all_of(value, [](QChar c) { return c.isDigit() || (c.toLower() >= u'a' && c.toLower() <= u'f'); });
        if (hex && (value.size() == 40 || value.size() == 64))
            return value.toLower();
    }
    return {};
}

} // namespace

std::expected<lt::add_torrent_params, QString> BtAddSource::fromTorrentFile(const QByteArray& data)
{
    if (data.isEmpty())
        return std::unexpected(QStringLiteral("empty torrent file"));
    if (data.size() > kMaxTorrentFile)
        return std::unexpected(QStringLiteral("torrent file too large"));
    try {
        lt::add_torrent_params atp = lt::load_torrent_buffer(lt::span<char const>(data.constData(), static_cast<std::ptrdiff_t>(data.size())));
        if (!atp.ti || !atp.ti->is_valid())
            return std::unexpected(QStringLiteral("not a torrent file"));
        return atp;
    } catch (const lt::system_error& e) {
        return std::unexpected(QString::fromStdString(e.code().message()));
    } catch (const std::exception& e) {
        return std::unexpected(QString::fromUtf8(e.what()));
    }
}

std::expected<lt::add_torrent_params, QString> BtAddSource::fromMagnet(const QString& uri)
{
    if (!isBtMagnet(uri))
        return std::unexpected(QStringLiteral("not a BitTorrent magnet link"));
    QString magnet = uri.trimmed();
    if (isEd3kFileLink(magnet)) {
        // the infohash only; the link itself goes to the join (ed3kLinkOf)
        const QString bt = btOf(magnet);
        magnet = bt.size() == 40 ? QStringLiteral("magnet:?xt=urn:btih:") + bt : QStringLiteral("magnet:?xt=urn:btmh:1220") + bt;
        for (const auto& [key, value] : queryOf(uri.trimmed()))
            if (key == QLatin1StringView("dn"))
                magnet += QStringLiteral("&dn=") + QString::fromLatin1(QUrl::toPercentEncoding(value));
    }
    lt::error_code ec;
    lt::add_torrent_params atp = lt::parse_magnet_uri(magnet.toStdString(), ec);
    if (ec)
        return std::unexpected(QString::fromStdString(ec.message()));
    if (!atp.info_hashes.has_v1() && !atp.info_hashes.has_v2())
        return std::unexpected(QStringLiteral("magnet link without an infohash"));
    return atp;
}

bool BtAddSource::isBtMagnet(const QString& text)
{
    const QString t = text.trimmed();
    if (isEd3kFileLink(t))
        return !btOf(t).isEmpty();
    if (!t.startsWith(QLatin1StringView("magnet:?"), Qt::CaseInsensitive))
        return false;
    const QUrlQuery query(t.mid(8));
    for (const auto& [key, value] : query.queryItems(QUrl::FullyDecoded)) {
        if (key.compare(QLatin1StringView("xt"), Qt::CaseInsensitive) != 0 && !key.startsWith(QLatin1StringView("xt."), Qt::CaseInsensitive))
            continue;
        if (value.startsWith(QLatin1StringView("urn:btih:"), Qt::CaseInsensitive) || value.startsWith(QLatin1StringView("urn:btmh:"), Qt::CaseInsensitive))
            return true;
    }
    return false;
}

QString BtAddSource::ed3kLinkOf(const QString& uri)
{
    const QString t = uri.trimmed();
    if (isEd3kFileLink(t))
        return t;
    if (!t.startsWith(QLatin1StringView("magnet:?"), Qt::CaseInsensitive))
        return {};
    for (const auto& [key, value] : queryOf(t))
        if (key == QLatin1StringView("xs") && isEd3kFileLink(value))
            return value;
    return {};
}

bool BtAddSource::applyI2p(lt::add_torrent_params& atp, const BtSettings& s, std::optional<bool> i2pOnly,
                           I2pListWait* wait)
{
    // load_torrent_buffer moved the .torrent's trackers into atp.trackers
    const bool hasI2pTracker = std::ranges::any_of(atp.trackers, &BtAddSource::isI2pTracker);
    const bool asked = i2pOnly.value_or(s.i2pEnabled && s.i2pOnlyNew);
    const bool i2p = asked || hasI2pTracker;
    if (i2p)
        atp.flags |= lt::torrent_flags::i2p_torrent;
    const bool isPrivate = atp.ti && atp.ti->priv();
    if (!s.i2pEnabled || isPrivate || (!i2p && !s.i2pMixed))
        return i2p;
    // may be private: don't announce its hash to public trackers before metadata
    if (!atp.ti && !asked && !atp.trackers.empty()) {
        if (wait)
            wait->held = true;
        return i2p;
    }
    atp.tracker_tiers.resize(atp.trackers.size(), 0);
    for (const QString& url : s.i2pTrackers) {
        const std::string u = url.trimmed().toStdString();
        if (u.empty() || std::ranges::find(atp.trackers, u) != atp.trackers.end())
            continue;
        atp.trackers.push_back(u);
        atp.tracker_tiers.push_back(0);
        if (wait && !atp.ti)
            wait->added.push_back(u);
    }
    spreadI2pTiers(atp.trackers, atp.tracker_tiers);
    return i2p;
}

bool BtAddSource::applyDefaultTrackers(lt::add_torrent_params& atp, const BtSettings& s)
{
    if (s.defaultTrackers.isEmpty() || (atp.flags & lt::torrent_flags::i2p_torrent))
        return false;
    if (!atp.ti)
        return true;
    if (atp.ti->priv())
        return false;
    atp.tracker_tiers.resize(atp.trackers.size(), 0);
    QList<BtTrackerEntry> current;
    current.reserve(static_cast<qsizetype>(atp.trackers.size()));
    for (std::size_t i = 0; i < atp.trackers.size(); ++i)
        current.append({QString::fromStdString(atp.trackers[i]), atp.tracker_tiers[i]});
    const QList<BtTrackerEntry> out = editTrackerList(current, {s.defaultTrackers, {}, false, true});
    if (out.size() == current.size())
        return false;
    atp.trackers.clear();
    atp.tracker_tiers.clear();
    for (const BtTrackerEntry& e : out) {
        atp.trackers.push_back(e.url.toStdString());
        atp.tracker_tiers.push_back(e.tier);
    }
    // mixed mode: the I2P trackers stay after the clearnet ones
    spreadI2pTiers(atp.trackers, atp.tracker_tiers);
    return false;
}

bool BtAddSource::applyStopAfterMetadata(lt::add_torrent_params& atp, const BtSettings& s,
                                         std::optional<bool> stop)
{
    if (!stop.value_or(s.stopAfterMetadata))
        return false;
    if (atp.ti) {
        atp.flags |= lt::torrent_flags::paused;
        atp.flags &= ~lt::torrent_flags::auto_managed;
        return false;
    }
    atp.file_priorities.clear();
    atp.flags |= lt::torrent_flags::default_dont_download;
    return true;
}

bool BtAddSource::isI2pTracker(const std::string& url)
{
    QString host = QUrl(QString::fromStdString(url)).host();
    while (host.endsWith(u'.'))
        host.chop(1);
    return host.endsWith(QLatin1StringView(".i2p"), Qt::CaseInsensitive);
}

bool BtAddSource::spreadI2pTiers(const std::vector<std::string>& urls, std::vector<int>& tiers)
{
    tiers.resize(urls.size(), 0);
    int base = -1;   // highest clearnet tier
    for (std::size_t i = 0; i < urls.size(); ++i)
        if (!isI2pTracker(urls[i]))
            base = std::max(base, tiers[i]);
    bool changed = false;
    int next = base + 1;
    for (std::size_t i = 0; i < urls.size(); ++i) {
        if (!isI2pTracker(urls[i]))
            continue;
        const int tier = std::min(next++, 255);   // announce_entry::tier is a byte
        changed |= tiers[i] != tier;
        tiers[i] = tier;
    }
    return changed;
}

} // namespace eMule::bt
