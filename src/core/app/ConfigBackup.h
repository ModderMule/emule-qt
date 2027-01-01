#pragma once

/// @file ConfigBackup.h
/// @brief Copy of the config folder into a new dated folder (#268, Tools › Backup Config) and
/// back (#371, Tools › Restore Config).
///
/// Everything the profile needs to come back: preferences, identity keys, credits, known
/// files, download/torrent/Usenet/hoster state, ed3k keys and sets. Left out: logs, locks,
/// temp files, crash dumps, downloads (incoming, category, temp and shared folders may sit in
/// the config folder, the default with --config) and what the app downloads again (I2P netDb, resolver/java
/// sidecars). A snapshot of a running core: files are copied as they are on disk.
///
/// Restore: stage() copies the backup beside the live files while the core runs, the next
/// start swaps it in by renames (applyPending) before anything is read. A failed copy changes
/// nothing. The replaced files stay in <config>/restore-backup-<stamp>, itself restorable.
/// Downloads in the temp folders are in no backup and stay as they are.

#include <QDateTime>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <expected>
#include <optional>
#include <utility>

namespace eMule {

class Preferences;

struct ConfigBackupResult {
    QString folder;          ///< the backup folder made
    int files = 0;
    std::int64_t bytes = 0;
    int failed = 0;          ///< files that could not be copied (busy, gone meanwhile)
};

struct ConfigBackupError {
    ConfigBackupError(QString t, bool open = false) : text(std::move(t)), readable(open) {}

    QString text;
    bool readable = false;   ///< only the folder's access is in the way: allowReadable gets past it
};

/// What a backup folder holds, for the question before a restore.
struct ConfigBackupInfo {
    QString folder;             ///< canonical
    QString version;            ///< app version that made it; empty: a copy without our note
    bool newer = false;         ///< made by a newer version than this one
    QDateTime created;
    int files = 0;              ///< that a restore brings back
    std::int64_t bytes = 0;
    int failed = 0;             ///< files missing in it: they could not be copied back then
    QString nick;
    QStringList parts;          ///< kPart...
    QStringList missingFolders; ///< its incoming and temp folders that are not there now
};

/// What applyPending() did.
struct ConfigRestoreResult {
    QString error;              ///< empty: restored
    QString undoFolder;         ///< the replaced files; on an error only when some are left there
    int files = 0;
};

namespace ConfigBackup {

inline constexpr QLatin1StringView kPartSettings{"settings"};
inline constexpr QLatin1StringView kPartIdentity{"identity"};
inline constexpr QLatin1StringView kPartCredits{"credits"};
inline constexpr QLatin1StringView kPartKnownFiles{"knownFiles"};
inline constexpr QLatin1StringView kPartEd3k{"ed3k"};
inline constexpr QLatin1StringView kPartTorrents{"torrents"};
inline constexpr QLatin1StringView kPartUsenet{"usenet"};

/// Copies @p configDir into @p destParent/eMuleQt-config-<yyyyMMdd-HHmmss>. Error: the
/// destination is missing, not writable, inside the config folder or in one of
/// @p refusedRoots; those inside the config folder are left out of the copy. The new folder is the owner's only (0700; Windows: an owner-only DACL);
/// where that does not hold (FAT, exFAT) an error, unless @p allowReadable. Any thread.
[[nodiscard]] std::expected<ConfigBackupResult, ConfigBackupError> run(const QString& configDir,
                                                                       const QString& destParent,
                                                                       const QStringList& refusedRoots = {},
                                                                       bool allowReadable = false);

/// true: @p relPath (config-relative, '/' separators) is left out of a backup.
[[nodiscard]] bool skipped(const QString& relPath);

/// Looks at the backup @p folder for the config @p configDir; nothing is changed. Error: no
/// backup, or a folder in the config folder that is no restore-backup-*. Any thread.
[[nodiscard]] std::expected<ConfigBackupInfo, QString> inspect(const QString& folder, const QString& configDir);

/// Copies the backup @p folder into @p configDir/restore-staged-<stamp>; the next start puts it
/// in place. Replaces an earlier staged one. On an error nothing is staged. Any thread.
[[nodiscard]] std::expected<void, QString> stage(const QString& folder, const QString& configDir);

/// Core start, lock held: swaps a staged restore in. nullopt: none. A failed swap is undone.
/// One cut off by a crash is finished.
std::optional<ConfigRestoreResult> applyPending(const QString& configDir);

/// How GUIs reach this core (IPC address, port, tokens) stays as in the replaced settings in
/// @p undoFolder, else the GUI that asked for the restore is locked out. Saves @p prefs.
void keepConnectionSettings(const QString& undoFolder, Preferences& prefs);

/// What applyPending() did in this process.
[[nodiscard]] std::optional<ConfigRestoreResult> lastRestore();

} // namespace ConfigBackup
} // namespace eMule
