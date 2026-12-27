#include <QElapsedTimer>
#include <QProcess>
#include <QScopeGuard>
#include <QStorageInfo>
#include <QTest>

#include "TestHelpers.h"
#include "utils/FileRelocate.h"
#include "utils/FolderList.h"
#include "utils/OpenLocalPath.h"
#include "utils/PathUtils.h"
#include "utils/SafeRemove.h"

#include <QTemporaryDir>

#include <memory>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

/// @brief Tests for PathUtils.h path utility functions.
class PathUtilsTest : public QObject {
    Q_OBJECT

private slots:
    // UNC share roots for the folder trees (#213)
    void uncShareRoot_parsesBothSeparators()
    {
        using eMule::uncShareRoot;
        QCOMPARE(uncShareRoot(QStringLiteral("\\\\nas\\media\\Movies")), QStringLiteral("//nas/media"));
        QCOMPARE(uncShareRoot(QStringLiteral("//nas/media/")), QStringLiteral("//nas/media"));
        QCOMPARE(uncShareRoot(QStringLiteral(" //nas/media ")), QStringLiteral("//nas/media"));
        QVERIFY(uncShareRoot(QStringLiteral("//nas")).isEmpty());
        QVERIFY(uncShareRoot(QStringLiteral("//nas/")).isEmpty());
        QVERIFY(uncShareRoot(QStringLiteral("\\\\?\\C:\\long")).isEmpty());
        QVERIFY(uncShareRoot(QStringLiteral("\\\\.\\pipe\\x")).isEmpty());
        QVERIFY(uncShareRoot(QStringLiteral("C:/Users")).isEmpty());
        QVERIFY(uncShareRoot(QStringLiteral("/home/me")).isEmpty());
    }

    void uncShareRoots_distinctAndSorted()
    {
        const QStringList dirs{QStringLiteral("//srv/b/x"), QStringLiteral("C:/share"), QStringLiteral("//SRV/B/y"),
                               QStringLiteral("//srv/a")};
        QCOMPARE(eMule::uncShareRoots(dirs), (QStringList{QStringLiteral("//srv/a"), QStringLiteral("//srv/b")}));
        QCOMPARE(eMule::uncLabel(QStringLiteral("//srv/a")), QStringLiteral("\\\\srv\\a"));
    }

    void isDriveRoot_onlyDriveLetters()
    {
        QVERIFY(eMule::isDriveRoot(QStringLiteral("C:/")));
        QVERIFY(eMule::isDriveRoot(QStringLiteral("d:")));
        QVERIFY(!eMule::isDriveRoot(QStringLiteral("/")));
        QVERIFY(!eMule::isDriveRoot(QStringLiteral("C:/Users")));
        QVERIFY(!eMule::isDriveRoot(QStringLiteral("//nas/a")));
    }

    // main-thread stat goes to the pool for these
    void onSlowVolume_windowsDriveTypes()
    {
#ifdef Q_OS_WIN
        QVERIFY(!eMule::onSlowVolume(QString()));
        QVERIFY(eMule::onSlowVolume(QStringLiteral("//nas/media/Movies")));
        QVERIFY(eMule::onSlowVolume(QStringLiteral("\\\\nas\\media")));
        // every drive letter as the drive table has it
        const DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(mask & (1u << i)))
                continue;
            const QChar letter(u'A' + i);
            const UINT type = GetDriveTypeW(QStringLiteral("%1:\\").arg(letter).toStdWString().c_str());
            const bool slow = type == DRIVE_REMOTE || type == DRIVE_REMOVABLE || type == DRIVE_CDROM;
            QCOMPARE(eMule::onSlowVolume(QStringLiteral("%1:/some/dir").arg(letter)), slow);
        }
        QVERIFY(!eMule::onSlowVolume(QDir::tempPath()));
#else
        QSKIP("drive types are Windows only");
#endif
    }

    // temp dir of a new download / a "Move to": the one on the disk of its final folder
    void tempDirForDest_sameDiskExactAndFallback()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString a = tmp.filePath(QStringLiteral("a"));
        const QString b = tmp.filePath(QStringLiteral("b"));
        QVERIFY(QDir().mkpath(a) && QDir().mkpath(b));
#ifdef Q_OS_WIN
        // "/Volumes/…" is on the current drive here: an unused drive letter is the gone disk
        QString goneRoot;
        for (char d = 'Z'; d >= 'D' && goneRoot.isEmpty(); --d)
            if (const QString r = QStringLiteral("%1:/").arg(QLatin1Char(d)); !QFileInfo::exists(r))
                goneRoot = r + QStringLiteral("NoSuchDisk_emuleqt_test");
        if (goneRoot.isEmpty())
            QSKIP("no free drive letter");
#else
        const QString goneRoot = QStringLiteral("/Volumes/NoSuchDisk_emuleqt_test");
#endif
        const QString gone = goneRoot + QStringLiteral("/Temp");

        QVERIFY(eMule::tempDirForDest({}, a).isEmpty());
        QCOMPARE(eMule::tempDirForDest({gone}, a), gone);   // nothing to choose
        // same disk: list order; a dest folder not made yet is asked by its parent
        QCOMPARE(eMule::tempDirForDest({gone, a, b}, tmp.filePath(QStringLiteral("in/new/pkg"))), a);
        QCOMPARE(eMule::tempDirOnVolumeOf({a, b}, b), b);   // the folder itself first
        QVERIFY(eMule::tempDirOnVolumeOf({a, b}, gone).isEmpty());
        // dest on a missing disk: first temp dir whose disk is there
        QCOMPARE(eMule::tempDirForDest({gone, b}, goneRoot + QStringLiteral("/In")), b);
    }

    void tempDirForDest_otherDiskNotTaken()
    {
#if defined(Q_OS_UNIX)
        if (QStorageInfo(QStringLiteral("/dev")).rootPath() != QStringLiteral("/dev"))
            QSKIP("/dev is no mount here");
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        if (QStorageInfo(tmp.path()).rootPath() == QStringLiteral("/dev"))
            QSKIP("temp dir on /dev");
        const QString dev = QStringLiteral("/dev/emuleqt-no-such-temp");
        QCOMPARE(eMule::tempDirForDest({dev, tmp.path()}, tmp.filePath(QStringLiteral("in"))), tmp.path());
        QCOMPARE(eMule::tempDirForDest({tmp.path(), dev}, QStringLiteral("/dev/emuleqt-in")), dev);
        QVERIFY(eMule::tempDirOnVolumeOf({dev}, tmp.path()).isEmpty());
#else
        QSKIP("needs a second mount");
#endif
    }

    // a mounted volume answers from the mount table: a folder not made yet on it is present
    // and its root is the mount point, no stat of the (maybe busy) disk
    void volumeRootOfPath_mountedVolumeByName()
    {
#if defined(Q_OS_UNIX)
        if (QStorageInfo(QStringLiteral("/dev")).rootPath() != QStringLiteral("/dev"))
            QSKIP("/dev is no mount here");
        const QString missing = QStringLiteral("/dev/emuleqt-no-such/deeper");
        QVERIFY(!eMule::volumeMissing(missing));
        QCOMPARE(eMule::volumeRootOfPath(missing), QStringLiteral("/dev"));
        QCOMPARE(eMule::volumeRootOfPath(QStringLiteral("/dev")), QStringLiteral("/dev"));
        // a name that only starts like the mount point is not on it
        QVERIFY(eMule::volumeRootOfPath(QStringLiteral("/devices-emuleqt-none")) != QStringLiteral("/dev"));
#else
        QSKIP("needs a mount table");
#endif
    }

    // FileRelocate (#187)
    void relocateFile_renamesAndReplacesTheTarget()
    {
        QTemporaryDir tmp;
        const QString src = tmp.filePath(QStringLiteral("a/x.part"));
        const QString dst = tmp.filePath(QStringLiteral("b/x.part"));
        QDir().mkpath(tmp.filePath(QStringLiteral("a")));
        QFile f(src);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("data");
        f.close();
        bool renamed = false;
        std::atomic<int> permille{0};
        QCOMPARE(eMule::relocateFile(src, dst, 0, false, &renamed, 0, &permille), QString());
        QVERIFY(renamed);
        QCOMPARE(permille.load(), 1000);   // a rename is done at once (the bar's 100 %)
        QVERIFY(!QFile::exists(src));
        QFile g(dst);
        QVERIFY(g.open(QIODevice::ReadOnly));
        QCOMPARE(g.readAll(), QByteArray("data"));
        QVERIFY(!eMule::relocateFile(src, dst, 0, false).isEmpty());   // gone: refused
    }

    void relocateDir_movesTheTreeOrCreatesAnEmptyOne()
    {
        QTemporaryDir tmp;
        const QString from = tmp.filePath(QStringLiteral("job"));
        QDir().mkpath(from + QStringLiteral("/sub"));
        QFile f(from + QStringLiteral("/sub/f.bin"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("x");
        f.close();
        const QString to = tmp.filePath(QStringLiteral("other/job"));
        std::atomic<int> permille{0};
        QCOMPARE(eMule::relocateDir(from, to, 0, &permille), QString());
        QCOMPARE(permille.load(), 1000);
        QVERIFY(QFile::exists(to + QStringLiteral("/sub/f.bin")));
        QVERIFY(!QFileInfo::exists(from));
        QVERIFY(!eMule::relocateDir(from + QStringLiteral("2"), to, 0).isEmpty());   // target exists
        QCOMPARE(eMule::relocateDir(tmp.filePath(QStringLiteral("none")), tmp.filePath(QStringLiteral("fresh")), 0), QString());
        QVERIFY(QFileInfo(tmp.filePath(QStringLiteral("fresh"))).isDir());
    }

    /// a reader opened shared does not keep a moved .part from being deleted (#187)
    void openReadShared_doesNotBlockDelete()
    {
        QTemporaryDir tmp;
        const QString path = tmp.filePath(QStringLiteral("001.part"));
        QFile w(path);
        QVERIFY(w.open(QIODevice::WriteOnly));
        w.write("data");
        w.close();
        QFile reader(path);
        QVERIFY(eMule::openReadShared(reader));
        QCOMPARE(reader.read(2), QByteArray("da"));
        QVERIFY(QFile::remove(path));
        reader.close();
        QVERIFY(!QFile::exists(path));
    }

    /// a file held without shared delete (Windows) goes once it is closed
    void removeWhenFree_retriesWhileHeld()
    {
        QTemporaryDir tmp;
        const QString path = tmp.filePath(QStringLiteral("002.part"));
        QFile w(path);
        QVERIFY(w.open(QIODevice::WriteOnly));
        w.write("data");
        w.close();
        auto holder = std::make_unique<QFile>(path);
        QVERIFY(holder->open(QIODevice::ReadOnly));   // plain QFile: no FILE_SHARE_DELETE
        const bool now = eMule::removeWhenFree(path);
#ifdef Q_OS_WIN
        QVERIFY(!now);
        QVERIFY(QFile::exists(path));
        holder.reset();
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(path), eMule::kRemoveRetryMs * 2);
#else
        QVERIFY(now);
        QVERIFY(!QFile::exists(path));
#endif
    }

    /// the folder pickers' listing (IPC ListFolders): visible folders only, by name; the
    /// tree walks a symlink loop once
    void folderList_subfoldersAndTree()
    {
        QTemporaryDir tmp;
        const QString root = tmp.path();
        for (const char* d : {"b/deep", "a", ".hidden/x"})
            QVERIFY(QDir().mkpath(root + u'/' + QLatin1StringView(d)));
        QFile file(root + QStringLiteral("/file.txt"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
#ifndef Q_OS_WIN
        QVERIFY(QFile::link(root + QStringLiteral("/b"), root + QStringLiteral("/b/deep/up")));
        // links to a file or nowhere are no folders (readdir: DT_LNK)
        QVERIFY(QFile::link(root + QStringLiteral("/file.txt"), root + QStringLiteral("/flink")));
        QVERIFY(QFile::link(root + QStringLiteral("/gone"), root + QStringLiteral("/dead")));
        QVERIFY(QFile::link(root + QStringLiteral("/file.txt"), root + QStringLiteral("/a/flink")));
#endif
        // NFC name back, as QDir hands it (APFS/HFS+ readdir may give NFD)
        const QString umlaut = QStringLiteral("c\u00E4");
        QVERIFY(QDir().mkpath(root + u'/' + umlaut));
        const QList<eMule::FolderEntry> rows = eMule::subfolders(root);
        QCOMPARE(rows.size(), 3);
        QCOMPARE(rows.at(0).label, QStringLiteral("a"));
        QVERIFY(!rows.at(0).hasSubfolders);
        QCOMPARE(rows.at(1).label, QStringLiteral("b"));
        QVERIFY(rows.at(1).hasSubfolders);
        QCOMPARE(QDir::cleanPath(rows.at(1).path), QDir::cleanPath(root + QStringLiteral("/b")));
        QCOMPARE(rows.at(2).label, umlaut);
        QCOMPARE(rows.at(2).path, root + u'/' + umlaut);

        const QStringList tree = eMule::folderTree(root + QStringLiteral("/b"));
        QVERIFY(tree.contains(QDir::cleanPath(root + QStringLiteral("/b"))));
        QVERIFY(tree.contains(QDir::cleanPath(root + QStringLiteral("/b/deep"))));
        QCOMPARE(tree.size(), 2);   // the link back up is walked no further
        QCOMPARE(eMule::folderTree(root, 1).size(), 1);
        QVERIFY(!eMule::folderRoots().isEmpty());

        // IPC CheckFolders: the shared tree's gone-folder overlay
        QCOMPARE(eMule::pathState(root + QStringLiteral("/a")), eMule::PathState::Folder);
        QCOMPARE(eMule::pathState(root + QStringLiteral("/file.txt")), eMule::PathState::File);
        QCOMPARE(eMule::pathState(root + QStringLiteral("/gone")), eMule::PathState::Missing);
    }

    void linuxMountRoots_likeAFileManager()
    {
        const QByteArray table =
            "/dev/sda2 / ext4 rw 0 0\n"
            "proc /proc proc rw 0 0\n"
            "tmpfs /run tmpfs rw 0 0\n"
            "/dev/sda1 /boot/efi vfat rw 0 0\n"
            "/dev/sda3 /home ext4 rw 0 0\n"
            "/dev/loop3 /snap/core22/1 squashfs ro 0 0\n"
            "/dev/sdb1 /media/bob/My\\040Stick vfat rw 0 0\n"
            "/dev/sdc1 /run/media/bob/Backup ext4 rw 0 0\n"
            "nas:/vol /mnt/nas nfs4 rw 0 0\n"
            "remote: /home/bob/cloud fuse.rclone rw 0 0\n"
            "gvfsd-fuse /run/user/1000/gvfs fuse.gvfsd-fuse rw 0 0\n"
            "/dev/sdd1 /downloads ext4 rw 0 0\n"   // container volume
            "overlay /var/lib/docker/x overlay rw 0 0\n"
            "/dev/sda2 /w/app.conf ext4 rw 0 0\n"     // file bind: dropped
            "nas:/vol /mnt/nas nfs4 rw 0 0\n"      // stacked: once
            "//nas2/Media /mnt/n2/Media cifs rw 0 0\n"
            "//nas/Media /mnt/n1/Media cifs rw 0 0\n";   // same share name, other NAS
        QStringList asked;
        const auto roots = eMule::linuxMountRoots(table, QStringLiteral("/home/bob"), [&asked](const QString& p) {
            asked.append(p);
            return !p.endsWith(QLatin1String(".conf"));
        });
        QVERIFY(!asked.contains(QStringLiteral("/mnt/nas")));   // network: never stat
        QStringList paths;
        for (const auto& e : roots)
            paths.append((e.server.isEmpty() ? QString() : e.server + u'>') + e.label + u'=' + e.path);
        // network shares last, under their server
        QCOMPARE(paths, (QStringList{QStringLiteral("Backup=/run/media/bob/Backup"),
                                     QStringLiteral("cloud=/home/bob/cloud"),
                                     QStringLiteral("downloads=/downloads"),
                                     QStringLiteral("GVfs=/run/user/1000/gvfs"),
                                     QStringLiteral("My Stick=/media/bob/My Stick"),
                                     QStringLiteral("nas>Media=/mnt/n1/Media"),
                                     QStringLiteral("nas>vol=/mnt/nas"),
                                     QStringLiteral("nas2>Media=/mnt/n2/Media")}));
    }

    void networkShare_bySource()
    {
        const auto ns = [](const char* type, const char* src) -> QString {
            const auto s = eMule::networkShare(QByteArray(type), QString::fromUtf8(src));
            return s.server + u'|' + s.share;
        };
        QCOMPARE(ns("smbfs", "//bob@dnas4/Container"), QStringLiteral("dnas4|Container"));
        QCOMPARE(ns("smbfs", "//WG;bob@nas.local/My%20Share"), QStringLiteral("nas.local|My Share"));
        QCOMPARE(ns("afpfs", "//bob@nas/Photos"), QStringLiteral("nas|Photos"));
        QCOMPARE(ns("cifs", "//nas/Media/sub"), QStringLiteral("nas|sub"));
        QCOMPARE(ns("nfs", "nas:/volume1/video"), QStringLiteral("nas|video"));
        QCOMPARE(ns("nfs4", "[fd00::2]:/export"), QStringLiteral("[fd00::2]|export"));
        QCOMPARE(ns("webdav", "https://nas.example:5006/dav/Media"), QStringLiteral("nas.example|Media"));
        QCOMPARE(ns("fuse.sshfs", "bob@box:/srv"), QStringLiteral("box|srv"));
        QCOMPARE(ns("smbfs", "//nas"), QStringLiteral("nas|nas"));
        // local and unknown types: no server
        QCOMPARE(ns("apfs", "/dev/disk3s1"), QStringLiteral("|"));
        QCOMPARE(ns("fuse.rclone", "remote:"), QStringLiteral("|"));
    }

    void testExecutablePath()
    {
        const QString path = eMule::executablePath();
        QVERIFY(!path.isEmpty());
        QVERIFY(QFile::exists(path));
    }

    void testExecutableDir()
    {
        const QString dir = eMule::executableDir();
        QVERIFY(!dir.isEmpty());
        QVERIFY(QDir(dir).exists());
    }

    void testEnsureTrailingSeparatorEmpty()
    {
        QCOMPARE(eMule::ensureTrailingSeparator(QString()), QString());
    }

    void testEnsureTrailingSeparatorAdds()
    {
        QCOMPARE(eMule::ensureTrailingSeparator(QStringLiteral("/tmp/foo")),
                 QStringLiteral("/tmp/foo/"));
    }

    void testEnsureTrailingSeparatorIdempotent()
    {
        QCOMPARE(eMule::ensureTrailingSeparator(QStringLiteral("/tmp/foo/")),
                 QStringLiteral("/tmp/foo/"));
    }

    void testRemoveTrailingSeparatorEmpty()
    {
        QCOMPARE(eMule::removeTrailingSeparator(QString()), QString());
    }

    void testRemoveTrailingSeparatorRemoves()
    {
        QCOMPARE(eMule::removeTrailingSeparator(QStringLiteral("/tmp/foo/")),
                 QStringLiteral("/tmp/foo"));
    }

    void testRemoveTrailingSeparatorPreservesRoot()
    {
        // Root "/" should not be stripped to empty
        QCOMPARE(eMule::removeTrailingSeparator(QStringLiteral("/")),
                 QStringLiteral("/"));
    }

    void testCanonicalPath()
    {
        // The temp dir definitely exists
        const QString canonical = eMule::canonicalPath(QDir::tempPath());   // no /tmp on Windows
        QVERIFY(!canonical.isEmpty());
    }

    void testCanonicalPathNonExistent()
    {
        const QString result = eMule::canonicalPath(
            QStringLiteral("/surely/this/does/not/exist/qwerty12345"));
        QVERIFY(result.isEmpty());
    }

    void testPathsEqualSamePath()
    {
        // A path should equal itself
        QVERIFY(eMule::pathsEqual(QDir::tempPath(), QDir::tempPath()));
    }

    void pathUnder_strictlyInsideOnly()
    {
        using namespace Qt::StringLiterals;
        using eMule::pathUnder;
        QCOMPARE(pathUnder(u"/a/b"_s, u"/a/b/c/d.bin"_s), u"c/d.bin"_s);
        QCOMPARE(pathUnder(u"/a/b/"_s, u"/a/b/c"_s), u"c"_s);
        QVERIFY(pathUnder(u"/a/b"_s, u"/a/b"_s).isEmpty());     // the folder itself
        QVERIFY(pathUnder(u"/a/b"_s, u"/a/bc/d"_s).isEmpty());  // sibling with same prefix
        QVERIFY(pathUnder(u"/a/b"_s, u"/a"_s).isEmpty());
        QVERIFY(pathUnder({}, u"/a"_s).isEmpty());
        QCOMPARE(pathUnder(u"/"_s, u"/x/y"_s), u"x/y"_s);       // root keeps its slash
        QCOMPARE(pathUnder(u"D:/"_s, u"D:/Rel/f.mkv"_s), u"Rel/f.mkv"_s);
#ifdef Q_OS_WIN
        QCOMPARE(pathUnder(u"D:\\Usenet"_s, u"D:\\Usenet\\Rel\\f.mkv"_s), u"Rel/f.mkv"_s);
#endif
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
        QCOMPARE(pathUnder(u"D:/usenet"_s, u"d:/Usenet/Rel"_s), u"Rel"_s);
#else
        QVERIFY(pathUnder(u"/a/usenet"_s, u"/a/Usenet/Rel"_s).isEmpty());
#endif
    }

    void testPathsEqualNonExistent()
    {
        // Non-existent paths should return false
        QVERIFY(!eMule::pathsEqual(
            QStringLiteral("/nonexistent_a_12345"),
            QStringLiteral("/nonexistent_b_12345")));
    }

    void testSanitizeFilenameClean()
    {
        QCOMPARE(eMule::sanitizeFilename(QStringLiteral("readme.txt")),
                 QStringLiteral("readme.txt"));
    }

    void testSanitizeFilenameInvalidChars()
    {
        const QString result = eMule::sanitizeFilename(QStringLiteral("file:name?.txt"));
        QVERIFY(!result.contains(QChar(u':')));
        QVERIFY(!result.contains(QChar(u'?')));
    }

    void testSanitizeFilenameLeadingDots()
    {
        const QString result = eMule::sanitizeFilename(QStringLiteral("...hidden"));
        QVERIFY(!result.startsWith(QChar(u'.')));
    }

    void testAppDirectoryConfig()
    {
        const QString dir = eMule::appDirectory(eMule::AppDir::Config);
        QVERIFY(!dir.isEmpty());
        QVERIFY(QDir(dir).exists());
    }

    void testAppDirectoryTemp()
    {
        const QString dir = eMule::appDirectory(eMule::AppDir::Temp);
        QVERIFY(!dir.isEmpty());
        QVERIFY(QDir(dir).exists());
    }

    void testFreeDiskSpace()
    {
        const auto space = eMule::freeDiskSpace(QDir::tempPath());
        // the temp dir should have some free space
        QVERIFY(space > 0);
    }

    /// freeDiskSpace() answers 0 for both "full" and "could not tell", and a
    /// guard that pauses downloads has to know which it is looking at.
    void anUnreadableVolumeIsTellableFromAFullOne()
    {
        QVERIFY(eMule::tryFreeDiskSpace(QDir::tempPath()).has_value());
        QVERIFY(!eMule::tryFreeDiskSpace(QString()).has_value());
        QCOMPARE(eMule::freeDiskSpace(QString()), std::uint64_t(0));
    }

    /// A scratch or incoming directory is created on first use, so the question
    /// is asked about a path that does not exist yet. QStorageInfo calls that
    /// invalid; answering "cannot measure" would park a fresh install forever.
    void aDirectoryThatDoesNotExistYetAnswersForItsVolume()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString unborn =
            QDir(tmp.path()).filePath(QStringLiteral("temp/Usenet/not/made/yet"));

        const auto space = eMule::tryFreeDiskSpace(unborn);
        QVERIFY2(space.has_value(), "a path that does not exist yet read as unmeasurable");
        // Same volume, not the same byte count: other processes write between the two reads
        const auto ref = eMule::tryFreeDiskSpace(tmp.path());
        QVERIFY(ref.has_value());
        const std::uint64_t drift = *space > *ref ? *space - *ref : *ref - *space;
        QVERIFY2(drift < (std::uint64_t{1} << 30), "answered for a different volume");
    }

    /// Windows: a drive letter or share gone is a missing volume, a folder not made yet is not.
    void aMissingDriveOrShareIsAMissingVolume()
    {
#ifndef Q_OS_WIN
        QSKIP("drive letters and UNC shares");
#else
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        QVERIFY(!eMule::volumeMissing(tmp.path()));
        QVERIFY(!eMule::volumeMissing(tmp.filePath(QStringLiteral("not/made/yet"))));
        QVERIFY(!eMule::volumeMissing(QDir::toNativeSeparators(tmp.filePath(QStringLiteral("not/made")))));

        QString drive;
        for (const char16_t c : u"ZYXWVUTSRQPONMLKJIHGFED") {
            if (c && !QFileInfo::exists(QString(QChar(c)) + QStringLiteral(":/"))) {
                drive = QString(QChar(c)) + u':';
                break;
            }
        }
        if (drive.isEmpty())
            QSKIP("every drive letter is in use");
        QVERIFY(eMule::volumeMissing(drive + QStringLiteral("/")));
        QVERIFY(eMule::volumeMissing(drive + QStringLiteral("/Downloads/sub")));
        QVERIFY(eMule::volumeMissing(drive + QStringLiteral("\\Downloads\\sub")));
        QVERIFY(!eMule::tryFreeDiskSpace(drive + QStringLiteral("/Downloads")).has_value());

        // .invalid never resolves (RFC 2606): fails fast
        const QString share = QStringLiteral("//emuleqt-no-such-host.invalid/share");
        QVERIFY(eMule::volumeMissing(share));
        QVERIFY(eMule::volumeMissing(share + QStringLiteral("/dir/sub")));
        QVERIFY(eMule::volumeMissing(QDir::toNativeSeparators(share + QStringLiteral("/dir"))));
        QVERIFY(!eMule::tryFreeDiskSpace(share + QStringLiteral("/dir")).has_value());

        // a share that is there (admin share, when reachable): a folder not made yet on it
        const QString live = QStringLiteral("//localhost/") + QDir::tempPath().left(1) + u'$';
        if (QFileInfo::exists(live)) {
            QVERIFY(!eMule::volumeMissing(live));
            QVERIFY(!eMule::volumeMissing(live + QStringLiteral("/emuleqt-no-such-dir/sub")));
            QVERIFY(eMule::tryFreeDiskSpace(live + QStringLiteral("/emuleqt-no-such-dir/sub")).has_value());
        }
#endif
    }

    /// Windows builds put the binaries in the build root, beside build/hoster-resolver/: the
    /// build-tree file is looked for in the app dir itself too, not only above it.
    void bundledFileInTheAppDirsBuildTree()
    {
        const QDir app(QCoreApplication::applicationDirPath());
        QTemporaryDir sub(app.filePath(QStringLiteral("bundled-XXXXXX")));
        QVERIFY(sub.isValid());
        const QString file = QDir(sub.path()).filePath(QStringLiteral("helper.bin"));
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        const QString rel = QDir(sub.path()).dirName() + QStringLiteral("/helper.bin");
        QCOMPARE(eMule::findBundledFile("EMULE_TEST_NO_SUCH_VAR", {}, rel), QDir::cleanPath(file));
        QVERIFY(eMule::findBundledFile("EMULE_TEST_NO_SUCH_VAR", {}, QStringLiteral("no/such/helper.bin")).isEmpty());
    }

    /// Report 39: the root is QStorageInfo's, asked once per path; a missing dir answers empty.
    void cachedVolumeRootMatchesStorageInfo()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString root = eMule::cachedVolumeRoot(tmp.path());
        QCOMPARE(root, QStorageInfo(tmp.path()).rootPath());
        QCOMPARE(eMule::cachedVolumeRoot(tmp.path() + u'/'), root);   // same key after cleanPath
        QVERIFY(eMule::cachedVolumeRoot(tmp.path() + QStringLiteral("/no/such/dir")).isEmpty());
    }

    /// Usenet preview mp4 tail: a file with data already in it, marked sparse, then written
    /// 1 GiB past EOF, must leave the gap a hole (no 1 GiB of zeros on disk).
    void aFileWithDataMarkedSparseLeavesAHoleBeforeAFarWrite()
    {
#ifndef Q_OS_WIN
        QSKIP("only Windows needs marking a file sparse");
#else
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString path = tmp.filePath(QStringLiteral("video.mp4"));
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(QByteArray(64 * 1024, 'h')), 64 * 1024);
        }
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadWrite));
        if (!eMule::markFileSparse(f))
            QSKIP("temp volume cannot hold sparse files (FAT32/exFAT)");
        f.close();

        QFile w(path);
        QVERIFY(w.open(QIODevice::ReadWrite));
        constexpr qint64 kGap = qint64(1) << 30;
        QVERIFY(w.seek(kGap));
        QCOMPARE(w.write(QByteArray(64 * 1024, 't')), 64 * 1024);
        w.close();

        QCOMPARE(QFileInfo(path).size(), kGap + 64 * 1024);
        QVERIFY2(eMule::diskFileSize(path) < 16 * 1024 * 1024,
                 qPrintable(QString::number(eMule::diskFileSize(path))));
#endif
    }

    // QDir("") is the cwd: an unset scratch folder once wiped the daemon's working directory
    void removeDirTree_refusesEmptyRelativeRootHomeAndCwd()
    {
        QTemporaryDir cwd;
        QDir().mkpath(cwd.filePath(QStringLiteral("keep")));
        const QString before = QDir::currentPath();
        QVERIFY(QDir::setCurrent(cwd.path()));
        QVERIFY(!eMule::removeDirTree(QString()));
        QVERIFY(!eMule::removeDirTree(QStringLiteral("  ")));
        QVERIFY(!eMule::removeDirTree(QStringLiteral("keep")));
        QVERIFY(!eMule::removeDirTree(QStringLiteral(".")));
        QVERIFY(!eMule::removeDirTree(cwd.path()));
        QVERIFY(QFileInfo(cwd.filePath(QStringLiteral("keep"))).isDir());
        QVERIFY(QDir::setCurrent(before));
        QVERIFY(!eMule::unsafeDirTreeReason(QDir::rootPath()).isEmpty());
        QVERIFY(!eMule::unsafeDirTreeReason(QDir::homePath()).isEmpty());
        QVERIFY(!eMule::unsafeDirTreeReason(QDir::rootPath() + QStringLiteral("Users")).isEmpty());
    }

    void removeDirTree_removesAScratchFolder()
    {
        QTemporaryDir tmp;
        const QString dir = tmp.filePath(QStringLiteral("jd-1/sub"));
        QVERIFY(QDir().mkpath(dir));
        QVERIFY(eMule::removeDirTree(tmp.filePath(QStringLiteral("jd-1"))));
        QVERIFY(!QFileInfo::exists(tmp.filePath(QStringLiteral("jd-1"))));
        QVERIFY(QFileInfo(tmp.path()).isDir());
    }

    // QDir::removeRecursively() follows an NTFS junction and empties its target
    void removeDirTree_neverFollowsALink()
    {
        QTemporaryDir tmp;
        const QString outside = tmp.filePath(QStringLiteral("outside/sub"));
        const QString tree = tmp.filePath(QStringLiteral("scratch/deep"));
        QVERIFY(QDir().mkpath(outside) && QDir().mkpath(tree));
        QFile kept(outside + QStringLiteral("/kept.txt"));
        QVERIFY(kept.open(QIODevice::WriteOnly) && kept.write("x") == 1);
        kept.close();
        QFile readOnly(tree + QStringLiteral("/ro.txt"));
        QVERIFY(readOnly.open(QIODevice::WriteOnly));
        readOnly.close();
        QVERIFY(readOnly.setPermissions(QFileDevice::ReadOwner | QFileDevice::ReadUser));
        QVERIFY(linkDir(tmp.filePath(QStringLiteral("outside")), tree + QStringLiteral("/link")));
        QVERIFY(QFileInfo::exists(tree + QStringLiteral("/link/sub/kept.txt")));
        QVERIFY(eMule::removeDirTree(tmp.filePath(QStringLiteral("scratch"))));
        QVERIFY(!QFileInfo::exists(tmp.filePath(QStringLiteral("scratch"))));
        QVERIFY(kept.exists());
        // the tree itself is one
        const QString link = tmp.filePath(QStringLiteral("link"));
        QVERIFY(linkDir(tmp.filePath(QStringLiteral("outside")), link));
        QVERIFY(eMule::removeDirTree(link));
        QVERIFY(!QFileInfo::exists(link));
        QVERIFY(kept.exists());
        // named with a trailing slash
        QVERIFY(linkDir(tmp.filePath(QStringLiteral("outside")), link));
        QVERIFY(eMule::removeDirTree(link + QLatin1Char('/')));
        QVERIFY(!QFileInfo::exists(link));
        QVERIFY(kept.exists());
    }

    // EMULE_TEST_OTHER_VOLUME: a writable folder on another volume than the temp dir
    void renameOnVolume_neverCopies()
    {
        QTemporaryDir tmp;
        const QString src = tmp.filePath(QStringLiteral("a.bin"));
        QFile f(src);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write("x") == 1);
        f.close();
        const QString same = tmp.filePath(QStringLiteral("b.bin"));
        QVERIFY(eMule::renameOnVolume(src, same));
        QVERIFY(!QFileInfo::exists(src) && QFileInfo::exists(same));
        // a name that is no valid UTF-16: no exception
        QString odd = tmp.filePath(QStringLiteral("c"));
        odd += QChar(0xD800);
        (void)eMule::renameOnVolume(same, odd);
        if (QFile::exists(odd))
            QVERIFY(eMule::renameOnVolume(odd, same));
        // over MAX_PATH
        QString deep = tmp.path();
        for (int i = 0; i < 4; ++i)
            deep += QLatin1Char('/') + QString(80, QLatin1Char('d'));
        QVERIFY(QDir().mkpath(deep));
        const QString longName = deep + QStringLiteral("/b.bin");
        QVERIFY(eMule::renameOnVolume(same, longName));
        QVERIFY(eMule::renameOnVolume(longName, same));
        const QString other = qEnvironmentVariable("EMULE_TEST_OTHER_VOLUME");
        if (other.isEmpty())
            QSKIP("EMULE_TEST_OTHER_VOLUME not set");
        QTemporaryDir distant(QDir(other).filePath(QStringLiteral("emule-rename-XXXXXX")));
        QVERIFY(distant.isValid());
        const QString dst = distant.filePath(QStringLiteral("a.bin"));
        QVERIFY(!eMule::renameOnVolume(same, dst));
        QVERIFY(QFileInfo::exists(same) && !QFileInfo::exists(dst));
        bool renamed = true;
        QCOMPARE(eMule::relocateFile(same, dst, 0, true, &renamed), QString());
        QVERIFY(!renamed);
        QVERIFY(!QFileInfo::exists(same) && QFileInfo::exists(dst));
    }

    // a stand-in for open / xdg-open, first in the PATH
    void openLocalPath_tellsHowItWentAndOpensOnce()
    {
#ifdef Q_OS_WIN
        QSKIP("the shell opens it on Windows");
#else
        QTemporaryDir bin;
        QVERIFY(bin.isValid());
        const QString log = bin.filePath(QStringLiteral("log"));
#ifdef Q_OS_MACOS
        const QString program = bin.filePath(QStringLiteral("open"));
#else
        const QString program = bin.filePath(QStringLiteral("xdg-open"));
#endif
        QFile script(program);
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\necho \"$1\" >> '" + QFile::encodeName(log)
                     + "'\ncase \"$1\" in *slow*) sleep 5;; *bad*) exit 1;; *) sleep 0.3;; esac\n");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const QByteArray path = qgetenv("PATH");
        qputenv("PATH", QByteArray(QFile::encodeName(bin.path()) + ':' + path));
        const auto restore = qScopeGuard([&path] { qputenv("PATH", path); });
        const auto opens = [&log] {
            QFile f(log);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).split(u'\n', Qt::SkipEmptyParts) : QStringList();
        };

        // two clicks: opened once, both told, and the caller goes on meanwhile
        const QString good = QStringLiteral("/data/a & b; 100%.mkv");
        QList<bool> told;
        const auto tell = [&told](bool opened) { told << opened; };
        eMule::openLocalPath(good, this, tell);
        eMule::openLocalPath(good, this, tell);
        QVERIFY(told.isEmpty());
        QTRY_COMPARE(told, (QList<bool>{true, true}));
        QCOMPARE(opens(), QStringList{good});
        // later on it opens again
        eMule::openLocalPath(good, this, tell);
        QTRY_COMPARE(told.size(), 3);
        QCOMPARE(opens().size(), 2);

        told.clear();
        eMule::openLocalPath(QStringLiteral("/data/bad.mkv"), this, tell);
        QTRY_COMPARE(told, QList<bool>{false});
        eMule::openLocalPath(QString(), this, tell);
        QCOMPARE(told.size(), 2);

        // nobody left to tell
        told.clear();
        {
            QObject gone;
            eMule::openLocalPath(good, &gone, tell);
        }
        // a program that stays in the foreground: answered before it ends
        QElapsedTimer clock;
        clock.start();
        eMule::openLocalPath(QStringLiteral("/data/slow.mkv"), this, tell);
        QTRY_COMPARE_WITH_TIMEOUT(told, QList<bool>{true}, 4500);
        QVERIFY(clock.elapsed() < 4500);

        // no such program at all
        told.clear();
        qputenv("PATH", "/nonexistent");
        eMule::openLocalPath(good, this, tell);
        QTRY_COMPARE(told, QList<bool>{false});
#endif
    }

private:
    /// A folder that points to another: a junction on Windows (needs no rights), else a symlink.
    static bool linkDir(const QString& target, const QString& link)
    {
#ifdef Q_OS_WIN
        return QProcess::execute(QStringLiteral("cmd.exe"), {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
                                                             QDir::toNativeSeparators(link), QDir::toNativeSeparators(target)}) == 0;
#else
        return QFile::link(target, link);
#endif
    }
};

QTEST_MAIN(PathUtilsTest)
#include "tst_PathUtils.moc"
