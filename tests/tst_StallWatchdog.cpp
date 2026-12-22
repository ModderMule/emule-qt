/// @file tst_StallWatchdog.cpp
/// @brief Tests for StallWatchdog — a blocked main thread is reported once, with a file —
/// and BackgroundFileWriter, which keeps file syncs off the main thread (report 23), and
/// AtomicFile, the main thread's save without the sync (report 43).

#include "TestHelpers.h"

#include "utils/AtomicFile.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/StallWatchdog.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>

#include <atomic>
#include <chrono>
#include <csignal>

#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <semaphore>
#include <thread>

using namespace eMule;
using namespace std::chrono_literals;

namespace {

/// Busy, not asleep: the stack signal would cut a sleep short
void blockFor(std::chrono::milliseconds ms)
{
    const auto until = std::chrono::steady_clock::now() + ms;
    while (std::chrono::steady_clock::now() < until) {
    }
}

void runLoopFor(std::chrono::milliseconds ms)
{
    const auto until = std::chrono::steady_clock::now() + ms;
    while (std::chrono::steady_clock::now() < until)
        QTest::qWait(20);
}

} // namespace

class tst_StallWatchdog : public QObject {
    Q_OBJECT

private slots:
    void runningLoop_noReport();
    void blockedLoop_reportedOnceWithStack();
    void named_ownFilesLeaveCoreReports();
    void systemSleep_notAStall();
    void phase_namedAndReportedEachLimit();
    void kernelBlocked_stackAddedOnceCallReturns();
    void linuxSyscall_namesTheFile();
    void backgroundWriter_newestWinsAndReadsBack();
    void backgroundWriter_discardDropsQueued();
    void backgroundWriter_flushUnderSkipsOtherFolders();
    void backgroundWriter_producedOnWorker();
    void atomicFile_replacesWholeLeavesNoTemp();
    void atomicFile_cancelKeepsOldFile();
    void backgroundWriter_readFileSeesQueued();
    void backgroundWriter_retriesThenReportsFailure();
    void backgroundWriter_discardEndsRetries();
    void backgroundWriter_folderGoneNoRetries();
    void backgroundWriter_writeAfterRemoveKeepsTheRemoval();
    void backgroundWriter_heldFileGoesOnceFree();
    void backgroundWriter_heldFileWrittenAgainStays();
    void backgroundWriter_stuckTempFileLeavesTheOthers();
    void backgroundWriter_removalWaitsForEarlierWrites();
};

// a .part another reader has open (Windows): not given up on after one try
void tst_StallWatchdog::backgroundWriter_heldFileGoesOnceFree()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("002.part"));
    QVERIFY(BackgroundFileWriter::saveFile(path, "data"));
    BackgroundFileWriter writer;
    {
        eMule::testing::HeldFile held(path);
        if (QFile::remove(path))
            QSKIP("nothing is held here (root)");
        writer.removeLater(path);
        writer.flush();   // does not wait for the reader
        QVERIFY(QFile::exists(path));
    }
    QTRY_VERIFY(!QFile::exists(path));
}

// written again while its removal waited: the new file stays
void tst_StallWatchdog::backgroundWriter_heldFileWrittenAgainStays()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("a.json"));
    QVERIFY(BackgroundFileWriter::saveFile(path, "old"));
    auto& writer = BackgroundFileWriter::instance();
    {
        eMule::testing::HeldFile held(path);
        if (QFile::remove(path))
            QSKIP("nothing is held here (root)");
        writer.removeLater(path);
        writer.flush();
        QVERIFY(!BackgroundFileWriter::readFile(path));   // gone for its readers
    }
    // in place: the same file, so only the writer knows it is new
    writer.write(path, "new", [](const QString& p, const QByteArray& data) {
        QFile f(p);
        return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
    });
    writer.flush();
    QTest::qWait(1000);   // past the next try
    writer.flush();
    QCOMPARE(BackgroundFileWriter::readFile(path), std::optional<QByteArray>("new"));
}

// removed, then written again before the writer got there: the .bak still goes
void tst_StallWatchdog::backgroundWriter_writeAfterRemoveKeepsTheRemoval()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("a.json"));
    const QString bak = path + QStringLiteral(".bak");
    QVERIFY(BackgroundFileWriter::saveFile(path, "old"));
    QVERIFY(BackgroundFileWriter::saveFile(bak, "older"));
    std::binary_semaphore started{0}, go{0};
    BackgroundFileWriter writer;
    writer.write(dir.filePath(QStringLiteral("first")), "x", [&](const QString&, const QByteArray&) {
        started.release();
        go.acquire();
        return true;
    });
    started.acquire();   // the worker is held: both below stay queued
    writer.removeWithBak(path);
    writer.write(path, "new", {});
    QCOMPARE(writer.pending(path), std::optional<QByteArray>("new"));
    go.release();
    writer.flush();
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll(), QByteArray("new"));
    QVERIFY(!QFile::exists(bak));
}

void tst_StallWatchdog::runningLoop_noReport()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    StallWatchdog watchdog(dir.path(), 400ms);
    runLoopFor(1500ms);
    QCOMPARE(watchdog.stallCount(), 0);
    QVERIFY(watchdog.lastReportPath().isEmpty());
}

void tst_StallWatchdog::blockedLoop_reportedOnceWithStack()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    StallWatchdog watchdog(dir.path(), 400ms);
    runLoopFor(300ms);
    blockFor(2000ms);   // one stall, however long
    runLoopFor(500ms);  // the loop runs again: no second report
    QCOMPARE(watchdog.stallCount(), 1);

    const QString path = watchdog.lastReportPath();
    QVERIFY(path.endsWith(QStringLiteral(".stall")));
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QByteArray text = f.readAll();
    QVERIFY(text.contains("main thread stalled for"));
    QVERIFY(text.contains("Main thread stack:"));
#if (!defined(Q_OS_WIN) && __has_include(<execinfo.h>)) || (defined(Q_OS_WIN) && (defined(_M_X64) || defined(_M_ARM64)))
    QVERIFY2(text.contains("#2 "), text.constData());   // frames past the top one
#endif
}

void tst_StallWatchdog::named_ownFilesLeaveCoreReports()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    // a full set of core reports: the GUI's pruning must not touch them
    for (int i = 0; i < StallWatchdog::kKeptReports; ++i) {
        QFile f(dir.filePath(QStringLiteral("stall-2026010%1-000000.stall").arg(i)));
        QVERIFY(f.open(QIODevice::WriteOnly));
    }
    StallWatchdog watchdog(dir.path(), 400ms, StallWatchdog::kDefaultSleepGap, QStringLiteral("GUI"));
    runLoopFor(300ms);
    blockFor(1000ms);
    runLoopFor(300ms);
    QCOMPARE(watchdog.stallCount(), 1);

    const QFileInfo report(watchdog.lastReportPath());
    QVERIFY2(report.fileName().startsWith(QStringLiteral("gui-stall-")), qPrintable(report.fileName()));
    QFile f(report.absoluteFilePath());
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY(f.readAll().startsWith("eMule Qt gui v"));
    QCOMPARE(QDir(dir.path()).entryList({QStringLiteral("stall-*.stall")}, QDir::Files).size(),
             StallWatchdog::kKeptReports);
}

void tst_StallWatchdog::phase_namedAndReportedEachLimit()
{
    // the core start runs before the loop: a long one may stall in several places
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    StallWatchdog watchdog(dir.path(), 400ms);
    watchdog.setPhase(QStringLiteral("core start"));
    blockFor(2000ms);
    watchdog.setPhase({});
    runLoopFor(500ms);
    QVERIFY2(watchdog.stallCount() >= 3, QByteArray::number(watchdog.stallCount()).constData());
    QFile f(watchdog.lastReportPath());
    QVERIFY(f.open(QIODevice::ReadOnly));
    QVERIFY(f.readAll().contains("During: core start"));

    // outside a phase: one report per stall, as before
    const int before = watchdog.stallCount();
    blockFor(2000ms);
    runLoopFor(500ms);
    QCOMPARE(watchdog.stallCount(), before + 1);
}

void tst_StallWatchdog::systemSleep_notAStall()
{
    // a gap under the 100 ms tick: every tick reads as a system sleep and restarts the beat,
    // as the first tick after a real sleep does (report 84)
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    StallWatchdog watchdog(dir.path(), 400ms, 1ms);
    runLoopFor(300ms);
    blockFor(1500ms);
    runLoopFor(300ms);
    QCOMPARE(watchdog.stallCount(), 0);
    QVERIFY(watchdog.lastReportPath().isEmpty());
}

void tst_StallWatchdog::kernelBlocked_stackAddedOnceCallReturns()
{
#if defined(Q_OS_WIN) || !__has_include(<execinfo.h>)
    QSKIP("signal stack capture only");
#else
    // A held signal is what a thread asleep in the kernel does with it (#169): it is
    // taken once the call returns, after the report was written
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    StallWatchdog watchdog(dir.path(), 400ms);
    runLoopFor(300ms);
    sigset_t held;
    sigemptyset(&held);
    sigaddset(&held, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &held, nullptr);
    blockFor(3000ms);   // report at 400 ms, its 2 s wait for the stack runs out
    pthread_sigmask(SIG_UNBLOCK, &held, nullptr);
    runLoopFor(1500ms);
    QCOMPARE(watchdog.stallCount(), 1);

    QFile f(watchdog.lastReportPath());
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QByteArray text = f.readAll();
    QVERIFY2(text.contains("no answer in 2 s"), text.constData());
    const qsizetype late = text.indexOf("Main thread stack once the kernel call returned:");
    QVERIFY2(late > 0, text.constData());
    QVERIFY2(text.indexOf("#2 ", late) > late, text.constData());
#endif
}

void tst_StallWatchdog::linuxSyscall_namesTheFile()
{
#ifndef Q_OS_LINUX
    QSKIP("Linux /proc only");
#else
    // Main thread asleep in read() on a FIFO; a helper writes after the report
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray fifo = QFile::encodeName(dir.filePath(QStringLiteral("stall.fifo")));
    QCOMPARE(::mkfifo(fifo.constData(), 0600), 0);
    const int fd = ::open(fifo.constData(), O_RDWR);   // RDWR: open does not wait for a writer
    QVERIFY(fd >= 0);

    StallWatchdog watchdog(dir.path(), 400ms);
    runLoopFor(300ms);
    sigset_t held;   // the stack signal would cut the read short
    sigemptyset(&held);
    sigaddset(&held, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &held, nullptr);
    std::thread writer([fd] {
        std::this_thread::sleep_for(3000ms);
        static_cast<void>(::write(fd, "x", 1));
    });
    char c = 0;
    QCOMPARE(::read(fd, &c, 1), 1);
    pthread_sigmask(SIG_UNBLOCK, &held, nullptr);
    writer.join();
    ::close(fd);
    runLoopFor(1500ms);
    QCOMPARE(watchdog.stallCount(), 1);

    QFile f(watchdog.lastReportPath());
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QByteArray text = f.readAll();
    const QByteArray want = QByteArray("Syscall: read fd ") + QByteArray::number(fd) + " → " + fifo;
    QVERIFY2(text.contains(want), text.constData());
    QVERIFY2(text.contains("Main thread stack once the kernel call returned:"), text.constData());
#endif
}

namespace {

QByteArray fileBytes(const QString& path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

} // namespace

void tst_StallWatchdog::backgroundWriter_newestWinsAndReadsBack()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString held = dir.filePath(QStringLiteral("held"));
    const QString path = dir.filePath(QStringLiteral("sub/state"));
    std::binary_semaphore release(0);
    std::atomic<int> writes{0};
    BackgroundFileWriter writer;
    // the worker is busy with the first file until released
    writer.write(held, "h", [&release](const QString& p, const QByteArray& d) {
        release.acquire();
        return BackgroundFileWriter::saveFile(p, d);
    });
    const auto counted = [&writes](const QString& p, const QByteArray& d) {
        ++writes;
        return BackgroundFileWriter::saveFile(p, d);
    };
    writer.write(path, "one", counted);
    writer.write(path, "two", counted);
    // not on disk yet, read back from the queue
    QVERIFY(!QFile::exists(path));
    QCOMPARE(writer.pending(path).value_or(QByteArray()), QByteArray("two"));
    QCOMPARE(writer.pending(held).value_or(QByteArray()), QByteArray("h"));
    release.release();
    writer.flush();
    QCOMPARE(fileBytes(path), QByteArray("two"));   // folder made, newest only
    QCOMPARE(writes.load(), 1);
    QCOMPARE(fileBytes(held), QByteArray("h"));
    QVERIFY(!writer.pending(path));
}

void tst_StallWatchdog::backgroundWriter_discardDropsQueued()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString held = dir.filePath(QStringLiteral("held"));
    const QString one = dir.filePath(QStringLiteral("one"));
    const QString nested = dir.filePath(QStringLiteral("kept/a/b"));
    const QString kept = dir.filePath(QStringLiteral("other"));
    std::binary_semaphore release(0);
    BackgroundFileWriter writer;
    writer.write(held, "h", [&release](const QString& p, const QByteArray& d) {
        release.acquire();
        return BackgroundFileWriter::saveFile(p, d);
    });
    writer.write(one, "1", &BackgroundFileWriter::saveFile);
    writer.write(nested, "n", &BackgroundFileWriter::saveFile);
    writer.write(kept, "k", &BackgroundFileWriter::saveFile);
    writer.discard(one);
    writer.discardUnder(dir.filePath(QStringLiteral("kept")));
    QVERIFY(!writer.pending(one));
    QVERIFY(!writer.pending(nested));
    release.release();
    writer.flush();
    QVERIFY(!QFile::exists(one));
    QVERIFY(!QFile::exists(nested));
    QCOMPARE(fileBytes(kept), QByteArray("k"));
}

void tst_StallWatchdog::backgroundWriter_flushUnderSkipsOtherFolders()
{
    // a stop's flush of the ed3k state: never behind a .part.met save on a slow temp mount
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString slow = dir.filePath(QStringLiteral("temp/1.hoster.part.met"));
    const QString state = dir.filePath(QStringLiteral("ed3k/shared-index.dat"));
    const QString beside = dir.filePath(QStringLiteral("ed3kother/x.dat"));
    std::binary_semaphore release(0);
    std::atomic<bool> slowDone{false};
    BackgroundFileWriter writer;
    writer.write(slow, "m", [&](const QString& p, const QByteArray& d) {
        release.acquire();
        slowDone = BackgroundFileWriter::saveFile(p, d);
        return slowDone.load();
    });
    writer.write(state, "s", &BackgroundFileWriter::saveFile);
    writer.flushUnder(dir.filePath(QStringLiteral("ed3k")));
    QCOMPARE(fileBytes(state), QByteArray("s"));
    QVERIFY(!slowDone.load());   // still held: not waited for
    std::binary_semaphore releaseBeside(0);
    writer.write(beside, "b", [&releaseBeside](const QString& p, const QByteArray& d) {
        releaseBeside.acquire();
        return BackgroundFileWriter::saveFile(p, d);
    });
    writer.flushUnder(dir.filePath(QStringLiteral("ed3k")));   // a name prefix is no folder
    release.release();
    releaseBeside.release();
    writer.flush();
    QCOMPARE(fileBytes(slow), QByteArray("m"));
    QCOMPARE(fileBytes(beside), QByteArray("b"));
}

void tst_StallWatchdog::backgroundWriter_producedOnWorker()
{
    // report 28: the bytes are made on the worker, not by the caller
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString held = dir.filePath(QStringLiteral("held"));
    const QString path = dir.filePath(QStringLiteral("resume"));
    std::binary_semaphore release(0);
    std::atomic<int> made{0};
    std::atomic<bool> madeOnCaller{false};
    const auto caller = std::this_thread::get_id();
    BackgroundFileWriter writer;
    writer.write(held, "h", [&release](const QString& p, const QByteArray& d) {
        release.acquire();
        return BackgroundFileWriter::saveFile(p, d);
    });
    writer.writeProduced(path, [&] {
        ++made;
        if (std::this_thread::get_id() == caller)
            madeOnCaller = true;
        return QByteArray("encoded");
    }, &BackgroundFileWriter::saveFile);
    QCOMPARE(made.load(), 0);   // queued, not made yet
    // a read-back makes it on the caller's thread
    QCOMPARE(writer.pending(path).value_or(QByteArray()), QByteArray("encoded"));
    QVERIFY(madeOnCaller.exchange(false));
    release.release();
    writer.flush();
    QCOMPARE(fileBytes(path), QByteArray("encoded"));
    QCOMPARE(made.load(), 2);
    QVERIFY(!madeOnCaller.load());   // the write made it on the worker
    QVERIFY(!writer.pending(path));
}

void tst_StallWatchdog::atomicFile_replacesWholeLeavesNoTemp()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("state.dat"));
    for (const QByteArray& data : {QByteArray("first, the longer one"), QByteArray("second")}) {
        AtomicFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(data), data.size());
        QVERIFY(!QFile::exists(path) || fileBytes(path) != data);   // not there before commit
        QVERIFY(f.commit());
        QCOMPARE(fileBytes(path), data);
    }
    {
        AtomicFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("third");
        QVERIFY(f.commit());
    }
    QCOMPARE(fileBytes(path), QByteArray("third"));
    QCOMPARE(QDir(dir.path()).entryList(QDir::Files), QStringList{QStringLiteral("state.dat")});
}

void tst_StallWatchdog::backgroundWriter_readFileSeesQueued()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("sub/state.json"));
    QVERIFY(!BackgroundFileWriter::readFile(path));   // neither queued nor on disk
    auto& writer = BackgroundFileWriter::instance();
    writer.write(path, QByteArray("one"), {});
    writer.write(path, QByteArray("two"), {});   // newest wins
    QCOMPARE(BackgroundFileWriter::readFile(path).value_or(QByteArray()), QByteArray("two"));
    writer.flush();
    QCOMPARE(fileBytes(path), QByteArray("two"));   // folder made, file landed
    QCOMPARE(BackgroundFileWriter::readFile(path).value_or(QByteArray()), QByteArray("two"));
}

void tst_StallWatchdog::atomicFile_cancelKeepsOldFile()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("state.dat"));
    {
        AtomicFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("kept");
        QVERIFY(f.commit());
    }
    {
        AtomicFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("dropped");
        f.cancelWriting();
        QVERIFY(!f.commit());
    }
    {
        AtomicFile f(path);   // never committed: the destructor drops it
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("dropped too");
    }
    QCOMPARE(fileBytes(path), QByteArray("kept"));
    QCOMPARE(QDir(dir.path()).entryList(QDir::Files), QStringList{QStringLiteral("state.dat")});
}

void tst_StallWatchdog::backgroundWriter_retriesThenReportsFailure()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("state.dat"));
    std::atomic<int> tries{0};
    BackgroundFileWriter writer;
    // fails twice (Windows: a scanner holding the file), then lands
    writer.write(path, "a", [&tries](const QString& p, const QByteArray& d) {
        return ++tries > 2 && BackgroundFileWriter::saveFile(p, d);
    });
    writer.flush();
    QCOMPARE(tries.load(), 3);
    QCOMPARE(fileBytes(path), QByteArray("a"));
    QVERIFY(!writer.failed(path));

    // never lands: failed after all tries, the old file stays
    tries = 0;
    writer.write(path, "b", [&tries](const QString&, const QByteArray&) {
        ++tries;
        return false;
    });
    writer.flush();
    QCOMPARE(tries.load(), 4);
    QVERIFY(writer.failed(path));
    QCOMPARE(fileBytes(path), QByteArray("a"));

    // newer data clears it
    writer.write(path, "c", &BackgroundFileWriter::saveFile);
    QVERIFY(!writer.failed(path));
    writer.flush();
    QCOMPARE(fileBytes(path), QByteArray("c"));
    QVERIFY(!writer.failed(path));
}

void tst_StallWatchdog::backgroundWriter_discardEndsRetries()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("state.dat"));
    std::counting_semaphore<16> tried(0);
    std::atomic<int> tries{0};
    BackgroundFileWriter writer;
    writer.write(path, "x", [&](const QString&, const QByteArray&) {
        ++tries;
        tried.release();
        return false;
    });
    tried.acquire();   // the first try failed, the retries wait
    QElapsedTimer timer;
    timer.start();
    writer.discard(path);   // the caller removes the file next: no more tries
    QVERIFY2(timer.elapsed() < 1000, "discard waited for all retries");
    QVERIFY(tries.load() <= 2);   // 1, unless the 100 ms retry won the race
    QVERIFY(!writer.failed(path));
    QVERIFY(!QFile::exists(path));
}

void tst_StallWatchdog::backgroundWriter_folderGoneNoRetries()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("gone/state.dat"));
    std::atomic<int> tries{0};
    BackgroundFileWriter writer;
    // a writer that makes no folders: the folder was deleted after the save was queued
    writer.write(path, "x", [&tries](const QString& p, const QByteArray& d) {
        ++tries;
        QFile f(p);
        return f.open(QIODevice::WriteOnly) && f.write(d) == d.size();
    });
    QElapsedTimer timer;
    timer.start();
    writer.flush();
    QCOMPARE(tries.load(), 1);
    QVERIFY2(timer.elapsed() < 1000, "flush waited for retries into a missing folder");
    QVERIFY(writer.failed(path));
}

// one call stuck on a cloud mount: the config and most other part files still land
void tst_StallWatchdog::backgroundWriter_stuckTempFileLeavesTheOthers()
{
    QTemporaryDir dir;
    std::binary_semaphore stuck{0};
    std::atomic<int> landed{0};
    BackgroundFileWriter writer;
    const QString hung = dir.filePath(QStringLiteral("hung.hoster.part.hash"));
    writer.write(hung, "h", [&stuck](const QString& p, const QByteArray& d) {
        stuck.acquire();
        return BackgroundFileWriter::saveFile(p, d);
    });
    const auto count = [&landed](const QString& p, const QByteArray& d) {
        ++landed;
        return BackgroundFileWriter::saveFile(p, d);
    };
    constexpr int kFiles = 64;
    for (int i = 0; i < kFiles; ++i)
        writer.write(dir.filePath(QStringLiteral("f%1.hoster.part.met").arg(i)), "m", count);
    writer.write(dir.filePath(QStringLiteral("known.met")), "k", {});
    writer.flush(dir.filePath(QStringLiteral("known.met")));
    // those that share its worker wait, about one in eight
    QTRY_VERIFY2(landed.load() >= kFiles / 2, qPrintable(QString::number(landed.load())));
    QVERIFY(!writer.flushFor(50ms));
    QCOMPARE(writer.outstanding().value(0), hung);
    // the same file's own order holds
    writer.write(hung, "newer", {});
    stuck.release();
    writer.flush();
    QVERIFY(writer.flushFor(0ms));
    QCOMPARE(landed.load(), kFiles);
    QCOMPARE(BackgroundFileWriter::readFile(hung), std::optional<QByteArray>("newer"));
    for (int i = 0; i < kFiles; ++i)
        QVERIFY(QFile::exists(dir.filePath(QStringLiteral("f%1.hoster.part.met").arg(i))));
}

// a move writes the new .met, then takes the old one away: never the other way round
void tst_StallWatchdog::backgroundWriter_removalWaitsForEarlierWrites()
{
    QTemporaryDir dir;
    std::binary_semaphore stuck{0};
    BackgroundFileWriter writer;
    constexpr int kFiles = 16;
    const auto old = [&dir](int i) { return dir.filePath(QStringLiteral("old%1.part.met").arg(i)); };
    for (int i = 0; i < kFiles; ++i)
        QVERIFY(BackgroundFileWriter::saveFile(old(i), "old"));
    const QString fresh = dir.filePath(QStringLiteral("new.part.met"));
    writer.write(fresh, "new", [&stuck](const QString& p, const QByteArray& d) {
        stuck.acquire();
        return BackgroundFileWriter::saveFile(p, d);
    });
    std::atomic<bool> early{false};
    for (int i = 0; i < kFiles; i += 2) {
        writer.removeLater(old(i));
        writer.writeAfterOthers(old(i + 1), {}, [&early, fresh](const QString& p, const QByteArray&) {
            if (!QFile::exists(fresh))
                early = true;
            return QFile::remove(p);
        });
    }
    QTest::qWait(200);
    for (int i = 0; i < kFiles; ++i)
        QVERIFY(QFile::exists(old(i)));
    stuck.release();
    writer.flush();
    QVERIFY(!early.load());
    QVERIFY(QFile::exists(fresh));
    for (int i = 0; i < kFiles; ++i)
        QVERIFY(!QFile::exists(old(i)));
}

QTEST_GUILESS_MAIN(tst_StallWatchdog)
#include "tst_StallWatchdog.moc"
