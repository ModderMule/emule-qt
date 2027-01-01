/// @file tst_ConfigBackup.cpp
/// @brief ConfigBackup (#268, restore #371) and BackgroundFileWriter's .bak keeping (#264).

#include "TestHelpers.h"

#include "app/ConfigBackup.h"
#include "prefs/Preferences.h"
#include "utils/OwnerOnly.h"
#include "utils/BackgroundFileWriter.h"

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;

namespace {

void put(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
}

QByteArray slurp(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

/// A profile with settings of its own; Incoming and Temp inside it, as with --config
void makeProfile(const QString& dir, const QString& nick, uint16 ipcPort, const QString& token)
{
    Preferences p;
    QVERIFY(p.load(dir + QStringLiteral("/preferences.yml")));
    p.setNick(nick);
    p.setIpcPort(ipcPort);
    p.setIpcTokens({token});
    p.setIncomingDir(dir + QStringLiteral("/Incoming"));
    p.setTempDirs({dir + QStringLiteral("/Temp")});
    QVERIFY(p.save());
    QDir().mkpath(dir + QStringLiteral("/Incoming"));
    QDir().mkpath(dir + QStringLiteral("/Temp"));
    BackgroundFileWriter::instance().flush();
}

QString nickIn(const QString& dir)
{
    Preferences p;
    return p.peek(dir + QStringLiteral("/preferences.yml")) ? p.nick() : QString();
}

QStringList restoreFolders(const QString& dir)
{
    return QDir(dir).entryList({QStringLiteral("restore-*")}, QDir::Dirs);
}

} // namespace

class tst_ConfigBackup : public QObject {
    Q_OBJECT

private slots:
    void copiesTheProfileWithoutLogsAndCaches();
    void refusesAFolderInsideTheConfig();
    void refusesFoldersOthersCanRead();
    void theFolderIsTheOwnersOnly();
    void refusesAFolderItCannotClose();
    void refusesAMissingFolder();
    void skipRules();
    void leavesDownloadsInsideTheConfigAlone();
    void inspectTellsWhatIsInIt();
    void inspectRefusesWhatIsNoBackup();
    void restoreSwapsTheProfileAndCanBeUndone();
    void restoreFinishesAfterACrash();
    void aFailedSwapIsUndone();
    void saveKeepsThePreviousFileAsBak();
    void removeWithBakDropsBoth();
};

void tst_ConfigBackup::copiesTheProfileWithoutLogsAndCaches()
{
    QTemporaryDir cfg;
    QTemporaryDir dest;
    put(cfg.filePath(QStringLiteral("preferences.yml")), "a: 1\n");
    put(cfg.filePath(QStringLiteral("BT/resume/x.fastresume")), "d4:abcde");
    put(cfg.filePath(QStringLiteral("ed3k/node.key")), QByteArray(32, 'k'));
    put(cfg.filePath(QStringLiteral("emulecored.log")), "log");
    put(cfg.filePath(QStringLiteral("emulecored.lock")), "1");
    put(cfg.filePath(QStringLiteral("I2P/netDb/r1.dat")), "x");
    put(cfg.filePath(QStringLiteral("crashes/a.dmp")), "x");

    const auto out = ConfigBackup::run(cfg.path(), dest.path());
    QVERIFY2(out.has_value(), qPrintable(out ? QString() : out.error().text));
    QCOMPARE(out->files, 3);
    QCOMPARE(out->failed, 0);
    const QDir b(out->folder);
    QVERIFY(QFileInfo(out->folder).fileName().startsWith(QStringLiteral("eMuleQt-config-")));
    QCOMPARE(slurp(b.filePath(QStringLiteral("preferences.yml"))), QByteArray("a: 1\n"));
    QCOMPARE(slurp(b.filePath(QStringLiteral("BT/resume/x.fastresume"))), QByteArray("d4:abcde"));
    QCOMPARE(slurp(b.filePath(QStringLiteral("ed3k/node.key"))), QByteArray(32, 'k'));
    QVERIFY(!QFileInfo::exists(b.filePath(QStringLiteral("emulecored.log"))));
    QVERIFY(!QFileInfo::exists(b.filePath(QStringLiteral("I2P/netDb"))));
    QVERIFY(!QFileInfo::exists(b.filePath(QStringLiteral("crashes"))));

    // a second one the same second: its own folder
    const auto again = ConfigBackup::run(cfg.path(), dest.path());
    QVERIFY(again.has_value());
    QVERIFY(again->folder != out->folder);
}

void tst_ConfigBackup::refusesAFolderInsideTheConfig()
{
    QTemporaryDir cfg;
    put(cfg.filePath(QStringLiteral("preferences.yml")), "a: 1\n");
    QDir(cfg.path()).mkpath(QStringLiteral("backups"));
    QVERIFY(!ConfigBackup::run(cfg.path(), cfg.filePath(QStringLiteral("backups"))).has_value());
    QVERIFY(!ConfigBackup::run(cfg.path(), cfg.path()).has_value());
}

void tst_ConfigBackup::refusesFoldersOthersCanRead()
{
    QTemporaryDir cfg;
    QTemporaryDir dest;
    put(cfg.filePath(QStringLiteral("preferences.yml")), "a: 1\n");
    QVERIFY(QDir(dest.path()).mkpath(QStringLiteral("shared/deep")));
    QVERIFY(QDir(dest.path()).mkpath(QStringLiteral("shared2")));
    const QStringList refused{dest.filePath(QStringLiteral("shared")), dest.filePath(QStringLiteral("gone")), {}};
    QVERIFY(!ConfigBackup::run(cfg.path(), dest.filePath(QStringLiteral("shared")), refused).has_value());
    QVERIFY(!ConfigBackup::run(cfg.path(), dest.filePath(QStringLiteral("shared/deep")), refused).has_value());
    QVERIFY(ConfigBackup::run(cfg.path(), dest.filePath(QStringLiteral("shared2")), refused).has_value());
    QVERIFY(ConfigBackup::run(cfg.path(), dest.path(), refused).has_value());   // the parent is not shared
#ifndef Q_OS_WIN
    QVERIFY(QFile::link(refused.first(), dest.filePath(QStringLiteral("link"))));
    QVERIFY(!ConfigBackup::run(cfg.path(), dest.filePath(QStringLiteral("link")), refused).has_value());
#endif
}

void tst_ConfigBackup::theFolderIsTheOwnersOnly()
{
    QTemporaryDir cfg;
    QTemporaryDir dest;
    put(cfg.filePath(QStringLiteral("preferences.yml")), "a: 1\n");
    const auto out = ConfigBackup::run(cfg.path(), dest.path());
    QVERIFY(out.has_value());
    QVERIFY(isOwnerOnly(out->folder));
}

/// its access cannot be set: refused, no secret copied and no folder left; made when allowed
void tst_ConfigBackup::refusesAFolderItCannotClose()
{
#ifndef Q_OS_WIN
    QSKIP("Windows ACLs");
#else
    QTemporaryDir cfg;
    QTemporaryDir dest;
    put(cfg.filePath(QStringLiteral("preferences.yml")), "a: 1\n");
    // OWNER RIGHTS: what is made in it cannot have its DACL changed, not even by its owner
    QCOMPARE(QProcess::execute(QStringLiteral("icacls"), {QDir::toNativeSeparators(dest.path()), QStringLiteral("/deny"),
                                                          QStringLiteral("*S-1-3-4:(OI)(CI)(IO)(WDAC)")}), 0);
    const auto out = ConfigBackup::run(cfg.path(), dest.path());
    QVERIFY(!out.has_value());
    QVERIFY(out.error().readable);
    QVERIFY(QDir(dest.path()).isEmpty());

    const auto allowed = ConfigBackup::run(cfg.path(), dest.path(), {}, true);
    QVERIFY2(allowed.has_value(), qPrintable(allowed ? QString() : allowed.error().text));
    QCOMPARE(slurp(QDir(allowed->folder).filePath(QStringLiteral("preferences.yml"))), QByteArray("a: 1\n"));
    // allowed says nothing about the folders never backed up to
    const auto shared = ConfigBackup::run(cfg.path(), dest.path(), {dest.path()}, true);
    QVERIFY(!shared.has_value());
    QVERIFY(!shared.error().readable);
#endif
}

void tst_ConfigBackup::refusesAMissingFolder()
{
    QTemporaryDir cfg;
    put(cfg.filePath(QStringLiteral("preferences.yml")), "a: 1\n");
    QVERIFY(!ConfigBackup::run(cfg.path(), cfg.filePath(QStringLiteral("../no-such-dir-268"))).has_value());
}

void tst_ConfigBackup::skipRules()
{
    QVERIFY(ConfigBackup::skipped(QStringLiteral("emulecored.log")));
    QVERIFY(ConfigBackup::skipped(QStringLiteral("emulecored.log.1")));
    QVERIFY(ConfigBackup::skipped(QStringLiteral("Usenet/x.nzbstate.backup")));
    QVERIFY(ConfigBackup::skipped(QStringLiteral("ed3k/resolver/a.jar")));
    QVERIFY(ConfigBackup::skipped(QStringLiteral("emulecored.running")));
    QVERIFY(ConfigBackup::skipped(QStringLiteral("restore-backup-20270101-000000/preferences.yml")));
    QVERIFY(ConfigBackup::skipped(QStringLiteral("eMuleQt-backup.json")));
    QVERIFY(!ConfigBackup::skipped(QStringLiteral("clients.met.bak")));
    QVERIFY(!ConfigBackup::skipped(QStringLiteral("logins.yml")));
    QVERIFY(!ConfigBackup::skipped(QStringLiteral("ed3k/resolver.json")));
}

void tst_ConfigBackup::leavesDownloadsInsideTheConfigAlone()
{
    QTemporaryDir cfg;
    QTemporaryDir dest;
    makeProfile(cfg.path(), QStringLiteral("a"), 1111, QStringLiteral("t"));
    put(cfg.filePath(QStringLiteral("Incoming/film.mkv")), "film");
    put(cfg.filePath(QStringLiteral("Temp/001.part")), "part");
    const auto out = ConfigBackup::run(cfg.path(), dest.path(), {cfg.filePath(QStringLiteral("Incoming")),
                                                                 cfg.filePath(QStringLiteral("Temp"))});
    QVERIFY(out.has_value());
    QVERIFY(QFileInfo::exists(out->folder + QStringLiteral("/preferences.yml")));
    QVERIFY(!QFileInfo::exists(out->folder + QStringLiteral("/Incoming/film.mkv")));
    QVERIFY(!QFileInfo::exists(out->folder + QStringLiteral("/Temp/001.part")));
}

void tst_ConfigBackup::inspectTellsWhatIsInIt()
{
    QTemporaryDir cfg;
    QTemporaryDir dest;
    makeProfile(cfg.path(), QStringLiteral("nicky"), 1111, QStringLiteral("t"));
    put(cfg.filePath(QStringLiteral("clients.met")), "c");
    put(cfg.filePath(QStringLiteral("BT/session.dat")), "s");
    const auto made = ConfigBackup::run(cfg.path(), dest.path());
    QVERIFY(made.has_value());

    auto info = ConfigBackup::inspect(made->folder, cfg.path());
    QVERIFY2(info.has_value(), qPrintable(info ? QString() : info.error()));
    QCOMPARE(info->nick, QStringLiteral("nicky"));
    QCOMPARE(info->files, made->files);
    QCOMPARE(info->bytes, made->bytes);
    QVERIFY(!info->version.isEmpty());
    QVERIFY(!info->newer);
    QVERIFY(qAbs(info->created.secsTo(QDateTime::currentDateTime())) < 60);
    QCOMPARE(info->parts, (QStringList{QStringLiteral("settings"), QStringLiteral("credits"), QStringLiteral("torrents")})
                              + (info->parts.contains(QStringLiteral("usenet")) ? QStringList{QStringLiteral("usenet")}
                                                                                : QStringList{}));
    QVERIFY(info->missingFolders.isEmpty());

    QDir(cfg.filePath(QStringLiteral("Temp"))).removeRecursively();
    put(made->folder + QStringLiteral("/eMuleQt-backup.json"), R"({"version":"99.0.0","failed":2})");
    info = ConfigBackup::inspect(made->folder, cfg.path());
    QVERIFY(info.has_value());
    QVERIFY(info->newer);
    QCOMPARE(info->failed, 2);
    QCOMPARE(info->missingFolders, QStringList{cfg.filePath(QStringLiteral("Temp"))});

    // a hand-made copy of a config folder has no note
    QFile::remove(made->folder + QStringLiteral("/eMuleQt-backup.json"));
    info = ConfigBackup::inspect(made->folder, cfg.path());
    QVERIFY(info.has_value());
    QVERIFY(info->version.isEmpty());
    QVERIFY(info->created.isValid());
}

void tst_ConfigBackup::inspectRefusesWhatIsNoBackup()
{
    QTemporaryDir cfg;
    QTemporaryDir other;
    makeProfile(cfg.path(), QStringLiteral("a"), 1111, QStringLiteral("t"));
    QVERIFY(!ConfigBackup::inspect(other.path(), cfg.path()).has_value());
    QVERIFY(!ConfigBackup::inspect(other.filePath(QStringLiteral("gone")), cfg.path()).has_value());
    QVERIFY(!ConfigBackup::inspect(cfg.path(), cfg.path()).has_value());
    put(cfg.filePath(QStringLiteral("sub/preferences.yml")), "nick: x\n");
    QVERIFY(!ConfigBackup::inspect(cfg.filePath(QStringLiteral("sub")), cfg.path()).has_value());
    put(other.filePath(QStringLiteral("preferences.yml")), "{ broken: [");
    QVERIFY(!ConfigBackup::stage(other.path(), cfg.path()).has_value());
    QVERIFY(restoreFolders(cfg.path()).isEmpty());
}

void tst_ConfigBackup::restoreSwapsTheProfileAndCanBeUndone()
{
    QTemporaryDir cfg;
    QTemporaryDir dest;
    makeProfile(cfg.path(), QStringLiteral("old"), 1111, QStringLiteral("token-old"));
    put(cfg.filePath(QStringLiteral("clients.met")), "credits then");
    put(cfg.filePath(QStringLiteral("ipc-key.pem")), "key then");
    const auto made = ConfigBackup::run(cfg.path(), dest.path());
    QVERIFY(made.has_value());

    makeProfile(cfg.path(), QStringLiteral("new"), 2222, QStringLiteral("token-new"));
    put(cfg.filePath(QStringLiteral("clients.met")), "credits now");
    put(cfg.filePath(QStringLiteral("ipc-key.pem")), "key now");
    put(cfg.filePath(QStringLiteral("Usenet/later.nzb")), "later");
    put(cfg.filePath(QStringLiteral("Incoming/film.mkv")), "film");
    put(cfg.filePath(QStringLiteral("Temp/001.part")), "part");
    put(cfg.filePath(QStringLiteral("emulecored.log")), "log");

    QVERIFY(!ConfigBackup::applyPending(cfg.path()).has_value());   // nothing staged
    const auto staged = ConfigBackup::stage(made->folder, cfg.path());
    QVERIFY2(staged.has_value(), qPrintable(staged ? QString() : staged.error()));
    QCOMPARE(nickIn(cfg.path()), QStringLiteral("new"));   // not before the next start

    auto done = ConfigBackup::applyPending(cfg.path());
    QVERIFY(done.has_value());
    QVERIFY2(done->error.isEmpty(), qPrintable(done->error));
    QVERIFY(ConfigBackup::lastRestore().has_value());
    QCOMPARE(nickIn(cfg.path()), QStringLiteral("old"));
    QCOMPARE(slurp(cfg.filePath(QStringLiteral("clients.met"))), QByteArray("credits then"));
    QCOMPARE(slurp(cfg.filePath(QStringLiteral("ipc-key.pem"))), QByteArray("key now"));
    QVERIFY(!QFileInfo::exists(cfg.filePath(QStringLiteral("Usenet/later.nzb"))));
    QCOMPARE(slurp(cfg.filePath(QStringLiteral("Incoming/film.mkv"))), QByteArray("film"));
    QCOMPARE(slurp(cfg.filePath(QStringLiteral("Temp/001.part"))), QByteArray("part"));
    QCOMPARE(slurp(cfg.filePath(QStringLiteral("emulecored.log"))), QByteArray("log"));
    QVERIFY(isOwnerOnly(done->undoFolder));
    QCOMPARE(restoreFolders(cfg.path()).size(), 1);   // the undo folder alone

    // the GUI gets back in
    Preferences p;
    QVERIFY(p.load(cfg.filePath(QStringLiteral("preferences.yml"))));
    ConfigBackup::keepConnectionSettings(done->undoFolder, p);
    QCOMPARE(p.nick(), QStringLiteral("old"));
    QCOMPARE(p.ipcPort(), uint16(2222));
    QCOMPARE(p.ipcTokens(), QStringList{QStringLiteral("token-new")});

    // undo: the folder is a backup itself
    QVERIFY(ConfigBackup::stage(done->undoFolder, cfg.path()).has_value());
    done = ConfigBackup::applyPending(cfg.path());
    QVERIFY(done.has_value());
    QVERIFY2(done->error.isEmpty(), qPrintable(done->error));
    QCOMPARE(nickIn(cfg.path()), QStringLiteral("new"));
    QCOMPARE(slurp(cfg.filePath(QStringLiteral("clients.met"))), QByteArray("credits now"));
    QCOMPARE(slurp(cfg.filePath(QStringLiteral("Usenet/later.nzb"))), QByteArray("later"));
}

/// Cut off while the new files went in; the start wrote default settings before it came here
void tst_ConfigBackup::restoreFinishesAfterACrash()
{
    QTemporaryDir cfg;
    const QString undo = cfg.filePath(QStringLiteral("restore-backup-20270101-000000"));
    const QString ready = cfg.filePath(QStringLiteral("restore-ready-20270101-000000"));
    makeProfile(undo, QStringLiteral("live"), 2222, QStringLiteral("t"));
    makeProfile(ready, QStringLiteral("backup"), 1111, QStringLiteral("t"));
    put(ready + QStringLiteral("/clients.met"), "credits then");
    put(cfg.filePath(QStringLiteral("server.met")), "in already");
    makeProfile(cfg.path(), QStringLiteral("defaults"), 3333, QStringLiteral("t"));
    put(cfg.filePath(QStringLiteral("restore-copying-20270101-000001/x")), "half");

    const auto done = ConfigBackup::applyPending(cfg.path());
    QVERIFY(done.has_value());
    QVERIFY2(done->error.isEmpty(), qPrintable(done->error));
    QCOMPARE(nickIn(cfg.path()), QStringLiteral("backup"));
    QCOMPARE(nickIn(undo), QStringLiteral("live"));
    QCOMPARE(slurp(cfg.filePath(QStringLiteral("clients.met"))), QByteArray("credits then"));
    QCOMPARE(slurp(cfg.filePath(QStringLiteral("server.met"))), QByteArray("in already"));
    QCOMPARE(restoreFolders(cfg.path()).size(), 1);
}

void tst_ConfigBackup::aFailedSwapIsUndone()
{
    QTemporaryDir cfg;
    QTemporaryDir dest;
    makeProfile(cfg.path(), QStringLiteral("old"), 1111, QStringLiteral("t"));
    put(cfg.filePath(QStringLiteral("zz")), "file then");
    const auto made = ConfigBackup::run(cfg.path(), dest.path());
    QVERIFY(made.has_value());
    makeProfile(cfg.path(), QStringLiteral("new"), 2222, QStringLiteral("t"));
    QVERIFY(QFile::remove(cfg.filePath(QStringLiteral("zz"))));
    // a folder with a log in it where the backup has a file: cannot be put in place
    put(cfg.filePath(QStringLiteral("zz/a.log")), "log");
    QVERIFY(ConfigBackup::stage(made->folder, cfg.path()).has_value());

    const auto done = ConfigBackup::applyPending(cfg.path());
    QVERIFY(done.has_value());
    QVERIFY(!done->error.isEmpty());
    QVERIFY(done->undoFolder.isEmpty());
    QCOMPARE(nickIn(cfg.path()), QStringLiteral("new"));
    QVERIFY(restoreFolders(cfg.path()).isEmpty());
    QVERIFY(!ConfigBackup::applyPending(cfg.path()).has_value());   // not tried again
}

void tst_ConfigBackup::saveKeepsThePreviousFileAsBak()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("t.json"));
    QVERIFY(BackgroundFileWriter::saveFileKeepBak(path, "one"));
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".bak")));   // nothing before
    QVERIFY(BackgroundFileWriter::saveFileKeepBak(path, "two"));
    QCOMPARE(slurp(path), QByteArray("two"));
    QCOMPARE(slurp(path + QStringLiteral(".bak")), QByteArray("one"));
    // an empty file is no backup: the good .bak stays
    put(path, {});
    QVERIFY(BackgroundFileWriter::saveFileKeepBak(path, "three"));
    QCOMPARE(slurp(path + QStringLiteral(".bak")), QByteArray("one"));
}

void tst_ConfigBackup::removeWithBakDropsBoth()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("t.json"));
    QVERIFY(BackgroundFileWriter::saveFileKeepBak(path, "one"));
    QVERIFY(BackgroundFileWriter::saveFileKeepBak(path, "two"));
    BackgroundFileWriter::instance().write(path, "three", {});   // queued: must not bring it back
    BackgroundFileWriter::instance().removeWithBak(path);
    QVERIFY(!BackgroundFileWriter::readFile(path));
    QVERIFY(!QFileInfo::exists(path));
    QVERIFY(!QFileInfo::exists(path + QStringLiteral(".bak")));
}

QTEST_MAIN(tst_ConfigBackup)
#include "tst_ConfigBackup.moc"
