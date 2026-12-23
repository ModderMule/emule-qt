/// @file tst_ConfigBackup.cpp
/// @brief ConfigBackup (#268) and BackgroundFileWriter's .bak keeping (#264).

#include "TestHelpers.h"

#include "app/ConfigBackup.h"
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
    QVERIFY(!ConfigBackup::skipped(QStringLiteral("clients.met.bak")));
    QVERIFY(!ConfigBackup::skipped(QStringLiteral("logins.yml")));
    QVERIFY(!ConfigBackup::skipped(QStringLiteral("ed3k/resolver.json")));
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
