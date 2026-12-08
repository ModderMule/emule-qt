/// @file tst_BlockFileWriter.cpp
/// @brief BlockFileWriter: ordered block writes off the main thread, discard, flush.

#include "utils/BlockFileWriter.h"

#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

using namespace eMule;

class TestBlockFileWriter : public QObject {
    Q_OBJECT

private slots:
    void write_landsInOrderThenTellsOnTheContextThread();
    void write_failureIsTold();
    void discard_dropsQueuedWithoutDone();
    void flush_waitsAndCloses();
    void whenWritten_tellsAfterTheQueuedOnes();
};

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
    w.write(dir.filePath(QStringLiteral("no/such/dir/x.part")), 0, QByteArrayLiteral("x"), [&](const QString& error) {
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

QTEST_MAIN(TestBlockFileWriter)
#include "tst_BlockFileWriter.moc"
