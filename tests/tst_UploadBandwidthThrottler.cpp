/// @file tst_UploadBandwidthThrottler.cpp
/// @brief Tests for transfer/UploadBandwidthThrottler.

#include "TestHelpers.h"
#include "prefs/Preferences.h"
#include "transfer/UploadBandwidthThrottler.h"
#include "utils/Opcodes.h"
#include "utils/TimeUtils.h"

#include <QElapsedTimer>
#include <QTest>

#include <algorithm>
#include <atomic>
#include <vector>

using namespace eMule;

// ---------------------------------------------------------------------------
// Fakes — the throttler's send loop drives these from its own thread
// ---------------------------------------------------------------------------

/// Control-only socket holding `pending` bytes, drained in full by one
/// sendControlData() call — which is exactly how the real UDP sockets behave and
/// why hasControlQueue() has to exist.
class FakeControlSocket : public ThrottledControlSocket {
public:
    SocketSentBytes sendControlData(uint32 maxNumberOfBytesToSend, uint32 /*minFragSize*/) override
    {
        sendCalls.fetch_add(1, std::memory_order_relaxed);
        SocketSentBytes result;
        result.success = true;
        const uint32 have = pending.load(std::memory_order_relaxed);
        if (have > 0) {
            const uint32 n = std::min(have, maxNumberOfBytesToSend);
            pending.fetch_sub(n, std::memory_order_relaxed);
            result.sentBytesControlPackets = n;
        }
        return result;
    }

    [[nodiscard]] bool hasControlQueue() const override
    {
        return pending.load(std::memory_order_relaxed) > 0;
    }

    std::atomic<uint32> pending{0};
    std::atomic<int> sendCalls{0};
};

/// File socket that always reports data ready, so the trickle / equal-bandwidth
/// loops service it.
class FakeFileSocket : public ThrottledFileSocket {
public:
    SocketSentBytes sendControlData(uint32, uint32) override { return {0, 0, true}; }

    SocketSentBytes sendFileAndControlData(uint32 maxNumberOfBytesToSend, uint32 /*minFragSize*/) override
    {
        fileSendCalls.fetch_add(1, std::memory_order_relaxed);
        SocketSentBytes result;
        result.success = true;
        result.sentBytesStandardPackets = std::min(maxNumberOfBytesToSend, perCall.load());
        sentBytes.fetch_add(result.sentBytesStandardPackets, std::memory_order_relaxed);
        return result;
    }

    [[nodiscard]] uint64 getLastCalledSend() const override { return lastCalledSend.load(); }
    // Only the trickle pass asks this, so the count tells that pass from the others.
    [[nodiscard]] uint32 getNeededBytes(uint32 paceBytesPerSec) override
    {
        lastPace.store(paceBytesPerSec, std::memory_order_relaxed);
        neededCalls.fetch_add(1, std::memory_order_relaxed);
        return 1024;
    }
    [[nodiscard]] bool isBusyExtensiveCheck() override { return busy.load(); }
    [[nodiscard]] bool isBusyQuickCheck() const override { return busy.load(); }
    [[nodiscard]] bool isEnoughFileDataQueued(uint32) const override { return true; }
    [[nodiscard]] bool hasQueues(bool) const override { return true; }
    [[nodiscard]] bool hasControlQueue() const override { return false; }

    std::atomic<bool> busy{false};            // peer takes nothing
    std::atomic<int> fileSendCalls{0};
    std::atomic<uint32> perCall{1024};        // what one send call takes at most
    std::atomic<uint64> sentBytes{0};
    std::atomic<int> neededCalls{0};
    std::atomic<uint32> lastPace{UINT32_MAX};   // UINT32_MAX = never asked
    std::atomic<uint64> lastCalledSend{0};   // 0 = silent for ever
};

/// A peer that takes at most `rate` B/s (0 = anything), and nothing at all in the first
/// `offMs` of every `periodMs`: busy whenever it can't take more, as EMSocket is.
class PacedFileSocket : public FakeFileSocket {
public:
    SocketSentBytes sendFileAndControlData(uint32 maxNumberOfBytesToSend, uint32 minFragSize) override
    {
        if (isBusyQuickCheck())
            return {0, 0, true};
        if (rate > 0)
            perCall = static_cast<uint32>(std::min<uint64>(room(), UINT32_MAX));
        // EMSocket rounds up to the next multiple of the fragment
        return FakeFileSocket::sendFileAndControlData(
            (maxNumberOfBytesToSend + minFragSize - 1) / minFragSize * minFragSize, minFragSize);
    }
    [[nodiscard]] bool isBusyExtensiveCheck() override { return isBusyQuickCheck(); }
    [[nodiscard]] bool isBusyQuickCheck() const override
    {
        if (offMs > 0 && clock.elapsed() % periodMs < offMs)
            return true;
        return rate > 0 && room() == 0;
    }

    uint32 rate = 0;
    int offMs = 0;
    int periodMs = 200;
    QElapsedTimer clock;   // started before the throttler gets the socket

private:
    [[nodiscard]] uint64 room() const
    {
        const uint64 allowed = uint64(clock.elapsed()) * rate / 1000;
        const uint64 sent = sentBytes.load(std::memory_order_relaxed);
        return allowed > sent ? allowed - sent : 0;
    }
};

/// Loop iterations an idle throttler may run in 500 ms. One 100 ms wait per
/// iteration, so 5 is the measured value. Before the idle tier existed it was ~500.
static constexpr uint64 kMaxIdleIterationsPer500ms = 40;

class tst_UploadBandwidthThrottler : public QObject {
    Q_OBJECT

private slots:
    void construction_defaults();
    void startStop_noCrash();
    void sentByteAccounting();
    void bytesSentOutsideTheLoopAreCounted();
    void slotLimit_calculation();
    void slotLimit_followsTheUserTargetRate();
    void pause_resume();
    void idleDoesNotSpin();
    void idleWakesFastOnData();
    void wakesOnControlPacketQueued();
    void wakesOnAddToStandardList();
    void trickleOnlyAfterASecondOfSilence();
    void trickleIsPacedOnACappedLine();
    void blockedSlotsLeaveNoLimitBehind();
    void noLimitUsesTheLineCapacity();
    void controlQueueDrainsWhenSocketEmpty();
    void surplusPassRotatesItsStartSlot();
    void foreignBytesStayInsideTheLimit_data();
    void foreignBytesStayInsideTheLimit();
    void foreignBurstsKeepEveryEd2kSlotSending();
    void slowSlotLeavesItsRemainderToTheOthers();
    void slotBlockedPartOfTheTimeStillGetsItsShare();

private:
    /// B/s of each slot on a line of @p limitKb, over 3 s after 1 s to settle.
    static std::vector<double> slotRates(uint32 limitKb, std::vector<PacedFileSocket>& socks);
};

void tst_UploadBandwidthThrottler::construction_defaults()
{
    UploadBandwidthThrottler throttler;
    QCOMPARE(throttler.standardListSize(), 0);
    QCOMPARE(throttler.getSentBytesSinceLastCallAndReset(), uint64(0));
    QCOMPARE(throttler.getSentBytesOverheadSinceLastCallAndReset(), uint64(0));
    QCOMPARE(throttler.getHighestNumberOfFullyActivatedSlotsSinceLastCallAndReset(), 0);
    throttler.endThread();
}

void tst_UploadBandwidthThrottler::startStop_noCrash()
{
    {
        UploadBandwidthThrottler throttler;
        QVERIFY(throttler.isRunning());
        throttler.endThread();
        QVERIFY(!throttler.isRunning());
    }
    // Verify double-stop doesn't crash
    {
        UploadBandwidthThrottler throttler;
        throttler.endThread();
        throttler.endThread();
    }
}

void tst_UploadBandwidthThrottler::sentByteAccounting()
{
    UploadBandwidthThrottler throttler;

    // Initially zero
    uint64 bytes = throttler.getSentBytesSinceLastCallAndReset();
    QCOMPARE(bytes, uint64(0));

    // Second call should also be zero (was reset)
    bytes = throttler.getSentBytesSinceLastCallAndReset();
    QCOMPARE(bytes, uint64(0));

    uint64 overhead = throttler.getSentBytesOverheadSinceLastCallAndReset();
    QCOMPARE(overhead, uint64(0));

    throttler.endThread();
}

// C77: TCP control packets leave on the socket's own thread. They are upload all
// the same: in the rate, and booked as overhead (MFC sends them through the loop).
void tst_UploadBandwidthThrottler::bytesSentOutsideTheLoopAreCounted()
{
    UploadBandwidthThrottler throttler;
    (void)throttler.getSentBytesSinceLastCallAndReset();
    (void)throttler.getSentBytesOverheadSinceLastCallAndReset();

    throttler.noteBytesSentOutsideTheLoop(3000);
    throttler.noteBytesSentOutsideTheLoop(2000);
    QCOMPARE(throttler.getSentBytesSinceLastCallAndReset(), uint64{5000});
    QCOMPARE(throttler.getSentBytesOverheadSinceLastCallAndReset(), uint64{5000});
    QCOMPARE(throttler.getSentBytesSinceLastCallAndReset(), uint64{0});
    QCOMPARE(throttler.getSentBytesOverheadSinceLastCallAndReset(), uint64{0});
    throttler.endThread();
}

void tst_UploadBandwidthThrottler::slotLimit_calculation()
{
    UploadBandwidthThrottler throttler;

    // Very low speed — minimum slots
    QCOMPARE(throttler.getSlotLimit(5 * 1024),
             static_cast<uint32>(MIN_UP_CLIENTS_ALLOWED));

    // Medium speed
    uint32 slots10k = throttler.getSlotLimit(10 * 1024);
    QVERIFY(slots10k >= MIN_UP_CLIENTS_ALLOWED);
    QVERIFY(slots10k <= MIN_UP_CLIENTS_ALLOWED + 1);

    // Higher speed
    uint32 slots50k = throttler.getSlotLimit(50 * 1024);
    QVERIFY(slots50k >= MIN_UP_CLIENTS_ALLOWED + 3);

    // Very high speed — more slots
    uint32 slots200k = throttler.getSlotLimit(200 * 1024);
    QVERIFY(slots200k >= MIN_UP_CLIENTS_ALLOWED + 3);
    QVERIFY(slots200k > slots50k);

    throttler.endThread();
}

void tst_UploadBandwidthThrottler::slotLimit_followsTheUserTargetRate()
{
    UploadBandwidthThrottler throttler;
    const uint32 saved = thePrefs.uploadSlotTargetRate();

    // 20 KiB/s target, 15 KiB/s minimum: 204'800 / 15'360 = 13, no boost, no floor
    thePrefs.setUploadSlotTargetRate(20);
    QCOMPARE(throttler.getSlotLimit(200 * 1024), 13u);
    QCOMPARE(throttler.getSlotLimit(20 * 1024), static_cast<uint32>(MIN_UP_CLIENTS_ALLOWED));

    thePrefs.setUploadSlotTargetRate(saved);
    throttler.endThread();
}

void tst_UploadBandwidthThrottler::pause_resume()
{
    UploadBandwidthThrottler throttler;

    // Pause and resume shouldn't crash
    throttler.pause(true);
    QTest::qWait(50);
    throttler.pause(false);
    QTest::qWait(50);

    QVERIFY(throttler.isRunning());
    throttler.endThread();
}

// ---------------------------------------------------------------------------
// Idle wakeup behaviour — the macOS kernel wakeup monitor allows 150 wakes/s
// sustained, and the 1 ms MFC poll put the daemon at ~850.
// ---------------------------------------------------------------------------

void tst_UploadBandwidthThrottler::idleDoesNotSpin()
{
    UploadBandwidthThrottler throttler;

    QTest::qWait(200);  // let the loop settle into the idle branch
    const uint64 before = throttler.loopIterations();
    QTest::qWait(500);
    const uint64 delta = throttler.loopIterations() - before;

    QVERIFY2(delta < kMaxIdleIterationsPer500ms,
             qPrintable(QStringLiteral("idle throttler ran %1 loops in 500ms").arg(delta)));

    throttler.endThread();
}

void tst_UploadBandwidthThrottler::idleWakesFastOnData()
{
    UploadBandwidthThrottler throttler;

    QTest::qWait(200);
    const uint64 before = throttler.loopIterations();

    // The 100 ms timeout is a safety net, not the delivery mechanism — a notify
    // must break the wait immediately.
    throttler.newUploadDataAvailable();
    QTRY_VERIFY_WITH_TIMEOUT(throttler.loopIterations() > before, 50);

    throttler.endThread();
}

void tst_UploadBandwidthThrottler::wakesOnControlPacketQueued()
{
    FakeControlSocket fake;
    UploadBandwidthThrottler throttler;

    QTest::qWait(200);
    fake.pending.store(256);
    // Kad and server UDP reach the throttler only through this call.
    throttler.queueForSendingControlPacket(&fake);

    QTRY_VERIFY_WITH_TIMEOUT(fake.sendCalls.load() > 0, 50);
    QTRY_VERIFY_WITH_TIMEOUT(fake.pending.load() == 0u, 200);

    throttler.removeFromAllQueues(static_cast<ThrottledControlSocket*>(&fake));
    throttler.endThread();
}

void tst_UploadBandwidthThrottler::wakesOnAddToStandardList()
{
    FakeFileSocket fake;
    UploadBandwidthThrottler throttler;

    QTest::qWait(200);
    // A new upload slot arrives without any standard packet being queued yet.
    throttler.addToStandardList(0, &fake);

    QTRY_VERIFY_WITH_TIMEOUT(fake.fileSendCalls.load() > 0, 50);

    throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&fake));
    throttler.endThread();
}

// The trickle pass is for a slot nobody has called send on for a second. Its stamp and
// the throttler's tick must come from one clock: with two, the gate was always open and
// every slot was offered bytes on every loop, outside the rate budget.
void tst_UploadBandwidthThrottler::trickleOnlyAfterASecondOfSilence()
{
    FakeFileSocket busy;
    FakeFileSocket silent;
    busy.lastCalledSend = getTickCount() + MIN2MS(10);   // "just sent", for the whole test
    silent.lastCalledSend = getTickCount() - SEC2MS(2);

    UploadBandwidthThrottler throttler;
    throttler.addToStandardList(0, &busy);
    throttler.addToStandardList(1, &silent);

    QTRY_VERIFY_WITH_TIMEOUT(silent.neededCalls.load() > 0, 500);
    QTest::qWait(300);
    QCOMPARE(busy.neededCalls.load(), 0);

    throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&busy));
    throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&silent));
    throttler.endThread();
}

// #254: no limit, every slot blocked by a slow peer for over a minute. MFC's guessed
// limit fell to 1 KB/s meanwhile and stayed there when fast peers took the slots.
// Takes a good minute: the guess only began 60 s after the third slot.
void tst_UploadBandwidthThrottler::blockedSlotsLeaveNoLimitBehind()
{
    const uint32 oldLimit = thePrefs.maxUpload();
    const uint32 oldCapacity = thePrefs.maxGraphUploadRate();
    const bool oldDyn = thePrefs.dynUpEnabled();
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);
    thePrefs.setMaxGraphUploadRate(0);

    FakeFileSocket socks[4];
    for (auto& s : socks)
        s.busy = true;
    UploadBandwidthThrottler throttler;
    for (int i = 0; i < 4; ++i)
        throttler.addToStandardList(i, &socks[i]);
    QTest::qWait(75'000);

    uint64 before = 0, after = 0;
    for (auto& s : socks) {
        before += s.sentBytes.load();
        s.busy = false;
    }
    QTest::qWait(3000);
    for (auto& s : socks) {
        throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&s));
        after += s.sentBytes.load();
    }
    throttler.endThread();
    thePrefs.setMaxUpload(oldLimit);
    thePrefs.setMaxGraphUploadRate(oldCapacity);
    thePrefs.setDynUpEnabled(oldDyn);

    const double kbPerSec = double(after - before) / 1024.0 / 3.0;
    QVERIFY2(kbPerSec > 200.0, qPrintable(QStringLiteral("%1 KB/s after the slots freed up").arg(kbPerSec)));
}

void tst_UploadBandwidthThrottler::noLimitUsesTheLineCapacity()
{
    const uint32 oldLimit = thePrefs.maxUpload();
    const uint32 oldCapacity = thePrefs.maxGraphUploadRate();
    const bool oldDyn = thePrefs.dynUpEnabled();
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);
    thePrefs.setMaxGraphUploadRate(100);

    FakeFileSocket socks[4];
    UploadBandwidthThrottler throttler;
    for (int i = 0; i < 4; ++i)
        throttler.addToStandardList(i, &socks[i]);
    QElapsedTimer clock;
    clock.start();
    QTest::qWait(3000);
    uint64 sent = 0;
    const qint64 ms = clock.elapsed();
    for (auto& s : socks) {
        throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&s));
        sent += s.sentBytes.load();
    }
    throttler.endThread();
    thePrefs.setMaxUpload(oldLimit);
    thePrefs.setMaxGraphUploadRate(oldCapacity);
    thePrefs.setDynUpEnabled(oldDyn);

    const double kbPerSec = double(sent) / 1024.0 * 1000.0 / double(ms);
    QVERIFY2(kbPerSec > 60.0 && kbPerSec < 120.0, qPrintable(QString::number(kbPerSec)));
}

// Report 25: 12 KB/s, 5 slots at 6.5 KB/s each from the trickle alone. Capped, each
// slot is paced at its share of half the line; uncapped, not at all.
void tst_UploadBandwidthThrottler::trickleIsPacedOnACappedLine()
{
    const uint32 oldLimit = thePrefs.maxUpload();
    const bool oldDyn = thePrefs.dynUpEnabled();
    thePrefs.setDynUpEnabled(false);

    const uint32 oldCapacity = thePrefs.maxGraphUploadRate();
    thePrefs.setMaxGraphUploadRate(0);

    const auto paceWith = [](uint32 limitKb) -> uint32 {
        thePrefs.setMaxUpload(limitKb);
        FakeFileSocket socks[5];
        for (auto& s : socks)
            s.lastCalledSend = getTickCount() - SEC2MS(2);
        UploadBandwidthThrottler throttler;
        for (int i = 0; i < 5; ++i)
            throttler.addToStandardList(i, &socks[i]);
        // timeout: pace stays UINT32_MAX, caught by the QCOMPAREs below
        (void)QTest::qWaitFor([&] { return socks[4].neededCalls.load() > 0; }, 1000);
        const uint32 pace = socks[4].lastPace.load();   // UINT32_MAX = never trickled
        for (auto& s : socks)
            throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&s));
        throttler.endThread();
        return pace;
    };
    const uint32 capped = paceWith(12);
    const uint32 uncapped = paceWith(0);

    thePrefs.setMaxGraphUploadRate(oldCapacity);
    thePrefs.setMaxUpload(oldLimit);
    thePrefs.setDynUpEnabled(oldDyn);

    QCOMPARE(capped, 12u * 1024u / 2u / 5u);
    QCOMPARE(uncapped, 0u);
}

void tst_UploadBandwidthThrottler::controlQueueDrainsWhenSocketEmpty()
{
    FakeControlSocket fake;
    UploadBandwidthThrottler throttler;

    QTest::qWait(200);

    // Two enqueues for what the socket drains in one call — the real pattern, since
    // queueForSendingControlPacket() is called once per packet. The second pop must
    // not re-queue the socket, or m_controlQueue never empties and the loop can
    // never detect idleness again.
    fake.pending.store(256);
    throttler.queueForSendingControlPacket(&fake);
    throttler.queueForSendingControlPacket(&fake);

    QTRY_VERIFY_WITH_TIMEOUT(fake.pending.load() == 0u, 200);
    QTest::qWait(200);  // let it fall back into the idle branch

    const uint64 before = throttler.loopIterations();
    QTest::qWait(500);
    const uint64 delta = throttler.loopIterations() - before;

    // Always report the margin: the 100 ms idle wait puts the expected value at ~5,
    // two orders of magnitude below the 1 ms spin this guards against, but the
    // headroom is machine-dependent and worth seeing on a passing run too.
    qInfo("idle loops in 500ms after draining control queue: %llu (limit %llu)",
          static_cast<unsigned long long>(delta),
          static_cast<unsigned long long>(kMaxIdleIterationsPer500ms));

    QVERIFY2(delta < kMaxIdleIterationsPer500ms,
             qPrintable(QStringLiteral("throttler ran %1 loops in 500ms after draining control queue").arg(delta)));

    throttler.removeFromAllQueues(static_cast<ThrottledControlSocket*>(&fake));
    throttler.endThread();
}

// One slot's fair share at this limit, and sockets that take less per call than a
// loop has to give: what the first slot leaves goes to the surplus pass. Started at
// slot 0 every time, the last slot never saw a byte.
void tst_UploadBandwidthThrottler::surplusPassRotatesItsStartSlot()
{
    const uint32 oldLimit = thePrefs.maxUpload();
    const bool oldDyn = thePrefs.dynUpEnabled();
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(5);   // KB/s: the equal pass serves one slot only

    FakeFileSocket socks[3];
    for (auto& s : socks) {
        s.perCall = 2;   // a loop has ~6 bytes to give at this limit
        s.lastCalledSend = getTickCount() + MIN2MS(10);   // keep the trickle pass out
    }

    {
        UploadBandwidthThrottler throttler;
        for (int i = 0; i < 3; ++i)
            throttler.addToStandardList(i, &socks[i]);

        QTest::qWait(3000);

        for (auto& s : socks)
            throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&s));
        throttler.endThread();
    }

    thePrefs.setMaxUpload(oldLimit);
    thePrefs.setDynUpEnabled(oldDyn);

    const uint64 first = socks[0].sentBytes.load();
    const uint64 last = socks[2].sentBytes.load();
    qInfo("bytes per slot: %llu %llu %llu", static_cast<unsigned long long>(first),
          static_cast<unsigned long long>(socks[1].sentBytes.load()),
          static_cast<unsigned long long>(last));
    QVERIFY(first > 0);
    QVERIFY2(last * 8 >= first, "the last slot is starved of the surplus");
}

// ed3k's bytes arrive in 500 ms batches (BandwidthCoordinator::sampleEd3k). The loop's
// carry-over clamp used to forgive most of each batch: eD2K kept the whole line, the sum
// ran at about twice the limit.
void tst_UploadBandwidthThrottler::foreignBytesStayInsideTheLimit_data()
{
    QTest::addColumn<bool>("relayed");
    QTest::newRow("ed3k file bytes") << false;
    QTest::newRow("forwarded for others") << true;   // were not charged at all
}

void tst_UploadBandwidthThrottler::foreignBytesStayInsideTheLimit()
{
    QFETCH(bool, relayed);
    const uint32 oldLimit = thePrefs.maxUpload();
    const bool oldDyn = thePrefs.dynUpEnabled();
    thePrefs.setDynUpEnabled(false);
    constexpr uint32 kLimitKb = 200;
    constexpr uint32 kForeignPerTick = 50 * 1024;   // 100 KiB/s
    thePrefs.setMaxUpload(kLimitKb);

    FakeFileSocket socks[3];
    for (auto& s : socks)
        s.perCall = 64 * 1024;
    UploadBandwidthThrottler throttler;
    for (int i = 0; i < 3; ++i)
        throttler.addToStandardList(i, &socks[i]);

    QElapsedTimer clock;
    clock.start();
    uint64 foreign = 0;
    while (clock.elapsed() < 3000) {
        if (relayed)
            throttler.noteRelayedBytesSent(kForeignPerTick);
        else
            throttler.noteForeignBytesSent(kForeignPerTick);
        foreign += kForeignPerTick;
        QTest::qWait(500);
    }
    const qint64 ms = clock.elapsed();
    uint64 own = 0;
    for (auto& s : socks) {
        throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&s));
        own += s.sentBytes.load();
    }
    throttler.endThread();
    thePrefs.setMaxUpload(oldLimit);
    thePrefs.setDynUpEnabled(oldDyn);

    const double line = double(kLimitKb) * 1024.0 * double(ms) / 1000.0;
    qInfo("own %llu + foreign %llu of a %.0f byte line", static_cast<unsigned long long>(own),
          static_cast<unsigned long long>(foreign), line);
    QVERIFY2(double(own + foreign) <= line * 1.15, "eD2K and the foreign engine overshoot the line");
    QVERIFY2(double(own) >= line * 0.3, "eD2K is starved below what the foreign engine left");
}

// Issue: after the ed2k/ed3k identity migration ed3k carried most of the upload; each
// 500 ms batch was paid off the line at once and all eD2K rows sawed to 0 and back together.
// ed3k at its cap (line - floor), sent in 1 s bursts, 6 eD2K slots: the floor keeps every
// slot sending in every window, the spread keeps eD2K's rate steady, the sum in the limit.
void tst_UploadBandwidthThrottler::foreignBurstsKeepEveryEd2kSlotSending()
{
    const uint32 oldLimit = thePrefs.maxUpload();
    const bool oldDyn = thePrefs.dynUpEnabled();
    thePrefs.setDynUpEnabled(false);
    constexpr uint32 kLimitKb = 200;
    constexpr uint32 kFloor = 60 * 1024;                  // B/s, eD2K's floor
    constexpr uint32 kForeignBurst = 140 * 1024;          // once a second: line - floor
    constexpr int kSlots = 6;
    constexpr int kWindowMs = 500;
    constexpr int kWindows = 10;
    thePrefs.setMaxUpload(kLimitKb);

    FakeFileSocket socks[kSlots];
    for (auto& s : socks)
        s.perCall = 64 * 1024;
    UploadBandwidthThrottler throttler;
    throttler.setOwnFloor(kFloor);
    for (int i = 0; i < kSlots; ++i)
        throttler.addToStandardList(i, &socks[i]);

    QElapsedTimer clock;
    clock.start();
    uint64 foreign = 0;
    uint64 last[kSlots] = {};
    std::vector<uint64> ownPerWindow;
    std::vector<int> silentSlotsPerSecond;
    uint64 secondStart[kSlots] = {};
    for (int w = 0; w < kWindows; ++w) {
        if (w % 2 == 0) {
            throttler.noteForeignBytesSent(kForeignBurst);
            foreign += kForeignBurst;
        }
        QTest::qWait(kWindowMs);
        uint64 own = 0;
        for (int i = 0; i < kSlots; ++i) {
            const uint64 now = socks[i].sentBytes.load();
            own += now - last[i];
            last[i] = now;
        }
        ownPerWindow.push_back(own);
        if (w % 2 == 1) {
            int silent = 0;
            for (int i = 0; i < kSlots; ++i) {
                if (last[i] == secondStart[i])
                    ++silent;
                secondStart[i] = last[i];
            }
            silentSlotsPerSecond.push_back(silent);
        }
    }
    const qint64 ms = clock.elapsed();
    uint64 own = 0;
    for (auto& s : socks) {
        throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&s));
        own += s.sentBytes.load();
    }
    throttler.endThread();
    thePrefs.setMaxUpload(oldLimit);
    thePrefs.setDynUpEnabled(oldDyn);

    const double line = double(kLimitKb) * 1024.0 * double(ms) / 1000.0;
    QString windows;
    for (const uint64 b : ownPerWindow)
        windows += QStringLiteral(" %1").arg(b / 1024);
    qInfo("own %llu + foreign %llu of a %.0f byte line; eD2K KiB per %d ms:%s",
          static_cast<unsigned long long>(own), static_cast<unsigned long long>(foreign), line,
          kWindowMs, qPrintable(windows));
    QVERIFY2(double(own + foreign) <= line * 1.15, "eD2K and the foreign engine overshoot the line");
    // the 1st window may still hold the start's carry; every later one gets the floor's bulk
    const auto floorWindow = uint64(kFloor) * kWindowMs / 1000;
    for (size_t w = 1; w < ownPerWindow.size(); ++w)
        QVERIFY2(ownPerWindow[w] >= floorWindow / 2, "eD2K's rate drops to near 0 while a burst is paid off");
    for (const int silent : silentSlotsPerSecond)
        QCOMPARE(silent, 0);   // no row at 0 B/s for a whole second
}

// One slot can't take its part of the line: it gets all it takes, the others split the rest
// evenly, and the line stays full.
void tst_UploadBandwidthThrottler::slowSlotLeavesItsRemainderToTheOthers()
{
    constexpr double kLine = 600 * 1024;
    constexpr double kSlow = 30 * 1024;   // its even part would be 150
    std::vector<PacedFileSocket> socks(4);
    socks[1].rate = static_cast<uint32>(kSlow);
    const std::vector<double> rates = slotRates(600, socks);

    QVERIFY2(rates[1] >= kSlow * 0.9, "the slow slot gets less than it can take");
    const double part = (kLine - kSlow) / 3;
    for (const size_t i : {0u, 2u, 3u}) {
        QVERIFY2(rates[i] >= part * 0.9, "a slot misses its part of the remainder");
        QVERIFY2(rates[i] <= part * 1.1, "a slot takes more than its part of the remainder");
    }
}

// A slot whose send buffer is full half of the time, but which takes its share over a second:
// a turn it misses is made up, not lost.
void tst_UploadBandwidthThrottler::slotBlockedPartOfTheTimeStillGetsItsShare()
{
    constexpr double kPart = 600 * 1024 / 4.0;
    std::vector<PacedFileSocket> socks(4);
    socks[1].offMs = 100;
    for (const double rate : slotRates(600, socks)) {
        QVERIFY2(rate >= kPart * 0.85, "a slot gets less than its even part");
        QVERIFY2(rate <= kPart * 1.15, "a slot gets more than its even part");
    }
}

std::vector<double> tst_UploadBandwidthThrottler::slotRates(uint32 limitKb, std::vector<PacedFileSocket>& socks)
{
    const uint32 oldLimit = thePrefs.maxUpload();
    const bool oldDyn = thePrefs.dynUpEnabled();
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(limitKb);
    std::vector<uint64> start;
    std::vector<double> rates;
    {
        UploadBandwidthThrottler throttler;
        for (size_t i = 0; i < socks.size(); ++i) {
            socks[i].perCall = UINT32_MAX;
            socks[i].lastCalledSend = getTickCount() + MIN2MS(10);   // keep the trickle pass out
            socks[i].clock.start();
            throttler.addToStandardList(static_cast<int>(i), &socks[i]);
        }
        QTest::qWait(1000);
        for (const auto& s : socks)
            start.push_back(s.sentBytes.load());
        QElapsedTimer clock;
        clock.start();
        QTest::qWait(3000);
        const double seconds = double(clock.elapsed()) / 1000.0;
        for (size_t i = 0; i < socks.size(); ++i)
            rates.push_back(double(socks[i].sentBytes.load() - start[i]) / seconds);
        for (auto& s : socks)
            throttler.removeFromAllQueues(static_cast<ThrottledFileSocket*>(&s));
        throttler.endThread();
    }
    thePrefs.setMaxUpload(oldLimit);
    thePrefs.setDynUpEnabled(oldDyn);

    QString line;
    for (const double r : rates)
        line += QStringLiteral(" %1").arg(r / 1024, 0, 'f', 1);
    qInfo("KiB/s per slot:%s", qPrintable(line));
    return rates;
}

QTEST_GUILESS_MAIN(tst_UploadBandwidthThrottler)
#include "tst_UploadBandwidthThrottler.moc"
