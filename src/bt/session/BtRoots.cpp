#include "session/BtRoots.h"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/torrent_info.hpp>

#include <QDir>
#include <QSet>

#include <algorithm>
#include <chrono>
#include <optional>
#include <vector>

namespace lt = libtorrent;

namespace eMule::bt {

namespace {

constexpr auto kPlaceWait = std::chrono::milliseconds(250);

std::vector<lt::sha1_hash> keysOf(const lt::info_hash_t& hashes)
{
    std::vector<lt::sha1_hash> out;
    if (hashes.has_v1())
        out.push_back(hashes.v1);
    if (hashes.has_v2())
        out.emplace_back(hashes.v2.data());   // truncated, as libtorrent does
    return out;
}

QString cleanDir(const QString& dir)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(dir));
}

/// one key per place on disk
QString pathKey(const QString& path)
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    return path.normalized(QString::NormalizationForm_C).toCaseFolded();
#else
    return path;
#endif
}

QString placeKey(const QString& dir, const QString& root)
{
    return pathKey(QDir::cleanPath(dir + u'/' + root));
}

qsizetype rootLength(const QString& path)
{
#ifdef Q_OS_WIN
    const auto sep = std::ranges::find_if(path, [](QChar c) { return c == u'\\' || c == u'/'; });
    return sep - path.begin();
#else
    const qsizetype sep = path.indexOf(u'/');
    return sep < 0 ? path.size() : sep;
#endif
}

struct Root {
    QString name;
    QString own;   ///< in the .torrent
    bool folder = false;
    bool renamed = false;
};

/// The root of the files under the save folder; none: every file is used elsewhere.
template <class PathOf>   // (file) → its path now, or nullopt when absolute
std::optional<Root> currentRoot(const lt::file_storage& fs, PathOf&& pathOf)
{
    for (const lt::file_index_t f : fs.file_range()) {
        if (fs.pad_file_at(f))
            continue;
        const std::optional<QString> path = pathOf(f);
        if (!path)
            continue;
        const QString own = QString::fromStdString(fs.file_path(f));
        Root r;
        r.name = path->left(rootLength(*path));
        r.folder = rootLength(*path) < path->size();
        r.own = own.left(rootLength(own));
        r.renamed = r.name != r.own;
        return r;
    }
    return std::nullopt;
}

std::optional<Root> rootOfRenames(const lt::file_storage& fs, const std::map<lt::file_index_t, std::string>& renames)
{
    return currentRoot(fs, [&](lt::file_index_t f) -> std::optional<QString> {
        const auto it = renames.find(f);
        const QString path = QString::fromStdString(it != renames.end() ? it->second : fs.file_path(f));
        if (QDir::isAbsolutePath(path))
            return std::nullopt;
        return path;
    });
}

/// "Movies" → "Movies (2)", a single file "film.mkv" → "film (2).mkv"
QString numbered(const QString& root, bool folder, int n)
{
    const QString mark = QStringLiteral(" (%1)").arg(n);
    const qsizetype dot = folder ? -1 : root.lastIndexOf(u'.');
    const QString ext = dot > 0 ? root.mid(dot) : QString();
    QString base = dot > 0 ? root.left(dot) : root;
    // a name on disk has 255 bytes at most
    while (base.size() > 1 && (base + mark + ext).toUtf8().size() > 250)
        base.chop(base.size() > 2 && base.back().isLowSurrogate() ? 2 : 1);
    return base + mark + ext;
}

} // namespace

QString withRoot(const QString& path, const QString& root)
{
    return root.isEmpty() ? path : root + path.mid(rootLength(path));
}

QString rootedPath(const lt::file_storage& fs, lt::file_index_t f, const QString& root)
{
    return withRoot(QString::fromStdString(fs.file_path(f)), root);
}

QString renamedRoot(const lt::file_storage& fs, const std::map<lt::file_index_t, std::string>& renames)
{
    const auto r = rootOfRenames(fs, renames);
    return r && r->renamed ? r->name : QString();
}

QString clashingPath(const QStringList& mine, const QStringList& others)
{
    const auto keyOf = [](const QString& path) { return pathKey(cleanDir(path)); };
    QSet<QString> files;
    QSet<QString> folders;
    for (const QString& path : others) {
        const QString key = keyOf(path);
        files.insert(key);
        for (qsizetype sep = key.lastIndexOf(u'/'); sep > 0; sep = key.lastIndexOf(u'/', sep - 1)) {
            const QString folder = key.left(sep);
            if (folders.contains(folder))
                break;
            folders.insert(folder);
        }
    }
    for (const QString& path : mine) {
        const QString key = keyOf(path);
        if (files.contains(key) || folders.contains(key))
            return path;
        for (qsizetype sep = key.lastIndexOf(u'/'); sep > 0; sep = key.lastIndexOf(u'/', sep - 1))
            if (files.contains(key.left(sep)))
                return path;
    }
    return {};
}

void BtRoots::allow(const lt::info_hash_t& hashes)
{
    const std::scoped_lock lock(m_mutex);
    for (const lt::sha1_hash& k : keysOf(hashes))
        m_allowed.insert(k);
}

QString BtRoots::claim(const lt::add_torrent_params& atp)
{
    if (!atp.ti || !atp.ti->is_valid())
        return {};
    const auto r = rootOfRenames(atp.ti->layout(), atp.renamed_files);
    if (!r)
        return {};
    const std::scoped_lock lock(m_mutex);
    put(atp.ti->info_hashes(),
        std::make_shared<Entry>(Entry{cleanDir(QString::fromStdString(atp.save_path)), {}, r->name, r->own, {}, r->renamed, r->folder, {}}));
    return r->renamed ? r->name : QString();
}

void BtRoots::place(const lt::torrent_info& ti, const QString& savePath, lt::renamed_files& renames)
{
    const lt::file_storage& fs = ti.layout();
    const auto pathOf = [&](lt::file_index_t f) -> std::optional<QString> {
        if (renames.file_absolute_path(fs, f))
            return std::nullopt;
        return QString::fromStdString(renames.file_path(fs, f));
    };
    auto r = currentRoot(fs, pathOf);
    {
        const std::scoped_lock lock(m_mutex);
        bool allowed = false;
        for (const lt::sha1_hash& k : keysOf(ti.info_hashes()))
            allowed |= m_allowed.erase(k) > 0;
        auto entry = std::make_shared<Entry>();
        entry->dir = cleanDir(savePath);
        if (r) {
            if (allowed && taken(entry->dir, r->name, find(ti.info_hashes()).get())) {
                int n = 2;
                while (taken(entry->dir, numbered(r->name, r->folder, n), nullptr))
                    ++n;
                const QString root = numbered(r->name, r->folder, n);
                for (const lt::file_index_t f : fs.file_range())
                    if (const auto path = pathOf(f))
                        renames.rename_file(fs, f, withRoot(*path, root).toStdString());
                r->name = root;
                r->renamed = true;
            }
            entry->root = r->name;
            entry->own = r->own;
            entry->renamed = r->renamed;
            entry->folder = r->folder;
        }
        put(ti.info_hashes(), std::move(entry));
    }
    m_placed.notify_all();
}

void BtRoots::release(const lt::info_hash_t& hashes)
{
    const std::scoped_lock lock(m_mutex);
    const EntryPtr entry = find(hashes);
    if (entry)
        std::erase_if(m_entries, [&](const auto& e) { return e.second == entry; });
    for (const lt::sha1_hash& k : keysOf(hashes))
        m_allowed.erase(k);
}

void BtRoots::clear()
{
    const std::scoped_lock lock(m_mutex);
    m_entries.clear();
    m_allowed.clear();
}

QString BtRoots::rootOf(const lt::info_hash_t& hashes) const
{
    const std::scoped_lock lock(m_mutex);
    const EntryPtr entry = find(hashes);
    return entry && entry->renamed ? entry->root : QString();
}

void BtRoots::waitPlaced(const lt::info_hash_t& hashes) const
{
    std::unique_lock lock(m_mutex);
    m_placed.wait_for(lock, kPlaceWait, [&] { return find(hashes) != nullptr; });
}

std::optional<std::vector<lt::info_hash_t>> BtRoots::sharing(const lt::info_hash_t& hashes, const QString& root) const
{
    const std::scoped_lock lock(m_mutex);
    std::vector<lt::info_hash_t> out;
    const EntryPtr entry = find(hashes);
    if (!entry)
        return out;
    for (const Entry* other : holders(entry->dir, root, entry.get())) {
        if (!entry->folder || !other->folder)
            return std::nullopt;
        out.push_back(other->hashes);
    }
    return out;
}

bool BtRoots::startRename(const lt::info_hash_t& hashes, const QString& root, bool share)
{
    const std::scoped_lock lock(m_mutex);
    const EntryPtr entry = find(hashes);
    if (!entry || entry->root.isEmpty() || !entry->renamingTo.isEmpty() || (!share && taken(entry->dir, root, entry.get())))
        return false;
    entry->renamingTo = root;
    return true;
}

void BtRoots::endRename(const lt::info_hash_t& hashes, bool renamed)
{
    const std::scoped_lock lock(m_mutex);
    const EntryPtr entry = find(hashes);
    if (!entry || entry->renamingTo.isEmpty())
        return;
    if (renamed) {
        entry->root = entry->renamingTo;
        entry->renamed = entry->root != entry->own;
    }
    entry->renamingTo.clear();
}

QString BtRoots::startMove(const lt::info_hash_t& hashes, const QString& dir, const std::function<bool(const QString& root)>& onDisk)
{
    const std::scoped_lock lock(m_mutex);
    const EntryPtr entry = find(hashes);
    if (!entry || entry->root.isEmpty())
        return {};
    entry->movingTo = cleanDir(dir);
    if (!taken(entry->movingTo, entry->root, entry.get()))
        return {};
    QString root;
    for (int n = 2;; ++n) {
        root = numbered(entry->root, entry->folder, n);
        if (!taken(entry->movingTo, root, entry.get()) && !taken(entry->dir, root, entry.get()) && !onDisk(root))
            break;
    }
    entry->renamingTo = root;
    return root;
}

void BtRoots::endMove(const lt::info_hash_t& hashes, bool moved)
{
    const std::scoped_lock lock(m_mutex);
    const EntryPtr entry = find(hashes);
    if (!entry || entry->movingTo.isEmpty())
        return;
    if (moved)
        entry->dir = entry->movingTo;
    entry->movingTo.clear();
}

BtRoots::EntryPtr BtRoots::find(const lt::info_hash_t& hashes) const
{
    for (const lt::sha1_hash& k : keysOf(hashes))
        if (const auto it = m_entries.find(k); it != m_entries.end())
            return it->second;
    return nullptr;
}

void BtRoots::put(const lt::info_hash_t& hashes, EntryPtr entry)
{
    entry->hashes = hashes;
    for (const lt::sha1_hash& k : keysOf(hashes))
        m_entries.insert_or_assign(k, entry);
}

std::vector<const BtRoots::Entry*> BtRoots::holders(const QString& dir, const QString& root, const Entry* self) const
{
    const QString key = placeKey(dir, root);
    std::vector<const Entry*> out;
    for (const auto& e : m_entries) {
        const Entry& other = *e.second;
        const auto holds = [&](const QString& name) {
            return !name.isEmpty()
                && (placeKey(other.dir, name) == key || (!other.movingTo.isEmpty() && placeKey(other.movingTo, name) == key));
        };
        // a hybrid has two keys
        if (&other != self && (holds(other.root) || holds(other.renamingTo)) && std::ranges::find(out, &other) == out.end())
            out.push_back(&other);
    }
    return out;
}

bool BtRoots::taken(const QString& dir, const QString& root, const Entry* self) const
{
    return !holders(dir, root, self).empty();
}

} // namespace eMule::bt
