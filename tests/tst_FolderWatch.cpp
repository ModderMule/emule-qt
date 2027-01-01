/// @file tst_FolderWatch.cpp
/// @brief Lost drives (DriveWatch), folder states and the look for keys and passwords
/// before folders are shared (#371).

#include "TestHelpers.h"

#include "files/ShareScan.h"
#include "prefs/Preferences.h"
#include "utils/DriveWatch.h"
#include "utils/FolderList.h"

#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <memory>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

using namespace eMule;

namespace {

void touch(const QString& path)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("x");
}

#ifdef Q_OS_WIN
const QString kDrive = QStringLiteral("X:/");
#else
const QString kDrive = QStringLiteral("/Volumes/EmuleTestDrive");
#endif

QString onDrive(const QString& sub)
{
    return QDir(kDrive).filePath(sub);
}

} // namespace

class TestFolderWatch : public QObject {
    Q_OBJECT

private slots:
    void topFoldersDropsSubfolders();
    void driveByName();
    void oneNoticePerLostDrive();
    void oneMissIsNoLoss();
    void mountInsideASharedFolder();
    void noAnswerIsALoss();
    void presentFolderIsNotGone();
    void folderStatusOfThisDisk();
    void sensitiveNames();
    void scanCountsAndLists();
    void secretsAreExcludedByDefault();
};

void TestFolderWatch::topFoldersDropsSubfolders()
{
    QCOMPARE(DriveWatch::topFolders({QStringLiteral("/a/b/c"), QStringLiteral("/a/b"), QStringLiteral("/a/bc"),
                                     QString(), QStringLiteral("/a/b/")}),
             (QStringList{QStringLiteral("/a/b"), QStringLiteral("/a/bc")}));
}

void TestFolderWatch::driveByName()
{
#ifdef Q_OS_WIN
    QCOMPARE(DriveWatch::driveByName(QStringLiteral("d:/media/x")), QStringLiteral("D:/"));
    QCOMPARE(DriveWatch::driveByName(QStringLiteral("\\\\nas\\media\\x")), QStringLiteral("//nas/media"));
    QCOMPARE(DriveWatch::driveByName(QStringLiteral("//NAS/Media/y")), QStringLiteral("//nas/media"));
#else
    QCOMPARE(DriveWatch::driveByName(QStringLiteral("/Volumes/WD/x/y")), QStringLiteral("/Volumes/WD"));
    QCOMPARE(DriveWatch::driveByName(QStringLiteral("/mnt/nas/x")), QStringLiteral("/mnt/nas"));
    QCOMPARE(DriveWatch::driveByName(QStringLiteral("/run/media/bob/USB/x")), QStringLiteral("/run/media/bob/USB"));
    QCOMPARE(DriveWatch::driveByName(QStringLiteral("/home/bob/x")), QString());
    QCOMPARE(DriveWatch::driveByName(QStringLiteral("/mnt")), QString());
#endif
}

void TestFolderWatch::oneNoticePerLostDrive()
{
    DriveWatch watch([] {
        return QStringList{onDrive(QStringLiteral("in")), onDrive(QStringLiteral("share")),
                           onDrive(QStringLiteral("share/sub")), QDir::homePath()};
    });
    auto gone = std::make_shared<std::atomic_bool>(true);
    // on Windows the home folder is on a drive too: that one stays
    watch.setProbeForTests([gone](const QString& folder, const QString&) { return *gone && folder.startsWith(kDrive); });
    watch.setTimesForTests(1, 60'000);
    QSignalSpy lost(&watch, &DriveWatch::lost);
    QSignalSpy back(&watch, &DriveWatch::back);

    watch.look();
    QTRY_COMPARE(lost.size(), 1);
    QCOMPARE(lost.at(0).at(0).toString(), kDrive);
    QCOMPARE(lost.at(0).at(1).toStringList(),
             (QStringList{onDrive(QStringLiteral("in")), onDrive(QStringLiteral("share"))}));
    QVERIFY(watch.isLost(onDrive(QStringLiteral("share/sub/deep"))));
    QVERIFY(!watch.isLost(QDir::homePath()));

    // still gone: no second notice
    for (int i = 0; i < 3; ++i) {
        watch.look();
        QTest::qWait(20);
    }
    QCOMPARE(lost.size(), 1);

    *gone = false;
    watch.look();
    QTRY_COMPARE(back.size(), 1);
    QVERIFY(!watch.isLost(onDrive(QStringLiteral("share"))));

    // lost again: told again
    *gone = true;
    watch.look();
    QTRY_COMPARE(lost.size(), 2);
}

void TestFolderWatch::oneMissIsNoLoss()
{
    DriveWatch watch([] { return QStringList{onDrive(QStringLiteral("in"))}; });
    auto asked = std::make_shared<std::atomic_int>(0);
    watch.setProbeForTests([asked](const QString&, const QString&) { return (*asked)++ == 0; });
    watch.setTimesForTests(1, 60'000);
    QSignalSpy lost(&watch, &DriveWatch::lost);
    watch.look();
    QTRY_VERIFY(*asked >= 2);
    QTest::qWait(50);
    QCOMPARE(lost.size(), 0);
}

void TestFolderWatch::mountInsideASharedFolder()
{
    // ~/media is shared and a NAS is mounted below it
    auto mounts = std::make_shared<QStringList>(QStringList{QStringLiteral("/home/bob/media/nas"), QStringLiteral("/other")});
    DriveWatch watch([] {
        return QStringList{QStringLiteral("/home/bob/media"), QStringLiteral("/home/bob/media/nas/films"),
                           QStringLiteral("/home/bob/media/nas/films/new")};
    });
    watch.setMountsForTests([mounts] { return *mounts; });
    auto gone = std::make_shared<std::atomic_bool>(false);
    auto asked = std::make_shared<std::atomic_int>(0);
    watch.setProbeForTests([gone, asked](const QString&, const QString& mount) {
        ++*asked;
        return *gone && mount == QLatin1String("/home/bob/media/nas");
    });
    watch.setTimesForTests(1, 60'000);
    QSignalSpy lost(&watch, &DriveWatch::lost);
    watch.look();
    QTRY_COMPARE(int(*asked), 1);   // only the drive in use
    QTest::qWait(20);
    *gone = true;
    mounts->clear();   // unmounted: still remembered
    watch.look();
    QTRY_COMPARE(lost.size(), 1);
    QCOMPARE(lost.at(0).at(0).toString(), QStringLiteral("/home/bob/media/nas"));
    QCOMPARE(lost.at(0).at(1).toStringList(), QStringList{QStringLiteral("/home/bob/media/nas/films")});
    QVERIFY(!watch.isLost(QStringLiteral("/home/bob/media/x")));
}

void TestFolderWatch::noAnswerIsALoss()
{
    DriveWatch watch([] { return QStringList{onDrive(QStringLiteral("in"))}; });
    auto hold = std::make_shared<QSemaphore>();
    auto asked = std::make_shared<std::atomic_int>(0);
    watch.setProbeForTests([hold, asked](const QString&, const QString&) {
        ++*asked;
        hold->acquire();
        return false;
    });
    watch.setTimesForTests(1, 30);
    QSignalSpy lost(&watch, &DriveWatch::lost);
    QSignalSpy back(&watch, &DriveWatch::back);
    watch.look();
    QTRY_COMPARE(int(*asked), 1);
    QTest::qWait(50);
    watch.look();
    QCOMPARE(lost.size(), 1);
    watch.look();
    QCOMPARE(int(*asked), 1);   // one worker per drive, not one per look
    QCOMPARE(lost.size(), 1);
    hold->release();
    QTRY_COMPARE(back.size(), 1);
}

void TestFolderWatch::presentFolderIsNotGone()
{
    QTemporaryDir dir;
    QVERIFY(!DriveWatch::driveGone(dir.path(), {}));
    QVERIFY(!DriveWatch::driveGone(dir.filePath(QStringLiteral("not made yet")), {}));
#ifndef Q_OS_WIN
    // was a mount point of its own, now an ordinary folder: the share is unmounted
    const QString mount = dir.path() + QStringLiteral("/nas-that-was-mounted-with-a-long-name");
    QDir().mkpath(mount);
    QVERIFY(DriveWatch::driveGone(mount + QStringLiteral("/x"), mount));
#endif
#ifdef Q_OS_MACOS
    QVERIFY(DriveWatch::driveGone(QStringLiteral("/Volumes/EmuleTestDrive/x"), {}));
#endif
}

void TestFolderWatch::folderStatusOfThisDisk()
{
    QTemporaryDir dir;
    const FolderStatus fine = folderStatus(dir.path());
    QCOMPARE(fine.state, PathState::Folder);
    QVERIFY(fine.readable && fine.writable);
    QVERIFY(fine.free && *fine.free > 0);
    touch(dir.filePath(QStringLiteral("f")));
    QCOMPARE(folderStatus(dir.filePath(QStringLiteral("f"))).state, PathState::File);
    QCOMPARE(folderStatus(dir.filePath(QStringLiteral("gone"))).state, PathState::Missing);
#ifdef Q_OS_MACOS
    QCOMPARE(folderStatus(QStringLiteral("/Volumes/EmuleTestDrive/x")).state, PathState::Offline);
#endif
#ifdef Q_OS_WIN
    const QString denied = dir.filePath(QStringLiteral("denied"));
    QDir().mkpath(denied);
    const QString native = QDir::toNativeSeparators(denied);
    const QString everyone = QStringLiteral("*S-1-1-0");
    QCOMPARE(QProcess::execute(QStringLiteral("icacls"), {native, QStringLiteral("/deny"), everyone + QStringLiteral(":(WD)")}), 0);
    const FolderStatus noWrite = folderStatus(denied);
    QCOMPARE(QProcess::execute(QStringLiteral("icacls"), {native, QStringLiteral("/remove:d"), everyone}), 0);
    QVERIFY(noWrite.readable && !noWrite.writable);
    QVERIFY(folderStatus(denied).writable);
#endif
#ifdef Q_OS_UNIX
    if (geteuid() == 0)
        QSKIP("root may write anywhere");
    const QString locked = dir.filePath(QStringLiteral("locked"));
    QDir().mkpath(locked);
    QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
    const FolderStatus ro = folderStatus(locked);
    QVERIFY(ro.readable && !ro.writable);
    QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
#endif
}

void TestFolderWatch::sensitiveNames()
{
    for (const char* name : {"server.pem", "WALLET.DAT", "passwords.txt", "Passwords 2026.xlsx", "id_rsa", "vault.kdbx",
                             "prod.env", "my.key", "BitLocker Recovery Key 12.TXT"})
        QVERIFY2(isSensitiveName(QLatin1StringView(name)), name);
    for (const char* name : {"movie.mkv", "Password.2019.1080p.mkv", "passwords.mp3", "my wallet.dat.jpg", "id_rsa.pub",
                             "environment.txt", "the passwords.txt"})
        QVERIFY2(!isSensitiveName(QLatin1StringView(name)), name);
}

void TestFolderWatch::scanCountsAndLists()
{
    QTemporaryDir dir;
    const QString root = dir.path();
    for (const char* name : {"movie.mkv", "a/cert.pem", "a/id_rsa", "a/x.part", "b/readme.txt", "c/passwords.txt"})
        touch(root + u'/' + QLatin1StringView(name));
    const QStringList dirs{root, root + QStringLiteral("/a"), root + QStringLiteral("/b")};   // not c

    ShareScan scan = scanShareFolders(dirs, Preferences::defaultSkippedShareExtensions(), {});
    QCOMPARE(scan.files, 3);   // id_rsa is excluded, .part never shared
    QCOMPARE(scan.sensitive, 1);
    QCOMPARE(scan.listed, QStringList{root + QStringLiteral("/a/cert.pem")});
    QVERIFY(!scan.cut);

    // taken off the exclusion list: warned about instead
    scan = scanShareFolders(dirs, {}, {});
    QCOMPARE(scan.files, 4);
    QCOMPARE(scan.sensitive, 2);

    scan = scanShareFolders({root + QStringLiteral("/b"), root + QStringLiteral("/gone")}, {}, {});
    QCOMPARE(scan.files, 1);
    QCOMPARE(scan.sensitive, 0);
}

void TestFolderWatch::secretsAreExcludedByDefault()
{
    const QStringList list = Preferences::defaultSkippedShareExtensions();
    QCOMPARE(Preferences::normalizedExtensions(list), list);
    for (const char* name : {"id_rsa", "id_ed25519", "Vault.KDBX", "server.ppk", ".env"})
        QVERIFY2(Preferences::hasSkippedExtension(QLatin1StringView(name), list), name);
    QVERIFY(!Preferences::hasSkippedExtension(QStringLiteral("talk.key"), list));   // Keynote
    QVERIFY(Preferences::inSkippedFolder(QStringLiteral("/home/bob/.ssh"), list));
    QVERIFY(Preferences::inSkippedFolder(QStringLiteral("/home/bob/.gnupg/private-keys-v1.d"), list));
}

QTEST_GUILESS_MAIN(TestFolderWatch)
#include "tst_FolderWatch.moc"
