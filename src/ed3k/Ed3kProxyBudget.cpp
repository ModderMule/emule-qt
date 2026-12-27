#include "Ed3kProxyBudget.h"

#include <QTimeZone>

#include <algorithm>
#include <utility>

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

void Ed3kProxyBudget::addSold(const QString& site, std::uint64_t bytes, const QDateTime& now, const File& file)
{
    Site& d = today(site, now);
    d.usedSince = true;
    if (d.trial && d.trial->file.id == file.id)
        d.trial->fetched += bytes;
    else
        d.trial.reset();
    if (!file.id.isEmpty()) {
        if (d.whole.value_or(false))
            return;
        Counted& c = d.files[file.id];
        c.size = file.size;
        c.sold += bytes;
    }
    d.sold += bytes;
    d.fetched += bytes;
}

void Ed3kProxyBudget::startFile(const QString& site, const File& file, const QDateTime& now)
{
    Site& d = today(site, now);
    if (d.files.contains(file.id))
        return;
    const qint64 at = now.toSecsSinceEpoch();
    // two at once tell nothing
    if (const auto old = std::exchange(d.trial, std::nullopt); old && at - old->at < kRefillWindowS)
        return;
    if (!d.usedSince && d.readAt > 0 && at - d.readAt <= kRefillWindowS && d.readLeft >= qint64(file.size))
        d.trial = Trial{file, at, d.readLeft, 0};
}

void Ed3kProxyBudget::charge(const QString& site, const File& file, const QDateTime& now)
{
    Site& d = today(site, now);
    const bool first = !d.files.contains(file.id);
    Counted& c = d.files[file.id];
    c.size = file.size;
    if (!first || !d.whole.value_or(false))
        return;
    c.sold = file.size;
    d.sold += file.size;
    d.fetched += file.size;
    d.usedSince = true;
    const qint64 at = now.toSecsSinceEpoch();
    d.chargedBytes = (at - d.chargedAt <= kChargeLagS ? d.chargedBytes : 0) + file.size;
    d.chargedAt = at;
}

bool Ed3kProxyBudget::charged(const QString& site, const QString& id, const QDateTime& now) const
{
    const auto it = m_sites.constFind(site);
    return it != m_sites.cend() && it->day == dayOf(site, now) && it->files.contains(id);
}

std::optional<bool> Ed3kProxyBudget::wholeFile(const QString& site) const
{
    const auto it = m_sites.constFind(site);
    return it == m_sites.cend() ? std::nullopt : it->whole;
}

bool Ed3kProxyBudget::trying(const QString& site) const
{
    const auto it = m_sites.constFind(site);
    return it != m_sites.cend() && it->trial;
}

void Ed3kProxyBudget::addFetched(const QString& site, std::uint64_t bytes)
{
    Site& s = m_sites[site];
    s.fetched += bytes;
    s.usedSince = true;
    s.trial.reset();
}

void Ed3kProxyBudget::trafficRead(const QString& site, const QDateTime& now)
{
    const auto it = m_sites.find(site);
    if (it == m_sites.end())
        return;
    // a file just started: maybe not in this read
    const bool late = now.isValid() && it->chargedAt > 0 && now.toSecsSinceEpoch() - it->chargedAt <= kChargeLagS;
    it->fetched = late ? it->chargedBytes : 0;
    it->usedSince = false;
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

bool Ed3kProxyBudget::observe(const QString& site, const Traffic& t, const QDateTime& now, bool others)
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
    if (others) {
        s.trial.reset();
        s.usedSince = true;   // what they take is not known yet
    } else if (s.trial) {
        judge(s, t.left, at);
    }
    if (!refilled)
        return false;
    s.trial.reset();
    s.refillAt = at;
    s.day.clear();
    s.sold = 0;
    s.files.clear();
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
        if (it->whole)
            s.insert(QStringLiteral("wholeFile"), *it->whole);
        QJsonObject files;
        for (auto f = it->files.cbegin(); f != it->files.cend(); ++f)
            files.insert(f.key(), QJsonObject{{QStringLiteral("size"), qint64(f->size)}, {QStringLiteral("sold"), qint64(f->sold)}});
        if (!files.isEmpty())
            s.insert(QStringLiteral("files"), files);
        // only read, nothing to keep
        if (it->sold > 0 || it->refillAt > 0 || it->resume || it->whole)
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
            const QJsonObject files = d.value(QStringLiteral("files")).toObject();
            for (auto f = files.begin(); f != files.end(); ++f) {
                const QJsonObject fo = f.value().toObject();
                Counted& c = s.files[f.key()];
                c.size = std::uint64_t(std::max<qint64>(0, fo.value(QStringLiteral("size")).toInteger()));
                c.sold += std::uint64_t(std::max<qint64>(0, fo.value(QStringLiteral("sold")).toInteger()));
            }
        }
        if (const QJsonValue w = d.value(QStringLiteral("wholeFile")); w.isBool() && !s.whole)
            s.whole = w.toBool();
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

Ed3kProxyBudget::Site& Ed3kProxyBudget::today(const QString& site, const QDateTime& now)
{
    const QString day = dayOf(site, now);
    Site& s = m_sites[site];
    if (s.day != day) {
        s.day = day;
        s.sold = 0;
        s.files.clear();
    }
    return s;
}

void Ed3kProxyBudget::judge(Site& s, qint64 left, qint64 at)
{
    const Trial& t = *s.trial;
    const std::uint64_t tolerance = std::max(kTolerance, t.file.size / 100);
    // refilled, or so much fetched that both look alike
    if (left > t.left || t.fetched + 4 * tolerance > t.file.size)
        return s.trial.reset();
    const std::uint64_t used = std::uint64_t(t.left - left);
    if (used + tolerance >= t.file.size && used <= t.file.size + tolerance) {
        // today's other files were charged so too
        if (!s.whole.value_or(false))
            for (Counted& c : s.files) {
                s.sold += c.size - std::min(c.size, c.sold);
                c.sold = std::max(c.size, c.sold);
            }
        s.whole = true;
        s.trial.reset();
    } else if (used > t.file.size + tolerance) {
        s.trial.reset();   // something else took traffic too
    } else if (at - t.at >= kTrialS && t.fetched >= 4 * kTolerance && used >= t.fetched / 2 && used <= t.fetched + tolerance) {
        s.whole = false;
        s.trial.reset();
    }
}

} // namespace eMule::ed3k
