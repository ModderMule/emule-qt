#pragma once

/// @file UploadBandwidthThrottler.h
/// @brief Thread-based per-socket bandwidth allocation — replaces MFC UploadBandwidthThrottler.
///
/// Controls how much data each socket may send per time slice.
/// Uses std::condition_variable instead of Windows CEvent,
/// std::list/std::vector instead of CTypedPtrList/CArray.

#include "net/ThrottledSocket.h"
#include "utils/Types.h"

#include <QThread>

#include <atomic>
#include <condition_variable>
#include <list>
#include <mutex>
#include <vector>

namespace eMule {

class UploadDiskIOThread;
class UploadQueue;

class UploadBandwidthThrottler : public QThread {
    Q_OBJECT
public:
    explicit UploadBandwidthThrottler(QObject* parent = nullptr);
    ~UploadBandwidthThrottler() override;

    UploadBandwidthThrottler(const UploadBandwidthThrottler&) = delete;
    UploadBandwidthThrottler& operator=(const UploadBandwidthThrottler&) = delete;

    // Data accounting (called by UploadQueue)
    uint64 getSentBytesSinceLastCallAndReset();
    uint64 getSentBytesOverheadSinceLastCallAndReset();
    int getHighestNumberOfFullyActivatedSlotsSinceLastCallAndReset();

    // Socket management
    int standardListSize() const;
    [[nodiscard]] bool isInStandardList(const ThrottledFileSocket* socket) const;
    void addToStandardList(int index, ThrottledFileSocket* socket);
    bool removeFromStandardList(ThrottledFileSocket* socket);
    void queueForSendingControlPacket(ThrottledControlSocket* socket);
    void removeFromAllQueues(ThrottledFileSocket* socket);
    void removeFromAllQueues(ThrottledControlSocket* socket);

    /// Bytes a socket sent on its own thread, past this loop (TCP control packets):
    /// counted in the rate, taken off the budget. Any thread.
    void noteBytesSentOutsideTheLoop(uint32 bytes)
    {
        m_outsideBytesForStats.fetch_add(bytes, std::memory_order_relaxed);
        m_outsideBytesForBudget.fetch_add(bytes, std::memory_order_relaxed);
    }
    /// File bytes another engine sent on this line (ed3k): in the rate, and a debt the budget
    /// pays off in full. Not clamped like the loop's carry-over, which forgave most of a
    /// 500 ms batch and let the sum run at twice the limit. Paid off spread over
    /// kForeignDebtSpreadMs and never from setOwnFloor()'s part. Any thread.
    void noteForeignBytesSent(uint32 bytes)
    {
        m_outsideBytesForStats.fetch_add(bytes, std::memory_order_relaxed);
        m_foreignBytesForBudget.fetch_add(bytes, std::memory_order_relaxed);
    }
    /// The same debt, not in the upload rate: what ed3k forwards for others is no upload.
    void noteRelayedBytesSent(uint32 bytes) { m_foreignBytesForBudget.fetch_add(bytes, std::memory_order_relaxed); }
    /// B/s of each accrual the foreign debt never takes: eD2K's slots keep sending while
    /// ed3k's batches are paid off (BandwidthSplit ed2kUploadFloorKb). 0 = none; at most
    /// half the allowed rate is honoured. Any thread.
    void setOwnFloor(uint32 bytesPerSec) { m_ownFloor.store(bytesPerSec, std::memory_order_relaxed); }
    [[nodiscard]] uint32 ownFloor() const { return m_ownFloor.load(std::memory_order_relaxed); }

    /// A foreign batch is paid off at debt × elapsed / this: a 500 ms batch no longer
    /// takes the next ms of the line in one go (eD2K rows sawed to 0 and back)
    static constexpr int64 kForeignDebtSpreadMs = 250;

    /// Bytes the loop sent for the upload slots since the start (no UDP or foreign bytes),
    /// for the split with ed3k. Any thread.
    [[nodiscard]] uint64 slotBytesSent() const { return m_slotBytesSent.load(std::memory_order_relaxed); }

    // Wakeup signals
    void newUploadDataAvailable();
    void socketAvailable();

    // Lifecycle
    void endThread();
    void pause(bool paused);

    // Component access
    void setUploadQueue(UploadQueue* uq) { m_uploadQueue = uq; }
    void setDiskIOThread(UploadDiskIOThread* dio) { m_diskIOThread = dio; }

    // Slot limit calculation
    uint32 getSlotLimit(uint32 currentUpSpeed) const;

    /// Number of send-loop iterations run so far. Exposed for tests and wakeup
    /// diagnostics: an idle throttler must advance this only a few times a second.
    [[nodiscard]] uint64 loopIterations() const
    {
        return m_loopIterations.load(std::memory_order_relaxed);
    }

protected:
    void run() override;

private:
    /// An upload slot and the bytes it was served. The least served slot goes first, so slots
    /// that can take it get even parts; one that can't leaves the rest to the others.
    struct Slot {
        ThrottledFileSocket* socket = nullptr;
        uint64 served = 0;
    };

    void runInternal();
    [[nodiscard]] uint64 mostServedNoLock() const;
    /// Slot indexes, least served first. Lifts slots more than @p catchUp bytes behind the
    /// most served one: what a peer could not take for longer is not owed to it.
    void sortByServedNoLock(uint64 catchUp, std::vector<int>& order);
    bool removeFromStandardListNoLock(ThrottledFileSocket* socket);
    void removeFromAllQueuesNoLock(ThrottledControlSocket* socket);

    /// Publish "there is work to do" and wake the send loop. Producers must have
    /// pushed the work onto their queue *before* calling this — see the ordering
    /// note on m_wakeMutex.
    void signalWorkAvailable();

    // Socket queues (guarded by m_sendMutex)
    std::list<ThrottledControlSocket*> m_controlQueue;
    std::vector<Slot> m_standardOrder;

    // Temp queues (guarded by m_tempMutex) — loose coupling
    std::list<ThrottledControlSocket*> m_tempControlQueue;

    // Synchronization
    mutable std::mutex m_sendMutex;
    mutable std::mutex m_tempMutex;

    /// Single wake channel for the send loop. One CV rather than one per flag so
    /// that *any* producer breaks the wait regardless of which branch the loop is
    /// parked in. Both m_dataAvailable and m_socketAvailable are stored under this
    /// mutex: the waiter holds it across its predicate check and its block, so a
    /// notify can no longer land in between and be lost. That was harmless while
    /// the loop polled every 1 ms; with the 100 ms idle wait it would be a stall.
    std::mutex m_wakeMutex;
    std::condition_variable m_wakeCV;

    std::mutex m_pauseMutex;
    std::condition_variable m_pauseCV;

    // Statistics (guarded by m_sendMutex)
    std::atomic<uint64> m_sentBytesSinceLastCall{0};
    std::atomic<uint64> m_sentBytesOverheadSinceLastCall{0};
    std::atomic<uint64> m_outsideBytesForStats{0};
    std::atomic<uint64> m_outsideBytesForOverheadStats{0};
    std::atomic<uint64> m_outsideBytesForBudget{0};
    std::atomic<uint64> m_foreignBytesForBudget{0};
    std::atomic<uint32> m_ownFloor{0};
    std::atomic<uint64> m_slotBytesSent{0};
    std::atomic<int> m_highestNumberOfFullyActivatedSlots{0};

    // Components (not owned)
    UploadQueue* m_uploadQueue = nullptr;
    UploadDiskIOThread* m_diskIOThread = nullptr;

    // State
    std::atomic<bool> m_run{true};
    std::atomic<bool> m_paused{false};
    std::atomic<bool> m_dataAvailable{false};
    std::atomic<bool> m_socketAvailable{false};
    std::atomic<uint64> m_loopIterations{0};
};

} // namespace eMule
