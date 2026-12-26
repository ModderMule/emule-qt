#include "pch.h"
/// @file Ed3kHosterUploadJobs.cpp
/// @brief Upload jobs: JSON and the pure rules.

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include "Ed3kHosterUploadJobs.h"

#include <QJsonArray>
#include <QRegularExpression>

#include <algorithm>

namespace eMule::ed3k {

namespace {

QString hex(const QByteArray& b) { return QString::fromLatin1(b.toHex()); }
QByteArray unhex(const QJsonValue& v) { return QByteArray::fromHex(v.toString().toLatin1()); }

QString modeName(int mode)
{
    return mode == kModeSealed     ? QStringLiteral("sealed")
           : mode == kModeOriginal ? QStringLiteral("original")
                                   : QStringLiteral("plain");
}

QJsonObject linkToJson(const UploadLink& l, bool withSecrets)
{
    QJsonObject o{{QStringLiteral("host"), l.host}, {QStringLiteral("url"), l.url}, {QStringLiteral("at"), l.at}};
    if (withSecrets && !l.deleteUrl.isEmpty())
        o.insert(QStringLiteral("deleteUrl"), l.deleteUrl);
    if (!l.fileId.isEmpty())
        o.insert(QStringLiteral("fileId"), l.fileId);
    if (l.checkedAt)
        o.insert(QStringLiteral("checkedAt"), l.checkedAt);
    if (l.offline)
        o.insert(QStringLiteral("offline"), true);
    return o;
}

UploadLink linkFromJson(const QJsonObject& o)
{
    UploadLink l;
    l.host = o.value(QStringLiteral("host")).toString();
    l.url = o.value(QStringLiteral("url")).toString();
    l.deleteUrl = o.value(QStringLiteral("deleteUrl")).toString();
    l.fileId = o.value(QStringLiteral("fileId")).toString();
    l.at = qint64(o.value(QStringLiteral("at")).toDouble());
    l.checkedAt = qint64(o.value(QStringLiteral("checkedAt")).toDouble());
    l.offline = o.value(QStringLiteral("offline")).toBool();
    return l;
}

} // namespace

int UploadVolume::liveLinks() const
{
    return int(std::ranges::count_if(links, [](const UploadLink& l) { return !l.offline; }));
}

bool UploadVolume::hasHost(const QString& host) const
{
    return std::ranges::any_of(links, [&host](const UploadLink& l) { return l.host == host && !l.offline; });
}

std::uint64_t UploadJob::uploadedBytes() const
{
    std::uint64_t n = sentNow;
    for (const UploadVolume& v : volumes)
        n += v.size * std::uint64_t(v.liveLinks());
    return n;
}

bool UploadJob::complete() const
{
    return !volumes.empty() && std::ranges::all_of(volumes, [](const UploadVolume& v) { return v.liveLinks() > 0; });
}

QString uploadStateName(UploadState s)
{
    switch (s) {
    case UploadState::Queued: return QStringLiteral("queued");
    case UploadState::Packing: return QStringLiteral("packing");
    case UploadState::Uploading: return QStringLiteral("uploading");
    case UploadState::Done: return QStringLiteral("done");
    case UploadState::Paused: return QStringLiteral("paused");
    case UploadState::Failed: return QStringLiteral("failed");
    }
    return QStringLiteral("queued");
}

std::optional<UploadState> uploadStateFrom(const QString& name)
{
    for (const UploadState s : {UploadState::Queued, UploadState::Packing, UploadState::Uploading, UploadState::Done,
                                UploadState::Paused, UploadState::Failed})
        if (uploadStateName(s) == name)
            return s;
    return std::nullopt;
}

QJsonObject jobToJson(const UploadJob& job, bool withSecrets)
{
    QJsonArray volumes;
    for (const UploadVolume& v : job.volumes) {
        QJsonArray links;
        for (const UploadLink& l : v.links)
            links.append(linkToJson(l, withSecrets));
        QJsonObject vo{{QStringLiteral("name"), v.name}, {QStringLiteral("size"), double(v.size)}, {QStringLiteral("links"), links}};
        if (withSecrets)
            vo.insert(QStringLiteral("path"), v.path);
        if (!v.root.isEmpty())
            vo.insert(QStringLiteral("root"), hex(v.root));
        if (withSecrets && !v.key.isEmpty()) {
            vo.insert(QStringLiteral("key"), hex(v.key));
            vo.insert(QStringLiteral("iv"), hex(v.iv));
        }
        if (!v.digest.isEmpty())
            vo.insert(QStringLiteral("digest"), hex(v.digest));
        if (!v.refused.empty()) {
            QJsonObject r;
            for (const auto& [host, code] : v.refused)
                r.insert(host, code);
            vo.insert(QStringLiteral("refused"), r);
        }
        volumes.append(vo);
    }
    QJsonObject o{
        {QStringLiteral("id"), job.id},
        {QStringLiteral("md4"), hex(job.md4)},
        {QStringLiteral("name"), job.name},
        {QStringLiteral("size"), double(job.size)},
        {QStringLiteral("mode"), modeName(job.mode)},
        {QStringLiteral("partSize"), double(job.partBytes)},
        {QStringLiteral("hosts"), QJsonArray::fromStringList(job.hosts)},
        {QStringLiteral("copies"), job.copies},
        {QStringLiteral("state"), uploadStateName(job.state)},
        {QStringLiteral("created"), double(job.created)},
        {QStringLiteral("volumes"), volumes},
    };
    if (!job.fileRoot.isEmpty())
        o.insert(QStringLiteral("root"), hex(job.fileRoot));
    if (job.autoJob) {
        o.insert(QStringLiteral("auto"), true);
        o.insert(QStringLiteral("why"), job.why);
    }
    if (!job.error.isEmpty())
        o.insert(QStringLiteral("error"), job.error);
    if (job.doneAt)
        o.insert(QStringLiteral("doneAt"), double(job.doneAt));
    if (!job.manifestRoot.isEmpty())
        o.insert(QStringLiteral("manifest"), hex(job.manifestRoot));
    if (job.published)
        o.insert(QStringLiteral("published"), true);
    if (job.withdrawn)
        o.insert(QStringLiteral("withdrawn"), true);
    if (withSecrets) {
        o.insert(QStringLiteral("path"), job.path);
        o.insert(QStringLiteral("mtime"), double(job.mtime));
        o.insert(QStringLiteral("archiver"), job.archiver);
        o.insert(QStringLiteral("dir"), job.dir);
        if (!job.password.isEmpty())
            o.insert(QStringLiteral("password"), job.password);
        if (!job.seed.isEmpty())
            o.insert(QStringLiteral("seed"), hex(job.seed));
    } else {
        o.insert(QStringLiteral("uploaded"), double(job.uploadedBytes()));
    }
    return o;
}

std::optional<UploadJob> jobFromJson(const QJsonObject& o)
{
    UploadJob j;
    j.id = o.value(QStringLiteral("id")).toString();
    j.md4 = unhex(o.value(QStringLiteral("md4")));
    if (j.id.isEmpty() || j.md4.size() != 16)
        return std::nullopt;
    j.fileRoot = unhex(o.value(QStringLiteral("root")));
    j.path = o.value(QStringLiteral("path")).toString();
    j.name = o.value(QStringLiteral("name")).toString();
    j.size = std::uint64_t(o.value(QStringLiteral("size")).toDouble());
    j.mtime = qint64(o.value(QStringLiteral("mtime")).toDouble());
    const QString mode = o.value(QStringLiteral("mode")).toString();
    j.mode = mode == modeName(kModeSealed) ? kModeSealed : mode == modeName(kModeOriginal) ? kModeOriginal : kModePlain;
    j.archiver = o.value(QStringLiteral("archiver")).toInt();
    j.partBytes = std::uint64_t(o.value(QStringLiteral("partSize")).toDouble());
    if (j.partBytes == 0)
        j.partBytes = 200ULL << 20;
    j.password = o.value(QStringLiteral("password")).toString();
    for (const QJsonValue& h : o.value(QStringLiteral("hosts")).toArray())
        j.hosts.append(h.toString());
    j.copies = std::max(1, o.value(QStringLiteral("copies")).toInt(2));
    j.autoJob = o.value(QStringLiteral("auto")).toBool();
    j.why = o.value(QStringLiteral("why")).toString();
    j.state = uploadStateFrom(o.value(QStringLiteral("state")).toString()).value_or(UploadState::Queued);
    j.error = o.value(QStringLiteral("error")).toString();
    j.created = qint64(o.value(QStringLiteral("created")).toDouble());
    j.doneAt = qint64(o.value(QStringLiteral("doneAt")).toDouble());
    j.dir = o.value(QStringLiteral("dir")).toString();
    j.seed = unhex(o.value(QStringLiteral("seed")));
    j.manifestRoot = unhex(o.value(QStringLiteral("manifest")));
    j.published = o.value(QStringLiteral("published")).toBool();
    j.withdrawn = o.value(QStringLiteral("withdrawn")).toBool();
    for (const QJsonValue& vv : o.value(QStringLiteral("volumes")).toArray()) {
        const QJsonObject vo = vv.toObject();
        UploadVolume v;
        v.name = vo.value(QStringLiteral("name")).toString();
        v.path = vo.value(QStringLiteral("path")).toString();
        v.size = std::uint64_t(vo.value(QStringLiteral("size")).toDouble());
        v.root = unhex(vo.value(QStringLiteral("root")));
        v.key = unhex(vo.value(QStringLiteral("key")));
        v.iv = unhex(vo.value(QStringLiteral("iv")));
        v.digest = unhex(vo.value(QStringLiteral("digest")));
        // an edited or damaged file: none, as if never packed
        const auto sized = [](QByteArray& b, qsizetype n) { if (b.size() != n) b.clear(); };
        sized(v.key, 32);
        sized(v.iv, 16);
        sized(v.digest, 32);
        for (const QJsonValue& l : vo.value(QStringLiteral("links")).toArray())
            v.links.push_back(linkFromJson(l.toObject()));
        const QJsonObject refused = vo.value(QStringLiteral("refused")).toObject();
        for (auto it = refused.begin(); it != refused.end(); ++it)
            v.refused[it.key()] = it.value().toString();
        j.volumes.push_back(std::move(v));
    }
    // a pack or upload that ran at the end of the last run starts again
    if (j.state == UploadState::Packing)
        j.state = UploadState::Queued;
    return j;
}

const UploadHostInfo* hostFor(const std::vector<UploadHostInfo>& hosts, const QString& domain)
{
    const QString d = domain.toLower();
    for (const UploadHostInfo& h : hosts)
        if (h.host == d || h.domains.contains(d))
            return &h;
    return nullptr;
}

QString nextHostFor(const UploadJob& job, const UploadVolume& v, const std::vector<UploadHostInfo>& hosts, const QStringList& busy)
{
    if (v.liveLinks() >= job.copies)
        return {};
    for (const QString& domain : job.hosts) {
        if (v.hasHost(domain) || v.refused.contains(domain) || busy.contains(domain))
            continue;
        const UploadHostInfo* h = hostFor(hosts, domain);
        if (!h || h->videoOnly != job.original() || (job.autoJob && !h->takesAuto()))
            continue;
        // sealed: the ciphertext is up to 16 bytes longer
        const std::uint64_t body = job.mode == 1 ? (v.size / 16 + 1) * 16 : v.size;
        if (h->maxSize && body > h->maxSize)
            continue;
        return domain;
    }
    return {};
}

bool deadLinkGoesUpAgain(const UploadJob& job, bool reupload)
{
    return reupload && !job.withdrawn && !job.original();
}

QString autoReason(const UploadCandidate& c, const Ed3kHosterUploadPrefs& p, const RequestSamples& samples, qint64 today)
{
    if (c.partFile || c.anon || c.size == 0)
        return {};
    if (c.size < std::uint64_t(p.autoMinSizeMB) << 20)
        return {};
    if (p.autoMaxSizeGB > 0 && c.size > std::uint64_t(p.autoMaxSizeGB) << 30)
        return {};
    if (c.sharedSecs < qint64(p.autoMinAgeHours) * 3600)
        return {};
    if (excludedName(c.name, p.autoExclude))
        return {};
    if (p.autoChosen && c.keep)
        return QStringLiteral("chosen");
    if (!c.category.isEmpty() && p.autoCategories.contains(c.category, Qt::CaseInsensitive))
        return QStringLiteral("category");
    if (!p.autoPopular || c.completeSources > p.autoMaxSources)
        return {};
    // requests since the sample autoDays ago; younger history: since the oldest sample
    const qint64 from = today - p.autoDays;
    std::uint32_t base = c.requests;
    if (auto it = samples.lower_bound(from); it != samples.end())
        base = it->second;
    else if (!samples.empty())
        base = samples.rbegin()->second;
    if (c.requests >= base && c.requests - base >= std::uint32_t(p.autoMinRequests))
        return QStringLiteral("popular");
    return {};
}

bool excludedName(const QString& name, const QString& patterns)
{
    for (const QString& raw : patterns.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const QString pat = raw.trimmed();
        if (pat.isEmpty())
            continue;
        const QRegularExpression re = QRegularExpression::fromWildcard(pat, Qt::CaseInsensitive, QRegularExpression::NonPathWildcardConversion);
        if (re.isValid() && re.match(name).hasMatch())
            return true;
    }
    return false;
}

} // namespace eMule::ed3k

#endif // EMULE_HAVE_HOSTER_UPLOAD
