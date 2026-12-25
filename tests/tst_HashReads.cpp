/// @file tst_HashReads.cpp
/// @brief Hashing at shutdown: reads are left behind, writes are waited for.

#include "TestHelpers.h"

#include "crypto/AICHHashSet.h"
#include "files/KnownFileList.h"
#include "files/SharedFileList.h"
#include "files/SideHasher.h"
#include "prefs/Preferences.h"
#include "utils/HashReads.h"
#include "utils/ShutdownFlag.h"

#include <QElapsedTimer>
#include <QFile>
#include <QScopeGuard>
#include <QSemaphore>
#include <QTest>
#include <QThread>
#include <QThreadPool>

#include <atomic>

using namespace eMule;

namespace {

/// Leaked on purpose: a thread left behind still uses it.
struct Stall {
    QSemaphore entered;
    QSemaphore go;
    std::atomic<bool> passed{false};
    std::atomic<bool> wrote{false};
};

constexpr int kStallMs = 20'000;

} // namespace

class tst_HashReads : public QObject {
    Q_OBJECT

private slots:
    void running_waitsForTheRead();
    void shutdown_savingIsWaitedFor();
    void shutdown_leavesAReadThatThenNeverWrites();
    void drivePool_oneReadPerDrive();
    void shutdown_poolDropsQueuedAndLeavesRunning();
    void shutdown_sharedListLeavesAStalledFile();
};

// No shutdown: waited for, however long it takes
void tst_HashReads::running_waitsForTheRead()
{
    auto* s = new Stall;
    std::unique_ptr<QThread> t(QThread::create([s] {
        const HashReads::Scope hashing;
        s->entered.release();
        QThread::msleep(HashReads::kLeaveMs * 2);
        s->passed = true;
    }));
    t->start();
    QVERIFY(s->entered.tryAcquire(1, 3000));
    QVERIFY(HashReads::leave(t.get()));
    QVERIFY(s->passed);
    QVERIFY(!HashReads::left());
}

void tst_HashReads::shutdown_savingIsWaitedFor()
{
    auto* s = new Stall;
    std::unique_ptr<QThread> t(QThread::create([s] {
        const HashReads::Scope hashing;
        const HashReads::Saving saving;
        s->entered.release();
        QThread::msleep(HashReads::kLeaveMs * 3);
        s->wrote = true;
    }));
    t->start();
    QVERIFY(s->entered.tryAcquire(1, 3000));
    setShuttingDown(true);
    const auto unflag = qScopeGuard([] { setShuttingDown(false); });
    // the write ends; after it the worker may end or be left at the end of its scope
    if (!HashReads::leave(t.get()))
        (void)t.release();
    QVERIFY(s->wrote);
}

void tst_HashReads::shutdown_leavesAReadThatThenNeverWrites()
{
    auto* s = new Stall;
    QThread* t = QThread::create([s] {
        const HashReads::Scope hashing;
        s->entered.release();
        (void)s->go.tryAcquire(1, kStallMs);
        s->passed = true;
        const HashReads::Saving saving;
        s->wrote = true;
    });
    t->start();
    QVERIFY(s->entered.tryAcquire(1, 3000));
    setShuttingDown(true);
    const auto unflag = qScopeGuard([] { setShuttingDown(false); });
    QElapsedTimer timer;
    timer.start();
    QVERIFY(!HashReads::leave(t));
    QVERIFY(timer.elapsed() < 5000);
    QVERIFY(HashReads::left());
    // the read comes back late: no write starts any more
    s->go.release();
    QTRY_VERIFY(s->passed);
    QTest::qWait(200);
    QVERIFY(!s->wrote);
}

// a read stuck on one drive: the next one there waits, another drive and a resume there do not
void tst_HashReads::drivePool_oneReadPerDrive()
{
    using Use = HashReads::Use;
    HashReads::setDriveResolver([](const QString& path) { return path.section(u'/', 0, 0); });
    const auto back = qScopeGuard([] { HashReads::setDriveResolver({}); });
    QVERIFY(HashReads::drivePool(QStringLiteral("A/1"), Use::Share) == HashReads::drivePool(QStringLiteral("A/2"), Use::Share));
    auto* s = new Stall;
    HashReads::drivePool(QStringLiteral("A/1"), Use::Share)->start([s] {
        s->entered.release();
        (void)s->go.tryAcquire(1, kStallMs);
    });
    QVERIFY(s->entered.tryAcquire(1, 3000));
    HashReads::drivePool(QStringLiteral("A/2"), Use::Share)->start([s] { s->passed = true; });
    QSemaphore others;
    HashReads::drivePool(QStringLiteral("B/1"), Use::Share)->start([&others] { others.release(); });
    HashReads::drivePool(QStringLiteral("A/3"), Use::Resume)->start([&others] { others.release(); });
    QVERIFY(others.tryAcquire(2, 3000));
    QVERIFY(!s->passed);
    s->go.release();
    QTRY_VERIFY(s->passed);
}

void tst_HashReads::shutdown_poolDropsQueuedAndLeavesRunning()
{
    auto* s = new Stall;
    QThreadPool* pool = HashReads::makePool(1);
    pool->start([s] {
        s->entered.release();
        (void)s->go.tryAcquire(1, kStallMs);
    });
    pool->start([s] { s->wrote = true; });
    QVERIFY(s->entered.tryAcquire(1, 3000));
    setShuttingDown(true);
    const auto unflag = qScopeGuard([] { setShuttingDown(false); });
    QElapsedTimer timer;
    timer.start();
    QVERIFY(!HashReads::leavePools());
    QVERIFY(timer.elapsed() < 5000);
    s->go.release();
    QVERIFY(pool->waitForDone(5000));
    QVERIFY(!s->wrote);
    QVERIFY(HashReads::leavePools());
}

// The whole way: a file stuck in its read holds up no stop, and stores no AICH set afterwards
void tst_HashReads::shutdown_sharedListLeavesAStalledFile()
{
    class Stuck final : public SideHash {
    public:
        explicit Stuck(Stall* s) : m_s(s) {}
        void update(std::span<const std::byte>) override
        {
            m_s->entered.release();
            (void)m_s->go.tryAcquire(1, kStallMs);
            m_s->passed = true;
        }
        void finish(const QByteArray&, const QString&, quint64, qint64) override { m_s->wrote = true; }
    private:
        Stall* m_s;
    };
    auto* s = new Stall;
    eMule::testing::TempDir tmp;
    const QString dir = tmp.filePath(QStringLiteral("share"));
    QVERIFY(QDir().mkpath(dir));
    QFile f(dir + QStringLiteral("/slow.bin"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(50'000, 's'));   // one read: the hash is whole once it returns
    f.close();
    thePrefs.setConfigDir(tmp.path());
    thePrefs.setIncomingDir(dir);
    thePrefs.setSharedDirs({});
    const QString known2 = tmp.filePath(QStringLiteral("known2_64.met"));
    AICHRecoveryHashSet::setKnown2MetPath(known2);

    KnownFileList known;
    QVERIFY(known.init(tmp.path()));
    auto shared = std::make_unique<SharedFileList>(&known);
    shared->setSideHasher([s](const QString&, quint64, bool) { return std::make_unique<Stuck>(s); });
    shared->reload();
    QTRY_VERIFY_WITH_TIMEOUT(s->entered.available() > 0, 10000);

    setShuttingDown(true);
    const auto unflag = qScopeGuard([] { setShuttingDown(false); });
    QElapsedTimer timer;
    timer.start();
    shared.reset();
    QVERIFY(timer.elapsed() < 5000);
    s->go.release();
    QTRY_VERIFY(s->passed);
    QTest::qWait(200);
    QVERIFY(!s->wrote);
    QVERIFY(!QFile::exists(known2));
}

QTEST_GUILESS_MAIN(tst_HashReads)
#include "tst_HashReads.moc"
