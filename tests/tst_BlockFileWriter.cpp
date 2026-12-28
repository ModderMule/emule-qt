/// @file tst_BlockFileWriter.cpp
/// @brief BlockFileWriter: ordered block writes off the main thread, discard, flush, remove, size.

#include "TestHelpers.h"

#include "utils/BackgroundFileWriter.h"
#include "utils/BlockFileWriter.h"
#include "utils/ShutdownFlag.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QScopeGuard>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>
#include <chrono>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

using namespace eMule;

class TestBlockFileWriter : public QObject {
    Q_OBJECT

private slots:
    void write_landsInOrderThenTellsOnTheContextThread();
    void write_failureIsTold();
    void discard_dropsQueuedWithoutDone();
    void flush_waitsAndCloses();
    void whenWritten_tellsAfterTheQueuedOnes();
    void write_makesTheFolder();
    void remove_dropsQueuedThenUnlinksInOrder();
    void remove_runsWhenTheWriterGoes();
    void discard_keepsAQueuedRemove();
    void sizeOf_tellsAfterTheQueuedOnes();
    void remove_leavesNoBytesCounted();
    void discard_closesTheFile();
    void retire_landsAfterTheOwnerWent();
    void remove_heldFileGoesOnceFree();
    void remove_heldFileWrittenAgainStays();
    void aStuckDriveHoldsUpItsOwnWritesOnly();
    void aFileKeepsItsLaneWhileTheMountTableChanges();
    void stateFilesOfAStuckDriveHoldUpNoOther();
    void writeFirstLeadsItsLane();
};

// a reader has the file open (Windows): tried again, the folder goes after it
void TestBlockFileWriter::remove_heldFileGoesOnceFree()
{
    QTemporaryDir dir;
    const QString pkg = dir.filePath(QStringLiteral("pkg"));
    const QString path = pkg + QStringLiteral("/h.part");
    BlockFileWriter w(this);
    w.write(path, 0, QByteArray(1024, 'x'), {});
    w.flush(path);
    {
        eMule::testing::HeldFile held(path);
        if (QFile::remove(path))
            QSKIP("nothing is held here (root)");
        w.remove(path, {pkg});
        w.flush(path);
        QVERIFY(QFile::exists(path));
        qint64 told = -2;
        w.sizeOf(path, [&](qint64 size) { told = size; });
        QTRY_COMPARE(told, qint64(-1));   // removed, for whoever asks
    }
    QTRY_VERIFY(!QFile::exists(path));
    QTRY_VERIFY(!QFileInfo::exists(pkg));
}

// added again while the old file was held: its blocks must not go
void TestBlockFileWriter::remove_heldFileWrittenAgainStays()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("i.part"));
    BlockFileWriter w(this);
    w.write(path, 0, QByteArray(1024, 'x'), {});
    w.flush(path);
    {
        eMule::testing::HeldFile held(path);
        if (QFile::remove(path))
            QSKIP("nothing is held here (root)");
        w.remove(path);
        w.flush(path);
        w.write(path, 0, QByteArray(1024, 'y'), {});
        w.flush(path);
    }
    QTest::qWait(1000);   // past the next try
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.read(1), QByteArrayLiteral("y"));
}

void TestBlockFileWriter::write_landsInOrderThenTellsOnTheContextThread()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("a.part"));
    BlockFileWriter w(this);
    QList<int> order;
    bool otherThread = false;
    for (int i = 0; i < 8; ++i)
        w.write(path, std::uint64_t(i) * 4, QByteArray(4, char('a' + i)), [&, i](const QString& error) {
            QVERIFY(error.isEmpty());
            otherThread |= QThread::currentThread() != thread();
            order << i;
        });
    // the same offset again: the later one wins
    w.write(path, 0, QByteArrayLiteral("zzzz"), {});
    QTRY_COMPARE(order.size(), 8);
    QCOMPARE(order, (QList<int>{0, 1, 2, 3, 4, 5, 6, 7}));
    QVERIFY(!otherThread);
    w.flush(path);
    QCOMPARE(w.queuedBytes(path), 0u);
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll(), QByteArrayLiteral("zzzzbbbbccccddddeeeeffffgggghhhh"));
}

void TestBlockFileWriter::write_failureIsTold()
{
    QTemporaryDir dir;
    BlockFileWriter w(this);
    QString told;
    bool called = false;
    // a file where its folder would be: no folder can be made
    QFile blocker(dir.filePath(QStringLiteral("blocker")));
    QVERIFY(blocker.open(QIODevice::WriteOnly));
    blocker.close();
    w.write(dir.filePath(QStringLiteral("blocker/x.part")), 0, QByteArrayLiteral("x"), [&](const QString& error) {
        told = error;
        called = true;
    });
    QTRY_VERIFY(called);
    QVERIFY(!told.isEmpty());
}

void TestBlockFileWriter::discard_dropsQueuedWithoutDone()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("d.part"));
    BlockFileWriter w(this);
    for (int i = 0; i < 64; ++i)
        w.write(path, std::uint64_t(i) * 65536, QByteArray(65536, 'x'), {});
    w.discard(path);
    QCOMPARE(w.queuedBytes(path), 0u);
    // the file can go now: nothing lands after to make it again
    QFile::remove(path);
    QTest::qWait(100);
    QVERIFY(!QFile::exists(path));
}

void TestBlockFileWriter::flush_waitsAndCloses()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("f.part"));
    const QString moved = dir.filePath(QStringLiteral("f.done"));
    BlockFileWriter w(this);
    for (int i = 0; i < 16; ++i)
        w.write(path, std::uint64_t(i) * 1024, QByteArray(1024, char('0' + i % 10)), {});
    w.flush(path);
    QCOMPARE(QFileInfo(path).size(), 16 * 1024);
    QVERIFY(QFile::rename(path, moved));   // closed: Windows renames an open file not
}

void TestBlockFileWriter::whenWritten_tellsAfterTheQueuedOnes()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("w.part"));
    BlockFileWriter w(this);
    // nothing queued: the caller goes on, no then()
    QVERIFY(!w.whenWritten(path, [](const QString&) { QFAIL("nothing was queued"); }));
    QList<int> order;
    for (int i = 0; i < 4; ++i)
        w.write(path, std::uint64_t(i) * 1024 * 1024, QByteArray(1024 * 1024, char('a' + i)), [&order, i](const QString&) { order << i; });
    bool told = false;
    qint64 sizeThen = -1;
    QVERIFY(w.whenWritten(path, [&](const QString& error) {
        QVERIFY(error.isEmpty());
        told = true;
        order << -1;
        sizeThen = QFileInfo(path).size();
    }));
    QVERIFY(!told);   // never right away
    QTRY_VERIFY(told);
    QCOMPARE(order, (QList<int>{0, 1, 2, 3, -1}));
    QCOMPARE(sizeThen, qint64(4 * 1024 * 1024));
    QCOMPARE(w.queuedBytes(path), 0u);
}

void TestBlockFileWriter::write_makesTheFolder()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("new/sub/m.part"));
    BlockFileWriter w(this);
    QString told = QStringLiteral("none");
    w.write(path, 0, QByteArrayLiteral("abc"), [&](const QString& error) { told = error; });
    QTRY_VERIFY(told != QStringLiteral("none"));
    QVERIFY(told.isEmpty());
    QCOMPARE(QFileInfo(path).size(), 3);
}

void TestBlockFileWriter::remove_dropsQueuedThenUnlinksInOrder()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("pkg/r.part"));
    const QString pkg = dir.filePath(QStringLiteral("pkg"));
    BlockFileWriter w(this);
    int dones = 0;
    for (int i = 0; i < 32; ++i)
        w.write(path, std::uint64_t(i) * 65536, QByteArray(65536, 'x'), [&dones](const QString&) { ++dones; });
    w.remove(path, {pkg});   // no wait
    // queued after the remove: the file is made anew from these
    w.write(path, 0, QByteArrayLiteral("new"), {});
    w.flush(path);
    QCOMPARE(QFileInfo(path).size(), 3);
    QCOMPARE(w.queuedBytes(path), 0u);
    // the folder goes with the file once empty
    w.remove(path, {pkg});
    w.flush(path);
    QVERIFY(!QFile::exists(path));
    QVERIFY(!QFileInfo::exists(pkg));
}

void TestBlockFileWriter::remove_runsWhenTheWriterGoes()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("g.part"));
    {
        BlockFileWriter w(this);
        for (int i = 0; i < 16; ++i)
            w.write(path, std::uint64_t(i) * 65536, QByteArray(65536, 'x'), {});
        w.flush(path);
        w.write(path, 0, QByteArray(65536, 'y'), {});
        w.remove(path);
    }
    QVERIFY(!QFile::exists(path));
}

void TestBlockFileWriter::discard_keepsAQueuedRemove()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("k.part"));
    BlockFileWriter w(this);
    w.write(path, 0, QByteArray(1024, 'x'), {});
    w.flush(path);
    w.remove(path);
    w.discard(path);
    w.flush(path);
    QVERIFY(!QFile::exists(path));
}

void TestBlockFileWriter::sizeOf_tellsAfterTheQueuedOnes()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("s.part"));
    BlockFileWriter w(this);
    qint64 missing = 0;
    bool otherThread = false;
    w.sizeOf(path, [&](qint64 size) {
        missing = size;
        otherThread |= QThread::currentThread() != thread();
    });
    QTRY_COMPARE(missing, qint64(-1));
    for (int i = 0; i < 4; ++i)
        w.write(path, std::uint64_t(i) * 1024 * 1024, QByteArray(1024 * 1024, 'z'), {});
    qint64 told = -2;
    w.sizeOf(path, [&](qint64 size) { told = size; });
    QCOMPARE(told, qint64(-2));   // never right away
    QTRY_COMPARE(told, qint64(4 * 1024 * 1024));
    QVERIFY(!otherThread);
}

// remove() under a write in progress left the dropped ones' bytes counted for good
void TestBlockFileWriter::remove_leavesNoBytesCounted()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("b.part"));
    BlockFileWriter w(this);
    bool told = false;
    for (int round = 0; round < 20; ++round) {
        for (int i = 0; i < 16; ++i)
            w.write(path, std::uint64_t(i) * 1048576, QByteArray(1048576, 'x'), {});
        QVERIFY(w.queuedBytes() > 0 || w.queuedBytes(path) == 0);
        (void)w.whenWritten(path, [&told](const QString&) { told = true; });
        w.remove(path);
        QVERIFY(w.queuedBytes(path) <= 1048576);   // at most the one in progress
        w.flush(path);
        QCOMPARE(w.queuedBytes(path), std::uint64_t(0));
    }
    QTest::qWait(50);
    QVERIFY(!told);   // dropped with the writes
    QCOMPARE(w.queuedBytes(), std::uint64_t(0));
}

// discard() while other jobs of the file or of another one are queued: not left open
void TestBlockFileWriter::discard_closesTheFile()
{
#ifdef Q_OS_UNIX
    const auto isOpen = [](const QString& path) {
        struct stat want{};
        if (::stat(QFile::encodeName(path).constData(), &want) != 0)
            return false;
        for (int fd = 0; fd < 256; ++fd) {
            struct stat st{};
            if (::fstat(fd, &st) == 0 && st.st_dev == want.st_dev && st.st_ino == want.st_ino)
                return true;
        }
        return false;
    };
    QTemporaryDir dir;
    const QString a = dir.filePath(QStringLiteral("a.part"));
    const QString b = dir.filePath(QStringLiteral("b.part"));
    BlockFileWriter w(this);
    for (int round = 0; round < 50; ++round) {
        for (int i = 0; i < 8; ++i) {
            w.write(a, std::uint64_t(i) * 65536, QByteArray(65536, 'a'), {});
            w.write(b, std::uint64_t(i) * 65536, QByteArray(65536, 'b'), {});
        }
        w.sizeOf(a, [](qint64) {});
        QThread::usleep(unsigned(round * 10));
        w.discard(a);
        QVERIFY(!isOpen(a));
        w.flush(b);
        QVERIFY(!isOpen(b));
    }
#else
    QSKIP("looks at file descriptors");
#endif
}

// a shutdown: the owner goes at once, the write in progress and the removes still land
void TestBlockFileWriter::retire_landsAfterTheOwnerWent()
{
    setShuttingDown(true);
    const auto unflag = qScopeGuard([] { setShuttingDown(false); });
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("r.part"));
    const QString gone = dir.filePath(QStringLiteral("gone.part"));
    { QFile f(gone); QVERIFY(f.open(QIODevice::WriteOnly)); }
    constexpr qint64 kBig = 64 * 1024 * 1024;
    bool told = false;
    {
        QObject owner;
        auto w = std::make_unique<BlockFileWriter>(&owner);
        w->write(path, 0, QByteArray(kBig, 'x'), [&told](const QString&) { told = true; });
        QTRY_VERIFY(QFile::exists(path));   // in progress, or just done
        w->write(path, kBig, QByteArray(1024, 'y'), {});
        w->dropQueued(path);
        w->remove(gone);
        BlockFileWriter::retire(std::move(w));
    }
    while (!BlockFileWriter::waitRetired(std::chrono::seconds(20)))
        QFAIL("still writing");
    QVERIFY(BlockFileWriter::retiredPaths().isEmpty());
    QVERIFY(QFileInfo(path).size() >= kBig);
    QVERIFY(!QFile::exists(gone));
    QCoreApplication::processEvents();
    Q_UNUSED(told)   // only if it landed before the owner went
}

namespace {
/// "slow/x" → "slow"
QString folderAsDrive(const QString& path) { return QFileInfo(path).dir().dirName(); }
} // namespace

// a cloud mount stuck in open(): the writes, removes and stats of the other drives go on
void TestBlockFileWriter::aStuckDriveHoldsUpItsOwnWritesOnly()
{
    QTemporaryDir dir;
    const QString slow = dir.filePath(QStringLiteral("slow/a.part"));
    const QString fast = dir.filePath(QStringLiteral("fast/b.part"));
    QSemaphore entered, gate;
    BlockFileWriter w(this);
    w.setDriveResolver(folderAsDrive);
    w.setBeforeWriteHook([&](const QString& path) {
        if (path == slow) {
            entered.release();
            gate.acquire();
        }
    });
    const auto open = qScopeGuard([&gate] { gate.release(1000); });   // before the writer goes
    QList<int> slowDone;
    for (int i = 0; i < 3; ++i)
        w.write(slow, std::uint64_t(i) * 1024, QByteArray(1024, 's'), [&slowDone, i](const QString&) { slowDone << i; });
    QVERIFY(entered.tryAcquire(1, 5000));

    bool told = false;
    w.write(fast, 0, QByteArray(2048, 'f'), [&told](const QString& error) { told = error.isEmpty(); });
    QTRY_VERIFY(told);
    qint64 size = -2;
    w.sizeOf(fast, [&size](qint64 s) { size = s; });
    QTRY_COMPARE(size, qint64(2048));
    w.remove(fast);
    w.flush(fast);
    QVERIFY(!QFile::exists(fast));

    QVERIFY(slowDone.isEmpty());
    QCOMPARE(w.driveCount(), std::size_t(2));
    QCOMPARE(w.queuedBytes(), std::uint64_t(3 * 1024));
    QCOMPARE(w.queuedBytesOnDrive(slow), std::uint64_t(3 * 1024));
    QCOMPARE(w.queuedBytesOnDrive(fast), std::uint64_t(0));
    gate.release(1000);
    QTRY_COMPARE(slowDone, (QList<int>{0, 1, 2}));   // in order
    QCOMPARE(w.queuedBytes(), std::uint64_t(0));
}

// a mount that comes or goes: the file's queued writes and the new ones stay in order
void TestBlockFileWriter::aFileKeepsItsLaneWhileTheMountTableChanges()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("m.part"));
    QSemaphore entered, gate;
    std::atomic<int> drive{1};
    BlockFileWriter w(this);
    w.setDriveResolver([&drive](const QString&) { return QString::number(drive.load()); });
    w.setBeforeWriteHook([&](const QString&) {
        entered.release();
        gate.acquire();
    });
    const auto open = qScopeGuard([&gate] { gate.release(1000); });
    w.write(path, 0, QByteArrayLiteral("old"), {});
    QVERIFY(entered.tryAcquire(1, 5000));
    drive = 2;
    w.write(path, 0, QByteArrayLiteral("new"), {});
    QCOMPARE(w.driveCount(), std::size_t(1));
    gate.release(1000);
    w.flush(path);
    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll(), QByteArrayLiteral("new"));
    f.close();
    // nothing of it left: the drive it is on now
    w.write(path, 0, QByteArrayLiteral("2nd"), {});
    QCOMPARE(w.driveCount(), std::size_t(2));
    w.flush(path);
}

// .met saves: all temp lanes stuck on one mount, those of a local disk still land
void TestBlockFileWriter::stateFilesOfAStuckDriveHoldUpNoOther()
{
    QTemporaryDir dir;
    QSemaphore gate;
    BackgroundFileWriter w;
    w.setDriveResolver(folderAsDrive);
    const auto open = qScopeGuard([&gate] { gate.release(1000); });
    for (int i = 0; i < 64; ++i)   // more than its lanes
        w.write(dir.filePath(QStringLiteral("slow/%1.part.met").arg(i)), "s", [&gate](const QString&, const QByteArray&) {
            gate.acquire();
            return true;
        });
    QStringList fast;
    for (int i = 0; i < 64; ++i) {
        fast << dir.filePath(QStringLiteral("fast/%1.part.met").arg(i));
        w.write(fast.last(), "f", {});
    }
    const auto landed = [&fast] { return std::ranges::all_of(fast, [](const QString& p) { return QFile::exists(p); }); };
    QTRY_VERIFY(landed());
    QCOMPARE(w.queuedUnder(dir.filePath(QStringLiteral("slow"))).writes.size(), qsizetype(64));
    QVERIFY(w.pending(dir.filePath(QStringLiteral("slow/63.part.met"))));
    gate.release(1000);
    w.flush();
    QVERIFY(w.outstanding().isEmpty());
}

// a hash state goes before the .met files queued; one replaced by a removal goes behind them
// again (it waits for the older writes: in front of them it never ended)
void TestBlockFileWriter::writeFirstLeadsItsLane()
{
    QTemporaryDir dir;
    QSemaphore gate;
    QSemaphore started;
    QMutex mutex;
    QStringList done;
    BackgroundFileWriter w;
    w.setDriveResolver(folderAsDrive);
    const auto open = qScopeGuard([&gate] { gate.release(1000); });
    const auto note = [&](const QString& p, const QByteArray&) {
        const QMutexLocker lock(&mutex);
        done << QFileInfo(p).fileName();
        return true;
    };
    // one part name: one lane
    const auto at = [&dir](const char* suffix) { return dir.filePath(QStringLiteral("d/1.part") + QLatin1StringView(suffix)); };
    w.write(at(".busy"), "b", [&](const QString&, const QByteArray&) {
        started.release();
        gate.acquire();
        return true;
    });
    started.acquire();
    w.write(at(".met"), "m", note);
    w.write(at(".src"), "s", note);
    w.writeFirst(at(".hash"), "h", note);
    w.writeFirst(at(".hash2"), "h", note);
    w.writeFirst(at(".gone"), "g", note);
    w.writeAfterOthers(at(".gone"), "g", note);
    gate.release(1000);
    QVERIFY(w.flushFor(std::chrono::seconds(10)));
    QCOMPARE(done, (QStringList{QStringLiteral("1.part.hash"), QStringLiteral("1.part.hash2"), QStringLiteral("1.part.met"),
                                QStringLiteral("1.part.src"), QStringLiteral("1.part.gone")}));
}

QTEST_MAIN(TestBlockFileWriter)
#include "tst_BlockFileWriter.moc"
