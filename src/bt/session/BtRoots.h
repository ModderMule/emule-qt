#pragma once

/// @file BtRoots.h
/// @brief Which folder (single file: which file) each torrent uses under its save folder. Two
/// torrents of the same name would share it: a new one gets "Name (2)" instead, by
/// libtorrent's own file renames (kept in the resume data).
///
/// Decided when libtorrent creates the storage, a magnet's too: before any file is looked at.
/// Only against listed torrents: a torrent added again finds its files on disk.

#include <libtorrent/file_storage.hpp>
#include <libtorrent/fwd.hpp>
#include <libtorrent/info_hash.hpp>

#include <QString>
#include <QStringList>

#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace eMule::bt {

/// @p path (relative to the save folder) with its first part replaced; empty @p root: as is.
[[nodiscard]] QString withRoot(const QString& path, const QString& root);

/// Path of file @p f relative to the save folder, its torrent's root being @p root.
[[nodiscard]] QString rootedPath(const libtorrent::file_storage& fs, libtorrent::file_index_t f, const QString& root);

/// The root @p renames (add_torrent_params) give a torrent; empty: its own name.
[[nodiscard]] QString renamedRoot(const libtorrent::file_storage& fs, const std::map<libtorrent::file_index_t, std::string>& renames);

/// The first of @p mine that cannot be next to @p others in one save folder: the same file, or a
/// file where the other has a folder. Empty: none. Paths relative to the save folder.
[[nodiscard]] QString clashingPath(const QStringList& mine, const QStringList& others);

/// Thread-safe. Hashes: any of a hybrid's finds it.
class BtRoots {
public:
    /// a new torrent: place() may give it another root
    void allow(const libtorrent::info_hash_t& hashes);
    /// a torrent of the last run: takes its root before libtorrent has it. Returns renamedRoot()
    QString claim(const libtorrent::add_torrent_params& atp);
    /// Network thread, storage about to be created: takes the root, @p renames changed on a clash.
    void place(const libtorrent::torrent_info& ti, const QString& savePath, libtorrent::renamed_files& renames);
    void release(const libtorrent::info_hash_t& hashes);
    void clear();

    /// The root when not the torrent's own name, else empty.
    [[nodiscard]] QString rootOf(const libtorrent::info_hash_t& hashes) const;
    /// metadata_received_alert comes a moment before place(): waits for it, briefly at most
    void waitPlaced(const libtorrent::info_hash_t& hashes) const;

    /// Other torrents using folder @p root next to this one's; empty: it is free. nullopt: not to be
    /// shared, a single file is no folder.
    [[nodiscard]] std::optional<std::vector<libtorrent::info_hash_t>> sharing(const libtorrent::info_hash_t& hashes, const QString& root) const;
    /// Takes @p root in the torrent's folder, its files are renamed to it next. endRename() ends it.
    /// @p share: also another torrent's (the caller compared their files).
    /// false: another torrent's, or this one has no root (every file used elsewhere).
    [[nodiscard]] bool startRename(const libtorrent::info_hash_t& hashes, const QString& root, bool share = false);
    /// @p renamed: the files are at the new root now; else the old one stays.
    void endRename(const libtorrent::info_hash_t& hashes, bool renamed);

    /// A move to @p dir starts: takes the place there. On a clash returns the new root to rename
    /// to first, free at both ends (@p onDisk: is that root there already), else empty. That root
    /// is held as by startRename(): endRename() too.
    QString startMove(const libtorrent::info_hash_t& hashes, const QString& dir, const std::function<bool(const QString& root)>& onDisk);
    void endMove(const libtorrent::info_hash_t& hashes, bool moved);

private:
    struct Entry {
        QString dir;
        QString movingTo;   ///< empty: no move
        QString root;
        QString own;         ///< root in the .torrent
        QString renamingTo;  ///< empty: no rename
        bool renamed = false;
        bool folder = false;
        libtorrent::info_hash_t hashes;
    };
    using EntryPtr = std::shared_ptr<Entry>;

    [[nodiscard]] EntryPtr find(const libtorrent::info_hash_t& hashes) const;
    void put(const libtorrent::info_hash_t& hashes, EntryPtr entry);
    /// torrents at @p dir / @p root, now or once their move or rename ends
    [[nodiscard]] std::vector<const Entry*> holders(const QString& dir, const QString& root, const Entry* self) const;
    [[nodiscard]] bool taken(const QString& dir, const QString& root, const Entry* self) const;

    mutable std::mutex m_mutex;
    mutable std::condition_variable m_placed;
    std::map<libtorrent::sha1_hash, EntryPtr> m_entries;   ///< v1 and truncated v2 hash, same entry
    std::set<libtorrent::sha1_hash> m_allowed;
};

} // namespace eMule::bt
