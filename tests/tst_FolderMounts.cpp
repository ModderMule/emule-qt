/// @file tst_FolderMounts.cpp
/// @brief Folder mounts as their own drive; which file system types are polled.

#include "TestHelpers.h"

#include "files/SharedDirWatcher.h"

#include "transfer/UploadDiskIOThread.h"
#include "utils/DiskLoadLimiter.h"
#include "utils/DriveTable.h"
#include "utils/FolderList.h"
#include "utils/FolderMounts.h"
#include "utils/PathUtils.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;

class tst_FolderMounts : public QObject {
    Q_OBJECT

private slots:
    void cleanup() { clearFolderMounts(); }
    void remoteTypes_data();
    void remoteTypes();
    void innermostMountWins();
    void aMountMatchesWholeNamesOnly();
    void windowsPathsCompareWithoutCase();
    void aListedFolderIsItsOwnDrive();
    void aListedFolderIsPolled();
    void aFileOnASlowDriveIsNotWaitedFor();
    void aSizeOnASlowDriveComesLater();
    void aDetectedLocalMountKeepsTheWatch();
    void aRealRemoteMountIsPolled();
    void sharesOfOneNasAreOneDrive();
    void shareHosts_data();
    void shareHosts();
    void mountInfoFindsTheDrives();
    void theLaterMountCoversTheOther();
    void realSharesOfOneNasAreOneDrive();
};

namespace {
QString driveAt(const QList<DriveMount>& mounts, const char* path)
{
    const DriveMount* m = mountHolding(mounts, QString::fromLatin1(path));
    return m ? m->drive : QString();
}
}

void tst_FolderMounts::remoteTypes_data()
{
    QTest::addColumn<QByteArray>("type");
    QTest::addColumn<bool>("remote");
    QTest::newRow("nfs") << QByteArray("nfs") << true;
    QTest::newRow("smbfs") << QByteArray("smbfs") << true;
    QTest::newRow("linux rclone") << QByteArray("fuse.rclone") << true;
    QTest::newRow("linux s3fs") << QByteArray("fuse.s3fs") << true;
    QTest::newRow("gvfs") << QByteArray("fuse.gvfsd-fuse") << true;
    QTest::newRow("sshfs") << QByteArray("fuse.sshfs") << true;
    QTest::newRow("macfuse") << QByteArray("macfuse") << true;
    QTest::newRow("osxfuse") << QByteArray("osxfuse") << true;
    QTest::newRow("windows rclone") << QByteArray("rclone") << true;
    QTest::newRow("windows rclone upper") << QByteArray("RCLONE") << true;
    QTest::newRow("winfsp fuse") << QByteArray("FUSE-sshfs") << true;
    QTest::newRow("mergerfs local") << QByteArray("fuse.mergerfs") << false;
    QTest::newRow("gocryptfs local") << QByteArray("fuse.gocryptfs") << false;
    QTest::newRow("ntfs-3g fuseblk") << QByteArray("fuseblk") << false;
    QTest::newRow("ext4") << QByteArray("ext4") << false;
    QTest::newRow("apfs") << QByteArray("apfs") << false;
    QTest::newRow("ntfs") << QByteArray("NTFS") << false;
    QTest::newRow("empty") << QByteArray() << false;
}

void tst_FolderMounts::remoteTypes()
{
    QFETCH(QByteArray, type);
    QFETCH(bool, remote);
    QCOMPARE(remoteFileSystemType(type), remote);
}

void tst_FolderMounts::innermostMountWins()
{
    const QList<FolderMount> mounts{{QStringLiteral("/mnt/cloud"), "fuse.rclone", true},
                                    {QStringLiteral("/mnt/cloud/inner"), "fuse.s3fs", true}};
    QCOMPARE(folderMountIn(mounts, QStringLiteral("/mnt/cloud/inner/a.mkv"), true)->root,
             QStringLiteral("/mnt/cloud/inner"));
    QCOMPARE(folderMountIn(mounts, QStringLiteral("/mnt/cloud/b"), true)->root, QStringLiteral("/mnt/cloud"));
    QCOMPARE(folderMountIn(mounts, QStringLiteral("/mnt/cloud"), true)->root, QStringLiteral("/mnt/cloud"));
}

void tst_FolderMounts::aMountMatchesWholeNamesOnly()
{
    const QList<FolderMount> mounts{{QStringLiteral("/mnt/cloud"), {}, true}};
    QVERIFY(!folderMountIn(mounts, QStringLiteral("/mnt/cloud2/a"), true));
    QVERIFY(!folderMountIn(mounts, QStringLiteral("/mnt"), true));
    QVERIFY(folderMountIn(mounts, QStringLiteral("/mnt/cloud/"), true));
}

void tst_FolderMounts::windowsPathsCompareWithoutCase()
{
    const QList<FolderMount> mounts{{QStringLiteral("C:/Cloud"), "rclone", true}};
    QVERIFY(folderMountIn(mounts, QStringLiteral("c:/cloud/Movies"), false));
    QVERIFY(!folderMountIn(mounts, QStringLiteral("c:/cloud/Movies"), true));
    QVERIFY(!folderMountIn(mounts, QStringLiteral("C:/Clouds"), false));
    const QList<FolderMount> root{{QStringLiteral("X:/"), "rclone", true}};
    QVERIFY(folderMountIn(root, QStringLiteral("x:/a"), false));
}

void tst_FolderMounts::aListedFolderIsItsOwnDrive()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString cloud = tmp.path() + QStringLiteral("/cloud");
    QVERIFY(QDir().mkpath(cloud + QStringLiteral("/sub")));
    const QString local = tmp.path() + QStringLiteral("/local");
    QVERIFY(QDir().mkpath(local));
    const QString file = cloud + QStringLiteral("/sub/a.bin");

    const QString driveBefore = UploadDiskIOThread::driveOf(file);
    QCOMPARE(driveBefore, UploadDiskIOThread::driveOf(local));

    setManualFolderMounts({QDir::toNativeSeparators(cloud) + QDir::separator(), QString(), cloud});
    const QString drive = UploadDiskIOThread::driveOf(file);
    QVERIFY(drive != driveBefore);
    QCOMPARE(drive, UploadDiskIOThread::driveOf(cloud));
    QCOMPARE(UploadDiskIOThread::driveOf(local), driveBefore);
    QVERIFY(DiskLoadLimiter::volumeKey(file) != DiskLoadLimiter::volumeKey(local));
    QCOMPARE(DiskLoadLimiter::volumeKey(file), DiskLoadLimiter::volumeKey(cloud + QStringLiteral("/sub")));
    QCOMPARE(cachedVolumeRoot(cloud + QStringLiteral("/sub")), QDir::cleanPath(cloud));

    setManualFolderMounts({});
    QCOMPARE(UploadDiskIOThread::driveOf(file), driveBefore);
}

void tst_FolderMounts::aFileOnASlowDriveIsNotWaitedFor()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("a.mkv"));
    // local disk: the answer at once
    QVERIFY(!cachedFileExists(path));

    // slow drive: taken as there until the pool has the answer
    setManualFolderMounts({tmp.path()});
    QVERIFY(onSlowVolume(path));
    QVERIFY(cachedFileExists(path));
    QTRY_VERIFY_WITH_TIMEOUT(!cachedFileExists(path), 5000);

    // back again: seen soon, not only after the 15 s of a "there"
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.close();
    QTRY_VERIFY_WITH_TIMEOUT(cachedFileExists(path), 6000);
    QVERIFY(!cachedFileExists(QString()));
}

void tst_FolderMounts::aSizeOnASlowDriveComesLater()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("a.mkv"));
    const auto write = [&path](qint64 size) {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.resize(size);
    };
    QCOMPARE(cachedFileSize(path).value_or(0), qint64(-1));
    QVERIFY(write(100));
    QCOMPARE(cachedFileSize(path).value_or(0), qint64(100));

    setManualFolderMounts({tmp.path()});
    QVERIFY(!cachedFileSize(path));
    QTRY_COMPARE_WITH_TIMEOUT(cachedFileSize(path).value_or(0), qint64(100), 5000);
    // remembered; a caller with a growing file asks more often
    QVERIFY(write(300));
    QCOMPARE(cachedFileSize(path).value_or(0), qint64(100));
    QTRY_COMPARE_WITH_TIMEOUT(cachedFileSize(path, 100).value_or(0), qint64(300), 5000);

    // gone counts for 2 s, then it is asked again: a drive back later is not told "gone" first
    QVERIFY(QFile::remove(path));
    QTRY_COMPARE_WITH_TIMEOUT(cachedFileSize(path, 100).value_or(0), qint64(-1), 5000);
    QTest::qWait(2100);
    QVERIFY(!cachedFileSize(path));
    QTRY_COMPARE_WITH_TIMEOUT(cachedFileSize(path).value_or(0), qint64(-1), 1500);
}

void tst_FolderMounts::aListedFolderIsPolled()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    QVERIFY(!isOnNetworkShare(tmp.path()));
    setManualFolderMounts({tmp.path()});
    QVERIFY(isOnNetworkShare(tmp.path()));
    QVERIFY(isOnNetworkShare(tmp.path() + QStringLiteral("/x")));
}

void tst_FolderMounts::aDetectedLocalMountKeepsTheWatch()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    addDetectedFolderMount({tmp.path(), "ntfs", false});
    QVERIFY(!isOnNetworkShare(tmp.path()));
    QCOMPARE(UploadDiskIOThread::driveOf(tmp.path() + QStringLiteral("/f")),
             QStringLiteral("mount:") + QDir::cleanPath(tmp.path()));
}

/// Live: EMULE_TEST_REMOTE_DIR = a real cloud/network mount (rclone, macFUSE,
/// mount_webdav...). Optional EMULE_TEST_REMOTE_BACKING = where a file can be added
/// so it shows up in the mount (the server side, or the mount itself if writable).
void tst_FolderMounts::aRealRemoteMountIsPolled()
{
    const QString dir = qEnvironmentVariable("EMULE_TEST_REMOTE_DIR");
    if (dir.isEmpty())
        QSKIP("set EMULE_TEST_REMOTE_DIR to a mounted cloud folder");
    const QByteArray type = QStorageInfo(dir).fileSystemType();
    qInfo("mount type: %s", type.constData());
    QVERIFY2(isOnNetworkShare(dir), type.constData());
    QVERIFY(UploadDiskIOThread::driveOf(dir + QStringLiteral("/f"))
            != UploadDiskIOThread::driveOf(QDir::homePath() + QStringLiteral("/f")));

    SharedDirWatcher watcher;
    watcher.setTimings(100, 1000, 1000);
    QSignalSpy changed(&watcher, &SharedDirWatcher::directoryChanged);
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());
    QCOMPARE(watcher.polledRoots(), QStringList{dir});

    const QString backing = qEnvironmentVariable("EMULE_TEST_REMOTE_BACKING");
    if (backing.isEmpty())
        return;
    QTest::qWait(1500);   // first listing taken
    changed.clear();
    const QString name = QStringLiteral("added-%1.bin").arg(QDateTime::currentMSecsSinceEpoch());
    QFile f(backing + u'/' + name);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(4096, 'x'));
    f.close();
    QTRY_VERIFY_WITH_TIMEOUT(changed.count() > 0, 30000);
    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(dir + u'/' + name), 30000);
    QFile::remove(backing + u'/' + name);
}

void tst_FolderMounts::sharesOfOneNasAreOneDrive()
{
    const auto share = [](const char* path, const char* source) {
        const QString src = QString::fromLatin1(source);
        return DriveMount{QString::fromLatin1(path), src, "smbfs", {}, src};
    };
    QList<DriveMount> mounts{share("/mnt/nas4/Movies", "//me@nas4/Movies"), share("/mnt/nas4/Books", "//me@nas4/Books"),
                             share("/mnt/nas4/Usb", "//me@nas4/Usb"), share("/mnt/nas8/Movies", "//me@nas8/Movies"),
                             share("/mnt/nas4/Down", "//me@nas4/Down")};
    const QHash<QString, quint64> totals{{mounts[0].path, 1000}, {mounts[1].path, 1000}, {mounts[2].path, 50},
                                         {mounts[3].path, 1000}};   // Down: did not answer
    groupShares(mounts, [&](const DriveMount& m) { return totals.value(m.path); });
    QCOMPARE(driveAt(mounts, "/mnt/nas4/Movies/a.mkv"), QStringLiteral("//me@nas4/Books"));
    QCOMPARE(driveAt(mounts, "/mnt/nas4/Books"), QStringLiteral("//me@nas4/Books"));
    QCOMPARE(driveAt(mounts, "/mnt/nas4/Usb/x"), QStringLiteral("//me@nas4/Usb"));      // another array
    QCOMPARE(driveAt(mounts, "/mnt/nas8/Movies/x"), QStringLiteral("//me@nas8/Movies"));  // another NAS
    QCOMPARE(driveAt(mounts, "/mnt/nas4/Down/x"), QStringLiteral("//me@nas4/Down"));
}

void tst_FolderMounts::shareHosts_data()
{
    QTest::addColumn<QByteArray>("type");
    QTest::addColumn<QString>("source");
    QTest::addColumn<QString>("host");
    const auto row = [](const char* name, const char* type, const char* source, const char* host) {
        QTest::newRow(name) << QByteArray(type) << QString::fromLatin1(source) << QString::fromLatin1(host);
    };
    row("macOS smb", "smbfs", "//me@NAS4/Movies", "nas4");
    row("macOS bonjour", "smbfs", "//me@nas4._smb._tcp.local/Movies", "nas4");
    row("linux cifs", "cifs", "//192.168.1.5/share/sub", "192.168.1.5");
    row("linux nfs", "nfs4", "nas.local:/export/movies", "nas");
    row("linux nfs ipv6", "nfs4", "[fd00::5]:/export", "[fd00::5]");
    row("windows", "cifs", "\\\\nas\\movies", "nas");
    row("windows webdav", "cifs", "\\\\cloud@ssl\\davwwwroot", "cloud@ssl");
    row("windows rclone", "cifs", "\\\\server\\gdrive", "");
    row("rclone nfsmount", "nfs", "localhost:/", "");
    row("rclone fuse", "fuse.rclone", "gdrive:/", "");
    row("disk", "ext4", "/dev/sda1", "");
}

void tst_FolderMounts::shareHosts()
{
    QFETCH(QByteArray, type);
    QFETCH(QString, source);
    QFETCH(QString, host);
    QCOMPARE(shareHostOf({QStringLiteral("/m"), source, type, {}, {}}), host);
}

void tst_FolderMounts::mountInfoFindsTheDrives()
{
    const QByteArray text =
        "22 1 8:2 / / rw,relatime shared:1 - ext4 /dev/sda2 rw\n"
        "30 22 8:17 / /mnt/usb\\040disk rw master:3 shared:5 - ext4 /dev/sdb1 rw\n"
        "31 22 0:40 / /media/me/btr rw - btrfs /dev/sdb2 rw,subvol=/\n"
        "32 22 0:41 / /mnt/tank/movies rw - zfs tank/movies rw\n"
        "33 22 0:42 / /mnt/tank/books rw - zfs tank/books rw\n"
        "34 22 0:43 / /mnt/nas rw - autofs systemd-1 rw\n"
        "35 34 0:44 / /mnt/nas rw - cifs //nas/movies rw\n"
        "36 22 0:45 / /run/media/me/x rw - fuse.rclone gdrive: rw\n";
    QList<DriveMount> mounts = parseMountInfo(text);
    QCOMPARE(mounts.size(), 8);
    const auto diskOf = [](const QByteArray& dev) {
        if (dev == "8:2")
            return QStringLiteral("sda");
        return dev == "8:17" || dev == "/dev/sdb2" ? QStringLiteral("sdb") : QString();
    };
    for (DriveMount& m : mounts)
        m.drive = linuxDriveOf(m, diskOf);
    sortMounts(mounts);
    QCOMPARE(driveAt(mounts, "/home/me/a"), QStringLiteral("sda"));
    QCOMPARE(driveAt(mounts, "/mnt/usb disk/a"), QStringLiteral("sdb"));
    QCOMPARE(driveAt(mounts, "/media/me/btr/a"), QStringLiteral("sdb"));
    QCOMPARE(driveAt(mounts, "/mnt/tank/movies/a"), QStringLiteral("zfs:tank"));
    QCOMPARE(driveAt(mounts, "/mnt/tank/books/a"), QStringLiteral("zfs:tank"));
    QCOMPARE(driveAt(mounts, "/mnt/nas/a"), QStringLiteral("dev:0:44"));   // the share, not autofs
    QCOMPARE(driveAt(mounts, "/mnt/nasty/a"), QStringLiteral("sda"));
    QCOMPARE(driveAt(mounts, "/run/media/me/x/a"), QStringLiteral("dev:0:45"));
}

void tst_FolderMounts::theLaterMountCoversTheOther()
{
    QList<DriveMount> mounts;
    for (int i = 0; i < 40; ++i)   // enough that an unstable sort would mix them
        mounts.append({QStringLiteral("/mnt/nas"), {}, {}, {}, QString::number(i)});
    sortMounts(mounts);
    QCOMPARE(driveAt(mounts, "/mnt/nas/a"), QStringLiteral("39"));
}

/// Live: EMULE_TEST_NAS_SHARES = mounted shares of one array of one NAS, ';' between them.
void tst_FolderMounts::realSharesOfOneNasAreOneDrive()
{
    const QStringList dirs = qEnvironmentVariable("EMULE_TEST_NAS_SHARES").split(u';', Qt::SkipEmptyParts);
    if (dirs.size() < 2)
        QSKIP("set EMULE_TEST_NAS_SHARES to two or more mounted shares of one NAS");
    const QString drive = UploadDiskIOThread::driveOf(dirs.first() + QStringLiteral("/f"));
    qInfo("drive: %s", qPrintable(drive));
    QVERIFY(drive != UploadDiskIOThread::driveOf(QDir::homePath()));
    for (const QString& dir : dirs) {
        QCOMPARE(UploadDiskIOThread::driveOf(dir + QStringLiteral("/f")), drive);
        QCOMPARE(DiskLoadLimiter::volumeKey(dir + QStringLiteral("/f")), drive);
    }
}

QTEST_GUILESS_MAIN(tst_FolderMounts)
#include "tst_FolderMounts.moc"
