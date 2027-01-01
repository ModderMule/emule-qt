#pragma once

/// @file PathUtils.h
/// @brief Portable path utilities replacing Windows GetModuleFileName / SHGetFolderPath.
///
/// Replaces MFC path helpers used across ~17 files:
///   GetModuleFileName  → executablePath()
///   SHGetFolderPath    → appDirectory(AppDir)
///   slosh() / unslosh()→ ensureTrailingSeparator / removeTrailingSeparator

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <optional>

class QFile;
class QFileDevice;

namespace eMule {

/// Application directory roles (resolved via QStandardPaths).
enum class AppDir {
    Config,     ///< User configuration (QStandardPaths::AppConfigLocation)
    Temp,       ///< Temporary files (QStandardPaths::TempLocation + /eMule)
    Incoming,   ///< Default incoming folder (AppConfig + /Incoming)
    Log,        ///< Log files (AppConfig + /Logs)
    Data,       ///< Application data (QStandardPaths::AppDataLocation)
    Cache,      ///< Cache files (QStandardPaths::CacheLocation)
};

/// Resolve an application directory path.  Creates the directory if it
/// does not exist.  Returns an empty string on failure.
[[nodiscard]] QString appDirectory(AppDir dir);

/// Full path to the running executable.
[[nodiscard]] QString executablePath();

/// Directory containing the running executable.
[[nodiscard]] QString executableDir();

/// Ensure the path ends with a directory separator (replaces MFC slosh()).
[[nodiscard]] QString ensureTrailingSeparator(const QString& path);

/// Remove any trailing directory separator (replaces MFC unslosh()).
[[nodiscard]] QString removeTrailingSeparator(const QString& path);

/// Return the canonical (absolute, no symlinks, no "." or "..") path.
/// Returns an empty string if the path does not exist.
[[nodiscard]] QString canonicalPath(const QString& path);

/// Compare two paths for equality (case-sensitivity depends on platform).
[[nodiscard]] bool pathsEqual(const QString& a, const QString& b);

/// Like pathsEqual() without touching the disk (folders that may not exist yet):
/// cleaned, separators normalised, case-insensitive on Windows and macOS.
[[nodiscard]] bool samePath(const QString& a, const QString& b);

/// @p path relative to @p base when it lies strictly inside it, else empty.
/// Same rules as samePath() (no disk access); a drive root like "D:/" works.
[[nodiscard]] QString pathUnder(const QString& base, const QString& path);

/// @p a and @p b are one existing file or folder, however spelled (links, case). Asks the disk.
[[nodiscard]] bool sameOnDisk(const QString& a, const QString& b);

/// @p path is the folder @p root or inside it, links resolved. False when either is missing.
/// Asks the disk.
[[nodiscard]] bool atOrBelowOnDisk(const QString& root, const QString& path);

/// The folders below the config folder that hold keys, tokens and passwords.
[[nodiscard]] const QStringList& appSecretFolders();

/// Whether @p dir is the config folder or one of appSecretFolders() with its subtree, by any
/// spelling or link. Other subfolders are not: with --config, incoming and temp may sit there.
[[nodiscard]] bool holdsAppSecrets(const QString& configDir, const QString& dir);

/// Free disk space in bytes on the volume containing @p path.
/// Returns 0 on error.
///
/// ⚠️ 0 therefore means *either* "full" or "could not tell" — an unmounted
/// volume, a drive letter that is gone. A guard that has to act on the answer
/// wants tryFreeDiskSpace() instead, which keeps the two apart.
[[nodiscard]] std::uint64_t freeDiskSpace(const QString& path);

/// Free disk space in bytes, or nothing when the volume could not be read.
///
/// The distinction freeDiskSpace() cannot make. Pausing downloads because a path
/// is unreadable is a different decision from pausing them because the disk is
/// full, and only the caller knows which way it wants to be wrong.
[[nodiscard]] std::optional<std::uint64_t> tryFreeDiskSpace(const QString& path);

/// Whether folder @p dir exists. On the main thread and a mounted volume (network, cloud,
/// external) no stat: the last answer, refreshed on a pool thread every 15 s, true until
/// the first. Elsewhere asked at once. Any thread.
[[nodiscard]] bool cachedDirExists(const QString& dir);

/// Size of file @p path, -1 when it is not there; asked like cachedDirExists(), nothing until
/// the first answer. A player polls it several times a second: refreshed every @p maxAgeMs,
/// not used beyond a minute. "Gone" counts for 2 s only, a drive may come back.
[[nodiscard]] std::optional<qint64> cachedFileSize(const QString& path, qint64 maxAgeMs = 15'000);

/// cachedFileSize() as a yes or no: true while unknown.
[[nodiscard]] bool cachedFileExists(const QString& path, qint64 maxAgeMs = 15'000);

/// tryFreeDiskSpace() kept like cachedDirExists(); @c known false until the first answer.
struct CachedFreeSpace {
    bool known = false;
    std::optional<std::uint64_t> free;
};
[[nodiscard]] CachedFreeSpace cachedFreeDiskSpace(const QString& path);

/// @p path is on a volume whose stat may block: a mounted one (network, cloud, external),
/// on Windows a share, network/removable/optical drive. Judged without asking the disk.
[[nodiscard]] bool onSlowVolume(const QString& path);

/// @p path is on a network or cloud mount (remoteFileSystemType, a share); an external disk is
/// not. Judged from the mount table, the disk is not asked (isOnNetworkShare() asks it).
[[nodiscard]] bool onNetworkVolume(const QString& path);

/// The mount point holding @p path, by name from the mount table: no disk is asked. Empty on
/// the system disk, when nothing is mounted there, and on Windows.
[[nodiscard]] QString mountedVolumeOf(const QString& path);
/// Every mount point but "/", as mountedVolumeOf().
[[nodiscard]] QStringList mountedVolumes();

/// The volume of @p path is gone: an external disk unplugged (/Volumes/X, /media/user/X,
/// /mnt/X), a drive letter or share missing. A folder not made yet on a present volume is not.
[[nodiscard]] bool volumeMissing(const QString& path);

/// May files be listed / made in the folder @p dir? Nothing is written. Windows: asks the
/// disk, QFileInfo knows no NTFS or share permissions there.
[[nodiscard]] bool folderReadable(const QString& dir);
[[nodiscard]] bool folderWritable(const QString& dir);

/// QStorageInfo::rootPath() of @p dir, cached per path for the process, any thread.
/// QStorageInfo stats every path element (canonicalFilePath): seconds on a busy
/// or sleeping disk, so the main thread asks this instead (report 39). Empty when
/// the volume could not be read; that answer is cached too.
[[nodiscard]] QString cachedVolumeRoot(const QString& dir);

/// cachedVolumeRoot() of @p path or, while it does not exist yet, of its nearest existing
/// parent. Empty when its volume is missing (volumeMissing) or unreadable.
[[nodiscard]] QString volumeRootOfPath(const QString& path);

/// The temp dir of @p tempDirs on the volume of @p dir, list order; @p dir itself when it
/// is one. Empty when none is there.
[[nodiscard]] QString tempDirOnVolumeOf(const QStringList& tempDirs, const QString& dir);

/// Where a new download's temp files go: the temp dir on the volume of @p destDir, its
/// final folder, so completing is a rename and no copy; else the first temp dir whose
/// volume is there; else the first. Empty when @p tempDirs is.
[[nodiscard]] QString tempDirForDest(const QStringList& tempDirs, const QString& destDir);

/// Bytes @p path actually takes on disk: a sparse .part counts only its written
/// blocks (MFC GetDiskFileSize). 0 when it cannot be read.
[[nodiscard]] std::uint64_t diskFileSize(const QString& path);

/// True when the write that just failed on @p file ran out of room. Qt says so
/// (ResourceError) on Unix only; on Windows a full disk is a plain WriteError.
[[nodiscard]] bool isDiskFullError(const QFileDevice& file);

/// Reserve the disk blocks for the first @p size bytes of an open file, so later
/// writes cannot run out of space or fragment. The logical size is not changed.
/// @return false when the file system cannot or will not.
[[nodiscard]] bool preallocateFile(QFile& file, std::uint64_t size);

#if defined(Q_OS_MACOS) || defined(Q_OS_FREEBSD) || defined(Q_OS_OPENBSD)
/// One row of the kernel's mount table (struct statfs, f_flags in flags).
struct MountEntry {
    QString path;
    QByteArray from;
    QByteArray fsType;
    std::uint64_t flags = 0;
    std::uint64_t totalBytes = 0;   ///< as last told to the kernel, 0: not yet
};
/// The mount table, no disk asked. Any thread.
[[nodiscard]] QList<MountEntry> mountEntries();
#endif

/// Mark an open, still empty file as sparse (NTFS). Only Windows needs asking: there a
/// resized file claims every cluster at once, elsewhere it has holes by default.
/// @return false when the file system cannot, and on every other platform.
[[nodiscard]] bool markFileSparse(QFile& file);
/// Gives the disk space of [offset, offset + len) of the open, writable @p file back (reads as
/// zeros, size kept). False: the file system can't (data unchanged or zeroed, never moved).
[[nodiscard]] bool punchFileHole(QFile& file, qint64 offset, qint64 len);

/// @p path for the Win32 API: native, absolute, "\\\\?\\" when over MAX_PATH. Elsewhere as it is.
[[nodiscard]] QString nativeLongPath(const QString& path);

/// Open @p file read-only without locking it against deletion or renaming: on Windows
/// QFile leaves FILE_SHARE_DELETE out, so a reader would keep a moved .part from going.
/// @p sequential: hint a front-to-back read.
[[nodiscard]] bool openReadShared(QFile& file, bool sequential = false);

/// Sanitize a file name by removing or replacing invalid characters.
[[nodiscard]] QString sanitizeFilename(const QString& name);

/// A file shipped with the app: $@p envVar when it names an existing file, else the
/// first of @p names relative to the binary's folder (app dir, ../Resources,
/// ../share/emuleqt, ...), else @p buildTreeRel in its folder or one up to 6 levels above.
/// Empty: none found.
[[nodiscard]] QString findBundledFile(const char* envVar, const QStringList& names, const QString& buildTreeRel = {});

} // namespace eMule
