/// @file tst_FolderMounts.cpp
/// @brief Folder mounts as their own drive; which file system types are polled.

#include "TestHelpers.h"

#include "files/SharedDirWatcher.h"

#include "transfer/UploadDiskIOThread.h"
#include "utils/DiskLoadLimiter.h"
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
    void aDetectedLocalMountKeepsTheWatch();
    void aRealRemoteMountIsPolled();
};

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

QTEST_GUILESS_MAIN(tst_FolderMounts)
#include "tst_FolderMounts.moc"
