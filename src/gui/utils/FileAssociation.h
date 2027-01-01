#pragma once

/// @file FileAssociation.h
/// @brief Registering .nzb, .torrent, .dlc, .emulecollection, magnet:, ed3k: and ed2k: with the desktop, on all three platforms.
///
/// The application registers *itself*, because there is nothing else to do it
/// with: bundle-win.ps1 produces a bare zip and bundle-linux.sh a bare tarball,
/// and neither has an installer to hang a registration step off. That is also
/// why every write here is per-user -- HKEY_CURRENT_USER and $XDG_DATA_HOME --
/// since a portable archive has no moment at which to ask for elevation.
///
/// Split the way IndexerQuery is split from IndexerClient, and for the same
/// reason: the two generators below are pure, so what registration *would*
/// write can be tested on any platform, including the ones where the writers do
/// not compile in.
///
/// macOS declares the types in Info.plist (LaunchServices registers the bundle
/// when it is installed), but only at Alternate rank. Becoming the *default*
/// app is a LaunchServices call, made on request only: the Options check boxes
/// show the live default (claimedTypes()) and nothing is re-applied at start,
/// so the app never takes a type from another one by itself.

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>

namespace eMule::gui::FileAssociation {

/// One file the Linux registration writes.
struct DesktopFile {
    QString path;       ///< absolute, under $XDG_DATA_HOME
    QString contents;
};

/// One value the Windows registration sets.
struct RegistryValue {
    QString key;        ///< relative to HKEY_CURRENT_USER\\Software\\Classes
    QString name;       ///< empty means the key's default value
    QString value;
};

/// What to claim. Each type the user can switch off on its own (Options).
struct FileTypes {
    bool nzb = false;
    /// .torrent (application/x-bittorrent) and the magnet: scheme
    bool torrent = false;
    /// the ed2k: scheme, with it ed3k:, .ed3kset and .emulecollection (wizard, Options → General)
    bool ed2k = false;
    /// .dlc link containers (the Hoster tab; Options → ed3k → Hoster, default off)
    bool dlc = false;

    [[nodiscard]] bool any() const { return nzb || torrent || ed2k || dlc; }
    /// Only the types that are in @p allowed too (a network switched off claims nothing, #121)
    [[nodiscard]] FileTypes masked(FileTypes allowed) const
    {
        return {.nzb = nzb && allowed.nzb,
                .torrent = torrent && allowed.torrent,
                .ed2k = ed2k && allowed.ed2k,
                .dlc = dlc && allowed.dlc};
    }
    /// Every type (the unregister and clean-up passes)
    [[nodiscard]] static constexpr FileTypes all() { return {.nzb = true, .torrent = true, .ed2k = true, .dlc = true}; }
    bool operator==(const FileTypes&) const = default;
};

/// The XDG desktop entry and the MIME definitions of @p types for @p exePath.
/// One entry for every type, so claiming one never drops another.
///
/// @p dataHome is $XDG_DATA_HOME, so a test can point it somewhere harmless.
/// @p menuEntry false: NoDisplay=true, it opens links but is not in the menu.
[[nodiscard]] QList<DesktopFile> desktopFiles(const QString& exePath, const QString& dataHome,
                                              FileTypes types, bool menuEntry = true);

/// The MIME types an XDG desktop gets told to open with us (`xdg-mime default`).
[[nodiscard]] QStringList xdgMimeTypes(FileTypes types);

/// @p mimeapps (a mimeapps.list) without emuleqt.desktop as handler of @p mimeTypes.
/// Other handlers on the same line stay; [Removed Associations] is left alone (#121).
[[nodiscard]] QString withoutMimeDefaults(const QString& mimeapps, const QStringList& mimeTypes);

/// @p mimeapps with emuleqt.desktop as [Default Applications] of @p mimeTypes: what
/// `xdg-mime default` writes, done by hand too since the tool may be missing.
[[nodiscard]] QString withMimeDefaults(const QString& mimeapps, const QStringList& mimeTypes);

/// The first [Default Applications] entry of @p mimeType in @p mimeapps; empty when none.
[[nodiscard]] QString mimeDefault(const QString& mimeapps, const QString& mimeType);

/// One icon the Linux launcher needs in the hicolor theme.
struct IconFile {
    QString path;       ///< absolute, under $XDG_DATA_HOME
    QString resource;   ///< the qrc PNG it is a copy of
};

/// Where `Icon=emuleqt` is looked up, one file per size we ship.
[[nodiscard]] QList<IconFile> hicolorIconFiles(const QString& dataHome);

/// A launcher entry that claims nothing: no MIME types, no schemes. It exists
/// so the desktop can put an icon on our window -- Wayland has no other way
/// than a .desktop file named after the app id.
[[nodiscard]] DesktopFile launcherDesktopFile(const QString& exePath,
                                              const QString& dataHome);

/// Copy the icons into the user's hicolor theme. Linux only, a no-op elsewhere.
void installDesktopIcons();

/// What a desktop entry's Exec= starts: this executable, quoted. On the Linux
/// tarball the launcher script, not the bare .bin (#111).
[[nodiscard]] QString launcherExec();

/// The launcher entry and its icons. With @p createMissing false a missing entry
/// stays missing (the user deleted it, #121); an existing stale bare one is rewritten,
/// one that claims types is left alone. Linux only.
void installLauncher(bool createMissing);

/// Removes the bare launcher entry. One that claims types stays (written hidden
/// while setMenuEntry() is off). Linux only.
void removeLauncher();

/// Whether the entries written from now on show in the application menu. Off: the
/// claims entry gets NoDisplay=true and no bare launcher is put back. Default on.
void setMenuEntry(bool on);

/// The per-user registry values of @p types for @p exePath, relative to Software\\Classes.
[[nodiscard]] QList<RegistryValue> registryValues(const QString& exePath, FileTypes types);

/// Whether the choice is stored and applied by the app when it changes (Windows,
/// Linux). False on macOS, where the system keeps the default app and
/// claimedTypes() reads it back.
[[nodiscard]] bool isRuntimeRegistration();

/// The types this app is the default for right now. macOS: a type counts when every
/// extension and scheme in it is ours. Windows, Linux: what our own entries claim
/// (registry keys, emuleqt.desktop), whoever the default is now.
[[nodiscard]] FileTypes claimedTypes();

/// Of @p types, those another app opens now although we claim them: macOS another
/// default app, Windows a UserChoice of another ProgId, Linux another default in
/// mimeapps.list. Turning the switch on again takes them back (applyFileTypes).
[[nodiscard]] FileTypes takenTypes(FileTypes types);

/// The types a desktop entry's MimeType= line claims (Linux claimedTypes()).
[[nodiscard]] FileTypes typesInDesktopEntry(const QString& contents);

/// Whether what applyFileTypes(@p types) wrote starts another executable now (moved
/// or updated install). False when nothing is written, and on macOS.
[[nodiscard]] bool isStale(FileTypes types);

/// For an install that claimed ed2k: before .emulecollection went with it: takes the
/// extension when no other app opens it. Windows only: on Linux isStale() sees the old
/// entry, on macOS Info.plist declares it.
void claimFreeCollections();

/// Claims @p types for this executable and gives up the others (only while still
/// ours). Idempotent. @p setDefault false rewrites the entries only, without making
/// us the default app again (Linux `xdg-mime default`). On macOS giving up hands the
/// type to another app that declares it; with none there, it stays ours.
bool applyFileTypes(FileTypes types, QString& error, bool setDefault = true);

/// The registry values of other programs (or another copy of ours) that claiming @p types
/// would overwrite, path under Software\\Classes → value. Entries of this executable or of
/// one that is gone don't count. Windows only, empty elsewhere.
[[nodiscard]] QMap<QString, QString> replacedValues(FileTypes types);

/// Writes replacedValues() back where nobody claimed the type since. Windows only.
void restoreValues(const QMap<QString, QString>& values);

/// Gives up every type. Idempotent (uninstall, --unregister-file-types).
bool unregisterFileTypes(QString& error);

/// The MIME type. NZB has no IANA registration; this is the de-facto one.
inline constexpr auto kNzbMimeType = "application/x-nzb";
inline constexpr auto kTorrentMimeType = "application/x-bittorrent";
/// No registration either; the name other Linux download managers use for .dlc.
inline constexpr auto kDlcMimeType = "application/x-dlc";

/// eMule's own file list; no registration.
inline constexpr auto kCollectionMimeType = "application/x-emulecollection";

/// An ed3k folder (a set's manifest); ours alone.
inline constexpr auto kEd3kSetMimeType = "application/x-ed3kset";

/// Basename of the .desktop file, the icon, and the Wayland app id / WM class.
/// They have to agree or the desktop cannot tie the window to its launcher.
inline constexpr auto kDesktopId = "emuleqt";

/// Hidden option in every handler command: a file-manager open, so torrents ask
/// "removed before" like a drop; a script's command line does not.
inline constexpr auto kShellOpenOption = "shell-open";

} // namespace eMule::gui::FileAssociation
