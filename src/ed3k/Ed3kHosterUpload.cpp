#include "pch.h"
/// @file Ed3kHosterUpload.cpp
/// @brief Uploads of shared files to file hosters (docs/hoster-upload.local.md §6).

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include "Ed3kHosterUpload.h"

#include "Ed3kArchiveContents.h"
#include "Ed3kJdResolver.h"
#include "Ed3kSession.h"
#include "Ed3kShared.h"
#include "app/AppConfig.h"
#include "archive/ArchiveVolumeWriter.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/ArgStr.h"
#include "utils/HashReads.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "utils/OwnerOnly.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QStorageInfo>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <utility>

namespace eMule::ed3k {

namespace {

constexpr int kTickMs = 2000;
constexpr qint64 kWorkerRetryMs = 60 * 1000;   // lockerup not found or not starting
constexpr int kAutoMs = 10 * 60 * 1000;
constexpr int kRecheckMs = 30 * 60 * 1000;
constexpr int kMaxTries = 3;
constexpr qint64 kRetryMs = 2 * 60 * 1000;
constexpr qint64 kQuotaPauseMs = 6LL * 3600 * 1000;
constexpr int kChecksAtOnce = 8;
/// links per volume in the SOURCE record, ALIAS url records, manifest member (hoster.md §2, §5)
constexpr int kShareLinks = 3;
constexpr int kAliasLinks = 4;
constexpr int kMemberLinks = 4;
/// request samples kept per file (days)
constexpr qint64 kSampleDays = 90;
/// zip/rar headers and directory on top of the file in a single volume
constexpr std::uint64_t kArchiveOverhead = 64ULL << 10;
/// staging room left over a pack
constexpr std::uint64_t kStagingMargin = 256ULL << 20;

/// Largest volume body of a file of @p size in @p partBytes volumes (sealed: AES padding).
std::uint64_t largestVolume(std::uint64_t size, std::uint64_t partBytes, int mode)
{
    const std::uint64_t v = std::min(partBytes, size + kArchiveOverhead);
    return mode == 1 ? (v / 16 + 1) * 16 : v;
}

qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }
qint64 dayNumber() { return QDate::currentDate().toJulianDay(); }

QByteArray randomBytes(int n)
{
    QByteArray b(n, Qt::Uninitialized);
    QRandomGenerator::system()->generate(reinterpret_cast<quint32*>(b.data()), reinterpret_cast<quint32*>(b.data() + n));
    return b;
}

ffi::Root rootFrom(const QByteArray& b)
{
    ffi::Root r;
    std::copy_n(reinterpret_cast<const std::uint8_t*>(b.constData()), std::min<qsizetype>(b.size(), 32), r.bytes.begin());
    return r;
}

QByteArray bytesOf(const ffi::Root& r) { return QByteArray(reinterpret_cast<const char*>(r.bytes.data()), qsizetype(r.bytes.size())); }

QString hashesPath(const QString& volumePath) { return volumePath + QStringLiteral(".b3h"); }

/// volume @p v's file name: the one to upload under
QString uploadName(const UploadJob& job, const UploadVolume& v)
{
    // sealed: the hoster sees an opaque blob under a random name
    return job.mode == 1 ? QString::fromLatin1(randomBytes(8).toHex()) + QStringLiteral(".bin") : v.name;
}

bool domainMatches(const QString& account, const QString& domain)
{
    const QString a = account.toLower(), d = domain.toLower();
    return a == d || a.endsWith(QLatin1Char('.') + d) || d.endsWith(QLatin1Char('.') + a);
}

/// Packing, one at a time. Not waited for at shutdown: a job stopped in it is queued again at
/// the next start and writes every volume anew.
QThreadPool& packPool()
{
    static QThreadPool* const p = HashReads::makePool(1);
    return *p;
}

/// hashes the volumes of an external tool (one read each)
std::optional<QString> hashFiles(std::vector<UploadVolume>& volumes, const std::atomic<bool>& cancel)
{
    std::vector<char> buf(1 << 20);
    for (UploadVolume& v : volumes) {
        QFile f(v.path);
        if (!f.open(QIODevice::ReadOnly))
            return QStringLiteral("cannot read %1").arg(v.path);
        ffi::Hasher h;
        for (;;) {
            if (cancel.load())
                return QStringLiteral("cancelled");
            const qint64 n = f.read(buf.data(), qint64(buf.size()));
            if (n < 0)
                return QStringLiteral("cannot read %1").arg(v.path);
            if (n == 0)
                break;
            (void)h.update(std::span{reinterpret_cast<const std::byte*>(buf.data()), std::size_t(n)});
        }
        auto done = h.finish();
        if (!done)
            return QStringLiteral("hashing %1 failed").arg(v.name);
        v.root = bytesOf(done->root);
        v.size = done->size;
        const auto hb = done->hashes.bytes();
        QFile out(hashesPath(v.path));
        if (out.open(QIODevice::WriteOnly | QIODevice::Truncate))
            out.write(reinterpret_cast<const char*>(hb.data()), qint64(hb.size()));
    }
    return std::nullopt;
}

/// A JD account session (its properties as JSON) as a lockerup session: the cookies under
/// "COOKIE_STORAGE:" (a JSON list: key, value, domain|host, path, expireTime ms), the plain
/// values as props. None without live cookies.
std::optional<lockerup::Session> jdSession(const QByteArray& json)
{
    const QJsonObject props = QJsonDocument::fromJson(json).object();
    lockerup::Session out;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (auto it = props.begin(); it != props.end(); ++it) {
        if (!it.key().startsWith(u"COOKIE_STORAGE")) {
            if (!it.value().isObject() && !it.value().isArray() && !it.value().isNull())
                out.props.insert(it.key(), it.value());
            continue;
        }
        const QString storage = it.value().toString().trimmed();
        if (!out.cookies.isEmpty() || !storage.startsWith(u'['))
            continue;
        for (const QJsonValue& v : QJsonDocument::fromJson(storage.toUtf8()).array()) {
            const QJsonObject c = v.toObject();
            const qint64 expires = qint64(c.value(QStringLiteral("expireTime")).toDouble());
            const QString name = c.value(QStringLiteral("key")).toString();
            if (name.isEmpty() || (expires > 0 && expires <= now))
                continue;
            QString domain = c.value(QStringLiteral("domain")).toString();
            if (domain.isEmpty())
                domain = c.value(QStringLiteral("host")).toString();
            QString path = c.value(QStringLiteral("path")).toString();
            if (path.isEmpty())
                path = QStringLiteral("/");
            out.cookies.append(QJsonObject{{QStringLiteral("name"), name},
                                           {QStringLiteral("value"), c.value(QStringLiteral("value")).toString()},
                                           {QStringLiteral("domain"), domain},
                                           {QStringLiteral("path"), path},
                                           {QStringLiteral("secure"), c.value(QStringLiteral("secure")).toBool()}});
        }
    }
    if (out.cookies.isEmpty())
        return std::nullopt;
    return out;
}

} // namespace

Ed3kHosterUpload::Ed3kHosterUpload(Ed3kSession& session, Ed3kShared& shared, const QString& configDir, QObject* parent)
    : Ed3kJoinBase(session, configDir, QStringLiteral("upload"), parent)
    , m_shared(shared)
    , m_configDir(configDir)
{
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kHosterUpload::tick);
    m_autoTimer.setInterval(kAutoMs);
    connect(&m_autoTimer, &QTimer::timeout, this, &Ed3kHosterUpload::runAutoRules);
    m_recheckTimer.setInterval(kRecheckMs);
    connect(&m_recheckTimer, &QTimer::timeout, this, &Ed3kHosterUpload::recheckLinks);
    load();
    loadSamples();
}

Ed3kHosterUpload::~Ed3kHosterUpload()
{
    if (m_packing)
        m_packing->cancel->store(true);
    if (m_dirty)
        save();
}

void Ed3kHosterUpload::start()
{
    if (isStarted() || !m_session.isRunning())
        return;
    beginStart();
    for (UploadJob& j : m_jobs)
        if (!j.volumes.empty() && !j.volumes.front().root.isEmpty())
            shareVolumes(j);
    m_tick.start();
    m_autoTimer.start();
    m_recheckTimer.start();
    // published records go out again with the node (the engine kept none)
    for (UploadJob& j : m_jobs)
        j.published = false;
    QTimer::singleShot(60 * 1000, this, &Ed3kHosterUpload::runAutoRules);
}

void Ed3kHosterUpload::stop()
{
    if (!isStarted())
        return;
    m_tick.stop();
    m_autoTimer.stop();
    m_recheckTimer.stop();
    if (m_packing)
        m_packing->cancel->store(true);
    for (const auto& [task, r] : m_running)
        if (m_worker)
            m_worker->cancel(task);
    m_running.clear();
    m_waitingSession.clear();
    save();
    closeAll();
}

void Ed3kHosterUpload::setConfig(const Ed3kHosterUploadPrefs& prefs, const QList<Ed3kHosterAccount>& accounts,
                                 const QStringList& tempDirs, int recheckHours)
{
    const bool was = m_prefs.enabled;
    m_prefs = prefs;
    // another account may take more: what tooLarge taught is for the old ones
    if (accounts != m_accounts)
        m_hostLimits.clear();
    m_accounts = accounts;
    m_tempDirs = tempDirs;
    m_recheckHours = recheckHours;
    if (!m_prefs.enabled && was) {
        // off: running uploads stop, nothing is withdrawn
        if (m_packing)
            m_packing->cancel->store(true);
        for (const auto& [task, r] : m_running)
            if (m_worker)
                m_worker->cancel(task);
    }
    m_nextWorkerTry = 0;   // saved options: look again now
    if (m_prefs.enabled)
        ensureWorker();
    emit changed();
}

void Ed3kHosterUpload::setNetwork(const QString& proxy, const QString& bind, bool blocked)
{
    m_proxy = proxy;
    m_bind = bind;
    m_blocked = blocked;
    // UA for API uploads; a JD session UA overrides it per request
    if (m_worker)
        m_worker->configure({m_proxy, m_bind, kUserAgent, m_rate, m_prefs.plainHttp});
}

void Ed3kHosterUpload::setRate(std::uint64_t bytesPerSecond)
{
    if (m_rate == bytesPerSecond)
        return;
    m_rate = bytesPerSecond;
    if (m_worker)
        m_worker->setRate(m_rate);
}

void Ed3kHosterUpload::setResolver(Ed3kJdResolver* resolver)
{
    if (m_resolver)
        disconnect(m_resolver, nullptr, this, nullptr);
    m_resolver = resolver;
    if (!resolver)
        return;
    connect(resolver, &Ed3kJdResolver::uploadSessionReady, this, &Ed3kHosterUpload::onSession);
    connect(resolver, &Ed3kJdResolver::uploadSessionFailed, this, &Ed3kHosterUpload::onSessionFailed);
    connect(resolver, &Ed3kResolver::taskEvent, this, [this](Ed3kResolver::TaskId task, const ResolverEvent& ev) {
        if (!m_checks.contains(task))
            return;
        if (ev.kind == ResolverEvent::Kind::Found)
            onResolverEvent(task, true);
        else if (ev.kind == ResolverEvent::Kind::Gone)
            onResolverEvent(task, false);
        else if (ev.kind == ResolverEvent::Kind::Failed || ev.kind == ResolverEvent::Kind::Cancelled
                 || ev.kind == ResolverEvent::Kind::NeedsUser)
            m_checks.erase(task);   // says nothing about the link: asked again next round
    });
}

void Ed3kHosterUpload::setWorkerBinary(const QString& path)
{
    m_binary = path;
    m_nextWorkerTry = 0;
}

std::expected<QStringList, QString> Ed3kHosterUpload::startUploads(const QList<QByteArray>& md4s, const QStringList& hosts,
                                                                   std::optional<int> mode, const QString& why)
{
    if (!m_prefs.enabled)
        return std::unexpected(QStringLiteral("hoster uploads are off"));
    const QStringList useHosts = hosts.isEmpty() ? m_prefs.hosts : hosts;
    if (useHosts.isEmpty())
        return std::unexpected(QStringLiteral("no hoster chosen (Options › ed3k › Hoster Upload)"));
    // hosts without login (gofile, buzzheavier, ...) upload with no account
    for (const QString& h : useHosts)
        if (const UploadHostInfo* info = hostFor(m_hosts, h);
            !accountFor(h) && !(info && info->login == QLatin1StringView("none")))
            return std::unexpected(QStringLiteral("no account for %1 in Options › ed3k › Hoster").arg(h));
    // video hosts take no volumes: the file itself, as a job of its own
    QStringList packHosts, videoHosts;
    for (const QString& h : useHosts) {
        const UploadHostInfo* info = hostFor(m_hosts, h);
        if (!why.isEmpty() && (!info || !info->takesAuto()))
            continue;
        (info && info->videoOnly ? videoHosts : packHosts) << h;
    }
    QStringList ids;
    QStringList errors;
    const auto add = [&](const QByteArray& md4, const SourceFile& file, const ffi::Root& root, const QStringList& to, int jobMode) {
        const auto same = [&md4, jobMode](const UploadJob& j) { return j.md4 == md4 && j.original() == (jobMode == kModeOriginal); };
        if (std::ranges::any_of(m_jobs, [&same](const UploadJob& j) { return same(j) && j.state != UploadState::Failed; })) {
            errors << QStringLiteral("%1: has a job").arg(file.name);
            return;
        }
        // before any packing: room for the volumes, a host that takes their size
        QStringList fitHosts = to;
        if (const QString e = checkFits(file, jobMode, fitHosts); !e.isEmpty()) {
            errors << file.name + QStringLiteral(": ") + e;
            return;
        }
        // a failed job of the file makes room
        std::erase_if(m_jobs, [&same](const UploadJob& j) { return same(j) && j.state == UploadState::Failed; });
        UploadJob j;
        j.id = QString::fromLatin1(randomBytes(8).toHex());
        j.md4 = md4;
        j.fileRoot = bytesOf(root);
        j.path = file.path;
        j.name = file.name;
        j.size = file.size;
        j.mtime = file.mtime;
        j.mode = jobMode;
        j.archiver = m_prefs.archiver;
        j.partBytes = m_prefs.partBytes();
        j.password = jobMode == kModePlain ? m_prefs.password : QString();
        j.hosts = fitHosts;
        j.copies = std::min<int>(m_prefs.copies, int(fitHosts.size()));
        j.autoJob = !why.isEmpty();
        j.why = why;
        j.created = nowMs();
        j.seed = randomBytes(32);
        ids << j.id;
        m_jobs.push_back(std::move(j));
    };
    for (const QByteArray& md4 : md4s) {
        const auto file = m_lookup ? m_lookup(md4) : std::nullopt;
        if (!file) {
            errors << QStringLiteral("%1: not a shared file").arg(QString::fromLatin1(md4.toHex()));
            continue;
        }
        // hops.md §1: a file of the anonymous key never goes out under this node
        if (const auto key = m_shared.keyOfFile(md4); key && *key == ffi::KeyKind::Anon) {
            errors << QStringLiteral("%1: under the anonymous key").arg(file->name);
            continue;
        }
        const auto root = m_shared.rootOf(md4);
        if (!root) {
            errors << QStringLiteral("%1: not hashed for ed3k yet").arg(file->name);
            continue;
        }
        if (!packHosts.isEmpty())
            add(md4, *file, *root, packHosts, mode.value_or(m_prefs.mode));
        // other files skip the video hosts of a mixed list
        if (!videoHosts.isEmpty() && (packHosts.isEmpty() || getED2KFileTypeID(file->name) == ED2KFileType::Video))
            add(md4, *file, *root, videoHosts, kModeOriginal);
    }
    if (ids.isEmpty())
        return std::unexpected(errors.isEmpty() ? QStringLiteral("no hoster for automatic uploads chosen") : errors.join(QStringLiteral("; ")));
    save();
    emit changed();
    return ids;
}

bool Ed3kHosterUpload::action(const QString& id, const QString& what)
{
    UploadJob* j = findJob(id);
    if (!j)
        return false;
    const auto stopRunning = [this, &id] {
        for (auto it = m_running.begin(); it != m_running.end();) {
            if (it->second.job == id) {
                if (m_worker)
                    m_worker->cancel(it->first);
                it = m_running.erase(it);
            } else {
                ++it;
            }
        }
        std::erase_if(m_waitingSession, [&id](const auto& kv) { return kv.second.job == id; });
        if (m_packing && m_packing->job == id)
            m_packing->cancel->store(true);
    };
    if (what == QLatin1StringView("pause")) {
        if (j->state == UploadState::Done || j->state == UploadState::Failed)
            return false;
        stopRunning();
        j->state = UploadState::Paused;
    } else if (what == QLatin1StringView("resume") || what == QLatin1StringView("retry")) {
        if (what == QLatin1StringView("retry"))
            for (UploadVolume& v : j->volumes)
                v.refused.clear();
        std::erase_if(m_retries, [&id](const auto& kv) { return kv.first.first.startsWith(id); });
        j->error.clear();
        j->state = j->volumes.empty() || j->volumes.front().root.isEmpty() ? UploadState::Queued : UploadState::Uploading;
    } else if (what == QLatin1StringView("cancel")) {
        stopRunning();
        j->state = UploadState::Failed;
        j->error = QStringLiteral("cancelled");
    } else if (what == QLatin1StringView("remove") || what == QLatin1StringView("deleteRemote")) {
        stopRunning();
        withdraw(*j);
        if (what == QLatin1StringView("deleteRemote"))
            deleteRemote(*j);
        unshareVolumes(*j);
        if (!j->dir.isEmpty())
            QDir(j->dir).removeRecursively();
        const QString gone = j->id;
        std::erase_if(m_jobs, [&gone](const UploadJob& x) { return x.id == gone; });
    } else {
        return false;
    }
    save();
    emit changed();
    return true;
}

void Ed3kHosterUpload::setKeep(const QList<QByteArray>& md4s, bool keep)
{
    for (const QByteArray& m : md4s) {
        if (keep)
            m_keep.insert(m);
        else
            m_keep.remove(m);
    }
    save();
    emit changed();
}

const UploadJob* Ed3kHosterUpload::job(const QString& id) const
{
    const auto it = std::ranges::find(m_jobs, id, &UploadJob::id);
    return it == m_jobs.end() ? nullptr : &*it;
}

QJsonObject Ed3kHosterUpload::jobsJson() const
{
    QJsonArray jobs;
    for (const UploadJob& j : m_jobs) {
        QJsonObject o = jobToJson(j, false);
        // running uploads: the volume, host and bytes sent
        QJsonArray running;
        for (const auto& [task, r] : m_running)
            if (r.job == j.id)
                running.append(QJsonObject{{QStringLiteral("volume"), r.volume}, {QStringLiteral("host"), r.host}});
        if (!running.isEmpty())
            o.insert(QStringLiteral("running"), running);
        if (!j.missing.isEmpty())
            o.insert(QStringLiteral("missing"), j.missing);
        jobs.append(o);
    }
    QJsonArray keep;
    for (const QByteArray& m : m_keep)
        keep.append(QString::fromLatin1(m.toHex()));
    return {{QStringLiteral("enabled"), m_prefs.enabled},
            {QStringLiteral("auto"), m_prefs.autoUpload},
            {QStringLiteral("jobs"), jobs},
            {QStringLiteral("keep"), keep},
            {QStringLiteral("dayBytes"), double(m_dayBytes)}};
}

QJsonObject Ed3kHosterUpload::hostsJson() const
{
    QJsonArray out;
    for (const UploadHostInfo& h : m_hosts) {
        QString account;
        for (const Ed3kHosterAccount& a : m_accounts)
            if (domainMatches(a.host, h.host) || std::ranges::any_of(h.domains, [&a](const QString& d) { return domainMatches(a.host, d); }))
                account = a.host;
        out.append(QJsonObject{{QStringLiteral("host"), h.host},
                               {QStringLiteral("domains"), QJsonArray::fromStringList(h.domains)},
                               {QStringLiteral("login"), h.login},
                               {QStringLiteral("maxSize"), double(h.maxSize)},
                               {QStringLiteral("apiKey"), h.apiKey},
                               {QStringLiteral("chunked"), h.chunked},
                               {QStringLiteral("videoOnly"), h.videoOnly},
                               {QStringLiteral("manualOnly"), h.manualOnly},
                               {QStringLiteral("account"), account},
                               {QStringLiteral("chosen"), m_prefs.hosts.contains(account.isEmpty() ? h.host : account)}});
    }
    QJsonArray keep;
    for (const QByteArray& m : m_keep)
        keep.append(QString::fromLatin1(m.toHex()));
    return {{QStringLiteral("hosts"), out}, {QStringLiteral("ready"), !m_hosts.empty()},
            {QStringLiteral("missing"), workerMissing()}, {QStringLiteral("keep"), keep}};
}

void Ed3kHosterUpload::runAutoRules()
{
    if (!m_prefs.enabled || !m_prefs.autoUpload || m_prefs.hosts.isEmpty() || !m_candidates)
        return;
    const auto candidates = m_candidates();
    sampleRequests(candidates);
    // which hosts take automatic uploads is lockerup's to say: not before it listed them
    const auto takesAuto = [this](const QString& h) {
        const UploadHostInfo* info = hostFor(m_hosts, h);
        return info && info->takesAuto();
    };
    if (std::ranges::none_of(m_prefs.hosts, takesAuto))
        return;
    if (dayNumber() != m_day) {
        m_day = dayNumber();
        m_dayBytes = 0;
        m_dayAutoJobs = 0;
    }
    const qint64 today = dayNumber();
    for (UploadCandidate c : candidates) {
        if (m_dayAutoJobs >= m_prefs.autoMaxJobs)
            break;
        if (std::ranges::any_of(m_jobs, [&c](const UploadJob& j) { return j.md4 == c.md4 && !j.original(); }))
            continue;
        c.keep = m_keep.contains(c.md4);
        const auto s = m_samples.find(c.md4);
        const QString why = autoReason(c, m_prefs, s == m_samples.end() ? RequestSamples{} : s->second, today);
        if (why.isEmpty())
            continue;
        if (!startUploads({c.md4}, {}, std::nullopt, why))
            continue;
        ++m_dayAutoJobs;
        logHosterUpload(QStringLiteral("hoster upload: %1 goes up by itself (%2)").arg(c.name, why));
    }
    save();
}

// -- Ed3kJoinBase -------------------------------------------------------------

std::vector<std::uint64_t> Ed3kHosterUpload::wantedBlocks(const Download& d) const
{
    Q_UNUSED(d) return {};
}

void Ed3kHosterUpload::onFileBlock(const Download& d, const ffi::event::Block& b)
{
    Q_UNUSED(d) Q_UNUSED(b)
}

void Ed3kHosterUpload::onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data)
{
    Q_UNUSED(owner) Q_UNUSED(member) Q_UNUSED(root) Q_UNUSED(data)
}

std::optional<Ed3kJoinBase::FileRead> Ed3kHosterUpload::sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const
{
    const UploadJob* j = job(s.owner);
    if (!j || s.member < 0 || std::size_t(s.member) >= j->volumes.size())
        return std::nullopt;
    const UploadVolume& v = j->volumes[std::size_t(s.member)];
    return FileRead{v.path, offset, len, qint64(v.size), -1};
}

bool Ed3kHosterUpload::hasOwner(const QString& owner) const { return job(owner) != nullptr; }

void Ed3kHosterUpload::saveOwner(const QString& owner)
{
    Q_UNUSED(owner)
    save();
}

// -- private --------------------------------------------------------------

UploadJob* Ed3kHosterUpload::findJob(const QString& id)
{
    const auto it = std::ranges::find(m_jobs, id, &UploadJob::id);
    return it == m_jobs.end() ? nullptr : &*it;
}

QString Ed3kHosterUpload::configPath(const QString& name) const
{
    return QDir(m_configDir).filePath(QStringLiteral("ed3k/hoster/upload/") + name);
}

void Ed3kHosterUpload::load()
{
    QFile f(configPath(QStringLiteral("jobs.json")));
    if (!f.open(QIODevice::ReadOnly))
        return;
    (void)makeOwnerOnly(f.fileName());   // written by an older version
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    for (const QJsonValue& v : root.value(QStringLiteral("jobs")).toArray())
        if (auto j = jobFromJson(v.toObject()))
            m_jobs.push_back(std::move(*j));
    for (const QJsonValue& v : root.value(QStringLiteral("keep")).toArray())
        if (const QByteArray m = QByteArray::fromHex(v.toString().toLatin1()); m.size() == 16)
            m_keep.insert(m);
    m_day = qint64(root.value(QStringLiteral("day")).toDouble());
    m_dayBytes = std::uint64_t(root.value(QStringLiteral("dayBytes")).toDouble());
    m_dayAutoJobs = root.value(QStringLiteral("dayAutoJobs")).toInt();
}

void Ed3kHosterUpload::save()
{
    m_dirty = false;
    QJsonArray jobs;
    for (const UploadJob& j : m_jobs)
        jobs.append(jobToJson(j, true));
    QJsonArray keep;
    for (const QByteArray& m : m_keep)
        keep.append(QString::fromLatin1(m.toHex()));
    const QJsonObject root{{QStringLiteral("jobs"), jobs},
                           {QStringLiteral("keep"), keep},
                           {QStringLiteral("day"), double(m_day)},
                           {QStringLiteral("dayBytes"), double(m_dayBytes)},
                           {QStringLiteral("dayAutoJobs"), m_dayAutoJobs}};
    // nothing on disk until there is something to keep (config-folder-layout)
    if (m_jobs.empty() && m_keep.isEmpty() && !QFile::exists(configPath(QStringLiteral("jobs.json"))))
        return;
    // signing seeds, volume keys, passwords, delete links
    BackgroundFileWriter::instance().write(configPath(QStringLiteral("jobs.json")), QJsonDocument(root).toJson(QJsonDocument::Compact),
                                           [](const QString& path, const QByteArray& data) {
                                               QDir().mkpath(QFileInfo(path).absolutePath());
                                               return writeOwnerOnly(path, data);
                                           });
}

void Ed3kHosterUpload::tick()
{
    if (!m_prefs.enabled || !isStarted())
        return;
    ensureWorker();
    if (dayNumber() != m_day) {
        m_day = dayNumber();
        m_dayBytes = 0;
        m_dayAutoJobs = 0;
    }
    // packing: one job at a time
    if (!m_packing)
        for (UploadJob& j : m_jobs)
            if (!j.original() && j.state == UploadState::Queued && j.missing.isEmpty() && !noteIfStorageGone(j)) {
                startPack(j);
                break;
            }
    for (UploadJob& j : m_jobs)
        if (j.original() && j.state == UploadState::Queued && j.missing.isEmpty() && !noteIfStorageGone(j))
            startOriginal(j);
    // uploads
    while (int(m_running.size() + m_waitingSession.size()) < m_prefs.maxParallel && startNextUpload()) {
    }
    // jobs nothing more can be done for
    for (UploadJob& j : m_jobs)
        if (j.state == UploadState::Uploading)
            finishIfDone(j);
    // records not out yet (node restarted, or not ready when the job ended)
    for (UploadJob& j : m_jobs)
        if (j.state == UploadState::Done && !j.published && !j.withdrawn && !j.original())
            publish(j);
    // was: a shared file gone: links withdrawn here, also with its disk only unplugged
    if (m_storage.due()) {
        QSet<QString> entries;
        for (const UploadJob& j : m_jobs)
            for (const QString& s : storageOf(j))
                entries.insert(s);
        m_storage.look(entries);
    }
}

QStringList Ed3kHosterUpload::storageOf(const UploadJob& job)
{
    const QString source = storageVolume(QFileInfo(job.path).absolutePath());
    switch (job.state) {
    case UploadState::Queued:
    case UploadState::Done:
        return {source};   // to read it; whether it may be withdrawn
    case UploadState::Uploading:
        if (job.original())
            return {source};
        return job.dir.isEmpty() ? QStringList{} : QStringList{storageVolume(job.dir)};
    default:
        return {};
    }
}

bool Ed3kHosterUpload::noteIfStorageGone(UploadJob& job)
{
    for (const QString& s : storageOf(job)) {
        if (!storageEntryGone(s))
            continue;
        job.missing = storageFolder(s);
        logHosterUploadWarning(QStringLiteral("hoster upload: %1 waits, folder not available: %2").arg(job.name, job.missing));
        emit changed();
        return true;
    }
    return false;
}

void Ed3kHosterUpload::storageChecked(const StorageAnswer& answer)
{
    bool any = false;
    for (UploadJob& j : m_jobs) {
        const QStringList needs = storageOf(j);
        if (needs.isEmpty()) {
            any = any || !j.missing.isEmpty();
            j.missing.clear();
            continue;
        }
        const auto missing = answer.missingOf(needs);
        if (!missing)
            continue;
        if (*missing != j.missing) {
            logHosterUpload(missing->isEmpty()
                                ? QStringLiteral("hoster upload: %1: folder available again: %2").arg(j.name, j.missing)
                                : QStringLiteral("hoster upload: %1: folder not available: %2").arg(j.name, *missing));
            j.missing = *missing;
            any = true;
        }
        // a shared file gone: its links are withdrawn. Two looks: a disk just back is scanned
        // into the share first
        const bool gone = m_prefs.withdraw && m_lookup && !j.original() && j.state == UploadState::Done && !j.withdrawn
                          && j.missing.isEmpty() && !m_lookup(j.md4);
        j.goneLooks = gone ? j.goneLooks + 1 : 0;
        if (j.goneLooks < 2)
            continue;
        j.goneLooks = 0;
        logHosterUpload(QStringLiteral("hoster upload: %1 is no longer shared, links withdrawn").arg(j.name));
        withdraw(j);
        any = true;
    }
    if (any) {
        save();
        emit changed();
    }
}

void Ed3kHosterUpload::startOriginal(UploadJob& job)
{
    // moved or renamed since: where the share has it now
    if (const auto now = m_lookup ? m_lookup(job.md4) : std::nullopt) {
        job.path = now->path;
        job.name = now->name;
    }
    const QFileInfo file(job.path);
    if (!file.isFile() || std::uint64_t(file.size()) != job.size) {
        job.state = UploadState::Failed;
        job.error = file.isFile() ? QStringLiteral("the file changed") : QStringLiteral("file not found");
        logHosterUploadWarning(QStringLiteral("hoster upload: %1 failed: %2").arg(argStr(job.name), job.error));
    } else {
        if (job.volumes.empty())
            job.volumes.emplace_back();
        UploadVolume& v = job.volumes.front();
        v.name = job.name;
        v.path = job.path;
        v.size = job.size;
        v.root = job.fileRoot;
        job.state = UploadState::Uploading;
        job.error.clear();
    }
    save();
    emit changed();
}

void Ed3kHosterUpload::startPack(UploadJob& job)
{
    const QString base = stagingRoot();
    if (base.isEmpty()) {
        job.state = UploadState::Failed;
        job.error = QStringLiteral("no temp folder");
        return;
    }
    // space and host limits again: queued a while, or a host answered tooLarge since
    if (job.volumes.empty()) {
        QStringList hosts = job.hosts;
        if (const QString e = checkFits(SourceFile{job.path, job.name, job.size, job.mtime}, job.mode, hosts); !e.isEmpty()) {
            job.state = UploadState::Failed;
            job.error = e;
            logHosterUploadWarning(QStringLiteral("hoster upload: %1 failed: %2").arg(job.name, e));
            save();
            emit changed();
            return;
        }
    }
    job.dir = QDir(base).filePath(job.id);
    QDir().mkpath(job.dir);
    job.state = UploadState::Packing;
    job.error.clear();
    // volumes of an earlier pack (re-upload): their roots must come out the same
    std::vector<QByteArray> oldRoots;
    for (const UploadVolume& v : job.volumes)
        oldRoots.push_back(v.root);
    m_packing = Packing{job.id, std::make_shared<std::atomic<bool>>(false)};
    auto cancel = m_packing->cancel;
    ArchiveVolumeWriter::Options o;
    o.dir = job.dir;
    o.baseName = job.name;
    o.partBytes = job.partBytes;
    o.password = job.password;
    o.mtime = job.mtime;
    const QString input = job.path;
    const QString name = job.name;
    const bool external = job.archiver == 1;
    const QString command = m_prefs.archiverCommand;
    const QPointer<Ed3kHosterUpload> self(this);
    const QString id = job.id;
    logHosterUpload(QStringLiteral("hoster upload: packing %1 (%2 MiB volumes)").arg(name).arg(job.partBytes >> 20));
    packPool().start([self, id, o, input, name, external, command, cancel, oldRoots] {
        std::vector<UploadVolume> out;
        QString error;
        if (external) {
            // volumes of a pack cut short: the tool would refuse or extend them
            ArchiveVolumeWriter::removeVolumes(o);
            auto r = ArchiveVolumeWriter::runExternal(command, input, o, cancel.get());
            if (!r.ok()) {
                error = r.error;
            } else {
                for (const auto& v : r.volumes)
                    out.push_back(UploadVolume{QFileInfo(v.path).fileName(), v.path, v.size});
                if (auto e = hashFiles(out, *cancel))
                    error = *e;
            }
        } else {
            // hashed while written: one pass over the input
            std::vector<std::unique_ptr<ffi::Hasher>> hashers;
            const auto sink = [&hashers](int index, const char* data, std::int64_t len) {
                while (int(hashers.size()) <= index)
                    hashers.push_back(std::make_unique<ffi::Hasher>());
                (void)hashers[std::size_t(index)]->update(std::span{reinterpret_cast<const std::byte*>(data), std::size_t(len)});
            };
            auto r = ArchiveVolumeWriter::writeZip({{input, name}}, o, sink, cancel.get());
            if (!r.ok()) {
                error = r.error;
            } else {
                for (std::size_t i = 0; i < r.volumes.size() && error.isEmpty(); ++i) {
                    UploadVolume v{QFileInfo(r.volumes[i].path).fileName(), r.volumes[i].path, r.volumes[i].size};
                    auto done = i < hashers.size() ? hashers[i]->finish() : std::unexpected(ffi::Error::State);
                    if (!done) {
                        error = QStringLiteral("hashing %1 failed").arg(v.name);
                        break;
                    }
                    v.root = bytesOf(done->root);
                    const auto hb = done->hashes.bytes();
                    QFile h(hashesPath(v.path));
                    if (h.open(QIODevice::WriteOnly | QIODevice::Truncate))
                        h.write(reinterpret_cast<const char*>(hb.data()), qint64(hb.size()));
                    out.push_back(std::move(v));
                }
            }
        }
        // a repack must give the volumes uploaded before; an external tool may not (rar output is not
        // deterministic): then the job starts over with the new set
        bool renewed = false;
        if (error.isEmpty() && !oldRoots.empty() && !oldRoots.front().isEmpty()) {
            const bool same = oldRoots.size() == out.size()
                              && std::ranges::equal(oldRoots, out, [](const QByteArray& a, const UploadVolume& b) { return a == b.root; });
            if (!same && external)
                renewed = true;
            else if (!same)
                error = QStringLiteral("packed again, the volumes differ: start a new upload");
        }
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, id, out = std::move(out), error, renewed] {
                if (self)
                    self->onPacked(id, out, error, renewed);
            },
            Qt::QueuedConnection);
    });
}

void Ed3kHosterUpload::onPacked(const QString& id, const std::vector<UploadVolume>& volumes, const QString& error, bool renewed)
{
    if (m_packing && m_packing->job == id)
        m_packing.reset();
    UploadJob* j = findJob(id);
    if (!j) {
        for (const UploadVolume& v : volumes) {
            QFile::remove(v.path);
            QFile::remove(hashesPath(v.path));
        }
        return;
    }
    if (!error.isEmpty()) {
        // a disk unplugged meanwhile: packed again once it is back
        if (j->state == UploadState::Packing && error != QLatin1StringView("cancelled")) {
            j->state = UploadState::Queued;
            if (noteIfStorageGone(*j)) {
                save();
                return;
            }
            j->state = UploadState::Packing;
        }
        if (j->state == UploadState::Packing) {
            j->state = error == QLatin1StringView("cancelled") ? UploadState::Paused : UploadState::Failed;
            j->error = error;
        }
        logHosterUploadWarning(QStringLiteral("hoster upload: packing %1 failed: %2").arg(j->name, error));
        save();
        emit changed();
        return;
    }
    if (renewed) {
        // the old volumes no longer fit together with new ones: their links go, all upload again
        logHosterUploadWarning(QStringLiteral("hoster upload: %1 packed again by the external tool into different volumes: "
                                              "old links withdrawn and deleted at the hosters, uploading all again")
                                   .arg(j->name));
        unpublishLinks(*j);
        deleteRemote(*j);
        unshareVolumes(*j);
        j->volumes.clear();
        j->published = false;
        j->manifestRoot.clear();
    }
    if (j->volumes.size() == volumes.size()) {
        // repacked: same roots, the links and keys stay
        for (std::size_t i = 0; i < volumes.size(); ++i) {
            j->volumes[i].path = volumes[i].path;
            j->volumes[i].size = volumes[i].size;
        }
    } else {
        j->volumes = volumes;
        // sealed: one key per volume, the same at every hoster (copies stay interchangeable)
        if (j->mode == 1)
            for (UploadVolume& v : j->volumes) {
                v.key = randomBytes(32);
                v.iv = randomBytes(16);
            }
    }
    if (j->state == UploadState::Packing)
        j->state = UploadState::Uploading;
    logHosterUpload(QStringLiteral("hoster upload: %1 packed into %2 volume(s)").arg(j->name).arg(j->volumes.size()));
    shareVolumes(*j);
    save();
    emit changed();
}

bool Ed3kHosterUpload::startNextUpload()
{
    if (!m_worker || !m_worker->isRunning() || m_hosts.empty() || m_blocked || dayCapReached())
        return false;
    const qint64 now = nowMs();
    QStringList busy;
    for (const auto& [task, r] : m_running)
        busy << r.host;
    for (const auto& [ask, r] : m_waitingSession)
        busy << r.host;
    for (const auto& [host, until] : m_hostPausedUntil)
        if (until > now)
            busy << host;
    for (UploadJob& j : m_jobs) {
        if (j.state != UploadState::Uploading || !j.missing.isEmpty())
            continue;
        // volume-major: every copy of .001 before .002
        for (int i = 0; i < int(j.volumes.size()); ++i) {
            UploadVolume& v = j.volumes[std::size_t(i)];
            if (v.root.isEmpty())
                continue;
            if (std::ranges::any_of(m_running, [&](const auto& kv) { return kv.second.job == j.id && kv.second.volume == i; }))
                continue;
            QStringList skip = busy;
            for (const auto& [key, retry] : m_retries)
                if (key.first == j.id + QLatin1Char('/') + QString::number(i) && retry.second > now)
                    skip << key.second;
            const QString host = nextHostFor(j, v, m_hosts, skip);
            if (host.isEmpty())
                continue;
            if (!QFileInfo::exists(v.path)) {
                if (noteIfStorageGone(j))
                    break;   // unplugged: waits, not packed again
                // a kept volume went missing: pack again (plain zip gives the same bytes); an
                // original() is looked up again
                j.state = UploadState::Queued;
                return true;
            }
            const UploadHostInfo* info = hostFor(m_hosts, host);
            if (info && info->login == QLatin1StringView("web")) {
                if (const auto s = m_sessions.find(host); s != m_sessions.end()) {
                    startUpload(j, i, host, s->second);
                    return true;
                }
                const auto acc = accountFor(host);
                // the resolver's saved login cookies first: no sidecar round trip
                if (acc && !acc->session.isEmpty())
                    if (auto saved = jdSession(acc->session)) {
                        m_sessions[host] = *saved;
                        startUpload(j, i, host, *saved);
                        return true;
                    }
                if (!m_resolver || !acc) {
                    v.refused[host] = QStringLiteral("needSession");
                    continue;
                }
                const quint64 ask = m_resolver->uploadSession(host, acc->user, acc->password, acc->session);
                if (!ask) {
                    v.refused[host] = QStringLiteral("needSession");
                    continue;
                }
                m_waitingSession[ask] = Running{j.id, i, host, ask, true};
                return true;
            }
            startUpload(j, i, host, std::nullopt);
            return true;
        }
    }
    return false;
}

void Ed3kHosterUpload::startUpload(UploadJob& job, int volume, const QString& host, const std::optional<lockerup::Session>& session)
{
    const UploadVolume& v = job.volumes[std::size_t(volume)];
    lockerup::UploadRequest r;
    const UploadHostInfo* info = hostFor(m_hosts, host);
    r.host = info ? info->host : host;
    r.path = v.path;
    r.name = uploadName(job, v);
    r.account = lockerupAccount(host);
    r.session = session;
    if (job.mode == 1)
        r.seal = lockerup::Seal{v.key, v.iv};
    const quint64 task = m_worker->upload(r);
    if (!task)
        return;
    m_running[task] = Running{job.id, volume, host, 0, session.has_value()};
    logHosterUpload(QStringLiteral("hoster upload: %1 → %2").arg(v.name, host));
    emit changed();
}

void Ed3kHosterUpload::onUploaded(quint64 task, const lockerup::UploadResult& r)
{
    const auto it = m_running.find(task);
    if (it == m_running.end())
        return;
    const Running run = it->second;
    m_running.erase(it);
    if (!r.token.isEmpty())
        m_tokens[run.host] = r.token;
    UploadJob* j = findJob(run.job);
    if (!j || run.volume < 0 || std::size_t(run.volume) >= j->volumes.size())
        return;
    UploadVolume& v = j->volumes[std::size_t(run.volume)];
    j->sentNow = 0;
    countDay(j->mode == 1 ? (v.size / 16 + 1) * 16 : v.size);
    if (j->mode == 1) {
        if (v.digest.isEmpty()) {
            v.digest = r.digest;
        } else if (v.digest != r.digest) {
            // one key, one ciphertext: a differing digest means a broken worker
            logHosterUploadWarning(QStringLiteral("hoster upload: %1 at %2: ciphertext digest differs, link dropped").arg(v.name, run.host));
            v.refused[run.host] = QStringLiteral("digest");
            save();
            return;
        }
    }
    v.links.push_back(UploadLink{run.host, r.url, r.deleteUrl, r.fileId, nowMs(), nowMs(), false});
    logHosterUpload(QStringLiteral("hoster upload: %1 at %2: %3").arg(v.name, run.host, r.url));
    // republished with the new link once the job is done
    j->published = false;
    save();
    finishIfDone(*j);
    emit changed();
}

void Ed3kHosterUpload::onFailed(quint64 task, const QString& code, const QString& message)
{
    const auto it = m_running.find(task);
    if (it == m_running.end())
        return;
    const Running run = it->second;
    m_running.erase(it);
    UploadJob* j = findJob(run.job);
    if (!j || run.volume < 0 || std::size_t(run.volume) >= j->volumes.size())
        return;
    j->sentNow = 0;
    UploadVolume& v = j->volumes[std::size_t(run.volume)];
    logHosterUploadWarning(QStringLiteral("hoster upload: %1 at %2 failed: %3 %4").arg(v.name, run.host, code, message));
    if (code == QLatin1StringView("cancelled"))
        return;
    // the volume's disk unplugged: not the host's fault
    if (j->state == UploadState::Uploading && noteIfStorageGone(*j))
        return;
    if (code == QLatin1StringView("needSession"))
        m_sessions.erase(run.host);   // the saved cookies are stale: the resolver logs in afresh
    if (code == QLatin1StringView("needSession") && !run.sessionTried && m_resolver) {
        if (const auto acc = accountFor(run.host))
            if (const quint64 ask = m_resolver->uploadSession(run.host, acc->user, acc->password, acc->session)) {
                m_waitingSession[ask] = Running{run.job, run.volume, run.host, ask, true};
                return;
            }
    }
    if (code == QLatin1StringView("quota")) {
        m_hostPausedUntil[run.host] = nowMs() + kQuotaPauseMs;
    } else if (code == QLatin1StringView("network") || code == QLatin1StringView("server")) {
        auto& [tries, next] = m_retries[{run.job + QLatin1Char('/') + QString::number(run.volume), run.host}];
        if (++tries >= kMaxTries)
            v.refused[run.host] = code;
        else
            next = nowMs() + kRetryMs;
    } else {
        if (code == QLatin1StringView("login")) {
            m_tokens.erase(run.host);
            m_sessions.erase(run.host);
        }
        v.refused[run.host] = code;
        // the same size fails there in every volume and job: refuse them now, not one by one
        if (code == QLatin1StringView("tooLarge"))
            learnTooLarge(run.host, j->mode == 1 ? (v.size / 16 + 1) * 16 : v.size);
    }
    save();
    finishIfDone(*j);
    emit changed();
}

void Ed3kHosterUpload::onSession(quint64 ask, const QJsonObject& session)
{
    const auto it = m_waitingSession.find(ask);
    if (it == m_waitingSession.end())
        return;
    const Running run = it->second;
    m_waitingSession.erase(it);
    lockerup::Session s;
    s.cookies = session.value(QStringLiteral("cookies")).toArray();
    s.userAgent = session.value(QStringLiteral("userAgent")).toString();
    s.props = session.value(QStringLiteral("props")).toObject();
    if (const QString key = session.value(QStringLiteral("apiKey")).toString(); !key.isEmpty())
        s.props.insert(QStringLiteral("apiKey"), key);
    m_sessions[run.host] = s;
    UploadJob* j = findJob(run.job);
    if (j && j->state == UploadState::Uploading && m_worker && m_worker->isRunning())
        startUpload(*j, run.volume, run.host, s);
}

void Ed3kHosterUpload::onSessionFailed(quint64 ask, const QString& code, const QString& message)
{
    const auto it = m_waitingSession.find(ask);
    if (it == m_waitingSession.end())
        return;
    const Running run = it->second;
    m_waitingSession.erase(it);
    logHosterUploadWarning(QStringLiteral("hoster upload: no login session for %1: %2 %3").arg(run.host, code, message));
    if (UploadJob* j = findJob(run.job); j && run.volume >= 0 && std::size_t(run.volume) < j->volumes.size()) {
        if (code == QLatin1StringView("unavailable"))
            m_hostPausedUntil[run.host] = nowMs() + kRetryMs * 5;
        else
            j->volumes[std::size_t(run.volume)].refused[run.host] = code.isEmpty() ? QStringLiteral("login") : code;
        finishIfDone(*j);
        save();
        emit changed();
    }
}

void Ed3kHosterUpload::finishIfDone(UploadJob& job)
{
    if (job.state != UploadState::Uploading)
        return;
    if (std::ranges::any_of(m_running, [&job](const auto& kv) { return kv.second.job == job.id; })
        || std::ranges::any_of(m_waitingSession, [&job](const auto& kv) { return kv.second.job == job.id; }))
        return;
    // lockerup did not list its hosts yet (just started): nothing to say about any
    // was: a job resumed after a restart failed here with "no host takes it"
    if (m_hosts.empty())
        return;
    // more copies still possible (a retry waits, a host is busy or paused): not yet
    for (const UploadVolume& v : job.volumes)
        if (!nextHostFor(job, v, m_hosts, {}).isEmpty())
            return;
    if (!job.complete()) {
        QStringList why;
        for (const UploadVolume& v : job.volumes)
            if (v.liveLinks() == 0) {
                QStringList codes;
                for (const auto& [host, code] : v.refused)
                    codes << host + QLatin1Char(' ') + code;
                why << v.name + QStringLiteral(": ") + (codes.isEmpty() ? QStringLiteral("no host takes it") : codes.join(QStringLiteral(", ")));
            }
        job.state = UploadState::Failed;
        job.error = why.join(QStringLiteral("; "));
        logHosterUploadWarning(QStringLiteral("hoster upload: %1 failed: %2").arg(job.name, job.error));
        save();
        emit changed();
        return;
    }
    job.state = UploadState::Done;
    job.doneAt = nowMs();
    logHosterUpload(QStringLiteral("hoster upload: %1 is on the hosters").arg(job.name));
    if (!job.original())
        publish(job);
    // plain volumes need not stay: the links serve them (sealed ones carry the key in their SOURCE record)
    if (!m_prefs.keepVolumes && job.mode == kModePlain) {
        unshareVolumes(job);
        for (UploadVolume& v : job.volumes) {
            QFile::remove(v.path);
            QFile::remove(hashesPath(v.path));
        }
    }
    save();
    emit changed();
}

void Ed3kHosterUpload::publish(UploadJob& job)
{
    auto* eng = m_session.engine();
    if (!eng || job.fileRoot.size() != 32 || job.volumes.empty())
        return;
    const auto t = m_session.now();
    const ffi::Root fileRoot = rootFrom(job.fileRoot);
    // 1. the volumes' links (vouched: uploaded them ourselves, hoster.md §2)
    for (UploadVolume& v : job.volumes) {
        if (v.root.size() != 32)
            continue;
        const ffi::Root root = rootFrom(v.root);
        std::vector<const UploadLink*> live;
        for (const UploadLink& l : v.links)
            if (!l.offline)
                live.push_back(&l);
        if (job.mode == 1) {
            // jobs.json damaged: no one could open these copies
            if (!live.empty() && (v.key.size() != 32 || v.iv.size() != 16 || v.digest.size() != 32)) {
                logHosterUploadWarning(QStringLiteral("hoster upload: sealed links of %1 not shared: its key is damaged").arg(v.name));
                continue;
            }
            std::vector<ffi::LinkSourceIn> sources;
            for (const UploadLink* l : live) {
                if (int(sources.size()) >= kShareLinks)
                    break;
                ffi::LinkSourceIn s;
                s.url = l->url.toStdString();
                s.offset = 0;
                s.length = v.size;
                s.expires = 0;
                ffi::SealedIn sealed;
                sealed.alg = 1;
                std::copy_n(reinterpret_cast<const std::uint8_t*>(v.key.constData()), 32, sealed.key.begin());
                std::copy_n(reinterpret_cast<const std::uint8_t*>(v.iv.constData()), 16, sealed.iv.begin());
                std::copy_n(reinterpret_cast<const std::uint8_t*>(v.digest.constData()), 32, sealed.digest.begin());
                s.sealed = sealed;
                sources.push_back(std::move(s));
            }
            if (auto ok = eng->linkShareSources(root, sources); !ok)
                logHosterUploadDebug(QStringLiteral("hoster upload: sealed links of %1 not shared (error %2)").arg(v.name).arg(int(ok.error())));
        } else {
            std::vector<std::string> urls;
            std::vector<ffi::Bytes> aliases;
            for (const UploadLink* l : live) {
                if (int(urls.size()) < kShareLinks)
                    urls.push_back(l->url.toStdString());
                if (int(aliases.size()) < kAliasLinks)
                    if (auto a = ffi::linkAliasSame(l->url.toStdString(), root, v.size, v.name.toStdString()))
                        aliases.push_back(std::move(*a));
            }
            if (auto ok = eng->linkShare(root, urls); !ok)
                logHosterUploadDebug(QStringLiteral("hoster upload: links of %1 not shared (error %2)").arg(v.name).arg(int(ok.error())));
            if (!aliases.empty())
                (void)publishAliasRecords(aliases);
        }
    }
    // 2. the volumes manifest: volumes in order, plain links per member
    std::vector<ffi::SetMemberIn> members;
    for (const UploadVolume& v : job.volumes) {
        ffi::SetMemberIn m;
        m.root = rootFrom(v.root);
        m.size = v.size;
        m.path = v.name.toStdString();
        if (job.mode == 0)
            for (const UploadLink& l : v.links)
                if (!l.offline && int(m.links.size()) < kMemberLinks)
                    m.links.push_back(l.url.toStdString());
        members.push_back(std::move(m));
    }
    ffi::SetFields fields;
    fields.title = job.name.toStdString();
    fields.created = std::uint64_t(job.created / 1000);
    if (job.seed.size() != 32)
        job.seed = randomBytes(32);
    ffi::Key32 seed{};
    std::copy_n(reinterpret_cast<const std::uint8_t*>(job.seed.constData()), 32, seed.begin());
    auto manifest = ffi::setManifestWrite(std::uint64_t(nowMs() / 1000), seed, fields, members);
    if (!manifest) {
        logHosterUploadWarning(QStringLiteral("hoster upload: no volumes manifest for %1 (error %2)").arg(job.name).arg(int(manifest.error())));
        return;
    }
    const auto mb = manifest->bytes();
    const QByteArray manifestBytes(reinterpret_cast<const char*>(mb.data()), qsizetype(mb.size()));
    const QString manifestName = job.name + QStringLiteral(".volumes");
    const auto manifestRoot = shareBlob(manifestBytes, manifestName, std::nullopt);
    if (!manifestRoot) {
        logHosterUploadWarning(QStringLiteral("hoster upload: volumes manifest of %1 not shared").arg(job.name));
        return;
    }
    job.manifestRoot = bytesOf(*manifestRoot);
    // 3. PACKED: the file unpacks from these volumes (hoster.md §6, packer)
    std::vector<std::uint32_t> volumeIdx(job.volumes.size());
    for (std::uint32_t i = 0; i < volumeIdx.size(); ++i)
        volumeIdx[i] = i;
    if (auto ok = eng->packedOwn(t, fileRoot, job.size, std::span{reinterpret_cast<const std::byte*>(mb.data()), mb.size()}, volumeIdx,
                                 job.name.toStdString(), job.password.toStdString(), manifestName.toStdString());
        !ok) {
        // the file not shared whole here, or the node not ready: the tick tries again
        logHosterUploadDebug(QStringLiteral("hoster upload: PACKED of %1 not published (error %2)").arg(job.name).arg(int(ok.error())));
        return;
    }
    // 4. what the archive holds (§6.1), keyed by the first volume
    if (m_contents && job.mode == 0) {
        ArchiveListing listing;
        listing.first = rootFrom(job.volumes.front().root);
        listing.firstName = job.volumes.front().name;
        listing.password = job.password;
        listing.entries.push_back(ArchiveEntry{job.name, job.size, fileRoot});
        (void)m_contents->publishListing(listing);
    }
    job.published = true;
    logHosterUpload(QStringLiteral("hoster upload: %1 published (PACKED, %2 volume(s))").arg(job.name).arg(job.volumes.size()));
}

void Ed3kHosterUpload::withdraw(UploadJob& job)
{
    if (job.original())
        return;   // nothing published; its root is the shared file's own
    job.withdrawn = true;
    job.published = false;
    unpublishLinks(job);
    unshareVolumes(job);
}

void Ed3kHosterUpload::deleteRemote(const UploadJob& job)
{
    if (!m_worker)
        return;
    for (const UploadVolume& v : job.volumes)
        for (const UploadLink& l : v.links)
            if (const quint64 task = m_worker->deleteRemote(l.host, l.url, l.deleteUrl, lockerupAccount(l.host)))
                m_deletes[task] = QStringLiteral("%1 at %2").arg(v.name, l.host);
}

void Ed3kHosterUpload::unpublishLinks(const UploadJob& job)
{
    auto* eng = m_session.engine();
    if (!eng)
        return;
    const auto t = m_session.now();
    for (const UploadVolume& v : job.volumes) {
        if (v.root.size() != 32)
            continue;
        const ffi::Root root = rootFrom(v.root);
        (void)eng->linkShare(root, {});
        std::vector<ffi::Bytes> aliases;
        for (const UploadLink& l : v.links)
            if (auto a = ffi::linkAliasSame(l.url.toStdString(), root, v.size, v.name.toStdString()))
                aliases.push_back(std::move(*a));
        if (!aliases.empty())
            (void)eng->unpublishAlias(t, aliases);
    }
}

void Ed3kHosterUpload::shareVolumes(UploadJob& job)
{
    if (!isStarted() || job.original())
        return;
    for (int i = 0; i < int(job.volumes.size()); ++i) {
        const UploadVolume& v = job.volumes[std::size_t(i)];
        if (v.root.size() != 32 || !QFileInfo::exists(v.path))
            continue;
        const ffi::Root root = rootFrom(v.root);
        if (isShared(root))
            continue;
        QFile h(hashesPath(v.path));
        const QByteArray hashes = h.open(QIODevice::ReadOnly) ? h.readAll() : QByteArray();
        const std::span<const std::byte> hs{reinterpret_cast<const std::byte*>(hashes.constData()), std::size_t(hashes.size())};
        if (!shareMember(ffi::SharedFile{root, v.size, v.name.toStdString(), std::nullopt, std::nullopt, ffi::Have::complete(), hs},
                         job.id, i))
            continue;
        ffi::FileInfo info;
        info.root = root;
        info.size = v.size;
        info.name = v.name.toStdString();
        (void)publishShared(info);
    }
}

void Ed3kHosterUpload::unshareVolumes(UploadJob& job)
{
    unshareOwner(job.id);
}

void Ed3kHosterUpload::recheckLinks()
{
    if (!m_resolver || m_recheckHours <= 0)
        return;
    const qint64 now = nowMs();
    const qint64 due = qint64(m_recheckHours) * 3600 * 1000;
    for (UploadJob& j : m_jobs) {
        if (j.state != UploadState::Done || j.withdrawn)
            continue;
        for (int vi = 0; vi < int(j.volumes.size()); ++vi)
            for (UploadLink& l : j.volumes[std::size_t(vi)].links) {
                if (int(m_checks.size()) >= kChecksAtOnce)
                    return;
                if (l.offline || now - std::max(l.checkedAt, l.at) < due)
                    continue;
                if (std::ranges::any_of(m_checks, [&](const auto& kv) { return kv.second.first == j.id + QLatin1Char('\n') + l.url; }))
                    continue;
                const auto task = m_resolver->check(l.url, std::nullopt);
                if (task)
                    m_checks[task] = {j.id + QLatin1Char('\n') + l.url, vi};
            }
    }
}

void Ed3kHosterUpload::onResolverEvent(quint64 task, bool online)
{
    const auto it = m_checks.find(task);
    if (it == m_checks.end())
        return;
    const auto [key, vi] = it->second;
    m_checks.erase(it);
    const qsizetype cut = key.indexOf(QLatin1Char('\n'));
    UploadJob* j = findJob(key.left(cut));
    if (!j || vi < 0 || std::size_t(vi) >= j->volumes.size())
        return;
    const QString url = key.mid(cut + 1);
    UploadVolume& v = j->volumes[std::size_t(vi)];
    for (UploadLink& l : v.links) {
        if (l.url != url)
            continue;
        l.checkedAt = nowMs();
        if (online)
            break;
        l.offline = true;
        logHosterUpload(QStringLiteral("hoster upload: %1 at %2 is offline").arg(v.name, l.host));
        j->published = false;
        // the NeoLoader rule: the own dead link goes up again, to the same host
        if (deadLinkGoesUpAgain(*j, m_prefs.reupload)) {
            std::erase_if(v.links, [&url](const UploadLink& x) { return x.url == url; });
            j->state = UploadState::Uploading;
        } else if (j->original()) {
            v.refused[l.host] = QStringLiteral("offline");   // keeps the video host out until Retry
        }
        break;
    }
    save();
    emit changed();
}

void Ed3kHosterUpload::ensureWorker()
{
    if (!m_prefs.enabled)
        return;
    if (!m_worker || !m_worker->isRunning()) {
        if (nowMs() < m_nextWorkerTry)
            return;
        if (workerMissing()) {
            m_nextWorkerTry = nowMs() + kWorkerRetryMs;
            if (!std::exchange(m_missingLogged, true))
                logHosterUploadWarning(QStringLiteral("hoster upload: lockerup not found: %1").arg(QDir::toNativeSeparators(workerBinary())));
            return;
        }
        m_missingLogged = false;
    }
    if (!m_worker) {
        m_worker = std::make_unique<lockerup::Worker>(this);
        connect(m_worker.get(), &lockerup::Worker::ready, this, [this](int protocol, const QString& version) {
            logHosterUpload(QStringLiteral("hoster upload: lockerup %1 (protocol %2)").arg(version).arg(protocol));
            m_hostsAsked = false;
        });
        connect(m_worker.get(), &lockerup::Worker::hostsListed, this, [this](quint64, const QList<lockerup::HostInfo>& hosts) {
            m_hosts.clear();
            for (const lockerup::HostInfo& h : hosts)
                m_hosts.push_back(UploadHostInfo{h.host.toLower(), h.domains, h.login, h.maxSize, h.apiKey, h.chunked, h.videoOnly, h.manualOnly});
            // what tooLarge taught this run stays
            for (UploadHostInfo& h : m_hosts)
                if (const auto it = m_hostLimits.find(h.host); it != m_hostLimits.end() && (!h.maxSize || it->second < h.maxSize))
                    h.maxSize = it->second;
            emit changed();
        });
        connect(m_worker.get(), &lockerup::Worker::progress, this, [this](quint64 task, quint64 sent, quint64 total) {
            Q_UNUSED(total)
            if (const auto it = m_running.find(task); it != m_running.end()) {
                if (sent > it->second.sent)
                    m_sentBytes += sent - it->second.sent;
                it->second.sent = sent;
                if (UploadJob* j = findJob(it->second.job))
                    j->sentNow = sent;
            }
        });
        connect(m_worker.get(), &lockerup::Worker::uploaded, this, &Ed3kHosterUpload::onUploaded);
        connect(m_worker.get(), &lockerup::Worker::failed, this, &Ed3kHosterUpload::onFailed);
        connect(m_worker.get(), &lockerup::Worker::deleted, this, [this](quint64 id, bool ok, const QString& message) {
            const auto it = m_deletes.find(id);
            const QString what = it == m_deletes.end() ? QStringLiteral("a file") : it->second;
            if (it != m_deletes.end())
                m_deletes.erase(it);
            if (ok)
                logHosterUpload(QStringLiteral("hoster upload: removed %1").arg(what));
            else
                logHosterUploadWarning(QStringLiteral("hoster upload: removing %1 failed: %2").arg(what, message));
        });
        connect(m_worker.get(), &lockerup::Worker::exited, this, [this](const QString& why) {
            logHosterUploadWarning(QStringLiteral("hoster upload: lockerup ended: %1").arg(why));
            m_hostsAsked = false;
        });
        connect(m_worker.get(), &lockerup::Worker::logLine, this, [](const QString& line) { logHosterUploadDebug(QStringLiteral("lockerup: ") + line); });
    }
    if (!m_worker->isRunning()) {
        m_worker->setBinary(workerBinary());   // may have been put next to the core meanwhile
        if (!m_worker->start()) {
            m_nextWorkerTry = nowMs() + kWorkerRetryMs;
            return;
        }
        m_worker->configure({m_proxy, m_bind, kUserAgent, m_rate, m_prefs.plainHttp});
        m_hostsAsked = false;
    }
    if (!m_hostsAsked) {
        m_hostsAsked = true;
        (void)m_worker->requestHosts();
    }
}

QString Ed3kHosterUpload::workerBinary() const
{
    return m_binary.isEmpty() ? lockerup::Worker::defaultBinary() : m_binary;
}

bool Ed3kHosterUpload::workerMissing() const
{
    return !(m_worker && m_worker->isRunning()) && !QFileInfo(workerBinary()).isExecutable();
}

std::optional<Ed3kHosterAccount> Ed3kHosterUpload::accountFor(const QString& domain) const
{
    for (const Ed3kHosterAccount& a : m_accounts)
        if (domainMatches(a.host, domain))
            return a;
    // the account may be under one of the host's other domains
    if (const UploadHostInfo* h = hostFor(m_hosts, domain))
        for (const Ed3kHosterAccount& a : m_accounts)
            if (domainMatches(a.host, h->host) || std::ranges::any_of(h->domains, [&a](const QString& d) { return domainMatches(a.host, d); }))
                return a;
    return std::nullopt;
}

std::optional<lockerup::Account> Ed3kHosterUpload::lockerupAccount(const QString& domain) const
{
    const auto a = accountFor(domain);
    if (!a)
        return std::nullopt;
    lockerup::Account out{a->user, a->password, {}, a->uploadKey, a->chunkedUpload};
    // the resolver's saved login (an API token, as for Keep2Share sites) spares a login and its captcha
    if (!a->session.isEmpty())
        out.token = QJsonDocument::fromJson(a->session).object().value(QStringLiteral("auth_token")).toString();
    if (const auto t = m_tokens.find(domain); t != m_tokens.end())
        out.token = t->second;
    return out;
}

QString Ed3kHosterUpload::stagingRoot() const
{
    for (const QString& t : m_tempDirs)
        if (!t.isEmpty() && QFileInfo(t).isDir())
            return QDir(t).filePath(QStringLiteral("hoster-upload"));
    return {};
}

bool Ed3kHosterUpload::dayCapReached() const
{
    return m_prefs.dayCapGB > 0 && m_dayBytes >= std::uint64_t(m_prefs.dayCapGB) << 30;
}

// Note: few hosters state a per-account size limit. Rapidgator (login reply upload.max_file_size)
// and XFS web (upload page MAX_FILE_SIZE / max_upload_filesize) do; lockerup reads both only at
// upload time. XFS API, K2S, Pixeldrain, Gofile, 1fichier and web hosters only document it or
// reply tooLarge after the upload. A lockerup limits probe would cover just those two, so the
// 200 MB default volume plus learning from tooLarge (learnTooLarge) is used.
std::uint64_t Ed3kHosterUpload::hostLimit(const QString& domain) const
{
    std::uint64_t limit = 0;
    const auto tighter = [&limit](std::uint64_t l) {
        if (l && (!limit || l < limit))
            limit = l;
    };
    const UploadHostInfo* info = hostFor(m_hosts, domain);
    if (info)
        tighter(info->maxSize);
    if (const auto it = m_hostLimits.find(info ? info->host : domain.toLower()); it != m_hostLimits.end())
        tighter(it->second);
    return limit;
}

QString Ed3kHosterUpload::checkFits(const SourceFile& file, int mode, QStringList& hosts) const
{
    const bool original = mode == kModeOriginal;
    // a name of no known type (.m2ts) is lockerup's to judge: it refuses before sending
    if (const ED2KFileType type = getED2KFileTypeID(file.name);
        original && type != ED2KFileType::Video && type != ED2KFileType::Any)
        return QStringLiteral("%1: video files only").arg(hosts.join(QStringLiteral(", ")));
    // the volumes are written before the first byte goes up
    if (const QString root = stagingRoot(); !original && !root.isEmpty()) {
        const QStorageInfo disk(QFileInfo(root).absolutePath());
        const std::uint64_t need = file.size + kArchiveOverhead + kStagingMargin;
        if (disk.isValid() && disk.bytesAvailable() >= 0 && std::uint64_t(disk.bytesAvailable()) < need)
            return QStringLiteral("%1 MiB free in the temp folder, the volumes need %2 MiB")
                .arg(argStr(disk.bytesAvailable() >> 20), argStr(need >> 20));
    }
    const std::uint64_t body = original ? file.size : largestVolume(file.size, m_prefs.partBytes(), mode);
    QStringList refused;
    bool tooLarge = false;
    for (auto it = hosts.begin(); it != hosts.end();) {
        // uploads are packed volumes, video hosts take none
        if (const UploadHostInfo* info = hostFor(m_hosts, *it); info && info->videoOnly && !original) {
            refused << QStringLiteral("%1 takes video files only").arg(argStr(*it));
            it = hosts.erase(it);
        } else if (const std::uint64_t limit = hostLimit(*it); limit && body > limit) {
            refused << QStringLiteral("%1 takes %2 MiB at most").arg(argStr(*it), argStr(limit >> 20));
            tooLarge = true;
            it = hosts.erase(it);
        } else {
            ++it;
        }
    }
    if (hosts.isEmpty() && !tooLarge && !refused.isEmpty())
        return QStringLiteral("no hoster for packed volumes (%1)").arg(refused.join(QStringLiteral(", ")));
    if (hosts.isEmpty() && original)
        return QStringLiteral("the file is too large (%1)").arg(refused.join(QStringLiteral(", ")));
    if (hosts.isEmpty())
        return QStringLiteral("volumes of %1 MiB are too large (%2): choose a smaller volume size")
            .arg(argStr(body >> 20), refused.join(QStringLiteral(", ")));
    if (!refused.isEmpty())
        logHosterUpload(QStringLiteral("hoster upload: %1 skips %2").arg(argStr(file.name), refused.join(QStringLiteral(", "))));
    return {};
}

void Ed3kHosterUpload::learnTooLarge(const QString& domain, std::uint64_t bytes)
{
    if (bytes == 0)
        return;
    const QString d = domain.toLower();
    const auto found = std::ranges::find_if(m_hosts, [&d](const UploadHostInfo& h) { return h.host == d || h.domains.contains(d); });
    UploadHostInfo* info = found == m_hosts.end() ? nullptr : &*found;
    const QString key = info ? info->host : d;
    const std::uint64_t limit = bytes - 1;
    if (auto& l = m_hostLimits[key]; !l || limit < l)
        l = limit;
    if (info && (!info->maxSize || limit < info->maxSize))
        info->maxSize = limit;
    logHosterUploadWarning(QStringLiteral("hoster upload: %1 takes less than %2 MiB per file, larger volumes skip it")
                   .arg(argStr(domain), argStr(bytes >> 20)));
    // the uploading jobs drop it now (nextHostFor skips it), ending the ones nothing else takes
    for (UploadJob& j : m_jobs)
        if (j.state == UploadState::Uploading)
            finishIfDone(j);
}

void Ed3kHosterUpload::countDay(std::uint64_t bytes)
{
    if (dayNumber() != m_day) {
        m_day = dayNumber();
        m_dayBytes = 0;
        m_dayAutoJobs = 0;
    }
    m_dayBytes += bytes;
}

void Ed3kHosterUpload::sampleRequests(const std::vector<UploadCandidate>& candidates)
{
    const qint64 today = dayNumber();
    QSet<QByteArray> seen;
    for (const UploadCandidate& c : candidates) {
        if (c.requests == 0 && !m_samples.contains(c.md4))
            continue;
        seen.insert(c.md4);
        m_samples[c.md4][today] = c.requests;
    }
    for (auto it = m_samples.begin(); it != m_samples.end();) {
        std::erase_if(it->second, [today](const auto& kv) { return kv.first < today - kSampleDays; });
        if (it->second.empty() || !seen.contains(it->first))
            it = m_samples.erase(it);
        else
            ++it;
    }
    saveSamples();
}

void Ed3kHosterUpload::loadSamples()
{
    QFile f(configPath(QStringLiteral("requests.json")));
    if (!f.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        const QByteArray md4 = QByteArray::fromHex(it.key().toLatin1());
        if (md4.size() != 16)
            continue;
        const QJsonObject days = it.value().toObject();
        for (auto d = days.begin(); d != days.end(); ++d)
            m_samples[md4][d.key().toLongLong()] = std::uint32_t(d.value().toDouble());
    }
}

void Ed3kHosterUpload::saveSamples() const
{
    QJsonObject root;
    for (const auto& [md4, days] : m_samples) {
        QJsonObject d;
        for (const auto& [day, n] : days)
            d.insert(QString::number(day), double(n));
        root.insert(QString::fromLatin1(md4.toHex()), d);
    }
    if (root.isEmpty() && !QFile::exists(configPath(QStringLiteral("requests.json"))))
        return;
    BackgroundFileWriter::instance().write(configPath(QStringLiteral("requests.json")), QJsonDocument(root).toJson(QJsonDocument::Compact),
                                           &BackgroundFileWriter::saveFile);
}

} // namespace eMule::ed3k

#endif // EMULE_HAVE_HOSTER_UPLOAD
