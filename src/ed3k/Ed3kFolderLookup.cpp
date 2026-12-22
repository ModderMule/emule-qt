/// @file Ed3kFolderLookup.cpp
/// @brief The SET records others published of a folder link — implementation.

#include "Ed3kFolderLookup.h"

#include "Ed3kSession.h"
#include "Ed3kSetManifest.h"
#include "Ed3kStore.h"
#include "utils/ArgStr.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/HosterLinkPrivacy.h"
#include "utils/Log.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <memory>
#include <set>
#include <utility>

namespace eMule::ed3k {

namespace ev = ::ed3k::event;

namespace {

constexpr int kDelayMs = 1500;                 ///< a plain file link is told by then: not searched
constexpr int kSearchMs = 45 * 1000;           ///< as the lookup of a file link
constexpr int kFetchMs = 30 * 1000;            ///< the manifests, once found
constexpr int kMoreMs = 8 * 1000;              ///< the other manifests, once one is here
constexpr qint64 kIdleMs = 30LL * 60 * 1000;   ///< a finished one nobody asks for
constexpr qint64 kKeepMs = 30LL * 24 * 3600 * 1000;
constexpr int kTickMs = 500;
constexpr int kSaveMs = 2000;
constexpr std::size_t kMaxTries = 3;           ///< roots per name (alias.md §3)

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString ownerOf(quint32 job)
{
    return QStringLiteral("F%1").arg(job);
}

QString hexOfKey(const ffi::Key32& key)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(key.data()), qsizetype(key.size())).toHex());
}

std::optional<ffi::Key32> keyOfHex(const QString& hex)
{
    const QByteArray b = QByteArray::fromHex(hex.toLatin1());
    ffi::Key32 key{};
    if (std::size_t(b.size()) != key.size())
        return std::nullopt;
    std::copy_n(reinterpret_cast<const std::uint8_t*>(b.constData()), key.size(), key.begin());
    return key;
}

} // namespace

Ed3kFolderLookup::Ed3kFolderLookup(Ed3kSession& session, const QString& configDir, QObject* parent)
    : Ed3kJoinBase(session, configDir, QStringLiteral("folderlookup"), parent)
    , m_configDir(configDir)
    , m_delayMs(kDelayMs)
    , m_searchMs(kSearchMs)
    , m_fetchMs(kFetchMs)
{
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, &Ed3kFolderLookup::onTick);
    m_save.setSingleShot(true);
    m_save.setInterval(kSaveMs);
    connect(&m_save, &QTimer::timeout, this, [this] {
        if (m_loaded)   // else adopt() saves
            save();
    });
}

Ed3kFolderLookup::~Ed3kFolderLookup()
{
    if (m_dirty)
        save();
}

void Ed3kFolderLookup::start()
{
    if (m_started || !m_session.isRunning())
        return;
    beginStart();
    dropBanned();
}

void Ed3kFolderLookup::stop()
{
    if (!m_started)
        return;
    m_tick.stop();
    // whoever waits goes on with nothing found
    std::vector<Done> waiting;
    for (auto& [id, j] : m_jobs)
        std::ranges::move(j.waiting, std::back_inserter(waiting));
    if (auto* e = m_session.engine())
        for (const auto& [search, id] : m_searches)
            (void)e->aliasSearchEnd(search);
    m_searches.clear();
    m_jobs.clear();
    closeAll();
    for (const Done& done : waiting)
        done({});
}

void Ed3kFolderLookup::loadAsync()
{
    if (m_loaded || m_loading)
        return;
    m_loading = true;
    QPointer<Ed3kFolderLookup> self(this);
    QThreadPool::globalInstance()->start([self, path = file()] {
        auto saved = std::make_shared<QHash<QByteArray, Known>>(readSaved(path));
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, saved] {
            if (self && !self->m_loaded)
                self->adopt(std::move(*saved));
        }, Qt::QueuedConnection);
    });
}

void Ed3kFolderLookup::save()
{
    if (!m_loaded)   // shutdown before the read came back
        adopt(readSaved(file()));
    m_save.stop();
    m_dirty = false;
    const qint64 now = nowMs();
    m_known.removeIf([now](const QHash<QByteArray, Known>::iterator it) { return now - it.value().at > kKeepMs; });
    QJsonArray list;
    for (auto it = m_known.cbegin(); it != m_known.cend(); ++it) {
        const Known& k = it.value();
        QJsonArray publishers;
        for (const ffi::Key32& p : k.file.publishers)
            publishers.append(hexOfKey(p));
        QJsonObject o{{QStringLiteral("link"), QString::fromLatin1(it.key().toHex())},
                      {QStringLiteral("manifest"), hexOf(k.manifest.bytes)},
                      {QStringLiteral("root"), hexOf(k.file.root.bytes)},
                      {QStringLiteral("size"), qint64(k.file.size)},
                      {QStringLiteral("name"), k.file.name},
                      {QStringLiteral("publishers"), publishers},
                      {QStringLiteral("own"), k.file.ownLink},
                      {QStringLiteral("at"), k.at}};
        if (!k.others.isEmpty())
            o.insert(QStringLiteral("others"), QJsonArray::fromStringList(k.others));
        list.append(o);
    }
    // nothing found and no file yet: create nothing under config/ed3k (#105)
    auto& writer = BackgroundFileWriter::instance();
    if (list.isEmpty() && !QFileInfo::exists(file()) && !writer.pending(file()))
        return;
    writer.write(file(), QJsonDocument(QJsonObject{{QStringLiteral("files"), list}}).toJson(QJsonDocument::Compact), {});
}

void Ed3kFolderLookup::crawling(const QString& url)
{
    (void)jobFor(url);
}

void Ed3kFolderLookup::expanded(const QString& url, const QList<ResolverLink>& links)
{
    // a file's own link or a video in several qualities: no folder
    const bool folder = !links.isEmpty() && std::ranges::none_of(links, [&url](const ResolverLink& l) { return l.url == url || !l.variants.isEmpty(); });
    const quint32 id = folder ? jobFor(url) : jobOf(url);
    const auto it = m_jobs.find(id);
    if (it == m_jobs.end())
        return;
    if (!folder) {
        if (it->second.waiting.empty())
            drop(id);
        return;
    }
    QStringList own;
    own.reserve(links.size());
    for (const ResolverLink& l : links)
        own << l.url;
    it->second.own = std::move(own);
    startNow(id);
    resolve(id);
}

bool Ed3kFolderLookup::listFor(const QString& url, Done done)
{
    const quint32 id = jobFor(url);
    const auto it = m_jobs.find(id);
    if (it == m_jobs.end())
        return false;
    it->second.waiting.push_back(std::move(done));
    startNow(id);
    // was: resolve(id) here; the caller first notes that it waits
    QTimer::singleShot(0, this, [this, id] { resolve(id); });
    return true;
}

std::optional<Ed3kHosterJoin::KnownFile> Ed3kFolderLookup::knownFile(const QString& url) const
{
    // was: none while off; callers ask only for links they look up (a link's own choice)
    if (m_known.isEmpty())
        return std::nullopt;
    const auto it = m_known.constFind(idOf(url));
    if (it == m_known.cend() || nowMs() - it->at > kKeepMs)
        return std::nullopt;
    return it->file;
}

QStringList Ed3kFolderLookup::otherLinks(const QString& url) const
{
    return m_known.isEmpty() ? QStringList() : m_known.value(idOf(url)).others;
}

void Ed3kFolderLookup::claimFalse(const QString& url)
{
    const auto it = m_known.constFind(idOf(url));
    if (it == m_known.cend())
        return;
    const Known k = *it;
    logWarning(QStringLiteral("the published list of a folder link is false (%1 delivers another file), its publisher(s) are ignored")
                   .arg(QUrl(url).host()));
    m_known.removeIf([&k](const QHash<QByteArray, Known>::iterator o) { return o.value().manifest == k.manifest; });
    changed();
    blame(k.file.publishers);
}

void Ed3kFolderLookup::setTimesForTests(int delayMs, int searchMs, int fetchMs)
{
    m_delayMs = delayMs;
    m_searchMs = searchMs;
    m_fetchMs = fetchMs;
}

void Ed3kFolderLookup::manifestForTests(const QString& url, const QByteArray& file, const std::vector<ffi::Key32>& publishers)
{
    quint32 id = jobOf(url);
    if (id == 0)
        id = m_nextJob++;
    Job& j = m_jobs[id];
    j.url = url;
    j.started = true;
    Candidate c;
    c.publishers = publishers;
    c.name = QStringLiteral("folder.ed3kset");
    ffi::Hasher h;
    (void)h.update(spanOf(file));
    if (const auto done = h.finish())
        c.manifest = done->root;
    takeManifest(c, file);
    if (!c.files.empty())
        j.candidates.push_back(std::move(c));
    finish(id);
}

// -- Ed3kJoinBase -------------------------------------------------------------

void Ed3kFolderLookup::onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data)
{
    const auto it = m_jobs.find(owner.startsWith(u'F') ? owner.mid(1).toUInt() : 0);
    if (it == m_jobs.end() || member < 0 || std::size_t(member) >= it->second.candidates.size())
        return;
    Job& j = it->second;
    Candidate& c = j.candidates[std::size_t(member)];
    if (!c.pending || c.manifest != root)
        return;
    c.pending = false;
    takeManifest(c, data);
    if (std::ranges::none_of(j.candidates, &Candidate::pending))
        finish(it->first);
    else if (!c.files.empty())
        j.endAt = std::min(j.endAt, nowMs() + kMoreMs);
}

void Ed3kFolderLookup::onOtherEvent(const ffi::Event& event)
{
    if (const auto* found = std::get_if<ev::AliasFound>(&event); found && m_searches.contains(found->search)) {
        onAliasFound(*found);
    } else if (const auto* banned = std::get_if<ev::AliasBanned>(&event); banned && !m_known.isEmpty()) {
        // ignored for whatever claim: what they alone named is not used
        const auto isBanned = [banned](const ffi::Key32& k) { return std::ranges::find(banned->publishers, k) != banned->publishers.end(); };
        const auto gone = m_known.removeIf([&isBanned](QHash<QByteArray, Known>::iterator it) {
            auto& p = it.value().file.publishers;
            return std::erase_if(p, isBanned) > 0 && p.empty();
        });
        if (gone > 0)
            changed();
    }
}

Ed3kJoinBase::LogCategory Ed3kFolderLookup::logCategory() const
{
    return &lcEmuleHoster;
}

// -- private ------------------------------------------------------------------

bool Ed3kFolderLookup::wanted(const QString& url) const
{
    // a link that may carry a login is never published; no contacts: nobody to ask
    return m_enabled && m_started && m_session.engine() && m_session.contactCount() > 0 && !linkLooksPrivate(url) && !idOf(url).isEmpty();
}

quint32 Ed3kFolderLookup::jobFor(const QString& url)
{
    if (const quint32 id = jobOf(url))
        return id;
    if (int(m_jobs.size()) >= kMaxJobs || !wanted(url))
        return 0;
    const quint32 id = m_nextJob++;
    Job& j = m_jobs[id];
    j.url = url;
    j.startAt = nowMs() + m_delayMs;
    if (!m_tick.isActive())
        m_tick.start();
    return id;
}

quint32 Ed3kFolderLookup::jobOf(const QString& url) const
{
    const auto it = std::ranges::find_if(m_jobs, [&url](const auto& j) { return j.second.url == url; });
    return it == m_jobs.end() ? 0 : it->first;
}

void Ed3kFolderLookup::startNow(quint32 id)
{
    const auto it = m_jobs.find(id);
    if (it == m_jobs.end() || it->second.started)
        return;
    Job& j = it->second;
    j.startAt = 0;
    // more than kMaxRunning: the tick starts it once one ended
    if (std::ranges::count_if(m_jobs, [](const auto& o) { return o.second.started && !o.second.finished; }) >= kMaxRunning)
        return;
    j.started = true;
    j.endAt = nowMs() + m_searchMs;
    auto* e = m_session.engine();
    const QByteArray link = idOf(j.url);
    const auto search = e ? e->aliasSearchStart(m_session.now(), "url",
                                                std::span{reinterpret_cast<const std::uint8_t*>(link.constData()), std::size_t(link.size())},
                                                ED3K_REL_SET)
                          : std::unexpected(ffi::Error::State);
    if (!search) {
        j.finished = true;   // resolved by the tick or the caller
        return;
    }
    j.search = *search;
    m_searches[*search] = id;
    pumpSession();
}

void Ed3kFolderLookup::onTick()
{
    const qint64 now = nowMs();
    std::vector<quint32> ids;
    for (const auto& [id, j] : m_jobs)
        ids.push_back(id);
    for (const quint32 id : ids) {
        const auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            continue;
        Job& j = it->second;
        if (!j.started && j.startAt <= now)
            startNow(id);
        else if (j.started && !j.finished && j.endAt <= now)
            finish(id);
        else if (j.finished && now - j.endAt > kIdleMs)
            drop(id);   // its expansion never answered
        else if (j.finished)
            resolve(id);
    }
    if (m_jobs.empty())
        m_tick.stop();
}

void Ed3kFolderLookup::onAliasFound(const ev::AliasFound& found)
{
    const quint32 id = m_searches[found.search];
    m_searches.erase(found.search);
    auto* e = m_session.engine();
    std::vector<Candidate> candidates;
    while (e && candidates.size() < std::min<std::size_t>(found.roots, kMaxTries)) {
        const auto next = e->aliasSearchNext(found.search);
        if (!next || !*next)
            break;
        const auto& c = **next;
        candidates.push_back({c.root, c.size, QString::fromStdString(c.name), c.publishers, {}, false});
    }
    if (e)
        (void)e->aliasSearchEnd(found.search);
    const auto it = m_jobs.find(id);
    if (it == m_jobs.end())
        return;
    Job& j = it->second;
    j.search.reset();
    j.candidates = std::move(candidates);
    j.endAt = nowMs() + m_fetchMs;
    bool any = false;
    for (std::size_t i = 0; i < j.candidates.size(); ++i) {
        Candidate& c = j.candidates[i];
        c.pending = fetchBlob(c.manifest, c.size, ownerOf(id), int(i));
        any = any || c.pending;
    }
    pumpSession();
    if (!any)
        finish(id);
}

void Ed3kFolderLookup::takeManifest(Candidate& c, const QByteArray& data)
{
    c.files.clear();
    const auto m = ffi::folderCheck(spanOf(data)) ? Ed3kSetManifest::parse(data) : std::nullopt;
    if (!m) {
        // §4: not the canonical manifest of a folder: a false claim
        logWarning(QStringLiteral("a published folder list is malformed, its %1 publisher(s) are ignored").arg(c.publishers.size()));
        blame(c.publishers);
        return;
    }
    for (const Ed3kSetEntry& f : m->files)
        if (f.size > 0)   // an empty file has nothing to download
            c.files.push_back({f.path.section(u'/', -1), f.size, f.root, f.links});
}

void Ed3kFolderLookup::finish(quint32 id)
{
    const auto it = m_jobs.find(id);
    if (it == m_jobs.end())
        return;
    Job& j = it->second;
    if (j.search) {
        if (auto* e = m_session.engine())
            (void)e->aliasSearchEnd(*j.search);
        m_searches.erase(*j.search);
        j.search.reset();
    }
    stopDownloads(ownerOf(id));
    for (Candidate& c : j.candidates)
        c.pending = false;
    std::erase_if(j.candidates, [](const Candidate& c) { return c.files.empty(); });
    j.finished = true;
    j.endAt = nowMs();
    resolve(id);
}

void Ed3kFolderLookup::resolve(quint32 id)
{
    const auto it = m_jobs.find(id);
    if (it == m_jobs.end() || !it->second.finished || (!it->second.own && it->second.waiting.empty()))
        return;
    const Job j = std::move(it->second);
    m_jobs.erase(it);
    const QString host = QUrl(j.url).host();
    QStringList urls;
    if (j.own) {
        // the own list wins: a file only for a link of it, of the record most sites publish
        QHash<QByteArray, QString> own;
        for (const QString& u : *j.own)
            if (const QByteArray link = idOf(u); !link.isEmpty())
                own.insert(link, u);
        for (const Candidate& c : j.candidates)
            for (const auto& f : c.files)
                for (const QString& l : f.links)
                    if (const QString u = own.take(idOf(l)); !u.isEmpty()) {
                        remember(c, f, u, true);
                        urls << u;
                    }
        if (!urls.isEmpty())
            logInfo(QStringLiteral("folder link at %1: %2 of %3 file(s) known in ed3k").arg(argStr(host), argStr(urls.size()), argStr(j.own->size())));
    }
    if (!j.waiting.empty()) {
        QList<ResolverLink> links;
        if (!j.candidates.empty()) {
            const Candidate& c = j.candidates.front();
            QString package = c.name;
            if (package.endsWith(QLatin1StringView(".ed3kset"), Qt::CaseInsensitive))
                package.chop(8);
            for (const auto& f : c.files) {
                for (const QString& l : f.links) {
                    remember(c, f, l, false);
                    urls << l;
                }
                ResolverLink r;
                r.url = f.links.constFirst();   // §4.2: every member has one
                r.name = f.name;
                r.host = QUrl(r.url).host();
                r.size = f.size;
                r.package = package;
                links << r;
            }
            logInfo(QStringLiteral("folder link at %1: the hoster gives no list, %2 file(s) from the one published in ed3k")
                        .arg(argStr(host), argStr(links.size())));
        }
        for (const Done& done : j.waiting)
            done(links);
    }
    if (!urls.isEmpty())
        emit filesKnown(urls);
}

void Ed3kFolderLookup::drop(quint32 id)
{
    const auto it = m_jobs.find(id);
    if (it == m_jobs.end())
        return;
    if (it->second.search) {
        if (auto* e = m_session.engine())
            (void)e->aliasSearchEnd(*it->second.search);
        m_searches.erase(*it->second.search);
    }
    m_jobs.erase(it);
    stopDownloads(ownerOf(id));
}

void Ed3kFolderLookup::remember(const Candidate& c, const Candidate::File& f, const QString& url, bool ownLink)
{
    const QByteArray id = idOf(url);
    if (id.isEmpty())
        return;
    if (m_known.size() >= kMaxKnown && !m_known.contains(id)) {
        auto oldest = m_known.begin();
        for (auto it = m_known.begin(); it != m_known.end(); ++it)
            if (it->at < oldest->at)
                oldest = it;
        m_known.erase(oldest);
    }
    Known& k = m_known[id];
    // what a list says of a link the hoster itself names wins over a list nobody could compare
    if (!ownLink && k.file.ownLink && nowMs() - k.at <= kKeepMs)
        return;
    // was: || k.file.ownLink; a list nobody could compare then took over the trust of an expired entry
    const bool own = ownLink;
    k.manifest = c.manifest;
    k.file = {f.root, f.size, f.name, c.publishers, own};
    k.others = own ? QStringList() : f.links;
    k.others.removeAll(url);
    k.at = nowMs();
    changed();
}

void Ed3kFolderLookup::blame(const std::vector<ffi::Key32>& publishers)
{
    auto* e = m_session.engine();
    if (!e || publishers.empty())
        return;
    if (auto ok = e->aliasBan(m_session.now(), publishers); !ok)
        logDebug([&]() -> QString { return QStringLiteral("ban of a folder link's publishers failed (error %1)").arg(errorName(ok.error())); });
}

void Ed3kFolderLookup::changed()
{
    m_dirty = true;
    m_save.start();
}

void Ed3kFolderLookup::adopt(QHash<QByteArray, Known> saved)
{
    m_loaded = true;
    m_loading = false;
    for (auto it = m_known.cbegin(); it != m_known.cend(); ++it)
        saved.insert(it.key(), it.value());
    m_known = std::move(saved);
    dropBanned();
    if (m_dirty)
        m_save.start();
}

void Ed3kFolderLookup::dropBanned()
{
    const auto banned = m_known.isEmpty() ? std::set<ffi::Key32>() : m_session.bannedPublishers();
    if (banned.empty())
        return;
    const auto gone = m_known.removeIf([&banned](QHash<QByteArray, Known>::iterator it) {
        auto& p = it.value().file.publishers;
        return std::erase_if(p, [&banned](const ffi::Key32& k) { return banned.contains(k); }) > 0 && p.empty();
    });
    if (gone > 0)
        changed();
}

QByteArray Ed3kFolderLookup::idOf(const QString& url)
{
    const auto id = ffi::linkId(url.toStdString());
    return id ? QByteArray(reinterpret_cast<const char*>(id->data()), qsizetype(id->size())) : QByteArray();
}

QHash<QByteArray, Ed3kFolderLookup::Known> Ed3kFolderLookup::readSaved(const QString& path)
{
    QHash<QByteArray, Known> out;
    const auto raw = BackgroundFileWriter::readFile(path);
    if (!raw)
        return out;
    const QJsonArray list = QJsonDocument::fromJson(*raw).object().value(QStringLiteral("files")).toArray();
    for (const QJsonValue& v : list) {
        const QJsonObject o = v.toObject();
        const QByteArray link = QByteArray::fromHex(o.value(QStringLiteral("link")).toString().toLatin1());
        const auto manifest = rootFromHex(o.value(QStringLiteral("manifest")).toString());
        const auto root = rootFromHex(o.value(QStringLiteral("root")).toString());
        const qint64 size = o.value(QStringLiteral("size")).toInteger();
        if (link.size() != 32 || !manifest || !root || size <= 0 || out.size() >= kMaxKnown)
            continue;
        Known k;
        k.manifest = *manifest;
        k.file.root = *root;
        k.file.size = std::uint64_t(size);
        k.file.name = o.value(QStringLiteral("name")).toString();
        k.file.ownLink = o.value(QStringLiteral("own")).toBool();
        k.at = o.value(QStringLiteral("at")).toInteger();
        const QJsonArray publishers = o.value(QStringLiteral("publishers")).toArray();
        for (const QJsonValue& p : publishers)
            if (const auto key = keyOfHex(p.toString()))
                k.file.publishers.push_back(*key);
        const QJsonArray others = o.value(QStringLiteral("others")).toArray();
        for (const QJsonValue& u : others)
            k.others << u.toString();
        out.insert(link, k);
    }
    return out;
}

QString Ed3kFolderLookup::file() const
{
    return QDir(stateDir(m_configDir)).filePath(QStringLiteral("hoster/folders_found.json"));
}

} // namespace eMule::ed3k
