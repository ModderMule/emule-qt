#pragma once

/// @file BtShareGuard.h
/// @brief Keeps files BitTorrent is still writing out of the eD2K / ed3k share (#124).
///
/// libtorrent writes into the download dir under the final names, so the share scan
/// would hash half-done files. Blocked: an unfinished torrent's whole content; once
/// done, only its files left incomplete (skipped ones). An unfinished torrent's complete
/// files are let through one by one (fileDone). Fed by the session's signals.
/// btShareMode (#177): Off keeps every torrent's content out, finished or not; Public
/// keeps private tracker (ALT) and I2P torrents out, unless an allowed torrent has the
/// same file. Fed from the resume data while BitTorrent is off.

#ifdef EMULE_HAVE_BITTORRENT

#include "BtTypes.h"

#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>

#include <cstddef>
#include <functional>
#include <optional>
#include <vector>

namespace eMule {

/// btShareMode pref: which finished torrents are shared on eD2K/Kad (and ed3k)
enum class BtShareMode : int {
    Off = 0,      ///< none
    Public = 1,   ///< not private (ALT), not I2P
    All = 2,      ///< default
};

class BtShareGuard {
public:
    /// The torrent's files, asked only when it turns done; nullopt: not known yet, the
    /// torrent comes again (BtSession::currentFiles)
    using FilesFn = std::function<std::optional<QList<bt::BtFileRow>>()>;

    struct Change {
        QStringList released;    ///< paths to rescan with their folders below (SharedFileList::rescanTrees)
        bool blockedMore = false;  ///< drop shared files that are blocked now
        /// its complete files, once, when a torrent seen downloading turns done (#131):
        /// shared one by one outside a shared folder
        QStringList finished;
        /// complete files of an unfinished torrent, first seen in its file list: share
        /// them where a shared folder covers them (SharedFileList::addFileInSharedLocation)
        QStringList completed;
    };

    /// Every file of torrent @p id, absolute: tells torrents in one folder apart. Before update()
    /// when they changed. Not called: the torrent counts for its whole folder.
    void setFiles(const QString& id, const QStringList& paths);
    /// The torrent as it is now; nullopt = removed (its blocks stay for the session).
    Change update(const QString& id, const std::optional<bt::BtTorrentRow>& row, const FilesFn& files);
    /// File @p path of unfinished torrent @p id is complete and on disk (BtSession::fileCompleted).
    /// True: newly let through, share it unless blocks() still says no (btShareMode).
    bool fileDone(const QString& id, const QString& path);
    [[nodiscard]] bool blocks(const QString& filePath) const;
    /// Finished torrents the mode leaves out are blocked too (btShareMode). False when unchanged.
    bool setShareMode(BtShareMode mode);
    [[nodiscard]] BtShareMode shareMode() const { return m_mode; }

private:
    struct Entry {
        bool done = false;
        bool downloading = false;   ///< settled and not done: done next = just finished
        QStringList paths;   ///< as on disk
        QStringList keys;    ///< SharedFileList::pathKey of each
        /// unfinished: pathKeys of its complete files, let through below the root block
        QSet<QString> complete;
        bool filesKnown = false;   ///< unfinished: complete is from a file list
    };
    QHash<QString, Entry> m_entries;
    struct Root {
        QString key;              ///< pathKey of the torrent's file or folder
        bool restricted = false;  ///< private tracker (ALT) or I2P: out unless All
        bool operator==(const Root&) const = default;
    };
    [[nodiscard]] bool rootBlocked(const Root& r) const;
    /// a blocked root is @p key, above or below it
    [[nodiscard]] bool overlapsBlocked(const QString& key) const;
    /// nullopt: its files are not known
    [[nodiscard]] std::optional<bool> hasFile(const QString& id, const QString& key) const;
    /// not a file of @p id but of another torrent
    [[nodiscard]] bool isAnothers(const QString& id, const QString& key) const;
    [[nodiscard]] static bool isUnder(const QString& key, const QString& root);
    /// each torrent's root, kept after removal for the session
    QHash<QString, Root> m_roots;
    QHash<QString, std::vector<std::size_t>> m_files;   ///< sorted hashes of the pathKeys, kept as m_roots
    BtShareMode m_mode = BtShareMode::All;
};

} // namespace eMule

#endif // EMULE_HAVE_BITTORRENT
