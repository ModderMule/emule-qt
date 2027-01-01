#pragma once

/// @file ShareScan.h
/// @brief What sharing some folders would offer: how many files, and which of them look
/// like keys or passwords. By name only, no file is opened.

#include <QString>
#include <QStringList>

namespace eMule {

struct ShareScan {
    static constexpr int kMaxListed = 200;

    int files = 0;            ///< that would be shared
    int sensitive = 0;        ///< of those, with a suspicious name
    QStringList listed;       ///< their paths, the first kMaxListed
    bool cut = false;         ///< stopped early: there are more files
};

/// A name that often holds keys or passwords, but not always ("server.pem",
/// "passwords.txt"). Clear cases are on the exclusion list (Preferences::defaultSkippedSecrets).
[[nodiscard]] bool isSensitiveName(const QString& fileName);

/// Files right in each of @p dirs, as the share scan takes them: without hidden ones and
/// those on @p skipped (Preferences::skippedShareExtensions). Reads the disk, any thread;
/// gives up after @p maxMs.
[[nodiscard]] ShareScan scanShareFolders(const QStringList& dirs, const QStringList& skipped,
                                         const QString& configDir, int maxMs = 60'000);

} // namespace eMule
