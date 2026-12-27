#pragma once

/// @file SharedDirSet.h
/// @brief The shared folder list, the folders in it that share new subfolders too, and
/// how an edit or a disk walk changes them.
///
/// The list stays flat: every shared folder is an entry. A recursive folder is an entry
/// whose new subfolders are added by the core ("Share with Subdirectories"). A subfolder
/// unshared below one is remembered, or the next walk would add it again.

#include <QCborMap>
#include <QSet>
#include <QString>
#include <QStringList>

#include <optional>

namespace eMule {

struct SharedDirSet {
    QStringList dirs;        ///< every shared folder
    QStringList recursive;   ///< of those: new subfolders are shared too
    QStringList excluded;    ///< below a recursive one, unshared by the user

    bool operator==(const SharedDirSet&) const = default;
};

/// A change of the list. With @p base only the difference to it counts, so a client with
/// an old list does not unshare what the core added since.
struct SharedDirsEdit {
    QStringList dirs;                  ///< the list as wanted
    std::optional<QStringList> base;   ///< the list it was made from; none = replace
    QStringList recursive;             ///< folders of dirs that share new subfolders from now on
    QStringList unshared;              ///< unshared on purpose, also when base lacks them

    [[nodiscard]] QCborMap toCbor() const;
    [[nodiscard]] static SharedDirsEdit fromCbor(const QCborMap& map);
};

[[nodiscard]] SharedDirSet applySharedDirsEdit(const SharedDirSet& now, const SharedDirsEdit& edit);

/// Folders a walk leaves out
struct SharedDirWalkRules {
    QSet<QString> refused;   ///< dirKey()s, left out with everything below
    QStringList skipped;     ///< Preferences::skippedShareExtensions()
    QString configDir;
};

struct SharedDirWalk {
    QStringList found;   ///< new subfolders to share
    QStringList gone;    ///< shared ones no longer on disk; found again when they return
    bool capped = false; ///< kFolderTreeCap reached

    [[nodiscard]] bool isEmpty() const { return found.isEmpty() && gone.isEmpty(); }
};

/// Looks for new and gone subfolders of the recursive folders. With @p scope only right
/// below those folders (and in what is new there). Reads the disk; thread-safe.
[[nodiscard]] SharedDirWalk walkRecursiveDirs(const SharedDirSet& set, const SharedDirWalkRules& rules,
                                              const QStringList& scope = {});

/// @p now with the result of a walk; gone folders are not remembered as unshared
[[nodiscard]] SharedDirSet applySharedDirWalk(const SharedDirSet& now, const SharedDirWalk& walk);

} // namespace eMule
