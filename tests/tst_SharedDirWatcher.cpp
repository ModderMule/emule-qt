/// @file tst_SharedDirWatcher.cpp
/// @brief The shared-directory watcher: settling, overflow, polled roots.

#include "TestHelpers.h"

#include "files/SharedDirWatcher.h"
#include "files/WinDirWatcher.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QSignalSpy>
#include <QTest>
#include <QThread>

#include <atomic>

#ifdef Q_OS_WIN
#include <QProcess>
#endif

using namespace eMule;

class tst_SharedDirWatcher : public QObject {
    Q_OBJECT

private slots:
    void aBurstOfChangesIsOneReport();
    void aBusyDirectoryIsReportedAnyway();
    void otherDirectoriesAreNotReported();
    void aMissingRootIsPolledAndThenWatched();
    void aVolumeGoneAndBackIsReportedWithoutAnOsEvent();
    void tooManyDirectoriesAtOnceIsAnOverflow();
    void aPollOverflowMayResetTheRoots();
    void aNetworkRootIsPolledEvenWhenWatched();
    void aBusyShareSkipsThePoll();
    void aZeroIntervalNeverPolls();
    void aMoveReportsBothDirectories();
    void aSlowOsWatchDoesNotBlockTheCaller();
    void aRootMadeBetweenItsPollAndItsWatchIsReported();
    void aRootMadeWhileFirstWatchedIsReported();
    void aRootMadeBeforeItsFirstListingIsReported();
    void aRootMadeBeforeTheFirstPresenceCheckIsReported();
    void aRootMadeAgainWhileRewatchedIsReported();
    void aRootMadeAgainBeforeThePollIsReported();
    void aChangeAfterTheListingIsNotLost();
    void aFileWrittenInPlaceIsReported();
    void aRootBehindALinkIsReportedAsGiven();
    void aRootAddedLaterLosesNoChangeOfTheOthers();
    void nestedRootsAreReportedOnTheirOwn();
    void aFolderAboveAWatchedOneCanBeRenamed();
    void windowsWatchesAreShared();
    void windowsWatchBehindAJunction();
};

namespace {

void touch(const QString& dir, const QString& name)
{
    QFile f(QDir(dir).filePath(name));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("x");
}

void make(const QString& dir, const QString& name)
{
    QDir().mkpath(dir);
    touch(dir, name);
}

/// Reads a directory like SharedFileList: the listing handed over, else the disk.
class Owner {
public:
    explicit Owner(SharedDirWatcher& watcher)
    {
        QObject::connect(&watcher, &SharedDirWatcher::directoryListed, &watcher,
                         [this](const QString& dir, const DirListing& listing) {
            QStringList names;
            for (const ListedFile& f : listing)
                names.append(f.info.fileName());
            names.sort();
            m_listed.insert(dir, names);
        });
        QObject::connect(&watcher, &SharedDirWatcher::directoryChanged, &watcher,
                         [this](const QString& dir) {
            files = m_listed.contains(dir) ? m_listed.take(dir) : QDir(dir).entryList(QDir::Files);
        });
    }

    QStringList files;   // as of the last report

private:
    QHash<QString, QStringList> m_listed;
};

} // namespace

void tst_SharedDirWatcher::aBurstOfChangesIsOneReport()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    QDir().mkpath(dir);

    SharedDirWatcher watcher;
    // A settle time well above the gaps below, also on a loaded machine where the
    // OS hands the events over late and in clumps.
    watcher.setTimings(1500, 20000, 60000);
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());
    QVERIFY(watcher.polledRoots().isEmpty());
    QSignalSpy changed(&watcher, &SharedDirWatcher::directoryChanged);

    for (int i = 0; i < 10; ++i) {
        touch(dir, QStringLiteral("f%1").arg(i));
        QTest::qWait(30);
    }
    QTRY_COMPARE_WITH_TIMEOUT(changed.count(), 1, 15000);
    QCOMPARE(changed.first().first().toString(), dir);
    QTest::qWait(2500);
    QCOMPARE(changed.count(), 1);
}

void tst_SharedDirWatcher::aBusyDirectoryIsReportedAnyway()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    QDir().mkpath(dir);

    SharedDirWatcher watcher;
    watcher.setTimings(400, 800, 60000);   // never quiet for 400 ms below
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());
    QSignalSpy changed(&watcher, &SharedDirWatcher::directoryChanged);

    for (int i = 0; i < 200 && changed.isEmpty(); ++i) {
        touch(dir, QStringLiteral("f%1").arg(i));
        QTest::qWait(100);
    }
    QVERIFY2(!changed.isEmpty(), "held back for ever by a directory that keeps changing");
}

void tst_SharedDirWatcher::otherDirectoriesAreNotReported()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    const QString other = tmp.filePath(QStringLiteral("other"));
    QDir().mkpath(dir);
    QDir().mkpath(other);

    SharedDirWatcher watcher;
    watcher.setTimings(100, 1000, 60000);
    watcher.setRoots({dir, other});
    watcher.setRoots({dir});   // dropped again
    QTRY_VERIFY(!watcher.watchesPending());
    QCOMPARE(watcher.roots(), QStringList{dir});
    QSignalSpy changed(&watcher, &SharedDirWatcher::directoryChanged);

    touch(other, QStringLiteral("f"));
    QTest::qWait(600);
    QCOMPARE(changed.count(), 0);
}

void tst_SharedDirWatcher::aMissingRootIsPolledAndThenWatched()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("later"));

    SharedDirWatcher watcher;
    watcher.setTimings(100, 1000, 150);
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());
    QCOMPARE(watcher.polledRoots(), QStringList{dir});
    QSignalSpy changed(&watcher, &SharedDirWatcher::directoryChanged);

    QDir().mkpath(dir);
    touch(dir, QStringLiteral("f"));
    QTRY_VERIFY_WITH_TIMEOUT(!changed.isEmpty(), 5000);
    QTRY_VERIFY2(watcher.polledRoots().isEmpty(), "watched once it exists");

    changed.clear();
    QTest::qWait(300);
    touch(dir, QStringLiteral("g"));
    QTRY_COMPARE_WITH_TIMEOUT(changed.count(), 1, 5000);
}

// macOS: an unmounted and remounted volume sends no event and keeps its watch;
// the presence check reports the root both ways.
void tst_SharedDirWatcher::aVolumeGoneAndBackIsReportedWithoutAnOsEvent()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("volume"));
    QDir().mkpath(dir);

    SharedDirWatcher watcher;
    std::atomic<bool> mounted = true;
    watcher.setPresenceCheck([&](const QString&) { return mounted.load(); });
    watcher.setTimings(50, 500, 60000);
    watcher.setPresenceInterval(50);
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());
    QVERIFY(watcher.polledRoots().isEmpty());
    QSignalSpy changed(&watcher, &SharedDirWatcher::directoryChanged);

    QTest::qWait(300);   // first checks only record the state
    QCOMPARE(changed.count(), 0);

    mounted = false;
    QTRY_COMPARE_WITH_TIMEOUT(changed.count(), 1, 5000);
    QTest::qWait(300);
    QCOMPARE(changed.count(), 1);   // once per change, not per check

    mounted = true;
    QTRY_COMPARE_WITH_TIMEOUT(changed.count(), 2, 5000);
    QCOMPARE(changed.last().first().toString(), dir);
}

void tst_SharedDirWatcher::tooManyDirectoriesAtOnceIsAnOverflow()
{
    eMule::testing::TempDir tmp;
    QStringList dirs;
    for (int i = 0; i <= SharedDirWatcher::kMaxPending; ++i) {
        dirs.append(tmp.filePath(QStringLiteral("d%1").arg(i)));
        QDir().mkpath(dirs.last());
    }

    SharedDirWatcher watcher;
    watcher.setTimings(2000, 10000, 60000);
    watcher.setRoots(dirs);
    QTRY_VERIFY(!watcher.watchesPending());
    QSignalSpy changed(&watcher, &SharedDirWatcher::directoryChanged);
    QSignalSpy overflow(&watcher, &SharedDirWatcher::overflow);

    for (const QString& dir : dirs)
        touch(dir, QStringLiteral("f"));
    QTRY_COMPARE_WITH_TIMEOUT(overflow.count(), 1, 10000);
    QTest::qWait(300);
    QCOMPARE(changed.count(), 0);
}

// More changed polled roots than kMaxPending overflow; the owner's reload then
// resets the roots while poll answers are still coming in (#117).
void tst_SharedDirWatcher::aPollOverflowMayResetTheRoots()
{
    eMule::testing::TempDir tmp;
    QStringList dirs;
    for (int i = 0; i <= SharedDirWatcher::kMaxPending + 10; ++i)
        dirs.append(tmp.filePath(QStringLiteral("missing%1").arg(i)));

    // one budget for all waits below
    const QDeadlineTimer deadline(10000);
    const auto left = [&] { return int(deadline.remainingTime()); };

    std::atomic<int> probes = 0;
    SharedDirWatcher watcher;
    watcher.setBeforeProbeHook([&](const QString&) { ++probes; });
    // Nothing settles meanwhile, and no poll runs while the directories are made:
    // on a loaded machine the changes else trickle in and never pile up.
    watcher.setTimings(60000, 60000, 60000);
    watcher.setRoots(dirs);
    QTRY_VERIFY_WITH_TIMEOUT(!watcher.watchesPending(), left());
    QCOMPARE(watcher.polledRoots().size(), dirs.size());
    int overflows = 0;
    connect(&watcher, &SharedDirWatcher::overflow, &watcher, [&] {
        // once: late watches report all roots too, resetting each time may never end
        if (++overflows > 1)
            return;
        watcher.setRoots({});        // what SharedFileList::reload() may do
        watcher.setRoots(dirs);
    });
    // first listings taken: all missing
    QTRY_COMPARE_WITH_TIMEOUT(probes.load(), int(dirs.size()), left());
    QCOMPARE(overflows, 0);

    for (const QString& dir : dirs) {
        QDir().mkpath(dir);
        touch(dir, QStringLiteral("f"));
    }
    watcher.setPollInterval(50);   // the next round finds them all
    QTRY_VERIFY_WITH_TIMEOUT(overflows >= 1, left());
    // the reset roots are asked for again and exist now: watched
    QTRY_VERIFY_WITH_TIMEOUT(!watcher.watchesPending() && watcher.polledRoots().isEmpty(), left());
}

// A watch on a network share is accepted and then tells little; such a root is
// listed at intervals whatever the watch says, and reported only when the listing
// changed (#84: a NAS rescanned every poll froze the core).
void tst_SharedDirWatcher::aNetworkRootIsPolledEvenWhenWatched()
{
    eMule::testing::TempDir tmp;
    const QString local = tmp.filePath(QStringLiteral("local"));
    const QString remote = tmp.filePath(QStringLiteral("remote"));
    QDir().mkpath(local);
    QDir().mkpath(remote);
    // What the share holds, kept elsewhere: the OS says nothing of a change made on the
    // NAS. An event of its own after the listing would outdate that, rightly.
    const QString nas = tmp.filePath(QStringLiteral("nas"));
    QDir().mkpath(nas);
    touch(nas, QStringLiteral("old"));

    SharedDirWatcher watcher;
    watcher.setRemoteCheck([&](const QString& dir) { return dir == remote; });
    watcher.setLister([&](const QString& dir) {
        DirListing listing;
        if (dir == remote) {
            ListedFile f{QFileInfo(QDir(nas).filePath(QStringLiteral("old"))), {}};
            f.info.stat();
            listing.append(f);
        }
        return listing;
    });
    watcher.setTimings(50, 500, 100);
    watcher.setRoots({local, remote});
    QTRY_VERIFY(!watcher.watchesPending());
    QCOMPARE(watcher.polledRoots(), QStringList{remote});
    QSignalSpy changed(&watcher, &SharedDirWatcher::directoryChanged);
    QSignalSpy listed(&watcher, &SharedDirWatcher::directoryListed);

    // nothing touched: several polls, no report
    QTest::qWait(800);
    QCOMPARE(changed.count(), 0);
    QCOMPARE(listed.count(), 0);

    // A file rewritten in place moves no directory date, but its own size: the
    // poll sees it and hands its listing over.
    {
        QFile f(QDir(nas).filePath(QStringLiteral("old")));
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Append));
        f.write("onger");   // one write: no poll sees it half done
    }
    QTRY_VERIFY_WITH_TIMEOUT(!listed.isEmpty(), 5000);
    QCOMPARE(listed.first().first().toString(), remote);
    const auto listing = listed.first().at(1).value<DirListing>();
    QCOMPARE(listing.size(), 1);
    QCOMPARE(listing.first().info.size(), 6);
    QTRY_VERIFY_WITH_TIMEOUT(!changed.isEmpty(), 5000);
    for (const auto& call : changed)
        QCOMPARE(call.first().toString(), remote);
}

// A share that hangs keeps its listing out on the worker: later polls skip it
// rather than queue more listings behind it.
void tst_SharedDirWatcher::aBusyShareSkipsThePoll()
{
    eMule::testing::TempDir tmp;
    const QString remote = tmp.filePath(QStringLiteral("remote"));
    QDir().mkpath(remote);

    SharedDirWatcher watcher;
    watcher.setRemoteCheck([](const QString&) { return true; });
    std::atomic<int> probes = 0;
    watcher.setBeforeProbeHook([&](const QString&) {
        ++probes;
        QThread::msleep(1500);
    });
    watcher.setTimings(50, 500, 50);
    watcher.setRoots({remote});
    QTRY_VERIFY(!watcher.watchesPending());

    QTest::qWait(1000);   // ~20 poll rounds while the first listing hangs
    QCOMPARE(probes.load(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(probes.load() >= 2, 5000);   // asked again once it answered
}

void tst_SharedDirWatcher::aZeroIntervalNeverPolls()
{
    eMule::testing::TempDir tmp;
    const QString remote = tmp.filePath(QStringLiteral("remote"));
    QDir().mkpath(remote);

    SharedDirWatcher watcher;
    watcher.setRemoteCheck([](const QString&) { return true; });
    std::atomic<int> probes = 0;
    watcher.setBeforeProbeHook([&](const QString&) { ++probes; });
    watcher.setTimings(50, 500, 0);
    watcher.setRoots({remote});
    QTRY_VERIFY(!watcher.watchesPending());
    QTest::qWait(400);
    QCOMPARE(probes.load(), 0);

    // turned on: listed at once, then at the interval
    watcher.setPollInterval(50);
    QTRY_VERIFY_WITH_TIMEOUT(probes.load() >= 2, 5000);
}

// Both ends of a move are reported, in batches — not necessarily the same one:
// the OS may hand over the second directory more than a settle time later.
void tst_SharedDirWatcher::aMoveReportsBothDirectories()
{
    eMule::testing::TempDir tmp;
    const QString from = tmp.filePath(QStringLiteral("from"));
    const QString to = tmp.filePath(QStringLiteral("to"));
    QDir().mkpath(from);
    QDir().mkpath(to);
    touch(from, QStringLiteral("moved"));

    SharedDirWatcher watcher;
    watcher.setTimings(300, 20000, 60000);
    watcher.setRoots({from, to});
    QTRY_VERIFY(!watcher.watchesPending());
    QSignalSpy batches(&watcher, &SharedDirWatcher::directoriesChanged);
    QSignalSpy single(&watcher, &SharedDirWatcher::directoryChanged);

    QVERIFY(QFile::rename(QDir(from).filePath(QStringLiteral("moved")),
                          QDir(to).filePath(QStringLiteral("moved"))));
    const auto reported = [&] {
        QSet<QString> dirs;
        for (const auto& batch : batches)
            for (const QString& dir : batch.first().toStringList())
                dirs.insert(dir);
        return dirs;
    };
    QTRY_COMPARE_WITH_TIMEOUT(reported(), (QSet<QString>{from, to}), 15000);
    // Per-directory signal too. The OS may report a directory a second time after
    // the first settle, so at least once each.
    QVERIFY(single.count() >= 2);
}

// macOS fseventsd took 19-38 s to accept a watch at startup and froze the core:
// setRoots() returns at once, and a late watch reports the root once (changes made
// meanwhile were not seen).
void tst_SharedDirWatcher::aSlowOsWatchDoesNotBlockTheCaller()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    QDir().mkpath(dir);

    SharedDirWatcher watcher;
    watcher.setTimings(50, 500, 60000);
    watcher.setBeforeAddHook([](const QString&) { QThread::msleep(1500); });
    QSignalSpy changed(&watcher, &SharedDirWatcher::directoryChanged);

    QElapsedTimer timer;
    timer.start();
    watcher.setRoots({dir});
    QVERIFY2(timer.elapsed() < 500, "setRoots() waited for the OS");
    QVERIFY(watcher.watchesPending());
    QVERIFY2(watcher.polledRoots().isEmpty(), "not polled while the worker is busy");

    QTRY_VERIFY_WITH_TIMEOUT(!watcher.watchesPending(), 10000);
    QVERIFY(watcher.polledRoots().isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(changed.count(), 1, 5000);
    QCOMPARE(changed.first().first().toString(), dir);
}

// The next tests put a change into one exact moment from the worker's hooks, and have
// no presence check that would find it a minute later.

// The poll finds the root missing, then the watch is set up on a root made in between:
// neither the listing nor the OS tells about it.
void tst_SharedDirWatcher::aRootMadeBetweenItsPollAndItsWatchIsReported()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("later"));

    std::atomic<int> adds = 0;
    SharedDirWatcher watcher;
    watcher.setPresenceInterval(0);
    watcher.setBeforeAddHook([&](const QString&) {
        if (++adds == 2)   // 1: setRoots()
            make(dir, QStringLiteral("f"));
    });
    watcher.setTimings(50, 500, 50);
    Owner owner(watcher);
    watcher.setRoots({dir});

    QTRY_COMPARE_WITH_TIMEOUT(owner.files, QStringList{QStringLiteral("f")}, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!watcher.watchesPending() && watcher.polledRoots().isEmpty(), 10000);
}

void tst_SharedDirWatcher::aRootMadeWhileFirstWatchedIsReported()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("later"));

    SharedDirWatcher watcher;
    watcher.setPresenceInterval(0);
    watcher.setBeforeAddHook([&](const QString&) { make(dir, QStringLiteral("f")); });
    watcher.setTimings(50, 500, 60000);
    Owner owner(watcher);
    watcher.setRoots({dir});

    QTRY_COMPARE_WITH_TIMEOUT(owner.files, QStringList{QStringLiteral("f")}, 10000);
    QVERIFY(watcher.polledRoots().isEmpty());
}

void tst_SharedDirWatcher::aRootMadeBeforeItsFirstListingIsReported()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("later"));

    std::atomic<int> probes = 0;
    SharedDirWatcher watcher;
    watcher.setPresenceInterval(0);
    watcher.setBeforeProbeHook([&](const QString&) {
        if (++probes == 1)
            make(dir, QStringLiteral("f"));
    });
    watcher.setTimings(50, 500, 60000);
    Owner owner(watcher);
    watcher.setRoots({dir});

    QTRY_COMPARE_WITH_TIMEOUT(owner.files, QStringList{QStringLiteral("f")}, 10000);
}

// Polling off: only the presence check can find the root.
void tst_SharedDirWatcher::aRootMadeBeforeTheFirstPresenceCheckIsReported()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("later"));

    SharedDirWatcher watcher;
    watcher.setPresenceInterval(0);
    watcher.setTimings(50, 500, 0);
    Owner owner(watcher);
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());
    QCOMPARE(watcher.polledRoots(), QStringList{dir});

    make(dir, QStringLiteral("f"));
    watcher.setPresenceInterval(50);
    QTRY_COMPARE_WITH_TIMEOUT(owner.files, QStringList{QStringLiteral("f")}, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!watcher.watchesPending() && watcher.polledRoots().isEmpty(), 10000);
}

// Deleted, reported, and made again just before the lost watch is set up anew.
void tst_SharedDirWatcher::aRootMadeAgainWhileRewatchedIsReported()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    make(dir, QStringLiteral("old"));

    std::atomic<int> adds = 0;
    SharedDirWatcher watcher;
    watcher.setPresenceInterval(0);
    watcher.setBeforeAddHook([&](const QString&) {
        if (++adds == 2) {
            QThread::msleep(500);   // the report is read first
            make(dir, QStringLiteral("f"));
        }
    });
    watcher.setTimings(50, 500, 60000);
    Owner owner(watcher);
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());

    QVERIFY(QDir(dir).removeRecursively());
    QTRY_COMPARE_WITH_TIMEOUT(owner.files, QStringList{QStringLiteral("f")}, 10000);
    QVERIFY(watcher.polledRoots().isEmpty());
}

// Deleted and found gone: what the first poll lists is new, not its baseline.
void tst_SharedDirWatcher::aRootMadeAgainBeforeThePollIsReported()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    make(dir, QStringLiteral("old"));

    std::atomic<int> probes = 0;
    SharedDirWatcher watcher;
    watcher.setPresenceInterval(0);
    watcher.setBeforeProbeHook([&](const QString&) {
        if (++probes == 1)
            make(dir, QStringLiteral("f"));
    });
    watcher.setTimings(50, 500, 300);
    Owner owner(watcher);
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());
    QVERIFY(watcher.polledRoots().isEmpty());

    QVERIFY(QDir(dir).removeRecursively());
    QTRY_COMPARE_WITH_TIMEOUT(owner.files, QStringList{QStringLiteral("f")}, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(!watcher.watchesPending() && watcher.polledRoots().isEmpty(), 10000);
}

// A file that arrives while a listing waits to settle: the old listing is not handed over.
void tst_SharedDirWatcher::aChangeAfterTheListingIsNotLost()
{
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("later"));

    SharedDirWatcher watcher;
    watcher.setPresenceInterval(0);
    watcher.setTimings(1500, 20000, 50);
    Owner owner(watcher);
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());

    make(dir, QStringLiteral("f"));
    QTRY_VERIFY_WITH_TIMEOUT(!watcher.watchesPending() && watcher.polledRoots().isEmpty(), 10000);
    QTest::qWait(300);   // listed and watched by now
    touch(dir, QStringLiteral("g"));
    QTRY_COMPARE_WITH_TIMEOUT(owner.files, (QStringList{QStringLiteral("f"), QStringLiteral("g")}), 10000);
}

// Shared folders inside each other, the outer one added last: each reports its own files.
// macOS only: inotify and Windows report names, not writes.
void tst_SharedDirWatcher::aFileWrittenInPlaceIsReported()
{
#ifndef Q_OS_MACOS
    QSKIP("macOS");
#endif
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    make(dir, QStringLiteral("f"));

    SharedDirWatcher watcher;
    watcher.setTimings(100, 20000, 60000);
    QSignalSpy spy(&watcher, &SharedDirWatcher::directoryChanged);
    watcher.setRoots({dir});
    QTRY_VERIFY(!watcher.watchesPending());
    QTest::qWait(400);
    spy.clear();
    QFile f(QDir(dir).filePath(QStringLiteral("f")));
    QVERIFY(f.open(QIODevice::Append));
    f.write("more");
    f.close();
    QTRY_VERIFY_WITH_TIMEOUT(!spy.isEmpty(), 10000);
}

void tst_SharedDirWatcher::aRootBehindALinkIsReportedAsGiven()
{
#ifndef Q_OS_MACOS
    QSKIP("macOS");
#endif
    eMule::testing::TempDir tmp;
    const QString real = tmp.filePath(QStringLiteral("real"));
    const QString link = tmp.filePath(QStringLiteral("link"));
    QDir().mkpath(real);
    QVERIFY(QFile::link(real, link));

    SharedDirWatcher watcher;
    watcher.setTimings(100, 20000, 60000);
    QSet<QString> seen;
    connect(&watcher, &SharedDirWatcher::directoryChanged, &watcher, [&](const QString& dir) { seen.insert(dir); });
    watcher.setRoots({link, real});
    QTRY_VERIFY(!watcher.watchesPending());
    QVERIFY(watcher.polledRoots().isEmpty());
    QTest::qWait(400);
    seen.clear();
    touch(real, QStringLiteral("f"));
    QTRY_COMPARE_WITH_TIMEOUT(seen, (QSet<QString>{link, real}), 10000);

    // one of the two unshared: the other goes on
    watcher.setRoots({link});
    QTest::qWait(400);
    seen.clear();
    touch(real, QStringLiteral("g"));
    QTRY_COMPARE_WITH_TIMEOUT(seen, QSet<QString>{link}, 10000);
}

// macOS starts one watch for all of them anew each time.
void tst_SharedDirWatcher::aRootAddedLaterLosesNoChangeOfTheOthers()
{
    eMule::testing::TempDir tmp;
    const QString first = tmp.filePath(QStringLiteral("first"));
    QDir().mkpath(first);

    SharedDirWatcher watcher;
    watcher.setTimings(50, 200, 60000);
    int reports = 0;
    connect(&watcher, &SharedDirWatcher::directoryChanged, &watcher, [&](const QString& dir) { reports += dir == first; });
    QStringList roots{first};
    watcher.setRoots(roots);
    QTRY_VERIFY(!watcher.watchesPending());
    for (int i = 0; i < 15; ++i) {
        QTest::qWait(300);   // what came before has settled
        const int before = reports;
        roots.append(tmp.filePath(QStringLiteral("more%1").arg(i)));
        QDir().mkpath(roots.last());
        watcher.setRoots(roots);
        QTest::qWait(i % 5);   // before, while and after the watch is made anew
        touch(first, QString::number(i));
        QTRY_VERIFY_WITH_TIMEOUT(reports > before, 10000);
    }
}

void tst_SharedDirWatcher::nestedRootsAreReportedOnTheirOwn()
{
    eMule::testing::TempDir tmp;
    const QString top = tmp.filePath(QStringLiteral("share"));
    const QString mid = top + QStringLiteral("/Album");
    const QString deep = mid + QStringLiteral("/CD1");
    const QString plain = top + QStringLiteral("/not shared");
    QDir().mkpath(deep);
    QDir().mkpath(plain);

    SharedDirWatcher watcher;
    watcher.setTimings(100, 20000, 60000);
    QSet<QString> seen;
    connect(&watcher, &SharedDirWatcher::directoryChanged, &watcher, [&](const QString& dir) { seen.insert(dir); });
    watcher.setRoots({deep});
    QTRY_VERIFY(!watcher.watchesPending());
    watcher.setRoots({deep, mid, top});
    QTRY_VERIFY(!watcher.watchesPending());
    QVERIFY(watcher.polledRoots().isEmpty());

    for (const QString& dir : {deep, mid, top}) {
        QTest::qWait(400);   // what came before has settled
        seen.clear();
        touch(plain, QStringLiteral("x") + QString::number(dir.size()));
        touch(dir, QStringLiteral("f"));
        QTRY_VERIFY_WITH_TIMEOUT(seen.contains(dir), 10000);
        QTest::qWait(400);
        QCOMPARE(seen, QSet<QString>{dir});
    }

    // the outer one unshared again
    watcher.setRoots({deep});
    QTest::qWait(400);
    seen.clear();
    touch(top, QStringLiteral("g"));
    touch(deep, QStringLiteral("g"));
    QTRY_VERIFY_WITH_TIMEOUT(seen.contains(deep), 10000);
    QTest::qWait(400);
    QCOMPARE(seen, QSet<QString>{deep});
}

// Windows refused it: a handle was open on each watched folder.
void tst_SharedDirWatcher::aFolderAboveAWatchedOneCanBeRenamed()
{
    eMule::testing::TempDir tmp;
    const QString top = tmp.filePath(QStringLiteral("share"));
    const QString mid = top + QStringLiteral("/Album");
    const QString deep = mid + QStringLiteral("/CD1");
    QDir().mkpath(deep);

    SharedDirWatcher watcher;
    watcher.setPresenceInterval(0);
    watcher.setTimings(100, 20000, 60000);
    QSet<QString> seen;
    connect(&watcher, &SharedDirWatcher::directoryChanged, &watcher, [&](const QString& dir) { seen.insert(dir); });
    // one by one: the outer watches come after the inner
    for (const QStringList& roots : {QStringList{deep}, {deep, mid}, {deep, mid, top}}) {
        watcher.setRoots(roots);
        QTRY_VERIFY(!watcher.watchesPending());
    }

    QVERIFY(QDir().rename(mid, top + QStringLiteral("/Renamed")));
    QTRY_VERIFY_WITH_TIMEOUT(seen.contains(top), 10000);

    // made again under the old name: watched again
    make(deep, QStringLiteral("f"));
    watcher.setRoots({top});
    watcher.setRoots({top, mid, deep});
    QTRY_VERIFY(!watcher.watchesPending());
    QVERIFY(watcher.polledRoots().isEmpty());
    QTest::qWait(400);
    seen.clear();
    touch(deep, QStringLiteral("g"));
    QTRY_VERIFY_WITH_TIMEOUT(seen.contains(deep), 10000);
}

void tst_SharedDirWatcher::windowsWatchesAreShared()
{
#ifndef Q_OS_WIN
    QSKIP("Windows only");
#else
    eMule::testing::TempDir tmp;
    const QString top = tmp.filePath(QStringLiteral("share"));
    const QString a = top + QStringLiteral("/a");
    const QString b = top + QStringLiteral("/a/b");
    const QString other = tmp.filePath(QStringLiteral("share2"));   // same start, not below
    QDir().mkpath(b);
    QDir().mkpath(other);

    QStringList seen;
    WinDirWatcher watcher([&](const QString& dir) { seen.append(dir); });
    QVERIFY(watcher.add(b));
    touch(b, QStringLiteral("early"));   // not read yet when the outer watch takes over
    QVERIFY(watcher.add(other));
    QVERIFY(watcher.add(top));
    QCOMPARE(watcher.watchCount(), 2);
    QTRY_VERIFY(seen.contains(b));
    QVERIFY(watcher.add(a));
    QCOMPARE(watcher.watchCount(), 2);
    QVERIFY(!watcher.add(top + QStringLiteral("/none")));
    QVERIFY(!watcher.contains(top + QStringLiteral("/none")));

    // the outer one goes and comes back
    watcher.remove(top);
    QVERIFY(!watcher.contains(top) && watcher.contains(b));
    QVERIFY(watcher.add(top));
    QCOMPARE(watcher.watchCount(), 2);

    // more at once than the buffer holds
    seen.clear();
    for (int i = 0; i < 1500; ++i)
        touch(a, QStringLiteral("a rather long file name to fill the buffer %1").arg(i));
    QTRY_VERIFY(seen.contains(a));

    // the top itself renamed: its handle goes along
    QVERIFY(QDir().rename(top, tmp.filePath(QStringLiteral("moved"))));
    QVERIFY(!watcher.contains(b));
    QVERIFY(!watcher.contains(top));
    QCOMPARE(watcher.watchCount(), 1);
    // deleted
    seen.clear();
    QVERIFY(QDir(other).removeRecursively());
    QTRY_VERIFY(seen.contains(other));
    QVERIFY(!watcher.contains(other));
    QCOMPARE(watcher.watchCount(), 0);
#endif
}

// A tree watch does not see through a junction: what is behind has a watch of its own.
void tst_SharedDirWatcher::windowsWatchBehindAJunction()
{
#ifndef Q_OS_WIN
    QSKIP("Windows only");
#else
    eMule::testing::TempDir tmp;
    const QString top = tmp.filePath(QStringLiteral("share"));
    const QString target = tmp.filePath(QStringLiteral("target"));
    const QString link = top + QStringLiteral("/link");
    QDir().mkpath(top);
    QDir().mkpath(target + QStringLiteral("/sub"));
    if (QProcess::execute(QStringLiteral("cmd"), {QStringLiteral("/c"), QStringLiteral("mklink"), QStringLiteral("/J"),
                                                  QDir::toNativeSeparators(link), QDir::toNativeSeparators(target)}) != 0)
        QSKIP("no junctions here");

    QStringList seen;
    WinDirWatcher watcher([&](const QString& dir) { seen.append(dir); });
    const QString sub = link + QStringLiteral("/sub");
    QVERIFY(watcher.add(sub) && watcher.add(top) && watcher.add(link));
    QCOMPARE(watcher.watchCount(), 2);
    touch(link, QStringLiteral("f"));
    QTRY_VERIFY(seen.contains(link));
    touch(sub, QStringLiteral("f"));
    QTRY_VERIFY(seen.contains(sub));
    QVERIFY(QDir().rmdir(link));   // the junction only, not what it points to
#endif
}

QTEST_GUILESS_MAIN(tst_SharedDirWatcher)
#include "tst_SharedDirWatcher.moc"
