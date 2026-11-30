#include "Ed3kProxyBudget.h"

#include <QTimeZone>

#include <algorithm>

namespace eMule::ed3k {

std::uint64_t Ed3kProxyBudget::sellMax(const Limits& l, const Traffic& t)
{
    if (t.unlimited || t.max <= 0)
        return l.fallbackCap;
    const int pct = std::clamp(l.sharePct, 0, 100);
    return std::uint64_t(t.max) / 100 * std::uint64_t(pct) + std::uint64_t(t.max) % 100 * std::uint64_t(pct) / 100;
}

std::uint64_t Ed3kProxyBudget::sellToday(const QString& site, const Limits& l, const Traffic& t, const QDateTime& now) const
{
    const std::uint64_t max = sellMax(l, t);
    const std::uint64_t done = sold(site, now);
    std::uint64_t out = max > done ? max - done : 0;
    // trafficLeft known: the user's reserve stays
    if (!t.unlimited && t.left >= 0) {
        // and what was fetched since it was read is gone from it
        const auto it = m_sites.constFind(site);
        const std::uint64_t off = l.reserve + (it == m_sites.cend() ? 0 : it->fetched);
        out = std::min(out, std::uint64_t(t.left) > off ? std::uint64_t(t.left) - off : 0);
    }
    return out;
}

std::uint64_t Ed3kProxyBudget::quota(const QString& site, const Limits& l, const Traffic& t, const QDateTime& now,
                                     std::uint64_t promised) const
{
    const std::uint64_t today = sellToday(site, l, t, now);
    return today > promised ? (today - promised) / kPiece * kPiece : 0;
}

std::uint64_t Ed3kProxyBudget::sold(const QString& site, const QDateTime& now) const
{
    const auto it = m_sites.constFind(site);
    return it == m_sites.cend() || it->day != dayOf(site, now) ? 0 : it->sold;
}

void Ed3kProxyBudget::addSold(const QString& site, std::uint64_t bytes, const QDateTime& now)
{
    const QString today = dayOf(site, now);
    Site& d = m_sites[site];
    if (d.day != today) {
        d.day = today;
        d.sold = 0;
    }
    d.sold += bytes;
    d.fetched += bytes;
}

void Ed3kProxyBudget::addFetched(const QString& site, std::uint64_t bytes)
{
    m_sites[site].fetched += bytes;
}

void Ed3kProxyBudget::trafficRead(const QString& site)
{
    if (const auto it = m_sites.find(site); it != m_sites.end())
        it->fetched = 0;
}

qint64 Ed3kProxyBudget::nextDay(const QString& site, const QDateTime& now) const
{
    if (const auto it = m_sites.constFind(site); it != m_sites.cend() && it->refillAt > 0) {
        const qint64 at = now.toSecsSinceEpoch();
        const qint64 days = std::max<qint64>(0, at - it->refillAt) / 86400;
        return it->refillAt + (days + 1) * 86400;
    }
    const QDateTime local = now.toLocalTime();
    return QDateTime(local.date().addDays(1), QTime(0, 0), QTimeZone::LocalTime).toSecsSinceEpoch();
}

bool Ed3kProxyBudget::observe(const QString& site, const Traffic& t, const QDateTime& now)
{
    if (t.unlimited || t.max <= 0 || t.left < 0)
        return false;
    const qint64 at = now.toSecsSinceEpoch();
    const auto it = m_sites.find(site);
    if (it == m_sites.end() && t.noRefill)
        return false;
    Site& s = it == m_sites.end() ? m_sites[site] : *it;
    // back at (nearly) the full quota from clearly below it, the quota itself unchanged; a rise
    // over hours could be a rolling window or several refills
    const bool refilled = !t.noRefill && s.readAt > 0 && at - s.readAt <= kRefillWindowS && s.readMax == t.max
                          && s.readLeft >= 0 && s.readLeft <= t.max / 10 * 9 && t.left >= t.max / 100 * 98;
    s.readAt = at;
    s.readLeft = t.left;
    s.readMax = t.max;
    if (!refilled)
        return false;
    s.refillAt = at;
    s.day.clear();
    s.sold = 0;
    return true;
}

void Ed3kProxyBudget::setResume(const QString& site, bool on, const QDateTime& now)
{
    Site& s = m_sites[site];
    s.resume = on;
    s.resumeAt = now.toSecsSinceEpoch();
}

std::optional<bool> Ed3kProxyBudget::resume(const QString& site, const QDateTime& now) const
{
    const auto it = m_sites.constFind(site);
    if (it == m_sites.cend() || !it->resume)
        return std::nullopt;
    if (!*it->resume && now.toSecsSinceEpoch() - it->resumeAt > kNoResumeS)
        return std::nullopt;
    return it->resume;
}

QJsonObject Ed3kProxyBudget::toJson() const
{
    QJsonObject o;
    for (auto it = m_sites.cbegin(); it != m_sites.cend(); ++it) {
        QJsonObject s{{QStringLiteral("day"), it->day}, {QStringLiteral("sold"), qint64(it->sold)}};
        if (it->refillAt > 0)
            s.insert(QStringLiteral("refillAt"), it->refillAt);
        if (it->resume) {
            s.insert(QStringLiteral("resume"), *it->resume);
            s.insert(QStringLiteral("resumeAt"), it->resumeAt);
        }
        // only read, nothing to keep
        if (it->sold > 0 || it->refillAt > 0 || it->resume)
            o.insert(it.key(), s);
    }
    return o;
}

void Ed3kProxyBudget::fromJson(const QJsonObject& o)
{
    m_sites.clear();
    mergeJson(o);
}

void Ed3kProxyBudget::mergeJson(const QJsonObject& o)
{
    for (auto it = o.begin(); it != o.end(); ++it) {
        const QJsonObject d = it.value().toObject();
        Site& s = m_sites[it.key()];
        const QString day = d.value(QStringLiteral("day")).toString();
        // what was counted since is of today: another day's is past
        if (s.day.isEmpty() || s.day == day) {
            s.day = day;
            s.sold += std::uint64_t(std::max<qint64>(0, d.value(QStringLiteral("sold")).toInteger()));
        }
        if (s.refillAt == 0)
            s.refillAt = d.value(QStringLiteral("refillAt")).toInteger();
        if (const QJsonValue r = d.value(QStringLiteral("resume")); r.isBool() && !s.resume) {
            s.resume = r.toBool();
            s.resumeAt = d.value(QStringLiteral("resumeAt")).toInteger();
        }
    }
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

QString Ed3kProxyBudget::dayOf(const QString& site, const QDateTime& now) const
{
    if (const auto it = m_sites.constFind(site); it != m_sites.cend() && it->refillAt > 0)
        return QStringLiteral("r%1+%2").arg(it->refillAt).arg(std::max<qint64>(0, now.toSecsSinceEpoch() - it->refillAt) / 86400);
    return now.toLocalTime().date().toString(Qt::ISODate);
}

} // namespace eMule::ed3k
