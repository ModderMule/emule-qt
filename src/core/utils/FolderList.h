#pragma once

/// @file FolderList.h
/// @brief Folder listing for the folder pickers and share trees. A GUI on another
/// host asks the core for these (IPC ListFolders), a local GUI calls them itself.
/// Blocking disk reads: a NAS folder can take a while.

#include <functional>
#include <optional>

#include <QList>
#include <QString>
#include <QStringList>

namespace eMule {

struct FolderEntry {
    QString label;              ///< shown name ("Data (E:)", a folder's name)
    QString path;               ///< absolute, '/' separators
    bool hasSubfolders = false; ///< draws the expand arrow
    QString server;             ///< roots only: NAS/server of a network share; trees group under it (Finder)
};

/// A network mount's server and share name
struct NetworkShare {
    QString server;   ///< host as mounted, no user ("nas")
    QString share;    ///< its name there ("Multimedia")
};

/// Server and share of a network mount from its source (statfs f_mntfromname, the first
/// field of /proc/self/mounts): "//user@nas/Share" (smbfs, afpfs, cifs), "nas:/export"
/// (nfs), "https://nas/dav" (webdav, davfs), "user@nas:/dir" (sshfs). Empty server for a
/// local or unknown @p type.
[[nodiscard]] NetworkShare networkShare(const QByteArray& type, const QString& source);

/// What a path is on disk (IPC CheckFolders sends the number). Offline: its drive is gone,
/// only told by folderStatus() and the core
enum class PathState : int { Missing = 0, Folder = 1, File = 2, Offline = 3 };

/// One stat of @p path; blocks on a sleeping disk
[[nodiscard]] PathState pathState(const QString& path);

/// A save folder as Options > Directories shows it
struct FolderStatus {
    PathState state = PathState::Missing;
    bool readable = false;
    bool writable = false;
    std::optional<qint64> free;   ///< bytes; empty: not known
};
/// Blocks on a sleeping disk
[[nodiscard]] FolderStatus folderStatus(const QString& path);

/// The machine's tops: "/" and browsable mounts on macOS/Linux, drives on Windows. Network
/// shares last, by server, named by share and tagged with FolderEntry::server.
[[nodiscard]] QList<FolderEntry> folderRoots();

/// Linux: user-facing mounts of @p procMounts (/proc/self/mounts) like a file
/// manager shows them: removable media, network/FUSE shares, container volumes.
/// System and virtual mounts left out (mounts below @p home kept); "/" not included.
/// @p isFolder drops file binds; asked only for local filesystems (no hang on a dead
/// NFS). Sorted by label. Platform-free so tests run anywhere.
/// Network shares (FolderEntry::server set) after the rest, by server then share.
[[nodiscard]] QList<FolderEntry> linuxMountRoots(const QByteArray& procMounts, const QString& home,
                                                 const std::function<bool(const QString&)>& isFolder = {});

/// Visible, readable folders right below @p path, by name. On a network share each
/// gets the arrow unread (Finder); expanding an empty one drops it
[[nodiscard]] QList<FolderEntry> subfolders(const QString& path);

/// Paths of the visible, readable folders right below @p path, by name; none is opened
[[nodiscard]] QStringList visibleSubfolders(const QString& path);

/// Names of the files right in @p path the share scan would look at, unsorted. Not hidden
/// ones (Windows: hidden too). One directory read, no stat per file
[[nodiscard]] QStringList visibleFiles(const QString& path);

/// True for a directory on a network filesystem
[[nodiscard]] bool isOnNetworkShare(const QString& dir);

/// Any visible, readable folder below @p path
[[nodiscard]] bool hasSubfolders(const QString& path);

/// Most folders one folderTree() call hands out
inline constexpr int kFolderTreeCap = 50000;

/// @p root and every visible folder below it, symlinks followed once; at most @p cap
[[nodiscard]] QStringList folderTree(const QString& root, int cap = kFolderTreeCap);

/// "//server/share" of a UNC path (either separator), "" for any other path. No
/// drive is listed for these: the trees add them as roots (MFC m_aUNCshares).
[[nodiscard]] QString uncShareRoot(const QString& path);

/// Distinct UNC share roots of @p dirs, sorted, case folded on compare
[[nodiscard]] QStringList uncShareRoots(const QStringList& dirs);

/// "\\server\share": a UNC root as Windows writes it
[[nodiscard]] QString uncLabel(const QString& root);

/// A drive root ("C:/"): the core runs on Windows
[[nodiscard]] bool isDriveRoot(const QString& path);

} // namespace eMule
