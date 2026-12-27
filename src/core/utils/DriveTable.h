#pragma once

/// @file DriveTable.h
/// @brief Which physical drive a path is on, for "one thread per drive".
///
/// From the mount table (Windows: drive letters), the drive itself is not asked. One drive:
/// - partitions of one disk, APFS volumes, LUKS/LVM on one disk, btrfs (also Windows letters)
/// - the datasets of one ZFS pool
/// - shares of one NAS that report the same total size: they sit on one disk array.
///   Two arrays in one NAS differ in size and stay two drives.

#include <cstdint>
#include <functional>

#include <QByteArray>
#include <QList>
#include <QString>

namespace eMule {

struct DriveMount {
    QString path;          ///< mount point; Windows: "C:" or "\\server\share"
    QString source;        ///< "/dev/sda1", "//user@nas/Movies", "nas:/export/movies", "tank/media"
    QByteArray fsType;     ///< lower case
    QByteArray device;     ///< Linux "major:minor"
    QString drive;         ///< equal for mounts on one drive
};

/// The drive @p path is on. Empty when unknown. Any thread; the first call may wait
/// kShareSizeWaitMs for the sizes of network shares.
[[nodiscard]] QString driveOfPath(const QString& path);

/// The server of a network share, lower case; empty for anything else and for local
/// tunnels (rclone's "localhost:/", "\\server\..."), where one host says nothing.
[[nodiscard]] QString shareHostOf(const DriveMount& mount);

/// Gives the shares of one server with the same total size one drive. @p totalBytes: 0 = unknown.
void groupShares(QList<DriveMount>& mounts, const std::function<std::uint64_t(const DriveMount&)>& totalBytes);

/// Deepest mount point first; of two at one path the later one (it covers the other:
/// autofs below the real share).
void sortMounts(QList<DriveMount>& mounts);

/// The mount holding @p path in a sorted list, by name alone.
[[nodiscard]] const DriveMount* mountHolding(const QList<DriveMount>& mounts, const QString& path);

/// /proc/self/mountinfo, `drive` left empty.
[[nodiscard]] QList<DriveMount> parseMountInfo(const QByteArray& text);

/// Linux: the drive of one row of mountinfo. @p diskOf names the whole disk of a
/// "major:minor" or "/dev/..." and returns empty when it knows none.
[[nodiscard]] QString linuxDriveOf(const DriveMount& mount, const std::function<QString(const QByteArray&)>& diskOf);

} // namespace eMule
