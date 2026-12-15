#pragma once

/// @file FolderMounts.h
/// @brief Volumes mounted into a folder, and file system types behind a network.
///
/// Windows names a volume by drive letter, so a cloud drive mounted at C:\Cloud
/// (rclone/WinFsp folder mount) counts as C: and shares its hashing worker, upload
/// read lane and disk load budget: slow cloud reads hold up local files. Folder
/// mounts found here, or listed by the user (files.ownVolumeFolders), are their own
/// drive for UploadDiskIOThread::driveOf, DiskLoadLimiter::volumeKey and
/// cachedVolumeRoot. POSIX finds its mounts in the mount table already; the
/// user's list applies there too.

#include <optional>

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

namespace eMule {

struct FolderMount {
    QString root;          ///< clean, '/' separators
    QByteArray fsType;     ///< as the OS names it, lower case; empty: user listed
    bool remote = false;   ///< polled, not watched (isOnNetworkShare)
};

/// A file system type behind a network or cloud: changes made there send no local
/// event, a stat may hang. Linux mount types ("nfs", "fuse.rclone"), macOS f_fstypename
/// ("smbfs", "macfuse"), Windows volume names ("rclone"). Case-insensitive, platform-free.
[[nodiscard]] bool remoteFileSystemType(const QByteArray& type);

/// Folders that count as their own drive whatever the OS says (files.ownVolumeFolders).
/// They are polled like network shares. Replaces the last list.
void setManualFolderMounts(const QStringList& folders);

/// Windows: finds folder mounts on the way to each of @p dirs (a reparse point whose
/// volume is not its drive's) and remembers them. Reads the disk: worker threads only.
/// No-op elsewhere.
void detectFolderMounts(const QStringList& dirs);

/// The folder mount holding @p path, innermost first; no disk read. Any thread.
[[nodiscard]] std::optional<FolderMount> folderMountOf(const QString& path);

/// The same over @p mounts; platform-free for tests. @p caseSensitive as the OS compares.
[[nodiscard]] std::optional<FolderMount> folderMountIn(const QList<FolderMount>& mounts,
                                                       const QString& path, bool caseSensitive);

/// Test seam: forgets detected and listed mounts.
void clearFolderMounts();

/// Test seam: adds one as if detected.
void addDetectedFolderMount(const FolderMount& mount);

} // namespace eMule
