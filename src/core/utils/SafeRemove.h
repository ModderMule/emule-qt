#pragma once

/// @file SafeRemove.h
/// @brief The one way to delete a folder tree: guarded, and never through a link or junction.
///
/// QDir("") is the working directory, and a relative path is resolved against it: an unset
/// scratch-folder field once wiped the daemon's working directory on shutdown. Every
/// recursive delete goes through removeDirTree(), which refuses such paths.
/// Header-only: core, daemon, ed3k, usenet and GUI all use it.

#include "utils/Log.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QStringList>

namespace eMule {

/// Why @p path must not be removed recursively; empty: it may.
[[nodiscard]] inline QString unsafeDirTreeReason(const QString& path)
{
    if (path.trimmed().isEmpty())
        return QStringLiteral("empty path");
    if (QDir::isRelativePath(path))
        return QStringLiteral("relative path");
    const QString clean = QDir::cleanPath(QDir(path).absolutePath());
    if (QDir(clean).isRoot())
        return QStringLiteral("filesystem root");
    // "/Users", "C:/Users", "/home": too close to the root to be a folder of ours
    QStringList parts = clean.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (!parts.isEmpty() && parts.first().endsWith(QLatin1Char(':')))
        parts.removeFirst();   // the drive letter
    if (parts.size() < 2)
        return QStringLiteral("top-level folder");
    // symlinks resolved: macOS /var is /private/var
    const auto canon = [](const QString& p) {
        const QString c = QFileInfo(p).canonicalFilePath();
        return c.isEmpty() ? QDir::cleanPath(p) : c;
    };
    const QString real = canon(clean);
    const auto same = [&](const QString& other) {
        return !other.isEmpty() && canon(other).compare(real, Qt::CaseInsensitive) == 0;
    };
    if (same(QDir::homePath()))
        return QStringLiteral("home folder");
    if (same(QDir::currentPath()))
        return QStringLiteral("working directory");
    return {};
}

/// A link or junction itself, never what it points to.
[[nodiscard]] inline bool isDirLink(const QFileInfo& fi)
{
    return fi.isJunction() || fi.isSymLink();
}

/// QDir::removeRecursively() follows NTFS junctions and empties their target: not this.
inline bool removeDirTreeUnchecked(const QString& path)
{
    const QFileInfo top(path);
    if (isDirLink(top))
        return QDir().rmdir(path) || QFile::remove(path);
    if (!top.exists())
        return true;
    bool ok = true;
    // listed whole first: entries go while we walk
    const QFileInfoList entries = QDir(path).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
    for (const QFileInfo& fi : entries) {
        const QString p = fi.filePath();
        if (isDirLink(fi)) {
            ok = (QDir().rmdir(p) || QFile::remove(p)) && ok;
        } else if (fi.isDir()) {
            ok = removeDirTreeUnchecked(p) && ok;
        } else if (!QFile::remove(p)) {
            // read-only (Windows), as removeRecursively()
            const bool gone = QFile::setPermissions(p, fi.permissions() | QFileDevice::WriteUser) && QFile::remove(p);
            ok = (gone || !QFileInfo::exists(p)) && ok;
        }
    }
    return QDir().rmdir(path) && ok;
}

/// Deletes the tree @p path, refused (false, logged) for an unsafe path. Links and junctions
/// in it go, what they point to stays.
inline bool removeDirTree(const QString& path)
{
    if (const QString why = unsafeDirTreeReason(path); !why.isEmpty()) {
        logWarning(QStringLiteral("Refused to delete folder tree \"%1\": %2").arg(path, why));
        return false;
    }
    // cleaned: "link/" would be what the link points to
    return removeDirTreeUnchecked(QDir::cleanPath(path));
}

} // namespace eMule
