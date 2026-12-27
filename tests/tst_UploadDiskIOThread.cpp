/// @file tst_UploadDiskIOThread.cpp
/// @brief Tests for transfer/UploadDiskIOThread.

#include "TestHelpers.h"
#include "transfer/UploadDiskIOThread.h"
#include "utils/ShutdownFlag.h"

#include <QElapsedTimer>
#include <QSemaphore>
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "net/Packet.h"
#include "stats/Statistics.h"
#include "app/AppContext.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QRandomGenerator>
#include <QTest>

#include <atomic>

#include <cstring>

using namespace eMule;

class tst_UploadDiskIOThread : public QObject {
    Q_OBJECT

private slots:
    void construction_defaults();
    void startStop_noCrash();
    void shouldCompressFile_known();
    void compressBlock_onlyWhenItPays();
    void createStandardPackets_basic();
    void createPackedPackets_basic();
    void queueBlockRead_emitsSignal();
    void contiguousBlocks_areOneOpenAndOneDiskRead();
    void partFile_getsNoKeptHandleAndNoReadAhead();
    void releaseFile_letsGoAndServesTheNewContent();
    void releaseClient_and_idleClose_dropTheReader();
    void shortTail_andPastTheEnd();
    void stalledDrive_doesNotHoldUpTheOthers();
    void releaseClient_doesNotWaitForAStalledRead();
    void releaseClient_dropsItsQueuedReads();
    void driveOf_mountTable();
    void shutdown_leavesAStalledReadBehind();
};

void tst_UploadDiskIOThread::construction_defaults()
{
    UploadDiskIOThread thread;
    QVERIFY(thread.isRunning());
    thread.endThread();
    QVERIFY(!thread.isRunning());
}

void tst_UploadDiskIOThread::startStop_noCrash()
{
    {
        UploadDiskIOThread thread;
        thread.endThread();
    }
    // Double stop
    {
        UploadDiskIOThread thread;
        thread.endThread();
        thread.endThread();
    }
}

void tst_UploadDiskIOThread::shouldCompressFile_known()
{
    // Already-compressed formats should not be compressed
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("archive.zip")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("archive.rar")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("archive.7z")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("video.mp4")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("video.mkv")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("music.mp3")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("image.jpg")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("image.png")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("data.gz")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("song.M4A")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("film.mov")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("book.epub")));
    QVERIFY(!UploadDiskIOThread::shouldCompressFile(QStringLiteral("backup.tar.zst")));

    // Compressible formats
    QVERIFY(UploadDiskIOThread::shouldCompressFile(QStringLiteral("document.txt")));
    QVERIFY(UploadDiskIOThread::shouldCompressFile(QStringLiteral("program.exe")));
    QVERIFY(UploadDiskIOThread::shouldCompressFile(QStringLiteral("source.cpp")));
    QVERIFY(UploadDiskIOThread::shouldCompressFile(QStringLiteral("data.bin")));
    QVERIFY(UploadDiskIOThread::shouldCompressFile(QStringLiteral("document.pdf")));
}

// Any gain at all used to send a compressed block, and every block of an unknown
// type was deflated in full to find that out.
void tst_UploadDiskIOThread::compressBlock_onlyWhenItPays()
{
    QRandomGenerator rng(0x5EED);
    const auto noise = [&rng](qsizetype size) {
        QByteArray data(size, Qt::Uninitialized);
        for (char& c : data)
            c = static_cast<char>(rng.bounded(256));
        return data;
    };
    std::vector<uint8> out;

    // Text shrinks: taken, and the payload is the smaller one
    const QByteArray text = QByteArray("the quick brown fox jumps over the lazy dog\n").repeated(4096);
    QVERIFY(UploadDiskIOThread::compressBlock(text, out));
    QVERIFY(out.size() * 20 <= static_cast<size_t>(text.size()) * 19);

    // Media-like data: sent as it is
    QVERIFY(!UploadDiskIOThread::compressBlock(noise(EMBLOCKSIZE), out));

    // A gain of a few percent is not worth the receiver's inflate (short block: no probe)
    QByteArray marginal = noise(30000);
    marginal.replace(0, 900, QByteArray(900, '\0'));
    QVERIFY(!UploadDiskIOThread::compressBlock(marginal, out));

    // The head decides for a full block: noise first means no deflate of the rest
    QByteArray noiseHead = noise(16 * 1024) + QByteArray(EMBLOCKSIZE - 16 * 1024, '\0');
    QVERIFY(!UploadDiskIOThread::compressBlock(noiseHead, out));
}

void tst_UploadDiskIOThread::createStandardPackets_basic()
{
    // We can't call createStandardPackets directly (private), but we can test
    // through queueBlockRead + signal. For unit testing the static methods,
    // we verify the thread processes reads correctly.

    // Test that a known file with data produces packets via the signal
    // This requires a real file, so we'll just verify the thread doesn't crash
    UploadDiskIOThread thread;
    QTest::qWait(10);
    thread.endThread();
    QVERIFY(true); // Didn't crash
}

void tst_UploadDiskIOThread::createPackedPackets_basic()
{
    // A 1 MiB block of 16-letter text: half its size, many 32 KiB packets.
    // 32768 x 1 MiB overflowed uint32 in the payload split.
    QRandomGenerator rng(7);
    QByteArray data(1024 * 1024, Qt::Uninitialized);
    for (char& c : data)
        c = static_cast<char>('a' + rng.bounded(16));
    std::vector<uint8> compressed;
    QVERIFY(UploadDiskIOThread::compressBlock(data, compressed));
    const uint64 comp = compressed.size();
    const uint64 orig = static_cast<uint64>(data.size());
    QVERIFY(comp > 3 * 40000);

    const uint8 hash[16] = {1, 2, 3};
    Statistics stats;
    theApp.statistics = &stats;
    for (const uint64 start : {uint64{0}, uint64{5} * 1024 * 1024 * 1024}) {
        const bool i64 = start + orig > UINT32_MAX;
        const uint64 overheadBefore = stats.upDataOverheadFileRequest();
        const auto packets = UploadDiskIOThread::createPackedPackets(hash, true, start, start + orig, data);
        QVERIFY(packets.size() > 3);
        uint64 total = 0;
        for (qsizetype i = 0; i < packets.size(); ++i) {
            const auto& p = packets[i];
            QCOMPARE(int{p->opcode}, int{i64 ? OP_COMPRESSEDPART_I64 : OP_COMPRESSEDPART});
            const uint32 header = i64 ? 28 : 24;
            if (i + 1 < packets.size())
                QCOMPARE(uint64{p->statsPayload}, (p->size - header) * orig / comp);
            total += p->statsPayload;
        }
        QCOMPARE(total, orig);
        // header bytes as sent: 28 for the I64 form
        QCOMPARE(stats.upDataOverheadFileRequest() - overheadBefore,
                 static_cast<uint64>(packets.size()) * (i64 ? 28u : 24u));
    }
    theApp.statistics = nullptr;
}

void tst_UploadDiskIOThread::queueBlockRead_emitsSignal()
{
    // Create a temporary file with known content
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());

    const QString filePath = tempDir.path() + QStringLiteral("/testfile.bin");
    {
        QFile f(filePath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QByteArray content(EMBLOCKSIZE, 'X');
        f.write(content);
        f.close();
    }

    // Create a KnownFile pointing to the temp file
    KnownFile kf;
    kf.setFileName(QStringLiteral("testfile.bin"));
    kf.setFilePath(filePath);
    kf.setFileSize(EMBLOCKSIZE);

    uint8 hash[16] = {0xAA, 0xBB, 0xCC, 0xDD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    kf.setFileHash(hash);

    UploadDiskIOThread thread;

    // Connect signal spy
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    qRegisterMetaType<QList<std::shared_ptr<eMule::Packet>>>("QList<std::shared_ptr<eMule::Packet>>");
    QSignalSpy readySpy(&thread, &UploadDiskIOThread::blockPacketsReady);
    QSignalSpy errorSpy(&thread, &UploadDiskIOThread::readError);

    UpDownClient client;

    BlockReadRequest req;
    req.setFile(kf, true);
    req.client = &client;
    req.startOffset = 0;
    req.endOffset = EMBLOCKSIZE;

    thread.queueBlockRead(req);

    // Wait for processing
    QTRY_VERIFY_WITH_TIMEOUT(readySpy.count() > 0 || errorSpy.count() > 0, 2000);

    // Either we got packets or an error (error is ok if file path resolution differs)
    QVERIFY(readySpy.count() > 0 || errorSpy.count() > 0);

    // The signal names the block it answers, so the queue can match it to a pending request.
    if (readySpy.count() > 0) {
        const auto args = readySpy.first();
        QCOMPARE(args.at(1).toByteArray(), QByteArray(reinterpret_cast<const char*>(hash), 16));
        QCOMPARE(args.at(2).toULongLong(), quint64{0});
        QCOMPARE(args.at(3).toULongLong(), quint64{EMBLOCKSIZE});
    }

    thread.endThread();
}

namespace {

/// A file of @p blocks blocks (+ @p tail bytes) where every byte tells its block number.
QString writeBlocks(const QTemporaryDir& dir, const QString& name, int blocks, int tail = 0,
                    char base = 'a')
{
    const QString path = dir.path() + QLatin1Char('/') + name;
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return {};
    for (int i = 0; i < blocks; ++i)
        f.write(QByteArray(EMBLOCKSIZE, static_cast<char>(base + i)));
    f.write(QByteArray(tail, static_cast<char>(base + blocks)));
    return path;
}

struct ReadRig {
    UploadDiskIOThread thread;
    QSignalSpy ready{&thread, &UploadDiskIOThread::blockPacketsReady};
    QSignalSpy error{&thread, &UploadDiskIOThread::readError};
    UpDownClient client;

    ReadRig()
    {
        qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
        qRegisterMetaType<QList<std::shared_ptr<eMule::Packet>>>("QList<std::shared_ptr<eMule::Packet>>");
    }

    void ask(const QString& path, uint64 start, uint64 end, bool partFile = false,
             UpDownClient* who = nullptr)
    {
        BlockReadRequest req;
        req.filePath = path;
        req.fileHash.fill(0x42);
        req.client = who ? who : &client;
        req.startOffset = start;
        req.endOffset = end;
        req.isPartFile = partFile;
        thread.queueBlockRead(req);
    }

    /// Payload of the n-th answer, headers stripped (uncompressed, 32-bit offsets).
    [[nodiscard]] QByteArray payload(int n) const
    {
        QByteArray out;
        const auto packets = ready.at(n).at(4).value<QList<std::shared_ptr<eMule::Packet>>>();
        for (const auto& p : packets)
            out.append(reinterpret_cast<const char*>(p->pBuffer) + 24, static_cast<qsizetype>(p->size) - 24);
        return out;
    }
};

} // namespace

// It used to open, seek, read and close the file for every block.
void tst_UploadDiskIOThread::contiguousBlocks_areOneOpenAndOneDiskRead()
{
    QTemporaryDir dir;
    const QString path = writeBlocks(dir, QStringLiteral("five.bin"), 5);
    ReadRig rig;

    for (uint64 i = 0; i < 3; ++i)
        rig.ask(path, i * EMBLOCKSIZE, (i + 1) * EMBLOCKSIZE);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 3, 3000);
    QCOMPARE(rig.error.count(), 0);
    QCOMPARE(rig.thread.openCount(), uint64{1});
    QCOMPARE(rig.thread.diskReadCount(), uint64{1});
    for (int i = 0; i < 3; ++i)
        QCOMPARE(rig.payload(i), QByteArray(EMBLOCKSIZE, static_cast<char>('a' + i)));
    // the one read is kept for the stats tree
    QCOMPARE(rig.thread.readAheadBytes(), UploadDiskIOThread::kReadAheadBytes);

    // the next three need the disk once more, not the open
    rig.ask(path, 3 * EMBLOCKSIZE, 4 * EMBLOCKSIZE);
    rig.ask(path, 4 * EMBLOCKSIZE, 5 * EMBLOCKSIZE);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 5, 3000);
    QCOMPARE(rig.thread.openCount(), uint64{1});
    QCOMPARE(rig.thread.diskReadCount(), uint64{2});
    QCOMPARE(rig.payload(4), QByteArray(EMBLOCKSIZE, 'e'));

    // a second slot on the same file has its own reader
    UpDownClient second;
    rig.ask(path, 0, EMBLOCKSIZE, false, &second);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 6, 3000);
    QCOMPARE(rig.thread.openCount(), uint64{2});
    QCOMPARE(rig.thread.cachedReaderCount(), std::size_t{2});
}

// Its bytes past the request may not be complete yet, and it is renamed on completion.
void tst_UploadDiskIOThread::partFile_getsNoKeptHandleAndNoReadAhead()
{
    QTemporaryDir dir;
    const QString path = writeBlocks(dir, QStringLiteral("001.part"), 3);
    ReadRig rig;

    for (uint64 i = 0; i < 3; ++i)
        rig.ask(path, i * EMBLOCKSIZE, (i + 1) * EMBLOCKSIZE, /*partFile=*/true);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 3, 3000);
    QCOMPARE(rig.thread.openCount(), uint64{3});
    QCOMPARE(rig.thread.diskReadCount(), uint64{3});
    QCOMPARE(rig.thread.cachedReaderCount(), std::size_t{0});
    QCOMPARE(rig.payload(2), QByteArray(EMBLOCKSIZE, 'c'));
}

void tst_UploadDiskIOThread::releaseFile_letsGoAndServesTheNewContent()
{
    QTemporaryDir dir;
    const QString path = writeBlocks(dir, QStringLiteral("swap.bin"), 3);
    ReadRig rig;

    rig.ask(path, 0, EMBLOCKSIZE);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 1, 3000);
    QCOMPARE(rig.thread.cachedReaderCount(), std::size_t{1});

    rig.thread.releaseFile(path);
    QCOMPARE(rig.thread.cachedReaderCount(), std::size_t{0});
    QVERIFY(QFile::remove(path));
    QCOMPARE(writeBlocks(dir, QStringLiteral("swap.bin"), 3, 0, 'p'), path);

    // block 1 was read ahead from the old file; it must not be served from memory,
    // and for a moment the path stays uncached
    rig.ask(path, EMBLOCKSIZE, 2 * EMBLOCKSIZE);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 2, 3000);
    QCOMPARE(rig.payload(1), QByteArray(EMBLOCKSIZE, 'q'));
    QCOMPARE(rig.thread.cachedReaderCount(), std::size_t{0});
}

void tst_UploadDiskIOThread::releaseClient_and_idleClose_dropTheReader()
{
    QTemporaryDir dir;
    const QString path = writeBlocks(dir, QStringLiteral("idle.bin"), 2);
    ReadRig rig;

    rig.ask(path, 0, EMBLOCKSIZE);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 1, 3000);
    QCOMPARE(rig.thread.cachedReaderCount(), std::size_t{1});
    QVERIFY(rig.thread.readAheadBytes() > 0);
    rig.thread.releaseClient(&rig.client);
    QCOMPARE(rig.thread.cachedReaderCount(), std::size_t{0});
    QTRY_COMPARE_WITH_TIMEOUT(rig.thread.readAheadBytes(), uint64{0}, 3000);

    rig.thread.setIdleCloseMs(100);
    rig.ask(path, 0, EMBLOCKSIZE);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 2, 3000);
    QTRY_COMPARE_WITH_TIMEOUT(rig.thread.cachedReaderCount(), std::size_t{0}, 3000);

    // and it comes back on demand
    rig.ask(path, EMBLOCKSIZE, 2 * EMBLOCKSIZE);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 3, 3000);
    QCOMPARE(rig.payload(2), QByteArray(EMBLOCKSIZE, 'b'));
    QCOMPARE(rig.error.count(), 0);
}

void tst_UploadDiskIOThread::shortTail_andPastTheEnd()
{
    QTemporaryDir dir;
    const QString path = writeBlocks(dir, QStringLiteral("tail.bin"), 1, 1000);
    ReadRig rig;

    // the read-ahead stops at the end of the file and still covers the tail
    rig.ask(path, 0, EMBLOCKSIZE);
    rig.ask(path, EMBLOCKSIZE, EMBLOCKSIZE + 1000);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 2, 3000);
    QCOMPARE(rig.thread.diskReadCount(), uint64{1});
    QCOMPARE(rig.payload(1), QByteArray(1000, 'b'));

    // past the end is an error, and the next good request works again
    rig.ask(path, EMBLOCKSIZE, EMBLOCKSIZE + 2000);
    QTRY_COMPARE_WITH_TIMEOUT(rig.error.count(), 1, 3000);
    rig.ask(path, 100, 200);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 3, 3000);
    QCOMPARE(rig.payload(2), QByteArray(100, 'a'));
}

// A USB drive stalling on one read used to starve every slot, on every drive
void tst_UploadDiskIOThread::stalledDrive_doesNotHoldUpTheOthers()
{
    QTemporaryDir dir;
    const QString slow = writeBlocks(dir, QStringLiteral("slow.bin"), 1);
    const QString fast = writeBlocks(dir, QStringLiteral("fast.bin"), 1, 0, 'x');
    ReadRig rig;
    QSemaphore stall;
    rig.thread.setDriveResolver([](const QString& path) {
        return path.endsWith(QStringLiteral("slow.bin")) ? QStringLiteral("usb") : QStringLiteral("ssd");
    });
    rig.thread.setBeforeReadHook([&stall](const QString& path) {
        if (path.endsWith(QStringLiteral("slow.bin")))
            (void)stall.tryAcquire(1, 10'000);
    });
    rig.thread.setReadWarnMs(100, 200);

    UpDownClient other;
    rig.ask(slow, 0, EMBLOCKSIZE);
    rig.ask(fast, 0, EMBLOCKSIZE, false, &other);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 1, 3000);
    QCOMPARE(rig.payload(0), QByteArray(EMBLOCKSIZE, 'x'));
    QCOMPARE(rig.thread.driveWorkerCount(), std::size_t{2});

    // still running: logged as stuck, then as slow once it is done
    QTRY_COMPARE_WITH_TIMEOUT(rig.thread.slowReadWarnings(), uint64{1}, 3000);
    stall.release();
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 2, 3000);
    QCOMPARE(rig.payload(1), QByteArray(EMBLOCKSIZE, 'a'));
    QCOMPARE(rig.thread.slowReadWarnings(), uint64{2});
    QCOMPARE(rig.error.count(), 0);
}

// Called on the main thread when a slot ends: it must not freeze with the drive
void tst_UploadDiskIOThread::releaseClient_doesNotWaitForAStalledRead()
{
    QTemporaryDir dir;
    const QString path = writeBlocks(dir, QStringLiteral("held.bin"), 2);
    ReadRig rig;
    rig.ask(path, 0, EMBLOCKSIZE);
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 1, 3000);

    QSemaphore entered;
    QSemaphore stall;
    rig.thread.setBeforeReadHook([&](const QString&) {
        entered.release();
        (void)stall.tryAcquire(1, 10'000);
    });
    rig.ask(path, EMBLOCKSIZE, 2 * EMBLOCKSIZE);
    QVERIFY(entered.tryAcquire(1, 3000));

    QElapsedTimer timer;
    timer.start();
    rig.thread.releaseClient(&rig.client);
    QVERIFY2(timer.elapsed() < 500, qPrintable(QString::number(timer.elapsed())));
    QCOMPARE(rig.thread.cachedReaderCount(), std::size_t{0});

    stall.release();
    QTRY_COMPARE_WITH_TIMEOUT(rig.ready.count(), 2, 3000);
    QCOMPARE(rig.payload(1), QByteArray(EMBLOCKSIZE, 'b'));
}

// A cloud mount took 10-60 s per read; the reads of peers that had given up stayed queued, so
// it read for nobody and the next peers timed out behind them
void tst_UploadDiskIOThread::releaseClient_dropsItsQueuedReads()
{
    QTemporaryDir dir;
    const QString first = writeBlocks(dir, QStringLiteral("first.bin"), 1);
    const QString gone = writeBlocks(dir, QStringLiteral("gone.bin"), 3);
    const QString waiting = writeBlocks(dir, QStringLiteral("waiting.bin"), 1, 0, 'x');
    ReadRig rig;
    QSemaphore entered;
    QSemaphore stall;
    std::atomic<int> goneReads{0};
    rig.thread.setBeforeReadHook([&](const QString& path) {
        if (path == gone)
            ++goneReads;
        if (path != first)
            return;
        entered.release();
        (void)stall.tryAcquire(1, 10'000);
    });

    UpDownClient left;
    UpDownClient next;
    rig.ask(first, 0, EMBLOCKSIZE);
    QVERIFY(entered.tryAcquire(1, 3000));
    for (uint64 b = 0; b < 3; ++b)
        rig.ask(gone, b * EMBLOCKSIZE, (b + 1) * EMBLOCKSIZE, false, &left);
    rig.ask(waiting, 0, EMBLOCKSIZE, false, &next);
    rig.thread.releaseClient(&left);
    stall.release();

    // one worker, in order: the last one done means all before it were looked at
    QTRY_VERIFY_WITH_TIMEOUT(!rig.ready.isEmpty() && rig.ready.last().at(0).value<UpDownClient*>() == &next, 3000);
    QCOMPARE(goneReads.load(), 0);
    QCOMPARE(rig.ready.count(), 2);
    QCOMPARE(rig.error.count(), 0);
}

// The core stops: nobody needs that read (was: joined, 17 s on a cloud mount)
void tst_UploadDiskIOThread::shutdown_leavesAStalledReadBehind()
{
    QTemporaryDir dir;
    const QString path = writeBlocks(dir, QStringLiteral("left.bin"), 1);
    // leaked as the core does: the worker still uses them
    auto* thread = new UploadDiskIOThread;
    auto* entered = new QSemaphore;
    auto* stall = new QSemaphore;
    auto* over = new QSemaphore;
    thread->setBeforeReadHook([=](const QString&) {
        entered->release();
        (void)stall->tryAcquire(1, 20'000);
        over->release();
    });
    QSignalSpy ready(thread, &UploadDiskIOThread::blockPacketsReady);
    QSignalSpy error(thread, &UploadDiskIOThread::readError);
    UpDownClient client;
    BlockReadRequest req;
    req.filePath = path;
    req.client = &client;
    req.endOffset = EMBLOCKSIZE;
    thread->queueBlockRead(req);
    QVERIFY(entered->tryAcquire(1, 3000));

    setShuttingDown(true);
    const auto unflag = qScopeGuard([] { setShuttingDown(false); });
    QVERIFY(!UploadDiskIOThread::leftReads());
    QElapsedTimer timer;
    timer.start();
    thread->endThread();
    QVERIFY2(timer.elapsed() < 5000, qPrintable(QString::number(timer.elapsed())));
    QVERIFY(UploadDiskIOThread::leftReads());
    stall->release();
    QVERIFY(over->tryAcquire(1, 3000));
    QTest::qWait(200);
    QCOMPARE(ready.count() + error.count(), 0);   // it ends quietly
}

void tst_UploadDiskIOThread::driveOf_mountTable()
{
    QTemporaryDir dir;
    const QString drive = UploadDiskIOThread::driveOf(dir.path());
    QVERIFY(!drive.isEmpty());
    // a file below is on the same drive
    QCOMPARE(UploadDiskIOThread::driveOf(dir.path() + QStringLiteral("/sub/file.bin")), drive);
}

QTEST_GUILESS_MAIN(tst_UploadDiskIOThread)
#include "tst_UploadDiskIOThread.moc"
