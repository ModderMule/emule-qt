/// @file Ed3kSets.cpp
/// @brief Followed file sets — implementation.

#include "Ed3kSets.h"

#include "Ed3kDownloads.h"
#include "Ed3kManifestFiles.h"
#include "Ed3kPaid.h"
#include "Ed3kPlumbing.h"
#include "Ed3kPlainCopies.h"
#include "Ed3kSealedOpener.h"
#include "Ed3kSession.h"
#include "Ed3kStore.h"

#include "prefs/DownloadCategory.h"
#include "protocol/ED2KLink.h"
#include "utils/FileTypeFilter.h"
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
#include <QRandomGenerator>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <cstring>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

/// inner sets below a set at most (file-set.md §2.5 has the core's limits; this only stops a loop)
constexpr int kDepthMax = 8;
/// infoOf reads the disk for members at most this often
constexpr qint64 kHereMs = 10'000;
/// a manifest not found is looked for again after this
constexpr int kManifestRetryMs = 2 * 60 * 1000;
/// progress of a set with more files than this is told every kManyMs
constexpr int kManyFiles = 200;
constexpr int kManyMs = 5000;
const QString kSetsFile = QStringLiteral("sets.json");

QByteArray bytesOf(const ffi::Bytes& b)
{
    return QByteArray(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
}

ffi::Bytes toBytes(const QByteArray& b)
{
    const auto* p = reinterpret_cast<const std::byte*>(b.constData());
    return {p, p + b.size()};
}

std::span<const std::byte> spanOf(const QByteArray& b)
{
    return {reinterpret_cast<const std::byte*>(b.constData()), std::size_t(b.size())};
}

QString hexOf(std::span<const std::uint8_t> b)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(b.data()), qsizetype(b.size())).toHex());
}

std::optional<ffi::Root> rootOf(const QString& hex)
{
    const QByteArray raw = QByteArray::fromHex(hex.toLatin1());
    ffi::Root r;
    if (raw.size() != qsizetype(r.bytes.size()))
        return std::nullopt;
    std::memcpy(r.bytes.data(), raw.constData(), r.bytes.size());
    return r;
}

/// whether @p path or a directory above it is in @p skipped
bool isSkipped(const QSet<QString>& skipped, const QString& path)
{
    if (skipped.contains(path))
        return true;
    for (qsizetype i = path.indexOf(QLatin1Char('/')); i > 0; i = path.indexOf(QLatin1Char('/'), i + 1))
        if (skipped.contains(path.left(i)))
            return true;
    return false;
}

} // namespace

Ed3kSets::Ed3kSets(Ed3kSession& session, Ed3kDownloads& downloads, const QString& configDir, QObject* parent)
    : QObject(parent)
    , m_session(session)
    , m_downloads(downloads)
    , m_configDir(configDir)
    , m_files(std::make_unique<Ed3kManifestFiles>(session, configDir))
    , m_opener(std::make_unique<Ed3kSealedOpener>())
    , m_plain(std::make_unique<Ed3kPlainCopies>(configDir))
{
    load();
    // #12: plain copies opened before the registry existed are never shared either
    for (auto& [id, s] : m_sets)
        notePlainCopies(s);
    // a sealed member opened: the list shows it complete
    connect(m_opener.get(), &Ed3kSealedOpener::opened, this, [this](const QString&, bool) { markChanged(); });
    // was: connect(&m_session, &Ed3kSession::eventPolled, this, &Ed3kSets::onEventPolled, Qt::DirectConnection);
    // node key's events as before; the anonymous node's from keyedEventPolled: each once
    connect(&m_session, &Ed3kSession::eventPolled, this,
            [this](const ffi::Event& ev, bool* handled) { onEventPolled(ev, ffi::KeyKind::Node, handled); }, Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::keyedEventPolled, this,
            [this](const ffi::Event& ev, ffi::KeyKind key, bool* handled) {
                if (key == ffi::KeyKind::Anon)
                    onEventPolled(ev, key, handled);
            },
            Qt::DirectConnection);
    connect(&m_session.hide(), &Ed3kHide::started, this, [this] { onHideChanged(true); });
    connect(&m_session.hide(), &Ed3kHide::stopped, this, [this] { onHideChanged(false); });
    connect(&m_session, &Ed3kSession::statusChanged, this, &Ed3kSets::onSessionStatus);
    // member progress shows in the list; a member's end gives the next its turn
    connect(&m_downloads, &Ed3kDownloads::changed, this, [this] {
        if (m_sets.empty())
            return;
        for (auto& [id, s] : m_sets)
            pumpQueue(s);
        const bool many = std::ranges::any_of(m_sets, [this](const auto& kv) { return wantedOf(kv.second).files > kManyFiles; });
        markChanged(many ? kManyMs : 300);
    });
    // connect(&m_downloads, &Ed3kDownloads::completed, this, [this](const ffi::Root& root, const QString&) { pumpOwnerOf(root); });
    connect(&m_downloads, &Ed3kDownloads::completed, this, [this](const ffi::Root& root, const QString&) {
        pumpOwnerOf(root);
        // a sealed member downloaded: opened (subscription.md §8.1)
        const auto d = m_downloads.info(root);
        for (auto& [id, s] : m_sets)
            if (d && d->owner == ownerOf(id)) {
                s.here.clear();
                if (wantedOf(s).sealed)
                    openSealed(s);
                copyTwins(s, root);
            }
    });
    connect(&m_downloads, &Ed3kDownloads::failed, this, [this](const ffi::Root& root, const QString&) { pumpOwnerOf(root); });
    connect(&m_downloads, &Ed3kDownloads::removed, this, [this](const ffi::Root&) {
        for (auto& [id, s] : m_sets)
            pumpQueue(s);
    });
    connect(&m_downloads, &Ed3kDownloads::added, this, &Ed3kSets::releaseOrphan);
    for (const auto& d : m_downloads.list())
        releaseOrphan(d.root);
    onSessionStatus();
}

Ed3kSets::~Ed3kSets() = default;

std::expected<std::uint32_t, QString> Ed3kSets::follow(const QString& link, Policy policy, const std::optional<QStringList>& exts,
                                                       const QString& dir)
{
    const QString text = link.trimmed();
    const auto parsed = parseLink(text);
    if (!parsed)
        return std::unexpected(tr("This is not a valid ed3k set link."));
    // followed already: the policy given now holds
    if (Set* held = sameAs(*parsed, text)) {
        held->draft = false;
        if (exts)
            held->exts = normalizeFileTypes(*exts);
        setPolicy(held->id, policy);
        return held->id;
    }
    Set& s = addSet(*parsed, text);
    s.policy = policy;
    if (exts)
        s.exts = normalizeFileTypes(*exts);
    if (!dir.trimmed().isEmpty()) {
        s.dir = QDir::cleanPath(QDir(dir.trimmed()).absolutePath());
        s.dirByUser = true;
    }
    if (m_attached)
        (void)followOnEngine(s);
    save();
    markChanged();
    return s.id;
}

std::expected<Ed3kSets::Opened, QString> Ed3kSets::open(const QString& link)
{
    const QString text = link.trimmed();
    const auto parsed = parseLink(text);
    if (!parsed)
        return std::unexpected(tr("This is not a valid ed3k folder link."));
    if (const Set* held = sameAs(*parsed, text))
        return Opened{held->id, !held->draft};
    Set& s = addSet(*parsed, text);
    s.draft = true;
    s.whole = true;
    const std::uint32_t id = s.id;
    QTimer::singleShot(kDraftMs, this, [this, id] {
        if (const Set* d = find(id); d && d->draft)
            (void)unfollow(id);
    });
    if (m_attached)
        (void)followOnEngine(s);
    markChanged();
    return Opened{id, false};
}

std::expected<Ed3kSets::Opened, QString> Ed3kSets::openFound(const QByteArray& root, std::uint64_t size, const QString& name)
{
    ffi::FileLink l;
    if (root.size() != qsizetype(l.root.bytes.size()))
        return std::unexpected(tr("This is not a valid ed3k folder file."));
    std::memcpy(l.root.bytes.data(), root.constData(), l.root.bytes.size());
    l.size = size;
    if (!name.isEmpty())
        l.name = name.toStdString();
    const auto link = ffi::writeFileLink(l);
    if (!link)
        return std::unexpected(tr("This is not a valid ed3k folder file."));
    return open(QString::fromStdString(*link));
}

std::expected<Ed3kSets::Opened, QString> Ed3kSets::openFile(const QByteArray& manifest, const QString& name)
{
    const auto root = Ed3kManifestFiles::isValid(manifest) ? Ed3kManifestFiles::rootOf(manifest) : std::nullopt;
    if (!root)
        return std::unexpected(tr("This is not a valid ed3k folder file."));
    // shown at once, no node needed
    const auto opened = openFound(QByteArray(reinterpret_cast<const char*>(root->bytes.data()), qsizetype(root->bytes.size())),
                                  std::uint64_t(manifest.size()), name);
    if (opened && !opened->existed)
        if (Set* s = find(opened->id); s && !s->pending)
            onManifestFile(*s, manifest);
    return opened;
}

std::expected<void, QString> Ed3kSets::accept(std::uint32_t id, const Choice& choice)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("Unknown ed3k folder."));
    const bool fresh = s->draft;
    s->draft = false;
    s->whole = true;
    s->takenAt = QDateTime::currentSecsSinceEpoch();
    if (fresh && !choice.parentDir.trimmed().isEmpty()) {
        // <folder>/<title>, as a torrent's own folder
        const QString own = ed3kSafeName(s->title.isEmpty() ? s->parsed.name : s->title);
        s->dir = QDir::cleanPath(QDir(choice.parentDir.trimmed()).absoluteFilePath(own));
        s->dirByUser = true;
    }
    s->category = choice.category;
    if (choice.keepUpdated) {
        s->policy = Policy::Download;
        s->exts = QStringList();   // every file: this is a folder, not a feed of one type
        const bool followed = std::ranges::any_of(m_sets, [s](const auto& kv) {
            const Set& o = kv.second;
            return o.id != s->id && !o.draft && !o.parsed.b3 && !o.parsed.hidden && o.parsed.key == s->parsed.key
                   && o.parsed.id == s->parsed.id;
        });
        if (followed)   // newer versions come to that one; this stays the version it is
            logEd3k(QStringLiteral("ed3k: folder %1 is followed already, this one stays at its version").arg(id));
        if (s->parsed.b3 && !s->parsed.fileOnly && !followed) {
            // from a file or a search row: its newer versions too
            unfollowOnEngine(*s);
            s->topic.reset();
            s->parsed.b3.reset();
            s->parsed.sz = 0;
            s->fromFile = false;
            s->link = setLink(s->parsed.key, s->parsed.id, s->title);
        }
    } else {
        s->policy = Policy::Browse;
    }
    logEd3k(QStringLiteral("ed3k: folder %1 taken, %2 path(s) left out%3")
                .arg(argStr(id), argStr(choice.skipped.size()), argStr(choice.keepUpdated ? QStringLiteral(", kept up to date") : QString())));
    if (s->pending || s->applied) {
        (void)setSkipped(id, choice.skipped);
        apply(*s, choice.paused);
    } else {
        // its list of files is not here yet: onManifest() goes by this
        s->skipped = QSet<QString>(choice.skipped.begin(), choice.skipped.end());
        s->startPaused = choice.paused;
    }
    if (m_attached && !s->topic)
        (void)followOnEngine(*s);
    save();
    markChanged();
    return {};
}

std::optional<Ed3kSets::Folder> Ed3kSets::folder(std::uint32_t id) const
{
    const Set* s = find(id);
    if (!s || s->draft)
        return std::nullopt;
    const Wanted& w = wantedOf(*s);
    return Folder{s->title.isEmpty() ? tr("ed3k set %1").arg(s->id) : s->title, setDir(*s), w.files, w.size, s->category, s->priority, s->key,
                  listStateOf(*s), s->startPaused, s->takenAt};
}

std::vector<std::uint32_t> Ed3kSets::awaited() const
{
    std::vector<std::uint32_t> out;
    for (const auto& [id, s] : m_sets)
        if (!s.draft && !s.applied && !s.pending && (s.whole || s.policy == Policy::Download))
            out.push_back(id);
    return out;
}

bool Ed3kSets::setStartPaused(std::uint32_t id, bool paused)
{
    Set* s = find(id);
    if (!s || s->applied || s->pending)
        return false;
    s->startPaused = paused;
    save();
    markChanged();
    return true;
}

std::uint32_t Ed3kSets::idOfOwner(const QString& owner)
{
    return owner.startsWith(QLatin1String("set:")) ? owner.mid(4).toUInt() : 0;
}

void Ed3kSets::leaveOut(std::uint32_t id, const ffi::Root& root)
{
    Set* s = find(id);
    if (!s || !s->applied)
        return;
    for (const Ed3kSetEntry& m : flatten(*s, s->applied->file))
        if (m.root == root)
            s->skipped.insert(m.path);
    save();
    markChanged();
}

bool Ed3kSets::setCategory(std::uint32_t id, int category)
{
    Set* s = find(id);
    if (!s)
        return false;
    s->category = category;
    save();
    return true;
}

void Ed3kSets::remapCategories(const QHash<std::uint32_t, std::uint32_t>& oldToNew)
{
    bool any = false;
    for (auto& [id, s] : m_sets) {
        const int to = remapCategoryIndex(s.category, oldToNew);
        any = any || to != s.category;
        s.category = to;
    }
    if (any)
        save();
}

bool Ed3kSets::setPriority(std::uint32_t id, int priority)
{
    Set* s = find(id);
    if (!s)
        return false;
    s->priority = std::clamp(priority, 0, 4);
    save();
    return true;
}

bool Ed3kSets::unfollow(std::uint32_t id)
{
    auto it = m_sets.find(id);
    if (it == m_sets.end())
        return false;
    Set& s = it->second;
    // was: if (auto* e = m_session.engine(); e && s.topic) (void)e->setUnfollow(*s.topic);
    unfollowOnEngine(s);
    if (const auto scope = paidScopeOf(s); scope && m_paid)
        m_paid->unfollow(*scope);
    std::erase_if(m_mountTopics, [id](const auto& kv) { return kv.second.first == id; });
    // the manifests go, the member files stay (file-set.md §5.3: nothing is deleted)
    for (const auto* v : {&s.applied, &s.pending})
        if (*v)
            dropManifest(s, (*v)->root);
    for (const auto& [root, file] : s.inner)
        dropManifest(s, root);
    m_sets.erase(it);
    logEd3k(QStringLiteral("ed3k: set %1 no longer followed").arg(id));
    save();
    markChanged();
    m_session.pump();
    return true;
}

bool Ed3kSets::setPolicy(std::uint32_t id, Policy policy)
{
    Set* s = find(id);
    if (!s)
        return false;
    s->policy = policy;
    // downloading by itself: the filter chooses, a version waiting is taken now
    if (policy == Policy::Download) {
        chooseByFilter(*s);
        if (s->pending || s->applied)
            applyVersion(id);
    }
    save();
    markChanged();
    return true;
}

bool Ed3kSets::setFilter(std::uint32_t id, const std::optional<QStringList>& exts)
{
    Set* s = find(id);
    if (!s)
        return false;
    if (exts)
        s->exts = normalizeFileTypes(*exts);
    else
        s->exts.reset();
    if (s->policy == Policy::Download) {
        chooseByFilter(*s);
        // the members left out stop (as setSkipped), the others come
        QStringList skipped(s->skipped.begin(), s->skipped.end());
        setSkipped(id, skipped);
        if (s->pending || s->applied)
            applyVersion(id);
    }
    save();
    markChanged();
    return true;
}

std::expected<void, QString> Ed3kSets::setFolder(std::uint32_t id, const QString& dir)
{
    Set* s = find(id);
    if (!s)
        return std::unexpected(tr("Unknown ed3k set."));
    const QString owner = ownerOf(id);
    // files on their way or here keep their place: changed only before any of them
    for (const auto& d : m_downloads.list())
        if (d.owner == owner)
            return std::unexpected(tr("Files of this set are downloaded already. The folder can be changed only before the "
                                      "first file of the set is downloaded."));
    const QString old = s->dir.isEmpty() ? setDir(*s) : s->dir;
    for (const Ed3kSetEntry& m : shownMembers(*s))
        if (const QString local = ed3kSetLocalPath(old, m.path); !local.isEmpty() && QFileInfo::exists(local))
            return std::unexpected(tr("Files of this set are in its folder already. The folder can be changed only before the "
                                      "first file of the set is downloaded."));
    const QString wanted = dir.trimmed();
    s->dirByUser = !wanted.isEmpty();
    // empty: the default again (<incoming>/<title>, kept at the first download)
    s->dir = s->dirByUser ? QDir::cleanPath(QDir(wanted).absolutePath()) : QString();
    logEd3k(QStringLiteral("ed3k: set %1: folder %2").arg(argStr(id), argStr(s->dirByUser ? s->dir : QStringLiteral("default"))));
    save();
    markChanged();
    return {};
}

bool Ed3kSets::setSkipped(std::uint32_t id, const QStringList& paths)
{
    Set* s = find(id);
    if (!s)
        return false;
    s->skipped = QSet<QString>(paths.begin(), paths.end());
    // members left out now: their unfinished downloads stop (part files go, nothing complete)
    if (s->applied) {
        for (const Ed3kSetEntry& m : flatten(*s, s->applied->file)) {
            if (!isSkipped(s->skipped, m.path))
                continue;
            const auto d = m_downloads.info(m.root);
            if (d && d->owner == ownerOf(id) && d->state != Ed3kDownloadInfo::State::Complete)
                m_downloads.cancel(m.root);
        }
    }
    save();
    markChanged();
    return true;
}

bool Ed3kSets::applyVersion(std::uint32_t id)
{
    Set* s = find(id);
    if (!s || (!s->pending && !s->applied))
        return false;
    apply(*s, false);
    return true;
}

bool Ed3kSets::downloadParts(std::uint32_t id, const std::optional<ffi::Key32>& author)
{
    Set* s = find(id);
    auto* e = m_session.engine();
    if (!s || !s->topic || !e)
        return false;
    // hops.md §1: a set followed on the anonymous node downloads its parts there
    // was: const auto ok = e->setPartDownload(m_session.now(), *s->topic, author ? &*author : nullptr);
    const auto* by = author ? &*author : nullptr;
    const auto ok = s->key == ffi::KeyKind::Anon ? e->setAnonPartDownload(m_session.now(), *s->topic, by)
                                                 : e->setPartDownload(m_session.now(), *s->topic, by);
    m_session.pump();
    if (!ok)
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: parts of set %1 not downloaded (error %2)").arg(argStr(id), argStr(int(ok.error()))); });
    return ok.has_value();
}

std::vector<Ed3kSets::Info> Ed3kSets::list() const
{
    std::vector<Info> out;
    out.reserve(m_sets.size());
    for (const auto& [id, s] : m_sets)
        if (!s.draft)
            out.push_back(infoOf(s));
    return out;
}

std::optional<Ed3kSets::Info> Ed3kSets::info(std::uint32_t id) const
{
    const Set* s = find(id);
    return s ? std::optional(infoOf(*s)) : std::nullopt;
}

std::optional<ffi::Key32> Ed3kSets::authorOfManifest(const ffi::Root& root) const
{
    for (const auto& [id, s] : m_sets) {
        if (s.parsed.hidden || s.parsed.fileOnly)
            continue;
        if ((s.applied && s.applied->root == root) || (s.pending && s.pending->root == root))
            return s.parsed.key;
    }
    return std::nullopt;
}

bool Ed3kSets::isRunning() const
{
    return m_session.isRunning();
}

QString Ed3kSets::ownerOf(std::uint32_t id)
{
    return QStringLiteral("set:%1").arg(id);
}

std::optional<std::pair<ffi::Key32, QByteArray>> Ed3kSets::openSetOf(const QString& link)
{
    const auto l = parseLink(link.trimmed());
    if (!l || l->hidden || l->id.isEmpty())
        return std::nullopt;
    return std::pair{l->key, l->id};
}

std::optional<Ed3kSets::HeldVersion> Ed3kSets::heldVersion(const ffi::Key32& key, const QByteArray& id) const
{
    for (const auto& [n, s] : m_sets) {
        if (s.parsed.hidden || s.parsed.key != key || s.parsed.id != id || !s.applied)
            continue;
        HeldVersion v;
        v.root = s.applied->root;
        v.size = std::uint64_t(s.applied->file.size());
        if (const auto m = Ed3kSetManifest::parse(s.applied->file)) {
            v.files = std::uint32_t(m->files.size());
            for (const auto& f : m->files)
                v.total += f.size;
        }
        return v;
    }
    return std::nullopt;
}

QString Ed3kSets::setLink(const ffi::Key32& key, const QByteArray& id, const QString& name)
{
    QString link = QStringLiteral("ed3k:set?key=%1&id=%2")
                       .arg(base32(key), base32(std::span(reinterpret_cast<const std::uint8_t*>(id.constData()), std::size_t(id.size()))));
    if (!name.isEmpty())
        link += QStringLiteral("&dn=") + QString::fromLatin1(QUrl::toPercentEncoding(name));
    return link;
}

QString Ed3kSets::pinnedLink(const ffi::Key32& key, const QByteArray& id, const ffi::Root& root, std::uint64_t size, const QString& name)
{
    QString link = setLink(key, id) + QStringLiteral("&b3=%1&sz=%2").arg(base32(root.bytes), QString::number(size));
    if (!name.isEmpty())
        link += QStringLiteral("&dn=") + QString::fromLatin1(QUrl::toPercentEncoding(name));
    return link;
}

QString Ed3kSets::statePath() const
{
    return QDir(stateDir(m_configDir)).filePath(kSetsFile);
}

void Ed3kSets::setPaid(Ed3kPaid* paid)
{
    if (m_paid)
        disconnect(m_paid, nullptr, this, nullptr);
    m_paid = paid;
    if (!m_paid)
        return;
    connect(m_paid, &Ed3kPaid::keysArrived, this, &Ed3kSets::onPaidKeys);
    for (const auto& [id, s] : m_sets)
        followPaid(s);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kSets::onEventPolled(const ffi::Event& event, ffi::KeyKind key, bool* handled)
{
    namespace e = ffi::event;
    QString mount;
    // the sets followed under the key of the node that had the event
    const auto setOfTopic = [this, key](const ffi::Topic& topic, QString* mountPath = nullptr) {
        return this->setOfTopic(topic, key, mountPath);
    };
    if (const auto* hc = std::get_if<e::SetHeadChecked>(&event)) {
        // kept for a set not followed here too (a website's): one taken later shows it
        if (hc->newer)
            m_checkedHeads.erase({key, hc->set});
        else
            m_checkedHeads.insert({key, hc->set});
        if (Set* s = setOfTopic(hc->set)) {
            *handled = true;
            if (!s->applied && !s->pending) {
                if (!hc->newer)
                    logEd3k(QStringLiteral("ed3k: set %1: list of files not found yet, searched again later").arg(s->id));
                markChanged();
            }
        }
    } else if (const auto* h = std::get_if<e::SetHead>(&event)) {
        if (Set* s = setOfTopic(h->set)) {
            *handled = true;
            logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: set %1 has version %2, fetching it").arg(argStr(s->id), argStr(h->seq)); });
        }
    } else if (const auto* hh = std::get_if<e::SetHiddenHead>(&event)) {
        if (Set* s = setOfTopic(hh->set)) {
            *handled = true;
            logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: hidden set %1 has version %2, fetching it").arg(argStr(s->id), argStr(hh->seq)); });
        }
    } else if (const auto* m = std::get_if<e::SetManifest>(&event)) {
        if (Set* s = setOfTopic(m->set, &mount)) {
            *handled = true;
            if (mount.isEmpty())
                onManifest(*s, m->root, m->file, m->seq);
            else
                onMountManifest(*s, mount, m->root, m->file);
        }
    } else if (const auto* r = std::get_if<e::SetManifestRefused>(&event)) {
        if (Set* s = setOfTopic(r->set)) {
            *handled = true;
            s->error = QStringLiteral("a version was refused (%1)").arg(int(r->why));
            logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: set %1: %2").arg(argStr(s->id), argStr(s->error)); });
            markChanged();
        }
    } else if (const auto* in = std::get_if<e::SetInner>(&event)) {
        if (Set* s = setOfTopic(in->set)) {
            *handled = true;
            onInner(*s, in->root, in->file);
        }
    } else if (const auto* mt = std::get_if<e::SetMount>(&event)) {
        if (Set* s = setOfTopic(mt->set, &mount)) {
            *handled = true;
            // a mount below a mount keeps the full path
            const QString path = mount.isEmpty() ? QString::fromStdString(mt->path) : mount + QLatin1Char('/') + QString::fromStdString(mt->path);
            m_mountTopics[mt->mounted] = {s->id, path};
            markChanged();
        }
    } else if (const auto* p = std::get_if<e::SetPart>(&event)) {
        if (Set* s = setOfTopic(p->set)) {
            *handled = true;
            Part part{p->author, p->seq, QString::fromStdString(p->dir), QString::fromStdString(p->name), 0, 0};
            if (const auto pm = Ed3kSetManifest::parse(bytesOf(p->file))) {
                part.files = int(pm->files.size());
                for (const auto& f : pm->files)
                    part.size += f.size;
            }
            std::erase_if(s->parts, [&](const Part& x) { return x.author == p->author; });
            s->parts.push_back(part);
            markChanged();
        }
    } else if (const auto* sm = std::get_if<e::SetMember>(&event)) {
        if (Set* s = setOfTopic(sm->set)) {
            *handled = true;
            onMember(*s, *sm);
        }
    } else if (const auto* ms = std::get_if<e::SetMemberSources>(&event)) {
        if (setOfTopic(ms->set)) {
            *handled = true;
            // the manifest's sources that have it: asked first (§3, §4.1)
            if (m_downloads.contains(ms->member))
                for (const auto& src : ms->sources)
                    m_downloads.addSourceTo(ms->member, src);
        }
    }
}

void Ed3kSets::onSessionStatus()
{
    // followed once the node has contacts: a HEAD search without any is tried again only
    // after 5 min (the core's SEARCH_RETRY_S)
    if (m_session.isRunning() && !m_attached && m_session.contactCount() > 0)
        attach();
    else if (!m_session.isRunning() && m_attached) {
        m_attached = false;
        for (auto& [id, s] : m_sets)
            s.topic.reset();
        m_mountTopics.clear();
        m_checkedHeads.clear();
        markChanged();
    }
}

void Ed3kSets::attach()
{
    m_attached = true;
    for (auto& [id, s] : m_sets) {
        (void)followOnEngine(s);
        pumpQueue(s);
    }
    markChanged();
}

void Ed3kSets::pumpOwnerOf(const ffi::Root& root)
{
    const auto d = m_downloads.info(root);
    for (auto& [id, s] : m_sets)
        if (!d || d->owner == ownerOf(id))
            pumpQueue(s);
}

void Ed3kSets::releaseOrphan(const ffi::Root& root)
{
    const auto d = m_downloads.info(root);
    if (!d || d->state == Ed3kDownloadInfo::State::Complete || !d->owner.startsWith(QLatin1String("set:")))
        return;
    bool ok = false;
    const std::uint32_t id = d->owner.mid(4).toUInt(&ok);
    if (ok && m_sets.contains(id))
        return;
    logEd3k(QStringLiteral("ed3k: \"%1\" belongs to a set not followed here: a plain download").arg(d->name));
    m_downloads.setOwner(root, Ed3kDownloads::kOwner);
}

Ed3kSets::ListState Ed3kSets::listStateOf(const Set& s) const
{
    if (s.applied || s.pending)
        return ListState::Here;
    if (s.parsed.fileOnly)   // fetchManifest() gave up, tries again
        return s.error.isEmpty() ? ListState::Searching : ListState::NotFound;
    // a pinned one is fetched by its root: its head says nothing about that
    return !s.parsed.b3 && s.topic && m_checkedHeads.contains({s.key, *s.topic}) ? ListState::NotFound : ListState::Searching;
}

bool Ed3kSets::followOnEngine(Set& s)
{
    auto* e = m_session.engine();
    if (!e)
        return false;
    // no author: no topic, only its file
    if (s.parsed.fileOnly) {
        if (s.pending || s.applied)
            fetchInner(s);
        else
            fetchManifest(s);
        return true;
    }
    const auto under = s.key;
    // hops.md §1: hiding off, nothing under the anonymous key (and nothing falls back)
    if (under == ffi::KeyKind::Anon && !m_session.hide().hiding()) {
        s.error = QStringLiteral("anonymous key: followed while hiding is on");
        return false;
    }
    const auto t = m_session.now();
    // the engine only tells; members are chosen here (see the header)
    constexpr auto kEngine = ffi::SetPolicy::Ask;
    ffi::Result<ffi::Topic> topic = std::unexpected(ffi::Error::State);
    if (s.parsed.hidden) {
        // a paid one (subscription.md §8.3): its scope is followed for the pass and keys
        followPaid(s);
        const QByteArray l = s.link.toUtf8();
        const std::string_view link(l.constData(), std::size_t(l.size()));
        // the version held: the plain manifest SetManifest gave, under its (sealed) root; a
        // paid set takes none (packmule batch 13)
        const auto& held = s.pending ? s.pending : s.applied;
        if (held && !s.parsed.paid)
            topic = e->setFollowHidden(t, link, spanOf(held->file), &held->root, kEngine, under);
        // topic = e->setFollowHidden(t, link, {}, nullptr, kEngine);   (was: the newest fetched again)
        if (!topic)
            topic = e->setFollowHidden(t, link, {}, nullptr, kEngine, under);
    } else if (s.parsed.b3) {
        topic = e->setFollowPinned(t, s.parsed.key, spanOf(s.parsed.id), *s.parsed.b3, s.parsed.sz, kEngine, under);
    } else {
        // the newest version held: only newer heads are fetched
        const auto& held = s.pending ? s.pending : s.applied;
        if (held)
            topic = e->setFollow(t, s.parsed.key, spanOf(s.parsed.id), spanOf(held->file), &held->root, kEngine, under);
        if (!topic)
            topic = e->setFollow(t, s.parsed.key, spanOf(s.parsed.id), {}, nullptr, kEngine, under);
    }
    if (!topic) {
        s.error = QStringLiteral("not followed (error %1)").arg(int(topic.error()));
        logEd3kWarning(QStringLiteral("ed3k: set %1 %2").arg(argStr(s.id), argStr(s.error)));
        return false;
    }
    s.topic = *topic;
    s.error.clear();
    m_session.pump();
    return true;
}

Ed3kSets::Set* Ed3kSets::setOfTopic(const ffi::Topic& topic, ffi::KeyKind key, QString* mountPath)
{
    for (auto& [id, s] : m_sets)
        if (s.topic == topic && s.key == key)
            return &s;
    if (const auto it = m_mountTopics.find(topic); it != m_mountTopics.end()) {
        Set* s = find(it->second.first);
        if (!s || s->key != key)
            return nullptr;
        if (mountPath)
            *mountPath = it->second.second;
        return s;
    }
    return nullptr;
}

void Ed3kSets::unfollowOnEngine(Set& s)
{
    auto* e = m_session.engine();
    if (!e || !s.topic)
        return;
    // the anonymous node's topic only while it runs (gone with it otherwise)
    if (s.key == ffi::KeyKind::Anon && !m_session.hide().hiding())
        return;
    // one follow per set in the engine: an open website keeps it (and what its last check gave)
    if (s.key == ffi::KeyKind::Node && m_followUser && m_followUser(*s.topic, s.parsed.b3.has_value()))
        return;
    (void)e->setUnfollow(m_session.now(), *s.topic, s.key);
    m_checkedHeads.erase({s.key, *s.topic});   // followed anew: checked anew
}

void Ed3kSets::onHideChanged(bool hiding)
{
    bool any = false;
    if (!hiding)
        std::erase_if(m_checkedHeads, [](const auto& k) { return k.first == ffi::KeyKind::Anon; });
    for (auto& [id, s] : m_sets) {
        if (s.key != ffi::KeyKind::Anon)
            continue;
        any = true;
        if (!hiding) {
            // the anonymous node took its topics along
            s.topic.reset();
            std::erase_if(m_mountTopics, [id](const auto& kv) { return kv.second.first == id; });
        } else if (m_attached && !s.topic) {
            (void)followOnEngine(s);
        }
    }
    if (any)
        markChanged();
}

Ed3kSets::Set* Ed3kSets::find(std::uint32_t id)
{
    const auto it = m_sets.find(id);
    return it == m_sets.end() ? nullptr : &it->second;
}

const Ed3kSets::Set* Ed3kSets::find(std::uint32_t id) const
{
    const auto it = m_sets.find(id);
    return it == m_sets.end() ? nullptr : &it->second;
}

void Ed3kSets::onManifest(Set& s, const ffi::Root& root, const ffi::Bytes& file, std::uint64_t seq)
{
    const QByteArray f = bytesOf(file);
    const auto m = Ed3kSetManifest::parse(f);
    if (!m) {
        logEd3kWarning(QStringLiteral("ed3k: set %1: a version that cannot be read").arg(s.id));
        return;
    }
    // the same again (a hidden set followed anew after a restart)
    if ((s.applied && s.applied->root == root) || (s.pending && s.pending->root == root))
        return;
    storeManifest(root, f);
    if (!m->title.isEmpty())
        s.title = m->title;
    s.error.clear();
    Version v{root, seq, f};
    // accepted before its list of files was here: taken now
    const bool awaited = s.whole && !s.draft && !s.applied;
    if (s.policy == Policy::Download || awaited) {
        if (s.pending)
            dropManifest(s, s.pending->root);
        s.pending = std::move(v);
        const QSet<QString> leftOut = awaited ? s.skipped : QSet<QString>();
        decideNew(s);
        s.skipped.unite(leftOut);   // the user's choice stands
        apply(s, std::exchange(s.startPaused, false));
        followPaid(s);
        return;
    }
    // Ask: the user decides (file-set.md §2.3, §5.3)
    if (s.pending)
        dropManifest(s, s.pending->root);
    s.pending = std::move(v);
    decideNew(s);
    followPaid(s);
    if (s.draft) {
        markChanged();
        return;
    }
    logEd3k(QStringLiteral("ed3k: set %1 has a new version %2 (waiting for the user)").arg(argStr(s.id), argStr(seq)));
    save();
    const Info i = infoOf(s);
    emit newVersion(s.id, s.title, seq, i.added, i.changed, i.removed);
    markChanged();
}

void Ed3kSets::onMountManifest(Set& s, const QString& path, const ffi::Root& root, const ffi::Bytes& file)
{
    const QByteArray f = bytesOf(file);
    if (!Ed3kSetManifest::parse(f))
        return;
    const auto held = s.mounts.find(path);
    if (held != s.mounts.end() && held->second == root)
        return;   // the same again
    if (const auto p = s.pendingMounts.find(path); p != s.pendingMounts.end() && p->second == root)
        return;   // offered already
    storeManifest(root, f);
    s.inner[root] = f;
    logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: set %1: a new version of the mount at %2").arg(argStr(s.id), argStr(path)); });
    // was: ToDo: a mount's new version under Policy::Ask is shown, downloaded on the next apply
    // (done: the first version is taken; a newer one under Ask waits for the user)
    // s.mounts[path] = root;
    if (s.policy == Policy::Download || held == s.mounts.end()) {
        s.mounts[path] = root;
        s.pendingMounts.erase(path);
        decideNew(s);
        if (s.policy == Policy::Download)
            download(s);
    } else {
        s.pendingMounts[path] = root;
        decideNew(s);
        save();
        if (const Info i = infoOf(s); !s.draft)
            emit newVersion(s.id, s.title, s.applied ? s.applied->seq : 0, i.added, i.changed, i.removed);
    }
    save();
    markChanged();
}

void Ed3kSets::onInner(Set& s, const ffi::Root& root, const ffi::Bytes& file)
{
    const QByteArray f = bytesOf(file);
    if (!Ed3kSetManifest::parse(f))
        return;
    storeManifest(root, f);
    s.inner[root] = f;
    decideNew(s);
    // of the version applied: its members come now
    if (s.applied && !s.pending)
        download(s);
    if (s.parsed.fileOnly)
        fetchInner(s);   // inner sets of this one
    save();
    markChanged();
}

void Ed3kSets::onMember(Set& s, const ffi::event::SetMember& m)
{
    // a member the core opened (open parts after downloadParts): written at `local`
    const QString target = ed3kSetLocalPath(setDir(s), QString::fromStdString(m.local));
    if (target.isEmpty())
        return;
    // was: added here at once (now addMember: queued in the set's order)
    (void)addMember(s, m.root, m.create ? 0 : m.size, target);
    pumpQueue(s);
    save();
    markChanged();
}

void Ed3kSets::apply(Set& s, bool paused)
{
    if (s.pending) {
        if (s.applied && s.applied->root != s.pending->root)
            dropManifest(s, s.applied->root);
        s.applied = std::move(s.pending);
        s.pending.reset();
        logEd3k(QStringLiteral("ed3k: set %1 version %2 taken").arg(argStr(s.id), argStr(s.applied->seq)));
    }
    // was: ToDo: a mount's new version under Ask downloaded on the next apply (done: it waits
    // in pendingMounts, shown in the dialog, taken here)
    for (auto& [path, root] : s.pendingMounts)
        s.mounts[path] = root;
    if (!s.pendingMounts.empty())
        logEd3k(QStringLiteral("ed3k: set %1: %2 mount version(s) taken").arg(argStr(s.id), argStr(s.pendingMounts.size())));
    s.pendingMounts.clear();
    s.wanted.reset();
    s.here.clear();
    download(s, paused);
    copyTwins(s);
    save();
    markChanged();
}

void Ed3kSets::download(Set& s, bool paused)
{
    if (!s.applied)
        return;
    if (s.dir.isEmpty()) {
        s.dir = setDir(s);
        save();
    }
    int added = 0;
    for (const Ed3kSetEntry& m : flatten(s, s.applied->file)) {
        // an inner set not fetched yet has nothing to download
        if (m.isSet || isSkipped(s.skipped, m.path))
            continue;
        const QString local = ed3kSetLocalPath(s.dir, m.path);
        if (m.isSealed()) {
            // §8.1: downloaded and shared sealed, opened into `local` (never over a file there)
            const QString sealed = sealedPathOf(s, m);
            if (!local.isEmpty() && !sealed.isEmpty() && !QFileInfo::exists(local) && addMember(s, m.root, m.size, sealed, {}, paused))
                ++added;
            continue;
        }
        if (!local.isEmpty() && addMember(s, m.root, m.size, local, m.ed2k, paused))
            ++added;
    }
    if (added > 0)
        logEd3k(QStringLiteral("ed3k: set %1: %2 member download(s) added").arg(argStr(s.id), argStr(added)));
    pumpQueue(s);
    // the sealed ones here already
    openSealed(s);
}

bool Ed3kSets::addMember(Set& s, const ffi::Root& root, std::uint64_t size, const QString& local, const QByteArray& md4, bool paused)
{
    const QFileInfo fi(local);
    // a member of size 0 is created without a download (§2.3); nothing is overwritten (§5.3)
    if (size == 0) {
        if (!fi.exists()) {
            QDir().mkpath(fi.absolutePath());
            QFile f(local);
            (void)f.open(QIODevice::WriteOnly);
        }
        return false;
    }
    if (m_downloads.contains(root) || (fi.exists() && fi.size() == qint64(size)))
        return false;
    // was: one member at a time (§4.2, Protocol.md §12.5: one file stream per uploader; a
    // second request to the same node replaces the first): added paused, resumed in turn
    // (pumpQueue). Now every member at once: members of one source take turns at it
    // (Ed3kJoinBase's turns), those of other sources do not wait. pumpQueue still resumes the
    // members queued in a sets.json of before.
    Ed3kDownloadSpec spec;
    spec.root = root;
    spec.size = size;
    spec.name = fi.fileName();
    spec.targetPath = local;
    spec.owner = ownerOf(s.id);
    spec.key = s.key;   // hops.md §1: under the set's key, not the hiding switch
    // spec.paused = true;
    spec.md4 = md4;
    spec.category = s.category;
    spec.priority = s.priority;
    spec.paused = paused;
    if (auto ok = m_downloads.add(spec); !ok) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: set %1: a member not added (%2)").arg(argStr(s.id), argStr(ok.error())); });
        return false;
    }
    // s.queued.push_back(root);
    return true;
}

void Ed3kSets::pumpQueue(Set& s)
{
    // queued ones the user took over (resumed, cancelled) leave the queue
    std::erase_if(s.queued, [this](const ffi::Root& r) {
        const auto d = m_downloads.info(r);
        return !d || d->state != Ed3kDownloadInfo::State::Paused;
    });
    if (s.queued.empty() || !m_attached)
        return;
    const QString owner = ownerOf(s.id);
    for (const auto& d : m_downloads.list())
        if (d.owner == owner && (d.state == Ed3kDownloadInfo::State::Downloading || d.state == Ed3kDownloadInfo::State::Verifying))
            return;   // its turn is running
    const ffi::Root next = s.queued.front();
    s.queued.erase(s.queued.begin());
    m_downloads.resume(next);
    save();
}

std::vector<Ed3kSetEntry> Ed3kSets::flatten(const Set& s, const QByteArray& file) const
{
    std::vector<Ed3kSetEntry> out;
    FlattenBudget budget;
    flattenInto(s, file, {}, 0, budget, out);
    return out;
}

void Ed3kSets::flattenInto(const Set& s, const QByteArray& file, const QString& prefix, int depth, FlattenBudget& budget,
                           std::vector<Ed3kSetEntry>& out) const
{
    budget.bytes -= std::min(budget.bytes, std::size_t(file.size()));
    const auto m = Ed3kSetManifest::parse(file);
    if (!m)
        return;
    budget.entries -= std::min(budget.entries, std::size_t(m->files.size()));
    for (Ed3kSetEntry e : m->files) {
        e.path = prefix + e.path;
        if (e.isSet || e.mount) {
            ffi::Root inner = e.root;
            if (const auto it = s.mounts.find(e.path); it != s.mounts.end())
                inner = it->second;
            const auto held = s.inner.find(inner);
            if (held != s.inner.end() && depth < kDepthMax && budget.entries > 0
                && budget.bytes >= std::size_t(held->second.size())) {
                // shown as a subfolder
                flattenInto(s, held->second, e.path + QLatin1Char('/'), depth + 1, budget, out);
                continue;
            }
            e.isSet = true;
        }
        out.push_back(std::move(e));
    }
}

Ed3kSets::Info Ed3kSets::infoOf(const Set& s) const
{
    Info i;
    i.id = s.id;
    i.hidden = s.parsed.hidden;
    i.link = s.parsed.hidden ? QString() : s.link;
    i.title = s.title.isEmpty() ? tr("ed3k set %1").arg(s.id) : s.title;
    i.authorKey = s.parsed.hidden || s.parsed.fileOnly ? QString() : hexOf(s.parsed.key);
    i.pinned = s.parsed.b3.has_value();
    i.followed = s.topic.has_value() || (s.parsed.fileOnly && (s.pending || s.applied));
    i.draft = s.draft;
    i.canUpdate = !s.parsed.b3 || s.fromFile;
    i.category = s.category;
    i.listState = int(listStateOf(s));
    i.policy = s.policy;
    i.exts = filterOf(s);
    i.extsByUser = s.exts.has_value();
    i.authorExts = authorExtsOf(s);
    i.dirByUser = s.dirByUser;
    i.key = s.key;
    if (s.applied)
        i.seq = s.applied->seq;
    if (s.pending)
        i.pendingSeq = s.pending->seq;
    i.dir = s.dir.isEmpty() ? setDir(s) : s.dir;
    i.error = s.error;
    i.parts = s.parts;
    for (const auto& [path, root] : s.pendingMounts)
        i.pendingMounts.append(path);
    if (const auto scope = paidScopeOf(s))
        i.paidScope = Ed3kPaid::hexOf(*scope);
    const auto& shown = s.pending ? s.pending : s.applied;
    if (!shown)
        return i;
    // the members as they will be: the pending version, mounts' pending versions in place
    std::optional<Set> view;
    if (!s.pendingMounts.empty()) {
        view.emplace(s);
        for (const auto& [path, root] : s.pendingMounts)
            view->mounts[path] = root;
    }
    // const auto members = flatten(s, shown->file);
    const auto members = flatten(view ? *view : s, shown->file);
    for (const Ed3kSetEntry& m : members) {
        if (m.isSet)
            continue;
        Member out;
        out.path = m.path;
        out.root = m.root;
        out.size = m.size;
        out.skipped = isSkipped(s.skipped, m.path);
        out.local = ed3kSetLocalPath(i.dir, m.path);
        i.totalSize += m.size;
        const bool queued = std::ranges::find(s.queued, m.root) != s.queued.end();
        if (m.isSealed()) {
            // §8.1: the plain file is there (12 bytes less), else the sealed one waits for its key
            const auto d = m_downloads.info(m.root);
            using S = Ed3kDownloadInfo::State;
            const QFileInfo plain(out.local);
            const QFileInfo sealed(sealedPathOf(s, m));
            if (!out.local.isEmpty() && plain.exists() && m.size >= 12 && plain.size() == qint64(m.size - 12)) {
                out.state = MemberState::Complete;
                out.done = m.size;
            } else if (d && !queued && d->state != S::Complete) {
                out.done = d->done;
                out.state = d->state == S::Failed ? MemberState::Failed : d->state == S::Paused ? MemberState::Paused : MemberState::Downloading;
            } else if ((d && d->state == S::Complete) || (sealed.exists() && sealed.size() == qint64(m.size))) {
                out.state = MemberState::Locked;
                out.done = m.size;
            } else if (out.skipped) {
                out.state = MemberState::Skipped;
            }
            i.members.push_back(std::move(out));
            continue;
        }
        if (const auto d = m_downloads.info(m.root); d && !queued) {
            using S = Ed3kDownloadInfo::State;
            out.done = d->done;
            out.state = d->state == S::Complete  ? MemberState::Complete
                        : d->state == S::Failed  ? MemberState::Failed
                        : d->state == S::Paused  ? MemberState::Paused
                                                 : MemberState::Downloading;
        } else if (fileHere(s, m.path, out.local, m.size)) {
            out.state = MemberState::Complete;
            out.done = m.size;
        } else if (out.skipped) {
            out.state = MemberState::Skipped;
        }
        i.members.push_back(std::move(out));
    }
    // the pending version against the applied one (§5.3 step 4)
    if (s.pending || view) {
        std::map<QString, ffi::Root> before;
        QSet<QString> rootsBefore;
        if (s.applied)
            for (const auto& m : flatten(s, s.applied->file))
                if (!m.isSet) {
                    before[m.path] = m.root;
                    rootsBefore.insert(hexOf(m.root.bytes));
                }
        QSet<QString> now;
        for (const auto& m : members) {
            if (m.isSet)
                continue;
            now.insert(m.path);
            const auto it = before.find(m.path);
            if (it == before.end()) {
                // a root held under another path is moved, not added
                if (!rootsBefore.contains(hexOf(m.root.bytes)))
                    i.added.append(m.path);
            } else if (it->second != m.root) {
                i.changed.append(m.path);
            }
        }
        for (const auto& [path, root] : before)
            if (!now.contains(path))
                i.removed.append(path);
    }
    return i;
}

QString Ed3kSets::setDir(const Set& s) const
{
    if (!s.dir.isEmpty())
        return s.dir;
    QString name = s.title.isEmpty() ? s.parsed.name : s.title;
    if (name.isEmpty())
        name = QStringLiteral("ed3k set %1").arg(s.id);
    return QDir(m_incomingDir).filePath(ed3kSafeName(name));
}

std::optional<Ed3kSets::Link> Ed3kSets::parseLink(const QString& link)
{
    static const QString kPrefix = QStringLiteral("ed3k:set?");
    // §5.4: a manifest by its own root, one version
    if (link.startsWith(QLatin1String("ed3k:file?"), Qt::CaseInsensitive)) {
        const QByteArray utf8 = link.toUtf8();
        const auto f = ffi::parseFileLink(std::string_view(utf8.constData(), std::size_t(utf8.size())));
        if (!f || f->size == 0 || f->size > Ed3kManifestFiles::kFileMax)
            return std::nullopt;
        Link out;
        out.fileOnly = true;
        out.b3 = f->root;
        out.sz = f->size;
        if (f->name)
            out.name = QString::fromUtf8(f->name->data(), qsizetype(f->name->size()));
        if (out.name.endsWith(Ed3kManifestFiles::kSuffix, Qt::CaseInsensitive))
            out.name.chop(Ed3kManifestFiles::kSuffix.size());
        return out;
    }
    if (!link.startsWith(kPrefix, Qt::CaseInsensitive))
        return std::nullopt;
    const QUrlQuery q = ed3kLinkQuery(link);
    const auto items = q.queryItems(QUrl::FullyDecoded);
    // §5.4: key, id, dn, path (and s, paid) at most once
    for (const QString& k : {QStringLiteral("key"), QStringLiteral("id"), QStringLiteral("dn"), QStringLiteral("path"),
                            QStringLiteral("s"), QStringLiteral("paid"), QStringLiteral("b3"), QStringLiteral("sz")})
        if (std::ranges::count_if(items, [&](const auto& kv) { return kv.first == k; }) > 1)
            return std::nullopt;
    Link out;
    const auto key = fromBase32(q.queryItemValue(QStringLiteral("key")));
    if (!key || key->size() != qsizetype(out.key.size()))
        return std::nullopt;
    std::memcpy(out.key.data(), key->constData(), out.key.size());
    out.name = q.queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded);
    const bool s = q.hasQueryItem(QStringLiteral("s"));
    const bool paid = q.queryItemValue(QStringLiteral("paid")) == QLatin1String("1");
    const bool hasId = q.hasQueryItem(QStringLiteral("id"));
    if (s || paid) {
        // a hidden set (hidden-set.md); with id as well: refused (§5.4)
        if (hasId)
            return std::nullopt;
        // subscription.md §8.3: paid=1 with s refused
        if (s && paid)
            return std::nullopt;
        out.hidden = true;
        out.paid = paid;
        return out;
    }
    const auto id = hasId ? fromBase32(q.queryItemValue(QStringLiteral("id"))) : std::nullopt;
    if (!id || id->isEmpty() || id->size() > 32)
        return std::nullopt;
    out.id = *id;
    // chaintube.md §3.1: b3 and sz pin one version
    if (q.hasQueryItem(QStringLiteral("b3"))) {
        const auto b3 = fromBase32(q.queryItemValue(QStringLiteral("b3")));
        bool ok = false;
        out.sz = q.queryItemValue(QStringLiteral("sz")).toULongLong(&ok);
        ffi::Root r;
        if (!b3 || b3->size() != qsizetype(r.bytes.size()) || !ok)
            return std::nullopt;
        std::memcpy(r.bytes.data(), b3->constData(), r.bytes.size());
        out.b3 = r;
    }
    return out;
}

QStringList Ed3kSets::filterOf(const Set& s) const
{
    if (s.exts)
        return *s.exts;
    if (QStringList author = authorExtsOf(s); !author.isEmpty())
        return author;
    return defaultSetFileTypes();
}

QStringList Ed3kSets::authorExtsOf(const Set& s) const
{
    const auto& shown = s.pending ? s.pending : s.applied;
    if (!shown)
        return {};
    const auto m = Ed3kSetManifest::parse(shown->file);
    return m ? m->exts : QStringList{};
}

std::vector<Ed3kSetEntry> Ed3kSets::shownMembers(const Set& s) const
{
    const auto& shown = s.pending ? s.pending : s.applied;
    if (!shown)
        return {};
    if (s.pendingMounts.empty())
        return flatten(s, shown->file);
    Set view = s;
    for (const auto& [path, root] : s.pendingMounts)
        view.mounts[path] = root;
    return flatten(view, shown->file);
}

void Ed3kSets::decideNew(Set& s)
{
    const QStringList filter = filterOf(s);
    const auto members = shownMembers(s);
    std::map<QString, QString> known;
    for (const Ed3kSetEntry& m : members) {
        if (m.isSet)
            continue;   // an inner set not fetched yet: its members come with it
        const QString root = hexOf(m.root.bytes);
        known[m.path] = root;
        if (const auto it = s.known.find(m.path); it != s.known.end() && it->second == root)
            continue;   // decided already
        // §5.3: Browse waits for the user's tick, Download takes the filter's file types
        // was: if (s.policy == Policy::Download && fileTypeMatches(…)); a folder taken whole: every file
        if (s.whole || (s.policy == Policy::Download && fileTypeMatches(m.path.section(QLatin1Char('/'), -1), filter)))
            s.skipped.remove(m.path);
        else
            s.skipped.insert(m.path);
    }
    // no version shown yet (an inner set alone): nothing forgotten
    if (!members.empty())
        s.known = std::move(known);
}

void Ed3kSets::chooseByFilter(Set& s)
{
    const QStringList filter = filterOf(s);
    const QString owner = ownerOf(s.id);
    const QString dir = s.dir.isEmpty() ? setDir(s) : s.dir;
    QSet<QString> skipped;
    for (const Ed3kSetEntry& m : shownMembers(s)) {
        if (m.isSet)
            continue;
        s.known[m.path] = hexOf(m.root.bytes);
        if (fileTypeMatches(m.path.section(QLatin1Char('/'), -1), filter))
            continue;
        // chosen and here or on its way: stays
        const auto d = m_downloads.info(m.root);
        const QString local = ed3kSetLocalPath(dir, m.path);
        const bool held = (d && d->owner == owner) || (!local.isEmpty() && QFileInfo::exists(local));
        if (held && !isSkipped(s.skipped, m.path))
            continue;
        skipped.insert(m.path);
    }
    s.skipped = std::move(skipped);
}

void Ed3kSets::markChanged(int delayMs)
{
    if (m_changePending)
        return;
    m_changePending = true;
    QTimer::singleShot(delayMs, this, [this] {
        m_changePending = false;
        emit changed();
    });
}

void Ed3kSets::load()
{
    const QByteArray raw = readBlob(statePath());
    if (raw.isEmpty())
        return;
    const QJsonObject root = QJsonDocument::fromJson(raw).object();
    m_nextId = std::max<std::uint32_t>(1, std::uint32_t(root.value(QStringLiteral("next")).toInteger(1)));
    const auto versionOf = [this](const QJsonValue& v) -> std::optional<Version> {
        const QJsonObject o = v.toObject();
        const auto r = rootOf(o.value(QStringLiteral("root")).toString());
        if (!r)
            return std::nullopt;
        QByteArray file = loadManifest(*r);
        if (file.isEmpty())
            return std::nullopt;
        return Version{*r, std::uint64_t(o.value(QStringLiteral("seq")).toString().toULongLong()), std::move(file)};
    };
    for (const QJsonValue& v : root.value(QStringLiteral("sets")).toArray()) {
        const QJsonObject o = v.toObject();
        Set s;
        s.id = std::uint32_t(o.value(QStringLiteral("id")).toInteger());
        s.link = o.value(QStringLiteral("link")).toString();
        const auto parsed = parseLink(s.link);
        if (s.id == 0 || !parsed || m_sets.contains(s.id))
            continue;
        s.parsed = *parsed;
        s.policy = o.value(QStringLiteral("policy")).toInt() == int(Policy::Download) ? Policy::Download : Policy::Browse;
        if (const QJsonValue e = o.value(QStringLiteral("exts")); e.isArray()) {
            QStringList list;
            for (const QJsonValue& x : e.toArray())
                list << x.toString();
            s.exts = normalizeFileTypes(list);
        }
        s.dirByUser = o.value(QStringLiteral("dirByUser")).toBool();
        const QJsonObject known = o.value(QStringLiteral("known")).toObject();
        for (auto it = known.begin(); it != known.end(); ++it)
            s.known[it.key()] = it.value().toString();
        s.key = o.value(QStringLiteral("anon")).toBool() ? ffi::KeyKind::Anon : ffi::KeyKind::Node;
        s.whole = o.value(QStringLiteral("whole")).toBool();
        s.fromFile = o.value(QStringLiteral("fromFile")).toBool();
        s.startPaused = o.value(QStringLiteral("startPaused")).toBool();
        s.takenAt = o.value(QStringLiteral("takenAt")).toInteger();
        s.category = o.value(QStringLiteral("category")).toInt();
        s.priority = std::clamp(o.value(QStringLiteral("priority")).toInt(1), 0, 4);
        s.title = o.value(QStringLiteral("title")).toString();
        s.dir = o.value(QStringLiteral("dir")).toString();
        for (const QJsonValue& p : o.value(QStringLiteral("skipped")).toArray())
            s.skipped.insert(p.toString());
        s.applied = versionOf(o.value(QStringLiteral("applied")));
        s.pending = versionOf(o.value(QStringLiteral("pending")));
        for (const QJsonValue& r : o.value(QStringLiteral("inner")).toArray())
            if (const auto innerRoot = rootOf(r.toString()))
                if (QByteArray f = loadManifest(*innerRoot); !f.isEmpty())
                    s.inner[*innerRoot] = std::move(f);
        for (const QJsonValue& r : o.value(QStringLiteral("queued")).toArray())
            if (const auto queuedRoot = rootOf(r.toString()))
                s.queued.push_back(*queuedRoot);
        const QJsonObject mounts = o.value(QStringLiteral("mounts")).toObject();
        for (auto it = mounts.begin(); it != mounts.end(); ++it)
            if (const auto r = rootOf(it.value().toString()))
                s.mounts[it.key()] = *r;
        const QJsonObject pendingMounts = o.value(QStringLiteral("pendingMounts")).toObject();
        for (auto it = pendingMounts.begin(); it != pendingMounts.end(); ++it)
            if (const auto r = rootOf(it.value().toString()); r && s.inner.contains(*r))
                s.pendingMounts[it.key()] = *r;
        m_nextId = std::max(m_nextId, s.id + 1);
        // a sets.json of before: the members shown count as decided
        if (!o.contains(QStringLiteral("known")))
            for (const Ed3kSetEntry& m : shownMembers(s))
                if (!m.isSet)
                    s.known[m.path] = hexOf(m.root.bytes);
        m_sets.emplace(s.id, std::move(s));
    }
}

void Ed3kSets::save() const
{
    QJsonArray sets;
    const auto versionOf = [](const std::optional<Version>& v) {
        return v ? QJsonValue(QJsonObject{{QStringLiteral("root"), hexOf(v->root.bytes)}, {QStringLiteral("seq"), QString::number(v->seq)}})
                 : QJsonValue();
    };
    for (const auto& [id, s] : m_sets) {
        s.wanted.reset();   // whatever changed
        if (s.draft)
            continue;
        QJsonArray inner;
        for (const auto& [root, f] : s.inner)
            inner.append(hexOf(root.bytes));
        QJsonArray queued;
        for (const auto& root : s.queued)
            queued.append(hexOf(root.bytes));
        QJsonObject mounts;
        for (const auto& [path, root] : s.mounts)
            mounts.insert(path, hexOf(root.bytes));
        QJsonObject pendingMounts;
        for (const auto& [path, root] : s.pendingMounts)
            pendingMounts.insert(path, hexOf(root.bytes));
        QStringList skipped(s.skipped.begin(), s.skipped.end());
        skipped.sort();
        QJsonObject known;
        for (const auto& [path, root] : s.known)
            known.insert(path, root);
        sets.append(QJsonObject{
            {QStringLiteral("id"), qint64(s.id)},
            {QStringLiteral("link"), s.link},
            {QStringLiteral("policy"), int(s.policy)},
            {QStringLiteral("title"), s.title},
            {QStringLiteral("whole"), s.whole},
            {QStringLiteral("fromFile"), s.fromFile},
            {QStringLiteral("startPaused"), s.startPaused},
            {QStringLiteral("takenAt"), s.takenAt},
            {QStringLiteral("category"), s.category},
            {QStringLiteral("priority"), s.priority},
            {QStringLiteral("dir"), s.dir},
            {QStringLiteral("skipped"), QJsonArray::fromStringList(skipped)},
            {QStringLiteral("applied"), versionOf(s.applied)},
            {QStringLiteral("pending"), versionOf(s.pending)},
            {QStringLiteral("inner"), inner},
            {QStringLiteral("mounts"), mounts},
            {QStringLiteral("pendingMounts"), pendingMounts},
            {QStringLiteral("queued"), queued},
            {QStringLiteral("anon"), s.key == ffi::KeyKind::Anon},
            {QStringLiteral("exts"), s.exts ? QJsonValue(QJsonArray::fromStringList(*s.exts)) : QJsonValue()},
            {QStringLiteral("dirByUser"), s.dirByUser},
            {QStringLiteral("known"), known},
        });
    }
    const QByteArray out = QJsonDocument(QJsonObject{{QStringLiteral("next"), qint64(m_nextId)}, {QStringLiteral("sets"), sets}})
                               .toJson(QJsonDocument::Compact);
    QDir().mkpath(stateDir(m_configDir));
    // links of hidden sets are credentials: owner-only (writeBlob)
    writeBlobLater(statePath(), spanOf(out));
}

void Ed3kSets::storeManifest(const ffi::Root& root, const QByteArray& file) const
{
    // under the root the core named (a hidden set's: the sealed file's)
    QDir().mkpath(setsDir());
    (void)writeBlob(QDir(setsDir()).filePath(hexOf(root.bytes) + QStringLiteral(".manifest")), spanOf(file));
}

QByteArray Ed3kSets::loadManifest(const ffi::Root& root) const
{
    return readBlob(QDir(setsDir()).filePath(hexOf(root.bytes) + QStringLiteral(".manifest")));
}

QString Ed3kSets::setsDir() const
{
    return QDir(stateDir(m_configDir)).filePath(QStringLiteral("sets"));
}

void Ed3kSets::dropManifest(const Set& s, const ffi::Root& root) const
{
    for (const auto& [id, o] : m_sets)
        if (&o != &s && ((o.applied && o.applied->root == root) || (o.pending && o.pending->root == root) || o.inner.contains(root)))
            return;
    QFile::remove(QDir(setsDir()).filePath(hexOf(root.bytes) + QStringLiteral(".manifest")));
}

Ed3kSets::Set* Ed3kSets::sameAs(const Link& link, const QString& text)
{
    for (auto& [id, s] : m_sets) {
        const auto holds = [&s](const ffi::Root& r) {
            return s.parsed.b3 == r || (s.applied && s.applied->root == r) || (s.pending && s.pending->root == r);
        };
        const bool same = link.hidden     ? s.link == text
                          : link.fileOnly ? !s.parsed.hidden && holds(*link.b3)
                                          : (!s.parsed.hidden && !s.parsed.fileOnly && s.parsed.key == link.key && s.parsed.id == link.id
                                             && s.parsed.b3 == link.b3);
        if (same)
            return &s;
    }
    return nullptr;
}

Ed3kSets::Set& Ed3kSets::addSet(const Link& link, const QString& text)
{
    Set s;
    s.id = m_nextId++;
    s.link = text;
    s.parsed = link;
    s.title = link.name;
    // hops.md §1: under the key of a new use, kept for good
    s.key = m_session.hide().keyForUse();
    auto [it, inserted] = m_sets.emplace(s.id, std::move(s));
    // the link of a hidden set is a credential: never in a log line
    logEd3k(QStringLiteral("ed3k: set %1 followed (%2)")
                .arg(argStr(it->first), link.hidden ? QStringLiteral("hidden") : hexOf(link.fileOnly ? link.b3->bytes : link.key).left(8)));
    return it->second;
}

void Ed3kSets::fetchManifest(Set& s)
{
    if (s.fetching)
        return;
    s.fetching = true;
    m_files->fetch(*s.parsed.b3, s.parsed.sz, [this, id = s.id](std::optional<QByteArray> file) {
        Set* s = find(id);
        if (!s)
            return;
        s->fetching = false;
        if (s->pending || s->applied)
            return;
        if (file && !file->isEmpty()) {
            onManifestFile(*s, *file);
            return;
        }
        s->error = file ? QStringLiteral("this file is no ed3k folder") : QStringLiteral("its list of files was not found yet");
        markChanged();
        if (!file)
            QTimer::singleShot(kManifestRetryMs, this, [this, id] {
                if (Set* again = find(id); again && m_attached && !again->pending && !again->applied)
                    fetchManifest(*again);
            });
    }, Ed3kManifestFiles::kFetchMs);
}

void Ed3kSets::onManifestFile(Set& s, const QByteArray& file)
{
    const auto root = Ed3kManifestFiles::rootOf(file);
    const auto m = root && root == s.parsed.b3 && Ed3kManifestFiles::isValid(file) ? Ed3kSetManifest::parse(file) : std::nullopt;
    if (!m) {
        s.error = QStringLiteral("this file is no ed3k folder");
        markChanged();
        return;
    }
    bool pinned = false;
    if (s.parsed.fileOnly && m->key.size() == 32 && !m->id.isEmpty()) {
        // an author's set: followed pinned to this version (its members' sources, mounts)
        Link l;
        std::memcpy(l.key.data(), m->key.constData(), l.key.size());
        l.id = m->id;
        l.b3 = root;
        l.sz = std::uint64_t(file.size());
        l.name = m->title;
        s.link = pinnedLink(l.key, l.id, *root, l.sz, l.name);
        s.parsed = l;
        s.fromFile = true;
        pinned = true;
    }
    onManifest(s, *root, toBytes(file), m->seq);
    if (pinned && m_attached && !s.topic)
        (void)followOnEngine(s);
    else if (!pinned)
        fetchInner(s);
}

void Ed3kSets::fetchInner(Set& s)
{
    if (!s.parsed.fileOnly || !m_attached)
        return;
    for (const Ed3kSetEntry& m : shownMembers(s)) {
        if (!m.isSet || m.mount || s.inner.contains(m.root))
            continue;
        m_files->fetch(m.root, m.size, [this, id = s.id, root = m.root](std::optional<QByteArray> file) {
            Set* s = find(id);
            if (!s || s->inner.contains(root) || !file || !Ed3kManifestFiles::isValid(*file))
                return;
            onInner(*s, root, toBytes(*file));
        }, Ed3kManifestFiles::kFetchMs);
    }
}

const Ed3kSets::Wanted& Ed3kSets::wantedOf(const Set& s) const
{
    if (s.wanted)
        return *s.wanted;
    Wanted& w = s.wanted.emplace();
    if (!s.applied)
        return w;
    std::map<ffi::Root, QString> first;
    for (const Ed3kSetEntry& m : flatten(s, s.applied->file)) {
        if (m.isSet || isSkipped(s.skipped, m.path))
            continue;
        ++w.files;
        w.sealed = w.sealed || m.isSealed();
        const auto [it, fresh] = first.try_emplace(m.root, m.path);
        if (fresh) {
            w.size += m.size;
        } else if (!m.isSealed() && m.size > 0) {
            QStringList& paths = w.twins[m.root];
            if (paths.isEmpty())
                paths << it->second;
            paths << m.path;
            w.twinSizes[m.root] = m.size;
        }
    }
    return w;
}

bool Ed3kSets::fileHere(const Set& s, const QString& path, const QString& local, std::uint64_t size) const
{
    if (local.isEmpty())
        return false;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - s.hereAt > kHereMs || now < s.hereAt) {
        s.here.clear();
        s.hereAt = now;
    }
    const auto [it, fresh] = s.here.try_emplace(path, false);
    if (fresh) {
        const QFileInfo fi(local);
        it->second = fi.exists() && fi.size() == qint64(size);
    }
    return it->second;
}

void Ed3kSets::copyTwins(const Set& s, const std::optional<ffi::Root>& of)
{
    if (!s.applied)
        return;
    const Wanted& w = wantedOf(s);
    struct Job {
        QStringList files;
        qint64 size = 0;
    };
    std::vector<Job> jobs;
    const QString dir = setDir(s);
    for (const auto& [root, paths] : w.twins) {
        if (of && *of != root)
            continue;
        Job j;
        j.size = qint64(w.twinSizes.at(root));
        for (const QString& p : paths)
            if (const QString local = ed3kSetLocalPath(dir, p); !local.isEmpty())
                j.files << local;
        // where the download put it, when not at one of its places
        if (const auto d = m_downloads.info(root); d && d->state == Ed3kDownloadInfo::State::Complete && !d->path.isEmpty())
            j.files.prepend(d->path);
        jobs.push_back(std::move(j));
    }
    if (jobs.empty())
        return;
    QPointer<Ed3kSets> self(this);
    QThreadPool::globalInstance()->start([self, jobs = std::move(jobs)] {
        for (const Job& j : jobs) {
            const auto whole = [&j](const QString& f) { const QFileInfo fi(f); return fi.exists() && fi.size() == j.size; };
            const auto from = std::ranges::find_if(j.files, whole);
            if (from == j.files.end())
                continue;   // not downloaded yet
            for (const QString& to : j.files) {
                if (QFileInfo::exists(to))
                    continue;   // never overwritten (§5.3)
                QDir().mkpath(QFileInfo(to).absolutePath());
                // own name per task: two may copy the same twin
                const QString tmp = to + QStringLiteral(".%1.tmp").arg(QRandomGenerator::global()->generate(), 8, 16, QLatin1Char('0'));
                if (!QFile::copy(*from, tmp) || !QFile::rename(tmp, to))
                    QFile::remove(tmp);
            }
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self] {
            if (!self)
                return;
            for (auto& [id, set] : self->m_sets)
                set.here.clear();
            self->markChanged();
        }, Qt::QueuedConnection);
    });
}

void Ed3kSets::onPaidKeys(const ffi::Scope& scope)
{
    auto* e = m_session.engine();
    if (!e)
        return;
    for (auto& [id, s] : m_sets) {
        if (!s.parsed.paid || s.applied || s.pending || paidScopeOf(s) != scope)
            continue;
        // §8.3: the record opens with a key covering its epoch: looked up again now
        // was: if (s.topic) (void)e->setUnfollow(*s.topic);
        unfollowOnEngine(s);
        s.topic.reset();
        if (m_attached)
            (void)followOnEngine(s);
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: set %1: keys arrived, followed again").arg(id); });
    }
    // §8.1: the sealed members waiting for these keys
    m_keysAsked.erase(scope);
    for (auto& [id, s] : m_sets)
        if (s.applied && paidScopeOf(s) == scope)
            openSealed(s);
    markChanged();
}

std::optional<ffi::Scope> Ed3kSets::paidScopeOf(const Set& s) const
{
    if (s.parsed.paid) {
        const auto scope = ffi::paidScope(3, s.parsed.key, {});
        return scope ? std::optional(*scope) : std::nullopt;
    }
    // a catalogue (§8.2): its manifest names the offer
    const auto& shown = s.pending ? s.pending : s.applied;
    if (s.parsed.hidden || !shown)
        return std::nullopt;
    const auto m = Ed3kSetManifest::parse(shown->file);
    if (!m || m->offer.isEmpty() || m->key.size() != 32 || m->id.isEmpty())
        return std::nullopt;
    ffi::Key32 key{};
    std::memcpy(key.data(), m->key.constData(), key.size());
    const auto scope = ffi::paidScope(2, key, spanOf(m->id));
    return scope ? std::optional(*scope) : std::nullopt;
}

void Ed3kSets::followPaid(const Set& s)
{
    if (!m_paid)
        return;
    const auto scope = paidScopeOf(s);
    if (!scope)
        return;
    const QString title = s.title.isEmpty() ? s.parsed.name : s.title;
    if (s.parsed.paid) {
        m_paid->follow(s.parsed.key, *scope, Ed3kPaid::Kind::HiddenSet, title);
        return;
    }
    const auto m = Ed3kSetManifest::parse((s.pending ? s.pending : s.applied)->file);
    if (!m)
        return;
    ffi::Key32 key{};
    std::memcpy(key.data(), m->key.constData(), key.size());
    m_paid->follow(key, *scope, Ed3kPaid::Kind::Set, title);
    (void)m_paid->setOffer(*scope, m->offer);
}

void Ed3kSets::openSealed(Set& s)
{
    if (!s.applied)
        return;
    const QString dir = s.dir.isEmpty() ? setDir(s) : s.dir;
    notePlainCopies(s);
    for (const Ed3kSetEntry& m : flatten(s, s.applied->file)) {
        if (m.isSet || !m.isSealed() || isSkipped(s.skipped, m.path))
            continue;
        const QString local = ed3kSetLocalPath(dir, m.path);
        const QString sealed = sealedPathOf(s, m);
        if (local.isEmpty() || sealed.isEmpty() || QFileInfo::exists(local))
            continue;
        // only once the sealed file is whole (its download verified it)
        const QFileInfo fi(sealed);
        const auto d = m_downloads.info(m.root);
        if (!fi.exists() || fi.size() != qint64(m.size) || (d && d->state != Ed3kDownloadInfo::State::Complete))
            continue;
        (void)openMember(s, m, sealed, local);
    }
}

bool Ed3kSets::openMember(Set& s, const Ed3kSetEntry& m, const QString& sealedPath, const QString& local)
{
    auto* e = m_session.engine();
    if (!e)
        return false;
    std::optional<ffi::Key32> kData;
    if (m.epoch) {
        // subscription.md §8.1: k_data of the member's epoch from the key held
        const auto scope = paidScopeOf(s);
        if (!scope)
            return false;
        // the key the pass was bought for; else the set's
        bool anon = s.key == ffi::KeyKind::Anon;
        if (m_paid)
            if (const auto i = m_paid->info(Ed3kPaid::hexOf(*scope)))
                anon = i->anon;
        auto got = e->paidMemberKey(m_session.now(), *scope, *m.epoch, anon);
        if (!got) {
            logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: set %1: no member key (error %2)").arg(argStr(s.id), argStr(int(got.error()))); });
            return false;
        }
        if (!*got) {
            // no key covering the epoch yet: asked for, opened on PAID_KEYS (onPaidKeys)
            if (m_keysAsked.insert(*scope).second) {
                // was: (void)e->paidWantKeys(m_session.now(), *scope);
                (void)(anon ? e->paidAnonWantKeys(m_session.now(), *scope) : e->paidWantKeys(m_session.now(), *scope));
                m_session.pump();
                logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: set %1: a sealed member waits for the key of epoch %2").arg(argStr(s.id), argStr(*m.epoch)); });
            }
            return false;
        }
        kData = **got;
        wipe(std::span<std::uint8_t>{**got});
    } else if (s.parsed.hidden && !s.parsed.paid) {
        // hidden-set.md §4.2: k_data of the link (a credential: never logged)
        const QByteArray utf8 = s.link.toUtf8();
        auto keys = ffi::hiddenLinkParse(std::string_view(utf8.constData(), std::size_t(utf8.size())));
        if (!keys)
            return false;
        kData = keys->kData;
        wipe(std::span<std::uint8_t>{keys->kData});
    } else {
        return false;   // `sealed` outside a hidden set: nothing opens it
    }
    const Secret key(*kData);
    wipe(std::span<std::uint8_t>{*kData});
    // #12 MUST: never shared, known before the first byte is written
    if (!m_opener->busy(local) && !QFileInfo::exists(local))
        m_plain->add(local);
    return m_opener->open(sealedPath, local, key.expose());
}

void Ed3kSets::notePlainCopies(const Set& s)
{
    if (!s.applied)
        return;
    const QString dir = s.dir.isEmpty() ? setDir(s) : s.dir;
    for (const Ed3kSetEntry& m : flatten(s, s.applied->file)) {
        if (m.isSet || !m.isSealed() || m.size < 12)
            continue;
        // an opened one: the plain file (12 bytes less) next to its sealed file
        const QString local = ed3kSetLocalPath(dir, m.path);
        const QFileInfo plain(local);
        const QFileInfo sealed(sealedPathOf(s, m));
        if (!local.isEmpty() && plain.exists() && sealed.exists() && plain.size() == qint64(m.size - 12))
            m_plain->add(local);
    }
}

QString Ed3kSets::sealedPathOf(const Set& s, const Ed3kSetEntry& m) const
{
    // the wire name (hidden-set.md §4.3): what others see of it, nothing of the member's name
    const auto name = ffi::sealedName(m.root);
    if (!name)
        return {};
    const QString dir = s.dir.isEmpty() ? setDir(s) : s.dir;
    return QDir(QDir(dir).filePath(QStringLiteral(".sealed"))).filePath(QString::fromStdString(*name));
}

} // namespace eMule::ed3k
