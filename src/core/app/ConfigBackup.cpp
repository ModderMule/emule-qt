#include "app/ConfigBackup.h"

#include "app/AppConfig.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"
#include "utils/ArgStr.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/OwnerOnly.h"
#include "utils/PathUtils.h"
#include "utils/ShutdownFlag.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QVersionNumber>

#include <algorithm>
#include <array>

namespace eMule::ConfigBackup {

namespace {

// regenerated, downloaded again, or of no use in another place
constexpr std::array kSkippedSuffixes{
    QLatin1StringView(".log"), QLatin1StringView(".lock"), QLatin1StringView(".pid"),
    QLatin1StringView(".tmp"), QLatin1StringView(".backup"),
    // run marker, start failure: of that run only
    QLatin1StringView(".running"), QLatin1StringView(".startfail"),
};
constexpr std::array kSkippedDirs{
    QLatin1StringView("crashes"),       QLatin1StringView("I2P/netDb"), QLatin1StringView("I2P/bin"),
    QLatin1StringView("ed3k/resolver"), QLatin1StringView("ed3k/java"),
};

/// In the backup folder only: version, date, failed copies
constexpr QLatin1StringView kNoteFile{"eMuleQt-backup.json"};
constexpr QLatin1StringView kPrefsFile{"preferences.yml"};

// A restore's folders in the config folder. The name is the state: a crash between two renames
// is picked up at the next start
constexpr QLatin1StringView kCopying{"restore-copying-"};   // unfinished, dropped
constexpr QLatin1StringView kStaged{"restore-staged-"};     // complete; the live files still in place
constexpr QLatin1StringView kReady{"restore-ready-"};       // live files moved out, these go in
constexpr QLatin1StringView kUndo{"restore-backup-"};       // the live files moved out

// top-level files no backup holds
constexpr std::array kSkippedFiles{kNoteFile, QLatin1StringView("mfc-import.yml")};

/// Left as they are by a restore when present: the certificate GUIs have pinned, and a database
/// that is downloaded anyway and may be open in the GUI
constexpr std::array kKeptFiles{
    QLatin1StringView("ipc-cert.pem"), QLatin1StringView("ipc-key.pem"),
    QLatin1StringView("ipc-known-cores.json"), QLatin1StringView("GeoLite2-Country.mmdb"),
};

std::optional<ConfigRestoreResult> s_lastRestore;   // core main thread

QStringList dataFolders(const QString& configDir, const QStringList& prefsFiles);
QStringList relativeTo(const QString& configDir, const QStringList& folders);
QStringList profileFiles(const QString& root, const QStringList& dataDirs);
bool makeOwnerFolder(const QString& path, QString* why = nullptr);
bool keptByRestore(const QString& relPath);
QStringList foldersNamed(const QDir& config, QLatin1StringView prefix);
void removeFolders(const QDir& config, QLatin1StringView prefix);
void writeNote(const QString& folder, int failed);
bool moveInto(const QDir& from, const QDir& to, const QString& rel);
bool moveBack(const QDir& undo, const QDir& config);

} // namespace

bool skipped(const QString& relPath)
{
    if (std::ranges::find(kSkippedFiles, relPath) != kSkippedFiles.end())
        return true;
    for (const auto prefix : {kCopying, kStaged, kReady, kUndo})
        if (relPath.startsWith(prefix))
            return true;
    for (const auto dir : kSkippedDirs)
        if (relPath == dir || relPath.startsWith(dir + u'/'))
            return true;
    const QString name = relPath.section(u'/', -1);
    if (name.contains(QLatin1StringView(".log.")))   // rotated logs
        return true;
    return std::ranges::any_of(kSkippedSuffixes, [&name](QLatin1StringView s) { return name.endsWith(s); });
}

std::expected<ConfigBackupResult, ConfigBackupError> run(const QString& configDir, const QString& destParent,
                                                         const QStringList& refusedRoots, bool allowReadable)
{
    const QFileInfo src(configDir);
    if (configDir.isEmpty() || !src.isDir())
        return std::unexpected(QStringLiteral("config folder not found"));
    const QFileInfo dst(destParent);
    if (destParent.isEmpty() || !dst.isDir())
        return std::unexpected(QStringLiteral("backup folder not found: %1").arg(QDir::toNativeSeparators(destParent)));
    const QString srcRoot = src.canonicalFilePath();
    if (atOrBelowOnDisk(srcRoot, destParent))
        return std::unexpected(QStringLiteral("the backup folder must not be inside the config folder"));
    for (const QString& root : refusedRoots)
        if (atOrBelowOnDisk(root, destParent))
            return std::unexpected(QStringLiteral("the backup holds keys and passwords: not inside a shared, "
                                                  "incoming, category or temp folder"));

    ConfigBackupResult out;
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    QString folder = QDir(dst.canonicalFilePath()).filePath(QStringLiteral("eMuleQt-config-") + stamp);
    for (int n = 2; QFileInfo::exists(folder); ++n)
        folder = QDir(dst.canonicalFilePath()).filePath(QStringLiteral("eMuleQt-config-%1-%2").arg(stamp).arg(n));
    // before the first copy
    QString why;
    if (!makeOwnerFolder(folder, &why))
        return std::unexpected(QStringLiteral("cannot create %1").arg(QDir::toNativeSeparators(folder)));
    // looked at, not trusted: a drive without permissions (FAT) may take them and keep none
    if (!isOwnerOnly(folder)) {
        if (why.isEmpty())
            why = QStringLiteral("the drive keeps no permissions");
        if (!allowReadable) {
            QDir().rmdir(folder);
            return std::unexpected(ConfigBackupError(
                QStringLiteral("the backup holds keys and passwords, and its folder cannot be closed to others: %1")
                    .arg(why), true));
        }
        logWarning(QStringLiteral("Config backup: others can read %1: %2")
                       .arg(argStr(QDir::toNativeSeparators(folder)), argStr(why)));
    }
    out.folder = folder;

    for (const QString& rel : profileFiles(srcRoot, relativeTo(configDir, refusedRoots))) {
        const QString target = QDir(folder).filePath(rel);
        QDir().mkpath(QFileInfo(target).absolutePath());
        if (QFile::copy(QDir(srcRoot).filePath(rel), target)) {
            ++out.files;
            out.bytes += QFileInfo(target).size();
        } else {
            ++out.failed;
            logWarning(QStringLiteral("Config backup: %1 not copied").arg(rel));
        }
    }
    if (out.files == 0)
        return std::unexpected(QStringLiteral("nothing copied into %1").arg(QDir::toNativeSeparators(folder)));
    writeNote(folder, out.failed);
    logInfo(QStringLiteral("Config backed up to %1 (%2 files%3)")
                .arg(argStr(QDir::toNativeSeparators(folder)),
                     argStr(out.files),
                     argStr(out.failed ? QStringLiteral(", %1 failed").arg(out.failed) : QString())));
    return out;
}

std::expected<ConfigBackupInfo, QString> inspect(const QString& folder, const QString& configDir)
{
    const QFileInfo dir(folder);
    if (folder.isEmpty() || !dir.isDir())
        return std::unexpected(QStringLiteral("backup folder not found: %1").arg(QDir::toNativeSeparators(folder)));
    ConfigBackupInfo out;
    out.folder = dir.canonicalFilePath();
    const QDir root(out.folder);
    // in the config folder only what an earlier restore replaced
    if (atOrBelowOnDisk(configDir, out.folder)
        && !(dir.canonicalFilePath().section(u'/', -1).startsWith(kUndo)
             && sameOnDisk(configDir, QFileInfo(out.folder).absolutePath())))
        return std::unexpected(QStringLiteral("this is the config folder in use, not a backup"));
    if (QFileInfo(root.filePath(kPrefsFile)).size() <= 0)
        return std::unexpected(QStringLiteral("no backup: there is no %1 in %2")
                                   .arg(QString(kPrefsFile), QDir::toNativeSeparators(out.folder)));

    out.created = QFileInfo(root.filePath(kPrefsFile)).lastModified();
    if (QFile note(root.filePath(kNoteFile)); note.open(QIODevice::ReadOnly)) {
        const QJsonObject o = QJsonDocument::fromJson(note.readAll()).object();
        out.version = o.value(QLatin1StringView("version")).toString();
        out.failed = o.value(QLatin1StringView("failed")).toInt();
        if (const auto at = QDateTime::fromString(o.value(QLatin1StringView("created")).toString(), Qt::ISODate);
            at.isValid())
            out.created = at;
        out.newer = QVersionNumber::fromString(out.version) > QVersionNumber::fromString(QString(kAppVersion));
    }

    const QStringList files = profileFiles(
        out.folder, dataFolders(configDir, {root.filePath(kPrefsFile), QDir(configDir).filePath(kPrefsFile)}));
    for (const QString& rel : files) {
        ++out.files;
        out.bytes += QFileInfo(root.filePath(rel)).size();
    }
    const auto add = [&](QLatin1StringView part, bool there) {
        if (there)
            out.parts.append(part);
    };
    const auto below = [&files](QLatin1StringView top) {
        return std::ranges::any_of(files, [top](const QString& f) { return f.startsWith(top); });
    };
    add(kPartSettings, true);
    add(kPartIdentity, files.contains(QLatin1StringView("cryptkey.dat"))
                           || files.contains(QLatin1StringView("ed3k/node.key")));
    add(kPartCredits, files.contains(QLatin1StringView("clients.met")));
    add(kPartKnownFiles, files.contains(QLatin1StringView("known.met")));
    add(kPartEd3k, below(QLatin1StringView("ed3k/")));
    add(kPartTorrents, below(QLatin1StringView("BT/")));
    add(kPartUsenet, below(QLatin1StringView("Usenet/")));

    Preferences prefs;
    if (!prefs.peek(root.filePath(kPrefsFile)))
        return std::unexpected(QStringLiteral("the %1 of this backup is damaged").arg(QString(kPrefsFile)));
    out.nick = prefs.nick();
    for (const QString& wanted : QStringList{prefs.incomingDir()} + prefs.tempDirs())
        if (!wanted.isEmpty() && !QFileInfo(wanted).isDir())
            out.missingFolders.append(wanted);
    return out;
}

std::expected<void, QString> stage(const QString& folder, const QString& configDir)
{
    const auto info = inspect(folder, configDir);
    if (!info)
        return std::unexpected(info.error());
    if (const auto free = tryFreeDiskSpace(configDir); free && *free < static_cast<std::uint64_t>(info->bytes))
        return std::unexpected(QStringLiteral("not enough free space on the drive of the config folder"));

    const QDir config(configDir);
    removeFolders(config, kCopying);
    QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    if (config.exists(kUndo + stamp))
        stamp += QStringLiteral("-2");
    const QString copying = config.filePath(kCopying + stamp);
    const auto fail = [&copying](const QString& why) {
        QDir(copying).removeRecursively();
        return std::unexpected(why);
    };
    if (!makeOwnerFolder(copying))
        return fail(QStringLiteral("cannot create %1").arg(QDir::toNativeSeparators(copying)));

    const QDir source(info->folder);
    const QStringList dataDirs =
        dataFolders(configDir, {source.filePath(kPrefsFile), config.filePath(kPrefsFile)});
    for (const QString& rel : profileFiles(info->folder, dataDirs)) {
        if (shuttingDown())
            return fail(QStringLiteral("the core is shutting down"));
        if (keptByRestore(rel) && config.exists(rel))
            continue;
        const QString target = QDir(copying).filePath(rel);
        QDir().mkpath(QFileInfo(target).absolutePath());
        if (!QFile::copy(source.filePath(rel), target))
            return fail(QStringLiteral("cannot copy %1").arg(rel));
#ifndef Q_OS_WIN
        // a backup from a drive without permissions (FAT): keys must not end up open to all
        QFile::setPermissions(target, QFile::ReadOwner | QFile::WriteOwner);
#endif
    }
    removeFolders(config, kStaged);
    if (!QDir().rename(copying, config.filePath(kStaged + stamp)))
        return fail(QStringLiteral("cannot rename %1").arg(QDir::toNativeSeparators(copying)));
    logInfo(QStringLiteral("Config restore from %1 is ready for the next start")
                .arg(QDir::toNativeSeparators(info->folder)));
    return {};
}

std::optional<ConfigRestoreResult> applyPending(const QString& configDir)
{
    const QDir config(configDir);
    removeFolders(config, kCopying);
    QStringList ready = foldersNamed(config, kReady);
    const QStringList staged = foldersNamed(config, kStaged);
    if (ready.isEmpty() && staged.isEmpty())
        return std::nullopt;
    BackgroundFileWriter::instance().flush();   // load() queues preferences.yml.bak

    const bool resumed = !ready.isEmpty();
    const QString stamp = resumed ? ready.last().mid(kReady.size()) : staged.last().mid(kStaged.size());
    const QDir undo(config.filePath(kUndo + stamp));
    const QString readyPath = config.filePath(kReady + stamp);
    const QString stagedPath = config.filePath(kStaged + stamp);
    // of the old and the new settings, wherever a cut-off start left them
    const QStringList dataDirs =
        dataFolders(configDir, {undo.filePath(kPrefsFile), config.filePath(kPrefsFile),
                                QDir(stagedPath).filePath(kPrefsFile), QDir(readyPath).filePath(kPrefsFile)});
    ConfigRestoreResult out;
    const auto finish = [&] {
        if (out.error.isEmpty())
            logInfo(QStringLiteral("Config restored (%1 files); the replaced files are in %2")
                        .arg(argStr(out.files), argStr(QDir::toNativeSeparators(out.undoFolder))));
        else
            logError(QStringLiteral("Config restore failed: %1%2")
                         .arg(argStr(out.error),
                              argStr(out.undoFolder.isEmpty() ? QStringLiteral("; the config is as before")
                                                              : QStringLiteral("; files left in ") + out.undoFolder)));
        s_lastRestore = out;
        return out;
    };

    if (!resumed) {
        if (!undo.exists())
            makeOwnerFolder(undo.path());
        for (const QString& rel : profileFiles(configDir, dataDirs)) {
            if (keptByRestore(rel))
                continue;
            // there from a start that was cut off: that one is the original
            if (QFileInfo::exists(undo.filePath(rel)) ? QFile::remove(config.filePath(rel))
                                                      : moveInto(config, undo, rel))
                continue;
            out.error = QStringLiteral("cannot move %1").arg(rel);
            break;
        }
        if (out.error.isEmpty() && !QDir().rename(stagedPath, readyPath))
            out.error = QStringLiteral("cannot rename %1").arg(QDir::toNativeSeparators(stagedPath));
        if (!out.error.isEmpty()) {
            if (!moveBack(undo, config))
                out.undoFolder = undo.path();
            removeFolders(config, kStaged);
            return finish();
        }
    }

    const QDir source(readyPath);
    for (const QString& rel : profileFiles(readyPath, {})) {
        if (moveInto(source, config, rel)) {
            ++out.files;
            continue;
        }
        out.error = QStringLiteral("cannot put %1 in place").arg(rel);
        break;
    }
    if (!out.error.isEmpty()) {
        // all files here now came from the backup: the live ones are in the undo folder
        for (const QString& rel : profileFiles(configDir, dataDirs))
            if (!keptByRestore(rel))
                QFile::remove(config.filePath(rel));
        if (!moveBack(undo, config))
            out.undoFolder = undo.path();
    } else {
        writeNote(undo.path(), 0);
        out.undoFolder = undo.path();
    }
    removeFolders(config, kReady);
    removeFolders(config, kStaged);
    return finish();
}

void keepConnectionSettings(const QString& undoFolder, Preferences& prefs)
{
    const QString file = QDir(undoFolder).filePath(kPrefsFile);
    Preferences old;
    if (!QFileInfo::exists(file) || !old.peek(file))
        return;
    prefs.setIpcEnabled(old.ipcEnabled());
    prefs.setIpcPort(old.ipcPort());
    prefs.setIpcListenAddress(old.ipcListenAddress());
    prefs.setIpcListenTemporaryIpv6(old.ipcListenTemporaryIpv6());
    prefs.setIpcTokens(old.ipcTokens());
    prefs.setIpcDaemonPath(old.ipcDaemonPath());
    prefs.save();
}

std::optional<ConfigRestoreResult> lastRestore()
{
    return s_lastRestore;
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

namespace {

/// The incoming, category, temp and shared folders inside @p configDir (the default with
/// --config), relative, as named in @p prefsFiles
QStringList dataFolders(const QString& configDir, const QStringList& prefsFiles)
{
    QStringList dirs;
    for (const QString& file : prefsFiles) {
        Preferences prefs;
        if (QFileInfo::exists(file) && prefs.peek(file))
            dirs += prefs.allIncomingDirs() + prefs.tempDirs() + prefs.sharedDirs()
                    + QStringList{prefs.btDownloadDir(), prefs.usenetTempDir(), prefs.hosterProxyTempDir()};
    }
    return relativeTo(configDir, dirs);
}

/// Those of @p folders inside @p configDir, relative to it
QStringList relativeTo(const QString& configDir, const QStringList& folders)
{
    QStringList out;
    for (const QString& base : {configDir, QFileInfo(configDir).canonicalFilePath()})
        for (const QString& folder : folders)
            if (const QString rel = pathUnder(base, folder); !rel.isEmpty() && !out.contains(rel))
                out.append(rel);
    return out;
}

/// A new folder only the owner can open; Windows: the files made in it inherit that
bool makeOwnerFolder(const QString& path, QString* why)
{
#ifdef Q_OS_WIN
    if (!QDir().mkdir(path))
        return false;
    makeOwnerOnly(path, why);   // nothing inherited from the parent folder
    return true;
#else
    Q_UNUSED(why);
    return QDir().mkdir(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
#endif
}

/// The files of a profile or backup below @p root, relative, without the skipped ones and the
/// downloads in @p dataDirs. No symlinks followed: a link out of the config folder is not ours.
QStringList profileFiles(const QString& root, const QStringList& dataDirs)
{
    const auto isData = [&dataDirs](const QString& rel) {
        return std::ranges::any_of(dataDirs, [&rel](const QString& d) {
            return !pathUnder(d, rel).isEmpty();
        });
    };
    QStringList out;
    const QDir dir(root);
    QDirIterator it(root, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString rel = dir.relativeFilePath(it.next());
        if (!skipped(rel) && !isData(rel))
            out.append(rel);
    }
    return out;
}

bool keptByRestore(const QString& relPath)
{
    return std::ranges::find(kKeptFiles, relPath) != kKeptFiles.end();
}

/// Names of the folders in @p config that begin with @p prefix, oldest first
QStringList foldersNamed(const QDir& config, QLatin1StringView prefix)
{
    return config.entryList({prefix + u'*'}, QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name);
}

void removeFolders(const QDir& config, QLatin1StringView prefix)
{
    for (const QString& name : foldersNamed(config, prefix))
        QDir(config.filePath(name)).removeRecursively();
}

void writeNote(const QString& folder, int failed)
{
    const QJsonObject o{
        {QStringLiteral("version"), QString(kAppVersion)},
        {QStringLiteral("created"), QDateTime::currentDateTime().toOffsetFromUtc(
                                        QDateTime::currentDateTime().offsetFromUtc()).toString(Qt::ISODate)},
        {QStringLiteral("failed"), failed},
    };
    QFile note(QDir(folder).filePath(kNoteFile));
    if (!note.open(QIODevice::WriteOnly) || note.write(QJsonDocument(o).toJson()) < 0)
        logWarning(QStringLiteral("Config backup: %1 not written").arg(QString(kNoteFile)));
}

/// Renames @p rel from @p from into @p to, over a file already there
bool moveInto(const QDir& from, const QDir& to, const QString& rel)
{
    const QString target = to.filePath(rel);
    QDir().mkpath(QFileInfo(target).absolutePath());
    if (QFileInfo::exists(target) && !QFile::remove(target))
        return false;
    return QFile::rename(from.filePath(rel), target);
}

/// Undoes the move of the live files; the undo folder goes when all are back
bool moveBack(const QDir& undo, const QDir& config)
{
    bool all = true;
    for (const QString& rel : profileFiles(undo.path(), {}))
        all = moveInto(undo, config, rel) && all;
    if (all)
        QDir(undo).removeRecursively();
    return all;
}

} // namespace

} // namespace eMule::ConfigBackup
