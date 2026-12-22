/// @file Ed3kFolderLinks.cpp
/// @brief The SET records of folder links — implementation.

#include "Ed3kFolderLinks.h"

#include "Ed3kSession.h"
#include "Ed3kStore.h"
#include "utils/ArgStr.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/HosterLinkPrivacy.h"
#include "utils/Log.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <memory>
#include <utility>

namespace eMule::ed3k {

namespace {

constexpr qint64 kDayMs = 24LL * 3600 * 1000;
constexpr qint64 kExpandEveryMs = 7 * kDayMs;   ///< hoster.md §4 (initial)
constexpr qint64 kRetryMs = kDayMs;             ///< after an expansion that could not tell
constexpr qint64 kForgetMs = 90 * kDayMs;       ///< a folder never downloaded whole
constexpr qint64 kRecheckMs = 3600 * 1000;      ///< a record that is out: told to the node again
constexpr int kTickMs = 60 * 1000;
constexpr int kSoonMs = 2000;
constexpr int kSaveMs = 2000;
constexpr std::size_t kMaxLinks = 65536;        ///< file-set.md §2.1

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

/// What a published record stands for: another one is published anew.
QByteArray digestOf(qint64 expandedAt, const std::vector<ffi::FolderMember>& members)
{
    QCryptographicHash h(QCryptographicHash::Sha256);
    const auto add = [&h](const void* p, std::size_t n) { h.addData(QByteArrayView(static_cast<const char*>(p), qsizetype(n))); };
    const auto text = [&add](const std::string& s) {
        const std::uint64_t n = s.size();
        add(&n, sizeof n);
        add(s.data(), s.size());
    };
    add(&expandedAt, sizeof expandedAt);
    for (const ffi::FolderMember& m : members) {
        text(m.entry.path);
        add(&m.entry.size, sizeof m.entry.size);
        add(m.entry.root.bytes.data(), m.entry.root.bytes.size());
        for (const std::string& l : m.links)
            text(l);
    }
    return h.result();
}

/// One path component of what the hoster calls a file.
QString component(const QString& name)
{
    QString n = name.trimmed();
    n.replace(QLatin1Char('/'), QLatin1Char('_'));
    n.replace(QLatin1Char('\\'), QLatin1Char('_'));
    return n;
}

/// The subfolder a link is in (§4.2); a level file-set.md §2.2 refuses ("..") gives no manifest.
QString dirOf(const QStringList& levels)
{
    QStringList out;
    for (const QString& l : levels)
        if (const QString c = component(l); !c.isEmpty())
            out << c;
    return out.join(QLatin1Char('/'));
}

} // namespace

Ed3kFolderLinks::Ed3kFolderLinks(Ed3kSession& session, const QString& configDir, QObject* parent)
    : Ed3kJoinBase(session, configDir, QStringLiteral("folders"), parent)
    , m_configDir(configDir)
    , m_expandEveryMs(kExpandEveryMs)
    , m_retryMs(kRetryMs)
{
    m_tick.setInterval(kTickMs);
    connect(&m_tick, &QTimer::timeout, this, qOverload<>(&Ed3kFolderLinks::update));
    m_soon.setSingleShot(true);
    m_soon.setInterval(kSoonMs);
    connect(&m_soon, &QTimer::timeout, this, qOverload<>(&Ed3kFolderLinks::update));
    m_save.setSingleShot(true);
    m_save.setInterval(kSaveMs);
    connect(&m_save, &QTimer::timeout, this, [this] {
        if (m_loaded)   // else adopt() saves
            save();
    });
}

Ed3kFolderLinks::~Ed3kFolderLinks()
{
    if (m_dirty)
        save();
}

void Ed3kFolderLinks::start()
{
    if (m_started || !m_session.isRunning())
        return;
    beginStart();
    m_tick.start();
    touch();
}

void Ed3kFolderLinks::stop()
{
    if (!m_started)
        return;
    m_tick.stop();
    m_soon.stop();
    // the node keeps when each record is due: not withdrawn, published again at the next start
    for (Folder& f : m_folders)
        f.out.reset();
    closeAll();
}

void Ed3kFolderLinks::setResolver(Ed3kResolver* resolver)
{
    if (m_resolver)
        disconnect(m_resolver, nullptr, this, nullptr);
    m_resolver = resolver;
    m_task.reset();
    if (m_resolver)
        connect(m_resolver, &Ed3kResolver::taskEvent, this, &Ed3kFolderLinks::onTaskEvent);
}

void Ed3kFolderLinks::setConfig(bool publish, bool ask)
{
    m_ask = ask;
    if (publish == m_publish)
        return;
    m_publish = publish;
    if (publish)
        touch();
    else
        withdrawAll();
}

void Ed3kFolderLinks::loadAsync()
{
    if (m_loaded || m_loading)
        return;
    m_loading = true;
    QPointer<Ed3kFolderLinks> self(this);
    QThreadPool::globalInstance()->start([self, path = file()] {
        auto saved = std::make_shared<std::vector<Folder>>(readSaved(path));
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, saved] {
            if (self && !self->m_loaded)
                self->adopt(std::move(*saved));
        }, Qt::QueuedConnection);
    });
}

void Ed3kFolderLinks::save()
{
    if (!m_loaded)   // shutdown before the read came back
        adopt(readSaved(file()));
    m_save.stop();
    m_dirty = false;
    QJsonArray folders;
    for (const Folder& f : m_folders) {
        QJsonArray links;
        for (const FolderLink& l : f.links) {
            QJsonObject o{{QStringLiteral("url"), l.url}, {QStringLiteral("name"), l.name}};
            if (!l.dir.isEmpty())
                o.insert(QStringLiteral("dir"), l.dir);
            if (l.dead)
                o.insert(QStringLiteral("dead"), true);
            links.append(o);
        }
        folders.append(QJsonObject{{QStringLiteral("url"), f.url},
                                   {QStringLiteral("name"), f.name},
                                   {QStringLiteral("expanded"), f.expandedAt},
                                   {QStringLiteral("published"), f.wasOut},
                                   {QStringLiteral("links"), links}});
    }
    // none kept and no file yet: create nothing under config/ed3k (#105)
    auto& writer = BackgroundFileWriter::instance();
    if (folders.isEmpty() && !QFileInfo::exists(file()) && !writer.pending(file()))
        return;
    writer.write(file(), QJsonDocument(QJsonObject{{QStringLiteral("folders"), folders}}).toJson(QJsonDocument::Indented), {});
}

void Ed3kFolderLinks::noteExpanded(const QString& url, const QList<ResolverLink>& links)
{
    if (url.isEmpty() || links.isEmpty() || linkLooksPrivate(url))
        return;
    if (std::size_t(links.size()) > kMaxLinks) {
        drop(url);
        return;
    }
    std::vector<FolderLink> now;
    QSet<QString> seen;
    QString name;
    for (const ResolverLink& l : links) {
        // a file's own link, a video in a chosen quality, a link of somebody's account: no folder to tell of
        if (l.url.isEmpty() || l.url == url || !l.variants.isEmpty() || linkLooksPrivate(l.url)) {
            drop(url);   // §4: one published before has other links now
            return;
        }
        if (name.isEmpty())
            name = component(l.package);
        if (!seen.contains(l.url)) {
            seen.insert(l.url);
            now.push_back({l.url, component(l.name), dirOf(l.dir)});
        }
    }
    if (name.isEmpty())
        name = QUrl(url).host();
    Folder* f = find(url);
    if (!f) {
        if (int(m_folders.size()) >= kMaxFolders) {
            // the oldest never published makes room
            auto oldest = m_folders.end();
            for (auto it = m_folders.begin(); it != m_folders.end(); ++it)
                if (!it->wasOut && (oldest == m_folders.end() || it->expandedAt < oldest->expandedAt))
                    oldest = it;
            if (oldest == m_folders.end())
                return;
            m_folders.erase(oldest);
        }
        f = &m_folders.emplace_back();
        f->url = url;
    }
    QHash<QString, bool> before;
    for (const FolderLink& l : f->links)
        before.insert(l.url, l.dead);
    const bool same = before.size() == qsizetype(now.size())
                      && std::ranges::all_of(now, [&before](const FolderLink& l) { return before.contains(l.url); });
    for (FolderLink& l : now)
        l.dead = before.value(l.url, false);
    if (!same) {
        // §4: other links than before end the record
        withdraw(*f);
        f->wasOut = false;
    }
    f->links = std::move(now);
    f->name = name.left(200);
    f->expandedAt = nowMs();
    f->retryAt = 0;
    changed();
    touch();
}

void Ed3kFolderLinks::onLinkChecked(const QString& url, Ed3kHosterJoin::LinkStatus status)
{
    using S = Ed3kHosterJoin::LinkStatus;
    if (status != S::Offline && status != S::Online)
        return;
    for (Folder& f : m_folders)
        for (FolderLink& l : f.links)
            if (l.url == url && l.dead != (status == S::Offline)) {
                l.dead = status == S::Offline;
                changed();
                touch();
            }
}

void Ed3kFolderLinks::touch()
{
    if (m_started && !m_folders.empty() && !m_soon.isActive())
        m_soon.start();
}

std::optional<ffi::Root> Ed3kFolderLinks::published(const QString& url) const
{
    const auto it = std::ranges::find(m_folders, url, &Folder::url);
    return it == m_folders.end() ? std::nullopt : it->out;
}

void Ed3kFolderLinks::setTimesForTests(qint64 expandEveryMs, qint64 retryMs)
{
    m_expandEveryMs = expandEveryMs;
    m_retryMs = retryMs;
}

Ed3kJoinBase::LogCategory Ed3kFolderLinks::logCategory() const
{
    return &lcEmuleHoster;
}

// -- private ------------------------------------------------------------------

Ed3kFolderLinks::Folder* Ed3kFolderLinks::find(const QString& url)
{
    const auto it = std::ranges::find(m_folders, url, &Folder::url);
    return it == m_folders.end() ? nullptr : &*it;
}

void Ed3kFolderLinks::update()
{
    if (!m_started || !m_loaded || !m_publish || !m_files || m_folders.empty() || !m_session.engine())
        return;
    const qint64 now = nowMs();
    if (std::erase_if(m_folders, [now](const Folder& f) { return !f.wasOut && !f.out && now - f.expandedAt > kForgetMs; }) > 0)
        changed();
    const auto files = m_files();
    for (Folder& f : m_folders)
        update(f, files);
    pumpSession();
    expandDue();
}

void Ed3kFolderLinks::update(Folder& f, const QHash<QString, Ed3kHosterJoin::LinkFile>& files)
{
    std::vector<ffi::FolderMember> members;
    std::vector<std::string> urls;
    f.ready = false;
    for (const FolderLink& l : f.links) {
        const auto file = files.constFind(l.url);
        const bool known = file != files.cend();
        if (known && file->root) {
            // §4: held whole; a volume deleted after unpacking counts (alias.md §3)
            if (file->size > 0 && !file->deleted && !hasLocalCopy(*file->root, {})) {
                withdraw(f);
                return;
            }
            QString name = l.name.isEmpty() ? component(file->name) : l.name;
            if (!l.dir.isEmpty())
                name = l.dir + QLatin1Char('/') + name;
            members.push_back({ffi::ContentEntry{name.toStdString(), file->size, *file->root}, {l.url.toStdString()}});
            urls.push_back(l.url.toStdString());
        } else if (!l.dead && !(known && file->dead)) {
            withdraw(f);   // not downloaded, or its link no longer confirmed
            return;
        }
    }
    if (members.empty()) {
        withdraw(f);
        return;
    }
    f.ready = true;
    // the list is old: asked again first (expandDue); one published before stays meanwhile
    if (isDue(f, nowMs()) && !f.wasOut)
        return;
    // out with exactly this: the manifest is not built again each minute, only now and then
    // (the node ends a record by itself when a member is no longer held)
    const QByteArray of = digestOf(f.expandedAt, members);
    if (f.out && f.outOf == of && nowMs() - f.outAt < kRecheckMs && isShared(*f.out))
        return;
    publish(f, members, urls);
    f.outOf = of;
    f.outAt = nowMs();
}

void Ed3kFolderLinks::publish(Folder& f, const std::vector<ffi::FolderMember>& members, const std::vector<std::string>& urls)
{
    const auto manifest = ffi::folderManifest(members);
    if (!manifest) {
        withdraw(f);
        fail(f, QStringLiteral("no manifest, error %1").arg(errorName(manifest.error())));
        return;
    }
    if (f.out && *f.out != manifest->root)
        withdraw(f);   // a link of it died
    auto* e = m_session.engine();
    const auto t = m_session.now();
    const std::string url = f.url.toStdString();
    if (auto ok = e->linkExpanded(t, url, urls); !ok) {
        withdraw(f);
        fail(f, QStringLiteral("error %1").arg(errorName(ok.error())));
        return;
    }
    const QString name = f.name + QStringLiteral(".ed3kset");
    const QByteArray file(reinterpret_cast<const char*>(manifest->file.data()), qsizetype(manifest->file.size()));
    if (!isShared(manifest->root) && !shareBlob(file, name, manifest->root)) {
        fail(f, QStringLiteral("manifest not shared"));
        return;
    }
    // while it is out this only checks that everything is still held
    if (auto ok = e->linkSetPublish(t, url, manifest->file, name.toStdString()); !ok) {
        f.out = manifest->root;   // the manifest goes too
        withdraw(f);
        fail(f, QStringLiteral("error %1").arg(errorName(ok.error())));
        return;
    }
    f.failed.clear();
    if (f.out)
        return;
    f.out = manifest->root;
    logInfo(QStringLiteral("folder link %1 published with %2 file(s) (ALIAS url SET)").arg(argStr(QUrl(f.url).host()), argStr(manifest->files)));
    if (!f.wasOut) {
        f.wasOut = true;
        changed();
    }
}

void Ed3kFolderLinks::withdraw(Folder& f)
{
    if (!f.out)
        return;
    const ffi::Root root = *std::exchange(f.out, std::nullopt);
    if (auto* e = m_session.engine())
        (void)e->linkExpanded(m_session.now(), f.url.toStdString(), {});   // stands for nothing: the record ends
    // two links to one folder share the manifest
    if (std::ranges::none_of(m_folders, [&root](const Folder& o) { return o.out == root; }))
        unshare(root);
    logInfo(QStringLiteral("folder link %1 no longer published").arg(QUrl(f.url).host()));
}

void Ed3kFolderLinks::drop(QString url)
{
    Folder* f = find(url);
    if (!f)
        return;
    withdraw(*f);
    std::erase_if(m_folders, [&url](const Folder& o) { return o.url == url; });
    changed();
}

void Ed3kFolderLinks::withdrawAll()
{
    for (Folder& f : m_folders)
        withdraw(f);
    if (m_started)
        pumpSession();
}

void Ed3kFolderLinks::expandDue()
{
    if (m_task || !m_ask || !m_resolver || !m_resolver->available())
        return;
    const qint64 now = nowMs();
    const auto it = std::ranges::find_if(m_folders, [&](const Folder& f) { return f.ready && isDue(f, now) && now >= f.retryAt; });
    if (it == m_folders.end())
        return;
    m_taskUrl = it->url;
    m_task = m_resolver->expand(it->url);
}

void Ed3kFolderLinks::onTaskEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    if (!ownsTask(task))
        return;
    using K = ResolverEvent::Kind;
    // §4: the user is not asked for a published folder
    if (ev.kind == K::Puzzle)
        m_resolver->answerPuzzle(ev.puzzle, {});
    else if (ev.kind == K::Code)
        m_resolver->answerCode(task, {});
    if (!ev.isFinal())
        return;
    // cleared after the other listeners of this event asked ownsTask()
    QTimer::singleShot(0, this, [this, task] {
        if (ownsTask(task))
            m_task.reset();
        touch();
    });
    Folder* f = find(m_taskUrl);
    if (!f)
        return;
    if (ev.kind == K::Gone) {
        drop(f->url);
        return;
    }
    // can't tell: kept, asked again later; a fresh list clears it
    f->retryAt = nowMs() + m_retryMs;
    if (ev.kind == K::Links)
        noteExpanded(QString(f->url), ev.links);
}

void Ed3kFolderLinks::fail(Folder& f, const QString& why)
{
    if (f.failed == why)
        return;
    f.failed = why;
    logDebug([&]() -> QString { return QStringLiteral("folder link %1 not published (%2)").arg(QUrl(f.url).host(), why); });
}

void Ed3kFolderLinks::changed()
{
    m_dirty = true;
    m_save.start();
}

void Ed3kFolderLinks::adopt(std::vector<Folder> saved)
{
    m_loaded = true;
    m_loading = false;
    for (Folder& f : saved)
        if (!find(f.url) && int(m_folders.size()) < kMaxFolders)
            m_folders.push_back(std::move(f));
    if (m_dirty)
        m_save.start();
    touch();
}

std::vector<Ed3kFolderLinks::Folder> Ed3kFolderLinks::readSaved(const QString& path)
{
    std::vector<Folder> out;
    const auto raw = BackgroundFileWriter::readFile(path);
    if (!raw)
        return out;
    const QJsonArray folders = QJsonDocument::fromJson(*raw).object().value(QStringLiteral("folders")).toArray();
    for (const QJsonValue& v : folders) {
        const QJsonObject o = v.toObject();
        Folder f;
        f.url = o.value(QStringLiteral("url")).toString();
        f.name = o.value(QStringLiteral("name")).toString();
        f.expandedAt = o.value(QStringLiteral("expanded")).toInteger();
        f.wasOut = o.value(QStringLiteral("published")).toBool();
        const QJsonArray links = o.value(QStringLiteral("links")).toArray();
        for (const QJsonValue& lv : links) {
            const QJsonObject l = lv.toObject();
            f.links.push_back({l.value(QStringLiteral("url")).toString(), l.value(QStringLiteral("name")).toString(),
                               l.value(QStringLiteral("dir")).toString(), l.value(QStringLiteral("dead")).toBool()});
        }
        if (!f.url.isEmpty() && !f.links.empty())
            out.push_back(std::move(f));
    }
    return out;
}

QString Ed3kFolderLinks::file() const
{
    return QDir(stateDir(m_configDir)).filePath(QStringLiteral("hoster/folders.json"));
}

} // namespace eMule::ed3k
