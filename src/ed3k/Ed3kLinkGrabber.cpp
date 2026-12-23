/// @file Ed3kLinkGrabber.cpp
/// @brief The Link Grabber — implementation.

#include "Ed3kLinkGrabber.h"

#include "Ed3kHosterJoin.h"
#include "Ed3kStore.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QRegularExpression>
#include <QThreadPool>
#include <QUrl>

#include <algorithm>
#include <memory>
#include <utility>

namespace eMule::ed3k {

namespace {

constexpr int kEmitMs = 200;
constexpr int kSaveMs = 2000;
constexpr qsizetype kMaxName = 255;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QStringList cleanPasswords(const QStringList& in)
{
    QStringList out;
    for (const QString& pw : in)
        if (const QString t = pw.trimmed(); !t.isEmpty() && !out.contains(t))
            out << t.left(kMaxName);
    return out;
}

QStringList mergePasswords(QStringList a, const QStringList& b)
{
    for (const QString& pw : b)
        if (!a.contains(pw))
            a << pw;
    return a;
}

QString cleanName(const QString& name)
{
    QString n = name.simplified().left(kMaxName);
    // a folder under incoming: no separators
    n.replace(QLatin1Char('/'), QLatin1Char('_'));
    n.replace(QLatin1Char('\\'), QLatin1Char('_'));
    return n;
}

QString urlFileName(const QString& url)
{
    return QUrl(url).fileName();
}

/// The set's name when @p n is a volume of an archive (JD's archive packagizer), else empty.
QString volumeSetName(const QString& n)
{
    static const QList<QRegularExpression> volume{
        QRegularExpression(QStringLiteral(R"(\.part\d+\.rar$)"), QRegularExpression::CaseInsensitiveOption),
        QRegularExpression(QStringLiteral(R"(\.(rar|zip|7z|tar|gz|bz2|xz)\.\d{2,4}$)"), QRegularExpression::CaseInsensitiveOption),
        QRegularExpression(QStringLiteral(R"(\.[rz]\d{2,3}$)"), QRegularExpression::CaseInsensitiveOption),
        QRegularExpression(QStringLiteral(R"(\.\d{3}$)")),
    };
    for (const QRegularExpression& re : volume)
        if (const auto m = re.match(n); m.hasMatch())
            return cleanName(n.left(m.capturedStart()));
    return {};
}

/// A package name without its last " (…)" or " […]" (a quality, language, part): "Title (1080p)" → "Title".
QString withoutTag(const QString& n)
{
    static const QRegularExpression tag(QStringLiteral("\\s*[(\\[][^()\\[\\]]*[)\\]]\\s*$"));
    const QString base = QString(n).remove(tag).trimmed();
    return base.isEmpty() ? n : base;
}

} // namespace

Ed3kLinkGrabber::Ed3kLinkGrabber(const QString& configDir, QObject* parent)
    : QObject(parent)
    , m_configDir(configDir)
{
    m_emit.setSingleShot(true);
    m_emit.setInterval(kEmitMs);
    // also with nothing in it: the crawling count moved
    connect(&m_emit, &QTimer::timeout, this, [this] { emit changed(std::exchange(m_delta, {})); });
    m_save.setSingleShot(true);
    m_save.setInterval(kSaveMs);
    // held while loadAsync() reads: a write now would drop the saved list
    connect(&m_save, &QTimer::timeout, this, [this] {
        if (m_loading)
            m_saveHeld = true;
        else
            save();
    });
}

Ed3kLinkGrabber::~Ed3kLinkGrabber()
{
    if (m_save.isActive() || m_saveHeld)
        save();
}

void Ed3kLinkGrabber::setResolver(Ed3kResolver* resolver)
{
    if (m_resolver)
        disconnect(m_resolver, nullptr, this, nullptr);
    m_resolver = resolver;
    m_crawls.clear();
    if (!m_resolver)
        return;
    connect(m_resolver, &Ed3kResolver::taskEvent, this, &Ed3kLinkGrabber::onTaskEvent);
    // plugins fetched or Java found: the waiting crawls go out
    connect(m_resolver, &Ed3kResolver::stateChanged, this, &Ed3kLinkGrabber::pump);
}

void Ed3kLinkGrabber::setEnabled(bool on, bool all)
{
    m_on = on;
    m_all = all;
}

bool Ed3kLinkGrabber::canDeepCrawl() const
{
    return m_resolver && m_resolver->canDeepCrawl();
}

quint64 Ed3kLinkGrabber::grab(const QString& text, const QString& source, bool deep, const QString& package,
                              const QStringList& passwords, Mode mode, bool clipboard, bool paused,
                              const QString& destDir, QString* why)
{
    const auto refuse = [why](QString reason) -> quint64 {
        if (why)
            *why = std::move(reason);
        return 0;
    };
    if (!m_resolver)
        return refuse(QStringLiteral("no resolver"));
    if (text.size() > kMaxTextBytes)
        return refuse(QStringLiteral("the text is too long (over %1 characters)").arg(kMaxTextBytes));
    QStringList urls = Ed3kHosterJoin::linksIn(text);
    // already in the list: nothing to crawl (a folder link is crawled again: it may have grown)
    if (mode == Mode::List)
        urls.removeIf([this](const QString& u) { return m_byUrl.contains(u); });
    // the clipboard (also at start: a link copied before the restart): not what is or was a download
    if (clipboard)
        urls.removeIf([this](const QString& u) { return knownToBackend(u); });
    if (urls.isEmpty())
        return refuse(QStringLiteral("no new links"));
    if (m_queue.size() + urls.size() > kMaxQueuedCrawls)
        return refuse(QStringLiteral("too many links: %1 new, %2 still waiting to be crawled, at most %3")
                          .arg(urls.size())
                          .arg(m_queue.size())
                          .arg(kMaxQueuedCrawls));
    const quint64 token = m_nextToken++;
    Grab g;
    g.source = source.left(1024);
    g.package = cleanName(package);
    g.passwords = cleanPasswords(passwords);
    g.mode = mode;
    g.clipboard = clipboard;
    g.paused = paused;
    g.destDir = destDir.trimmed();
    g.open = int(urls.size());
    m_grabs[token] = g;
    for (const QString& u : std::as_const(urls))
        m_queue.append(Crawl{token, u, deep, clipboard});
    logHosterDebug([&]() -> QString {
        return QStringLiteral("link grabber: %1 link(s) to crawl from %2%3")
            .arg(argStr(urls.size()),
                 argStr(source.isEmpty() ? QStringLiteral("?") : source), argStr(deep ? QStringLiteral(" (deep)") : QString()));
    });
    if (!m_resolver->available())
        m_resolver->wantPlugins();   // none shipped: fetched on the first link
    pump();
    m_emit.start();   // the crawling count
    return token;
}

int Ed3kLinkGrabber::add(const QList<ResolverLink>& links, const QString& source, const QString& package,
                         const QStringList& passwords, bool paused, const QString& destDir)
{
    const QString given = cleanName(package);
    const QStringList givenPw = cleanPasswords(passwords);
    // no package from the plugin: files of one link that differ only by a tag ("Title (1080p).mp4",
    // "Title (English).srt") share "Title", as JD's packager does for one crawled link
    QHash<QString, int> tagged;
    if (given.isEmpty())
        for (const ResolverLink& l : links)
            if (cleanName(l.package).isEmpty() && !cleanName(l.name).isEmpty())
                ++tagged[withoutTag(packageNameFor(cleanName(l.name))).toCaseFolded()];
    QStringList urls;
    for (const ResolverLink& l : links) {
        if (l.url.isEmpty() || m_byUrl.contains(l.url))
            continue;
        if (int(m_links.size()) >= kMaxLinks) {
            logHosterWarning(QStringLiteral("link grabber: the list is full (%1 links)").arg(kMaxLinks));
            break;
        }
        Link k;
        k.id = m_nextLink++;
        k.url = l.url;
        k.name = cleanName(l.name);
        k.host = l.host;
        k.size = l.size;
        k.variants = l.variants;
        k.variant = l.variant;
        k.dupe = m_backend.isItem && m_backend.isItem(l.url);
        QString pkg = cleanName(l.package);
        if (pkg.isEmpty())
            pkg = given;
        if (pkg.isEmpty()) {
            const QString n = !k.name.isEmpty() ? k.name : urlFileName(k.url);
            pkg = packageNameFor(n);
            k.autoNamed = k.name.isEmpty();
            if (const QString base = withoutTag(pkg); !k.autoNamed && tagged.value(base.toCaseFolded()) > 1)
                pkg = base;
        }
        if (pkg.isEmpty())
            pkg = QUrl(k.url).host();
        k.packageId =
            packageFor(pkg, source, mergePasswords(cleanPasswords(l.passwords), givenPw), paused, destDir);
        m_byUrl.insert(k.url, k.id);
        m_links[k.id] = k;
        touchLink(k.id);
        urls << k.url;
    }
    startChecks(urls);
    if (!urls.isEmpty())
        logHoster(QStringLiteral("link grabber: %1 link(s) added from %2")
                      .arg(argStr(urls.size()),
                           argStr(source.isEmpty() ? QStringLiteral("?") : source)));
    return int(urls.size());
}

void Ed3kLinkGrabber::onLinkChecked(const QString& url, int status, const QString& host, const QString& name,
                                    std::uint64_t size, bool folder)
{
    const auto byUrl = m_byUrl.constFind(url);
    if (byUrl == m_byUrl.cend())
        return;
    const auto it = m_links.find(*byUrl);
    if (it == m_links.end())
        return;
    Link& k = it->second;
    k.status = Status(std::clamp(status, 0, 3));
    // gone at the hoster, but a folder's published list named the file: ed3k users may have it
    if (k.status == Status::Offline && finds(k) && m_backend.knownInEd3k && m_backend.knownInEd3k(url))
        k.status = Status::Unknown;
    if (!host.isEmpty())
        k.host = host;
    if (!name.isEmpty())
        k.name = cleanName(name);
    if (size > 0)
        k.size = size;
    touchLink(k.id);
    if (folder) {
        openFolder(k);
        return;
    }
    // no name when added: it joins the package its name says
    if (k.autoNamed && !k.name.isEmpty()) {
        k.autoNamed = false;
        const QString want = packageNameFor(k.name);
        const auto p = m_packages.find(k.packageId);
        if (!want.isEmpty() && p != m_packages.end() && p->second.name != want) {
            const Package old = p->second;
            k.packageId = packageFor(want, old.source, old.passwords, old.paused, old.destDir);
            // the user's choice for the package it leaves goes along
            if (const auto to = m_packages.find(k.packageId); old.find != 0 && k.find == 0 && to != m_packages.end() && to->second.find != old.find)
                k.find = old.find;
            touchPackage(old.id);
            touchPackage(k.packageId);
            dropEmptyPackages();
        }
    }
}

void Ed3kLinkGrabber::onKnownInEd3k(const QStringList& urls)
{
    for (const QString& url : urls)
        if (const auto it = m_links.find(m_byUrl.value(url)); it != m_links.end() && it->second.status == Status::Offline && finds(it->second)) {
            it->second.status = Status::Unknown;
            touchLink(it->first);
        }
}

bool Ed3kLinkGrabber::editPackages(const QList<quint32>& ids, const QString& name,
                                   const std::optional<QStringList>& passwords)
{
    const QString n = cleanName(name);
    bool any = false;
    for (const quint32 id : ids) {
        const auto it = m_packages.find(id);
        if (it == m_packages.end())
            continue;
        if (!n.isEmpty())
            it->second.name = n;
        if (passwords)
            it->second.passwords = cleanPasswords(*passwords);
        touchPackage(id);
        any = true;
    }
    return any;
}

bool Ed3kLinkGrabber::setDestDir(const QList<quint32>& packageIds, const QList<quint32>& linkIds, const QString& dir)
{
    if (!QDir::isAbsolutePath(dir.trimmed()))
        return false;
    const QString dest = QDir::cleanPath(dir.trimmed());
    const QSet<quint32> whole(packageIds.cbegin(), packageIds.cend());
    const QSet<quint32> picked(linkIds.cbegin(), linkIds.cend());
    QSet<quint32> pids;
    for (const quint32 id : whole)
        if (m_packages.contains(id))
            pids.insert(id);
    for (const quint32 id : picked)
        if (const Link* k = link(id))
            pids.insert(k->packageId);
    // by the name shown; .rar of an old-style set (.rar, .r00, ...) counts as its volume
    const auto setOf = [](const Link& k) {
        const QString n = k.name.isEmpty() ? urlFileName(k.url) : k.name;
        const QString set = volumeSetName(n);
        return (set.isEmpty() && n.endsWith(QLatin1StringView(".rar"), Qt::CaseInsensitive) ? cleanName(n.chopped(4)) : set)
            .toLower();
    };
    for (const quint32 pid : std::as_const(pids)) {
        const auto pit = m_packages.find(pid);
        if (pit == m_packages.end())
            continue;
        QList<quint32> move;
        bool all = whole.contains(pid);
        if (!all) {
            // one folder per archive, else it cannot be unpacked
            QSet<QString> sets;
            for (const auto& [id, k] : m_links)
                if (k.packageId == pid && picked.contains(id))
                    if (const QString s = setOf(k); !s.isEmpty())
                        sets.insert(s);
            all = true;
            for (const auto& [id, k] : m_links) {
                if (k.packageId != pid)
                    continue;
                if (picked.contains(id) || sets.contains(setOf(k)))
                    move << id;
                else
                    all = false;
            }
        }
        if (all) {
            pit->second.destDir = dest;
            touchPackage(pid);
            continue;
        }
        if (pit->second.destDir == dest)
            continue;
        // files sent there before: their package takes these too
        const Package base = pit->second;
        const auto there = std::ranges::find_if(m_packages, [&base, &dest](const auto& e) {
            const Package& p = e.second;
            return p.id != base.id && p.destDir == dest && p.paused == base.paused && p.passwords == base.passwords
                && p.name == base.name;
        });
        quint32 target = there != m_packages.end() ? there->first : 0;
        if (target == 0) {
            Package p = base;
            p.id = target = m_nextPackage++;
            p.destDir = dest;
            p.added = nowMs();
            m_packages[target] = p;
        }
        for (const quint32 id : std::as_const(move)) {
            m_links[id].packageId = target;
            m_links[id].autoNamed = false;
            touchLink(id);
        }
        touchPackage(target);
        touchPackage(pid);
    }
    return !pids.isEmpty();
}

void Ed3kLinkGrabber::setLinksEnabled(const QList<quint32>& linkIds, bool on)
{
    for (const quint32 id : linkIds)
        if (const auto it = m_links.find(id); it != m_links.end() && it->second.enabled != on) {
            it->second.enabled = on;
            touchLink(id);
        }
}

void Ed3kLinkGrabber::setPriority(const QList<quint32>& packageIds, const QList<quint32>& linkIds, int priority)
{
    priority = std::clamp(priority, -3, 3);
    for (const quint32 id : packageIds)
        if (const auto it = m_packages.find(id); it != m_packages.end() && it->second.priority != priority) {
            it->second.priority = priority;
            touchPackage(id);
        }
    for (const quint32 id : linkIds)
        if (const auto it = m_links.find(id); it != m_links.end() && it->second.priority != priority) {
            it->second.priority = priority;
            touchLink(id);
        }
}

void Ed3kLinkGrabber::setFind(const QList<quint32>& packageIds, const QList<quint32>& linkIds, int find)
{
    find = std::clamp(find, -1, 1);
    QSet<quint32> pkgs;
    for (const quint32 id : packageIds)
        if (const auto it = m_packages.find(id); it != m_packages.end() && it->second.find != find) {
            it->second.find = find;
            pkgs.insert(id);
            touchPackage(id);
        }
    const QSet<quint32> picked(linkIds.cbegin(), linkIds.cend());
    for (auto& [id, k] : m_links) {
        const bool own = picked.contains(id) && k.find != find;
        if (own)
            k.find = find;
        // on now: a dead link whose file is known may be tried
        const bool known = (own || pkgs.contains(k.packageId)) && k.status == Status::Offline && finds(k)
                           && m_backend.knownInEd3k && m_backend.knownInEd3k(k.url);
        if (known)
            k.status = Status::Unknown;
        if (own || known)
            touchLink(id);
    }
}

int Ed3kLinkGrabber::setVariant(const QList<quint32>& linkIds, const QString& name)
{
    QStringList urls;
    for (const quint32 id : linkIds) {
        const auto it = m_links.find(id);
        if (it == m_links.end())
            continue;
        Link& k = it->second;
        const auto at = std::ranges::find_if(k.variants, [&name](const ResolverVariant& v) { return v.name == name; });
        if (at == k.variants.end())
            continue;
        const int index = int(at - k.variants.begin());
        // that quality is listed already (another link of the video): kept apart
        if (index == k.variant || m_byUrl.contains(at->url))
            continue;
        m_byUrl.remove(k.url);
        k.variant = index;
        k.url = at->url;
        if (!at->file.isEmpty())
            k.name = cleanName(at->file);
        k.size = 0;
        k.dupe = m_backend.isItem && m_backend.isItem(k.url);
        m_byUrl.insert(k.url, k.id);
        touchLink(k.id);
        urls << k.url;
    }
    startChecks(urls);
    return int(urls.size());
}

quint32 Ed3kLinkGrabber::moveLinks(const QList<quint32>& linkIds, quint32 packageId, const QString& newName)
{
    quint32 target = m_packages.contains(packageId) ? packageId : 0;
    if (target == 0) {
        const QString n = cleanName(newName);
        if (n.isEmpty())
            return 0;
        // a new package: the passwords of the packages its links leave
        QStringList pw;
        QString source;
        bool paused = false;
        QString destDir;
        int priority = 0;
        int find = 0;
        for (const quint32 id : linkIds)
            if (const Link* k = link(id))
                if (const Package* p = package(k->packageId)) {
                    pw = mergePasswords(pw, p->passwords);
                    paused = paused || p->paused;
                    if (priority == 0)
                        priority = p->priority;
                    if (find == 0)
                        find = p->find;
                    if (destDir.isEmpty())
                        destDir = p->destDir;
                    if (source.isEmpty())
                        source = p->source;
                }
        Package p;
        p.id = m_nextPackage++;
        p.name = n;
        p.passwords = pw;
        p.paused = paused;
        p.destDir = destDir;
        p.priority = priority;
        p.find = find;
        p.source = source;
        p.added = nowMs();
        m_packages[p.id] = p;
        target = p.id;
        touchPackage(target);
    }
    for (const quint32 id : linkIds) {
        const auto it = m_links.find(id);
        if (it == m_links.end() || it->second.packageId == target)
            continue;
        touchPackage(it->second.packageId);
        it->second.packageId = target;
        it->second.autoNamed = false;
        touchLink(id);
    }
    touchPackage(target);
    dropEmptyPackages();
    return m_packages.contains(target) ? target : 0;
}

void Ed3kLinkGrabber::splitByHost(const QList<quint32>& packageIds)
{
    for (const quint32 pid : packageIds) {
        const auto pit = m_packages.find(pid);
        if (pit == m_packages.end())
            continue;
        const Package base = pit->second;
        // the first hoster stays; each other one gets "<name> (<host>)"
        QStringList hosts;
        QHash<QString, QList<quint32>> byHost;
        for (const auto& [id, k] : m_links) {
            if (k.packageId != pid)
                continue;
            const QString h = k.host.isEmpty() ? QUrl(k.url).host() : k.host;
            if (!hosts.contains(h))
                hosts << h;
            byHost[h] << id;
        }
        for (qsizetype i = 1; i < hosts.size(); ++i) {
            Package p = base;
            p.id = m_nextPackage++;
            p.name = cleanName(QStringLiteral("%1 (%2)").arg(base.name, hosts[i]));
            p.added = nowMs();
            m_packages[p.id] = p;
            for (const quint32 id : byHost.value(hosts[i])) {
                m_links[id].packageId = p.id;
                touchLink(id);
            }
            touchPackage(p.id);
        }
        touchPackage(pid);
    }
}

void Ed3kLinkGrabber::remove(const QList<quint32>& linkIds, const QList<quint32>& packageIds)
{
    const QSet<quint32> pkgs(packageIds.cbegin(), packageIds.cend());
    QSet<quint32> drop(linkIds.cbegin(), linkIds.cend());
    for (const auto& [id, k] : m_links)
        if (pkgs.contains(k.packageId))
            drop.insert(id);
    for (const quint32 id : std::as_const(drop)) {
        const auto it = m_links.find(id);
        if (it == m_links.end())
            continue;
        touchPackage(it->second.packageId);
        m_byUrl.remove(it->second.url);
        m_links.erase(it);
        m_delta.links.remove(id);
        m_delta.removedLinks.insert(id);
    }
    for (const quint32 pid : pkgs)
        if (m_packages.erase(pid)) {
            m_delta.packages.remove(pid);
            m_delta.removedPackages.insert(pid);
        }
    dropEmptyPackages();
    m_emit.start();
    m_save.start();
}

bool Ed3kLinkGrabber::cleanup(const QString& mode)
{
    std::function<bool(const Link&)> pick;
    if (mode == QLatin1StringView("offline"))
        pick = [](const Link& k) { return k.status == Status::Offline; };
    else if (mode == QLatin1StringView("disabled"))
        pick = [](const Link& k) { return !k.enabled; };
    else if (mode == QLatin1StringView("dupes"))
        pick = [](const Link& k) { return k.dupe; };
    else if (mode == QLatin1StringView("all"))
        pick = [](const Link&) { return true; };
    else
        return false;
    QList<quint32> ids;
    for (const auto& [id, k] : m_links)
        if (pick(k))
            ids << id;
    if (mode == QLatin1StringView("all") && m_loading) {
        // the saved ones go too: the read still out must not bring them back
        m_loading = false;
        ++m_loadGen;
        m_save.start();
    }
    remove(ids, {});
    if (mode == QLatin1StringView("all"))
        abortCrawls();
    return true;
}

void Ed3kLinkGrabber::recheck(const QList<quint32>& linkIds, const QList<quint32>& packageIds)
{
    const QSet<quint32> pkgs(packageIds.cbegin(), packageIds.cend());
    QSet<quint32> ids(linkIds.cbegin(), linkIds.cend());
    for (const auto& [id, k] : m_links)
        if (pkgs.contains(k.packageId))
            ids.insert(id);
    QStringList urls;
    for (const quint32 id : std::as_const(ids))
        if (const auto it = m_links.find(id); it != m_links.end()) {
            it->second.dupe = m_backend.isItem && m_backend.isItem(it->second.url);
            urls << it->second.url;
        }
    startChecks(urls);
}

void Ed3kLinkGrabber::abortCrawls()
{
    if (m_resolver)
        for (const auto& [task, t] : m_crawls)
            m_resolver->cancel(task);
    m_crawls.clear();
    m_queue.clear();
    m_publishedWaits.clear();
    // an asking grab ends with what it has
    for (auto& [token, g] : m_grabs)
        if (g.mode == Mode::Ask)
            emit grabbed(token, g.source, g.found, g.found.isEmpty() ? QStringLiteral("cancelled") : QString());
    m_grabs.clear();
    m_emit.start();
}

QList<quint32> Ed3kLinkGrabber::confirm(const QList<quint32>& packageIds, const QList<quint32>& linkIds,
                                        bool includeOffline, int* kept)
{
    QList<quint32> added;
    if (kept)
        *kept = 0;
    if (!m_backend.add)
        return added;
    const QSet<quint32> pkgs(packageIds.cbegin(), packageIds.cend());
    const QSet<quint32> picked(linkIds.cbegin(), linkIds.cend());
    // per package, in the list's order
    std::map<quint32, QList<quint32>> byPackage;
    for (const auto& [id, k] : m_links) {
        if (!pkgs.contains(k.packageId) && !picked.contains(id))
            continue;
        if (!k.enabled || k.dupe || (!includeOffline && k.status == Status::Offline))
            continue;
        byPackage[k.packageId] << id;
    }
    QList<quint32> done;
    for (const auto& [pid, ids] : byPackage) {
        const Package* p = package(pid);
        QList<QStringList> files;
        for (const quint32 id : ids)
            files.append(QStringList{m_links[id].url} + (m_backend.mirrorsOf && finds(m_links[id]) ? m_backend.mirrorsOf(m_links[id].url) : QStringList{}));
        QHash<QString, int> ownFind;
        for (const quint32 id : ids)
            if (const Link& k = m_links[id]; k.find != 0)
                ownFind.insert(k.url, k.find);
        if (m_backend.findNext && (!ownFind.isEmpty() || (p && p->find != 0)))
            m_backend.findNext(p ? p->find : 0, ownFind);
        // no folder of its own: the remembered one
        const QList<quint32> got = m_backend.add(files, p ? p->name : QString(), p ? p->passwords : QStringList{},
                                                 p && p->paused, p && !p->destDir.isEmpty() ? p->destDir : defaultDestDir());
        added += got;
        if (m_backend.prioritize && !got.isEmpty()) {
            QHash<QString, int> own;
            for (const quint32 id : ids)
                if (const Link& k = m_links[id]; k.priority != 0)
                    own.insert(k.url, k.priority);
            if (own.size() > 0 || (p && p->priority != 0))
                m_backend.prioritize(got, p ? p->priority : 0, own);
        }
        // fewer ids: a download already, or refused (hoster list full); only the refused stay
        int stay = 0;
        if (got.size() < ids.size() && m_backend.isItem) {
            for (const quint32 id : ids) {
                if (m_backend.isItem(m_links[id].url))
                    done << id;
                else
                    ++stay;
            }
        } else {
            done += ids;
        }
        if (kept)
            *kept += stay;
        logHoster(QStringLiteral("link grabber: %1 link(s) of %2 start downloading")
                      .arg(ids.size() - stay)
                      .arg(p ? p->name : QStringLiteral("?")));
        if (stay > 0)
            logHoster(QStringLiteral("link grabber: %1 link(s) of %2 not taken by the hoster list, kept")
                          .arg(stay)
                          .arg(p ? p->name : QStringLiteral("?")));
    }
    remove(done, {});
    return added;
}

QList<Ed3kLinkGrabber::Package> Ed3kLinkGrabber::packages() const
{
    QList<Package> out;
    out.reserve(qsizetype(m_packages.size()));
    for (const auto& [id, p] : m_packages)
        out << p;
    return out;
}

QList<Ed3kLinkGrabber::Link> Ed3kLinkGrabber::links() const
{
    QList<Link> out;
    out.reserve(qsizetype(m_links.size()));
    for (const auto& [id, k] : m_links)
        out << k;
    return out;
}

const Ed3kLinkGrabber::Package* Ed3kLinkGrabber::package(quint32 id) const
{
    const auto it = m_packages.find(id);
    return it == m_packages.end() ? nullptr : &it->second;
}

const Ed3kLinkGrabber::Link* Ed3kLinkGrabber::link(quint32 id) const
{
    const auto it = m_links.find(id);
    return it == m_links.end() ? nullptr : &it->second;
}

QString Ed3kLinkGrabber::packageNameFor(const QString& fileName)
{
    QString n = fileName.trimmed();
    if (n.isEmpty())
        return {};
    // volumes of one archive set: the set's name
    if (const QString set = volumeSetName(n); !set.isEmpty())
        return set;
    // a single file: its name without the extension
    if (const qsizetype dot = n.lastIndexOf(QLatin1Char('.')); dot > 0 && n.size() - dot <= 6)
        n.truncate(dot);
    return cleanName(n);
}

void Ed3kLinkGrabber::load()
{
    if (m_loaded)
        return;
    m_loaded = true;
    adopt(readSaved(file()));
}

void Ed3kLinkGrabber::loadAsync()
{
    if (m_loaded)
        return;
    m_loaded = true;
    m_loading = true;
    const quint64 gen = ++m_loadGen;
    QPointer<Ed3kLinkGrabber> self(this);
    QThreadPool::globalInstance()->start([self, gen, path = file()] {
        auto saved = std::make_shared<Saved>(readSaved(path));
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, gen, saved] {
            if (!self || !self->m_loading || gen != self->m_loadGen)
                return;
            self->m_loading = false;
            self->adopt(std::move(*saved));
        }, Qt::QueuedConnection);
    });
}

void Ed3kLinkGrabber::save()
{
    if (m_loading) {
        // shutdown before the read came back: read here, the worker's result dropped
        m_loading = false;
        ++m_loadGen;
        adopt(readSaved(file()));
    }
    m_save.stop();
    m_saveHeld = false;
    QJsonArray pkgs;
    for (const auto& [id, p] : m_packages)
        pkgs.append(QJsonObject{{QStringLiteral("id"), qint64(id)},
                                {QStringLiteral("name"), p.name},
                                {QStringLiteral("passwords"), QJsonArray::fromStringList(p.passwords)},
                                {QStringLiteral("source"), p.source},
                                {QStringLiteral("added"), p.added},
                                {QStringLiteral("paused"), p.paused},
                                {QStringLiteral("destDir"), p.destDir},
                                {QStringLiteral("prio"), p.priority},
                                {QStringLiteral("find"), p.find}});
    QJsonArray links;
    for (const auto& [id, k] : m_links) {
        QJsonObject o{{QStringLiteral("id"), qint64(id)},
                      {QStringLiteral("pkg"), qint64(k.packageId)},
                      {QStringLiteral("url"), k.url},
                      {QStringLiteral("name"), k.name},
                      {QStringLiteral("host"), k.host},
                      {QStringLiteral("size"), qint64(k.size)},
                      {QStringLiteral("status"), int(k.status)},
                      {QStringLiteral("enabled"), k.enabled}};
        if (k.autoNamed)
            o.insert(QStringLiteral("autoNamed"), true);
        if (k.priority != 0)
            o.insert(QStringLiteral("prio"), k.priority);
        if (k.find != 0)
            o.insert(QStringLiteral("find"), k.find);
        if (!k.variants.isEmpty()) {
            QJsonArray vs;
            for (const ResolverVariant& v : k.variants)
                vs.append(QJsonObject{{QStringLiteral("url"), v.url},
                                      {QStringLiteral("name"), v.name},
                                      {QStringLiteral("file"), v.file},
                                      {QStringLiteral("height"), v.height}});
            o.insert(QStringLiteral("variants"), vs);
            o.insert(QStringLiteral("variant"), k.variant);
        }
        links.append(o);
    }
    // none kept and no file yet: create nothing under config/ed3k (#105)
    auto& writer = BackgroundFileWriter::instance();
    if (links.isEmpty() && pkgs.isEmpty() && !QFileInfo::exists(file()) && !writer.pending(file()))
        return;
    // off the main thread (report 43); the writer logs a failed write
    writer.write(file(),
                 QJsonDocument(QJsonObject{{QStringLiteral("packages"), pkgs}, {QStringLiteral("links"), links}})
                     .toJson(QJsonDocument::Indented),
                 {});
}

// ---- private ----

Ed3kLinkGrabber::Saved Ed3kLinkGrabber::readSaved(const QString& path)
{
    Saved out;
    const auto raw = BackgroundFileWriter::readFile(path);   // a queued save is newer
    if (!raw)
        return out;
    const QJsonObject root = QJsonDocument::fromJson(*raw).object();
    for (const QJsonValue& v : root.value(QStringLiteral("packages")).toArray()) {
        const QJsonObject o = v.toObject();
        Package p;
        p.id = quint32(o.value(QStringLiteral("id")).toInteger());
        p.name = cleanName(o.value(QStringLiteral("name")).toString());
        for (const QJsonValue& pw : o.value(QStringLiteral("passwords")).toArray())
            p.passwords << pw.toString();
        p.source = o.value(QStringLiteral("source")).toString();
        p.added = o.value(QStringLiteral("added")).toInteger();
        p.paused = o.value(QStringLiteral("paused")).toBool(false);
        p.destDir = o.value(QStringLiteral("destDir")).toString();
        p.priority = std::clamp(o.value(QStringLiteral("prio")).toInt(0), -3, 3);
        p.find = std::clamp(o.value(QStringLiteral("find")).toInt(0), -1, 1);
        out.packages.push_back(std::move(p));
    }
    for (const QJsonValue& v : root.value(QStringLiteral("links")).toArray()) {
        const QJsonObject o = v.toObject();
        Link k;
        k.id = quint32(o.value(QStringLiteral("id")).toInteger());
        k.packageId = quint32(o.value(QStringLiteral("pkg")).toInteger());
        k.url = o.value(QStringLiteral("url")).toString();
        k.name = o.value(QStringLiteral("name")).toString();
        k.host = o.value(QStringLiteral("host")).toString();
        k.size = std::uint64_t(std::max<qint64>(0, o.value(QStringLiteral("size")).toInteger()));
        const int st = o.value(QStringLiteral("status")).toInt(int(Status::Unknown));
        // a check that ran when the core stopped: not known
        k.status = st == int(Status::Online) || st == int(Status::Offline) ? Status(st) : Status::Unknown;
        k.enabled = o.value(QStringLiteral("enabled")).toBool(true);
        k.autoNamed = o.value(QStringLiteral("autoNamed")).toBool(false);
        k.priority = std::clamp(o.value(QStringLiteral("prio")).toInt(0), -3, 3);
        k.find = std::clamp(o.value(QStringLiteral("find")).toInt(0), -1, 1);
        for (const QJsonValue& vv : o.value(QStringLiteral("variants")).toArray()) {
            const QJsonObject v = vv.toObject();
            k.variants.append({v.value(QStringLiteral("url")).toString(), v.value(QStringLiteral("name")).toString(),
                               v.value(QStringLiteral("file")).toString(), v.value(QStringLiteral("height")).toInt()});
        }
        k.variant = int(o.value(QStringLiteral("variant")).toInt(-1));
        if (k.variant < 0 || k.variant >= k.variants.size()) {
            k.variants.clear();
            k.variant = -1;
        }
        out.links.push_back(std::move(k));
    }
    return out;
}

void Ed3kLinkGrabber::adopt(Saved saved)
{
    // grabbed while the read was out: those keep their ids, saved ones taken get new ones
    const bool fresh = m_packages.empty() && m_links.empty();
    for (const Package& p : saved.packages)
        m_nextPackage = std::max(m_nextPackage, p.id + 1);
    for (const Link& k : saved.links)
        m_nextLink = std::max(m_nextLink, k.id + 1);
    QHash<quint32, quint32> pkgIds;   // saved -> now
    for (Package& p : saved.packages) {
        if (p.id == 0 || pkgIds.contains(p.id))
            continue;
        const quint32 savedId = p.id;
        if (m_packages.contains(p.id))
            p.id = m_nextPackage++;
        pkgIds.insert(savedId, p.id);
        m_packages[p.id] = std::move(p);
    }
    for (Link& k : saved.links) {
        const auto pkg = pkgIds.constFind(k.packageId);
        if (k.id == 0 || k.url.isEmpty() || pkg == pkgIds.cend() || m_byUrl.contains(k.url)
            || int(m_links.size()) >= kMaxLinks)
            continue;
        k.packageId = *pkg;
        if (m_links.contains(k.id))
            k.id = m_nextLink++;
        m_byUrl.insert(k.url, k.id);
        m_links[k.id] = std::move(k);
    }
    dropEmptyPackages();
    touchAll();
    if (fresh && !m_saveHeld)
        m_save.stop();   // nothing new to write
    else if (std::exchange(m_saveHeld, false))
        save();
}

void Ed3kLinkGrabber::onTaskEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev)
{
    const auto it = m_crawls.find(task);
    if (it == m_crawls.end() || !ev.isFinal())
        return;
    const Task t = it->second;
    m_crawls.erase(it);
    using K = ResolverEvent::Kind;
    if (t.kind == TaskKind::Match) {
        // the clipboard: only links a plugin takes are crawled; of plain web links only those
        // naming a file (every copied page URL would land here)
        if (ev.kind != K::Matched || ev.host.isEmpty() || ev.generic == QLatin1StringView("any")) {
            crawlDone(t.crawl.token, {}, QStringLiteral("noPlugin"));
        } else if (m_resolver) {
            expand(t.crawl);
            return;
        }
    } else if (const QString code = ev.kind == K::Gone ? QStringLiteral("gone") : ev.code;
               ev.kind != K::Cancelled && (ev.kind != K::Links || ev.links.isEmpty()) && askPublished(t.crawl, code)) {
        // goes on once the lookup ended
    } else if (ev.kind == K::Links) {
        if (!t.crawl.deep && m_backend.expanded)
            m_backend.expanded(t.crawl.url, ev.links);
        crawlDone(t.crawl.token, ev.links, {});
    } else {
        crawlDone(t.crawl.token, {}, code);
    }
    pump();
}

void Ed3kLinkGrabber::pump()
{
    if (!m_resolver || !m_resolver->available())
        return;
    while (int(m_crawls.size()) < kMaxCrawls && !m_queue.isEmpty()) {
        const Crawl c = m_queue.takeFirst();
        if (!m_grabs.contains(c.token))
            continue;
        if (c.clipboard)
            m_crawls[m_resolver->match(c.url)] = Task{TaskKind::Match, c};
        else
            expand(c);
    }
    m_emit.start();
}

void Ed3kLinkGrabber::expand(const Crawl& c)
{
    m_crawls[c.deep ? m_resolver->expandDeep(c.url) : m_resolver->expand(c.url)] = Task{TaskKind::Expand, c};
    if (!c.deep && m_backend.crawling)
        m_backend.crawling(c.url);
}

bool Ed3kLinkGrabber::askPublished(const Crawl& c, const QString& code)
{
    if (c.deep || !m_backend.published || !m_grabs.contains(c.token))
        return false;
    const quint64 wait = m_nextWait++;
    m_publishedWaits[wait] = c;
    const bool asked = m_backend.published(c.url, [self = QPointer(this), wait, code](const QList<ResolverLink>& links) {
        if (!self || !self->m_publishedWaits.contains(wait))
            return;   // aborted meanwhile
        const quint64 token = self->m_publishedWaits.extract(wait).mapped().token;
        self->crawlDone(token, links, links.isEmpty() ? code : QString());
        self->m_emit.start();
    });
    if (!asked)
        m_publishedWaits.erase(wait);
    return asked;
}

void Ed3kLinkGrabber::crawlDone(quint64 token, const QList<ResolverLink>& links, const QString& code)
{
    const auto it = m_grabs.find(token);
    if (it == m_grabs.end())
        return;
    Grab& g = it->second;
    --g.open;
    if (!code.isEmpty())
        g.code = code;
    if (const quint32 folder = g.folder; folder != 0) {
        m_grabs.erase(it);
        replaceFolder(folder, links);
        m_emit.start();
        return;
    }
    QList<ResolverLink> fresh = links;
    if (g.clipboard)   // a copied folder link: its files already listed or removed stay out
        fresh.removeIf([this](const ResolverLink& l) { return knownToBackend(l.url); });
    if (g.mode == Mode::List)
        add(fresh, g.source, g.package, g.passwords, g.paused, g.destDir);
    else
        for (const ResolverLink& l : std::as_const(fresh))
            if (std::none_of(g.found.cbegin(), g.found.cend(), [&l](const ResolverLink& f) { return f.url == l.url; })) {
                ResolverLink x = l;
                if (x.package.isEmpty())
                    x.package = g.package;
                x.passwords = mergePasswords(cleanPasswords(x.passwords), g.passwords);
                g.found << x;
            }
    if (g.open > 0)
        return;
    const Grab done = g;
    m_grabs.erase(it);
    if (done.mode == Mode::Ask)
        emit grabbed(token, done.source, done.found, done.found.isEmpty() ? done.code : QString());
    m_emit.start();
}

void Ed3kLinkGrabber::openFolder(const Link& k)
{
    if (!m_resolver || std::ranges::any_of(m_grabs, [&k](const auto& g) { return g.second.folder == k.id; }))
        return;
    const quint64 token = m_nextToken++;
    Grab g;
    g.folder = k.id;
    g.open = 1;
    m_grabs[token] = g;
    m_queue.append(Crawl{token, k.url});
    pump();
}

void Ed3kLinkGrabber::replaceFolder(quint32 id, const QList<ResolverLink>& links)
{
    constexpr int kMaxFolderDepth = 5;   // folders naming each other end there
    const auto it = m_links.find(id);
    if (it == m_links.end() || it->second.depth >= kMaxFolderDepth)
        return;   // removed or downloaded meanwhile
    const Link folder = it->second;
    const Package pkg = m_packages[folder.packageId];
    QList<ResolverLink> files;
    QStringList fresh;
    for (ResolverLink l : links) {
        if (l.url.isEmpty() || l.url == folder.url)
            continue;
        if (!folder.autoNamed)
            l.package = pkg.name;   // named by its container or the user
        if (!m_byUrl.contains(l.url))
            fresh << l.url;
        files << l;
    }
    if (files.isEmpty())
        return;
    // its own package keeps what it has; one the plugin names takes it along
    add(files, pkg.source, pkg.name, pkg.passwords, folder.autoNamed && pkg.paused, folder.autoNamed ? pkg.destDir : QString());
    bool all = true;
    for (const QString& url : std::as_const(fresh)) {
        const auto k = m_links.find(m_byUrl.value(url));
        if (k == m_links.end()) {
            all = false;   // the list is full: the folder stays for the rest
            continue;
        }
        Link& n = k->second;
        // two packages may share a name (their folders differ)
        if (!folder.autoNamed && n.packageId != folder.packageId) {
            touchPackage(n.packageId);
            n.packageId = folder.packageId;
        }
        n.enabled = folder.enabled;
        n.priority = folder.priority;
        n.find = folder.find;
        n.depth = folder.depth + 1;
        touchLink(n.id);
    }
    if (all)
        remove({id}, {});
    else
        dropEmptyPackages();
}

bool Ed3kLinkGrabber::knownToBackend(const QString& url) const
{
    return (m_backend.isItem && m_backend.isItem(url)) || (m_backend.wasRemoved && m_backend.wasRemoved(url));
}

QString Ed3kLinkGrabber::defaultDestDir() const
{
    return m_backend.defaultDestDir ? m_backend.defaultDestDir().trimmed() : QString();
}

quint32 Ed3kLinkGrabber::packageFor(const QString& name, const QString& source, const QStringList& passwords,
                                    bool paused, const QString& destDir)
{
    for (auto& [id, p] : m_packages)
        if (p.name.compare(name, Qt::CaseInsensitive) == 0) {
            if (const QStringList pw = mergePasswords(p.passwords, passwords); pw != p.passwords) {
                p.passwords = pw;
                touchPackage(id);
            }
            p.paused = p.paused || paused;   // one paused add holds the whole package
            if (!destDir.isEmpty())
                p.destDir = destDir;         // the last "Download to" given wins
            return id;
        }
    Package p;
    p.id = m_nextPackage++;
    p.name = name;
    p.passwords = passwords;
    p.paused = paused;
    p.destDir = destDir.isEmpty() ? defaultDestDir() : destDir;   // none given: the remembered one
    p.source = source.left(1024);
    p.added = nowMs();
    m_packages[p.id] = p;
    touchPackage(p.id);
    return p.id;
}

bool Ed3kLinkGrabber::finds(const Link& k) const
{
    const Package* p = package(k.packageId);
    const int own = k.find != 0 ? k.find : p ? p->find : 0;
    return own != 0 ? own > 0 : !m_backend.findOnEd3k || m_backend.findOnEd3k();
}

void Ed3kLinkGrabber::dropEmptyPackages()
{
    QSet<quint32> used;
    for (const auto& [id, k] : m_links)
        used.insert(k.packageId);
    for (auto it = m_packages.begin(); it != m_packages.end();) {
        if (used.contains(it->first)) {
            ++it;
            continue;
        }
        m_delta.packages.remove(it->first);
        m_delta.removedPackages.insert(it->first);
        it = m_packages.erase(it);
        m_emit.start();
        m_save.start();
    }
}

void Ed3kLinkGrabber::touchLink(quint32 id)
{
    m_delta.links.insert(id);
    if (const Link* k = link(id))
        m_delta.packages.insert(k->packageId);   // its sums
    m_emit.start();
    m_save.start();
}

void Ed3kLinkGrabber::touchPackage(quint32 id)
{
    if (!m_packages.contains(id))
        return;
    m_delta.packages.insert(id);
    m_emit.start();
    m_save.start();
}

void Ed3kLinkGrabber::touchAll()
{
    m_delta = {};
    m_delta.all = true;
    m_emit.start();
    m_save.start();
}

void Ed3kLinkGrabber::startChecks(const QStringList& urls)
{
    if (urls.isEmpty())
        return;
    // before the check: a known result comes back inside it
    for (const QString& u : urls)
        if (const auto id = m_byUrl.value(u); id != 0) {
            m_links[id].status = Status::Checking;
            touchLink(id);
        }
    if (m_backend.check && m_backend.check(urls))
        return;
    for (const QString& u : urls)
        if (const auto id = m_byUrl.value(u); id != 0)
            m_links[id].status = Status::Unknown;
}

QString Ed3kLinkGrabber::file() const
{
    return QDir(stateDir(m_configDir)).filePath(QStringLiteral("hoster/linkgrabber.json"));
}

} // namespace eMule::ed3k
