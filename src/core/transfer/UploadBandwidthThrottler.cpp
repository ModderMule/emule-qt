#include "pch.h"
/// @file UploadBandwidthThrottler.cpp
/// @brief Thread-based per-socket bandwidth allocation — port of MFC UploadBandwidthThrottler.cpp.
///
/// Replaces Windows CEvent with std::condition_variable, CTypedPtrList with std::list,
/// CArray with std::vector, timeGetTime() with getTickCount().

#include "transfer/UploadBandwidthThrottler.h"
#include "transfer/UploadDiskIOThread.h"
#include "transfer/UploadQueue.h"
#include "app/AppContext.h"
#include "net/LastCommonRouteFinder.h"
#include "prefs/Preferences.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"
#include "utils/TimeUtils.h"

#include <algorithm>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#ifdef _MSC_VER
#pragma comment(lib, "winmm.lib")
#endif
#endif



namespace eMule {

namespace {

#ifdef Q_OS_WIN
/// Windows rounds sleeps and timed waits up to the 15.6 ms system tick, so the 1 ms
/// pacing of the loop sends in bursts. 1 ms timer resolution while the thread runs.
class HighResTimerScope
{
public:
    HighResTimerScope()
    {
#ifdef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
        // Windows 11 may ignore the request for a windowless process unless it opts out
        PROCESS_POWER_THROTTLING_STATE state{};
        state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        state.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
        state.StateMask = 0;
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
#endif
        m_active = timeBeginPeriod(1) == TIMERR_NOERROR;
    }
    ~HighResTimerScope()
    {
        if (m_active)
            timeEndPeriod(1);
    }
    HighResTimerScope(const HighResTimerScope&) = delete;
    HighResTimerScope& operator=(const HighResTimerScope&) = delete;

private:
    bool m_active = false;
};
#endif

} // namespace

UploadBandwidthThrottler::UploadBandwidthThrottler(QObject* parent)
    : QThread(parent)
{
    start();
}

UploadBandwidthThrottler::~UploadBandwidthThrottler()
{
    endThread();
}

uint64 UploadBandwidthThrottler::getSentBytesSinceLastCallAndReset()
{
    // no m_sendMutex: the loop holds it across whole send rounds
    const uint64 outside = m_outsideBytesForStats.exchange(0, std::memory_order_relaxed);
    m_outsideBytesForOverheadStats.fetch_add(outside, std::memory_order_relaxed);   // all of it is overhead
    return m_sentBytesSinceLastCall.exchange(0, std::memory_order_relaxed) + outside;
}

uint64 UploadBandwidthThrottler::getSentBytesOverheadSinceLastCallAndReset()
{
    return m_sentBytesOverheadSinceLastCall.exchange(0, std::memory_order_relaxed)
         + m_outsideBytesForOverheadStats.exchange(0, std::memory_order_relaxed);
}

int UploadBandwidthThrottler::getHighestNumberOfFullyActivatedSlotsSinceLastCallAndReset()
{
    return m_highestNumberOfFullyActivatedSlots.exchange(0, std::memory_order_relaxed);
}

int UploadBandwidthThrottler::standardListSize() const
{
    std::lock_guard lock(m_sendMutex);
    return static_cast<int>(m_standardOrder.size());
}

bool UploadBandwidthThrottler::isInStandardList(const ThrottledFileSocket* socket) const
{
    std::lock_guard lock(m_sendMutex);
    return std::ranges::find(m_standardOrder, socket, &Slot::socket) != m_standardOrder.end();
}

void UploadBandwidthThrottler::addToStandardList(int index, ThrottledFileSocket* socket)
{
    if (!socket)
        return;

    {
        std::lock_guard lock(m_sendMutex);
        removeFromStandardListNoLock(socket);

        if (index > static_cast<int>(m_standardOrder.size()))
            index = static_cast<int>(m_standardOrder.size());

        // level with the most served slot: a new one gets its part, not the line
        m_standardOrder.insert(m_standardOrder.begin() + index, Slot{socket, mostServedNoLock()});
    }

    // A new upload slot may need the trickle loop before any standard packet is
    // queued — the OP_ACCEPTUPLOADREQ that precedes it is a *control* packet, which
    // does not set wakeThrottler in EMSocket::sendPacket().
    signalWorkAvailable();
}

bool UploadBandwidthThrottler::removeFromStandardList(ThrottledFileSocket* socket)
{
    std::lock_guard lock(m_sendMutex);
    return removeFromStandardListNoLock(socket);
}

bool UploadBandwidthThrottler::removeFromStandardListNoLock(ThrottledFileSocket* socket)
{
    for (auto it = m_standardOrder.begin(); it != m_standardOrder.end(); ++it) {
        if (it->socket == socket) {
            m_standardOrder.erase(it);
            int listSize = static_cast<int>(m_standardOrder.size());
            if (m_highestNumberOfFullyActivatedSlots > listSize)
                m_highestNumberOfFullyActivatedSlots = listSize;
            return true;
        }
    }
    return false;
}

void UploadBandwidthThrottler::queueForSendingControlPacket(ThrottledControlSocket* socket)
{
    if (!m_run.load())
        return;

    {
        std::lock_guard lock(m_tempMutex);
        m_tempControlQueue.push_back(socket);
    }

    // All Kad and server UDP traffic arrives here (ClientUDPSocket, UDPSocket).
    // Without this the idle wait would add up to kIdleSleepMs of datagram latency.
    signalWorkAvailable();
}

void UploadBandwidthThrottler::removeFromAllQueuesNoLock(ThrottledControlSocket* socket)
{
    if (!m_run.load())
        return;

    // Remove from main control queues
    m_controlQueue.remove(socket);

    // Remove from temp control queues
    {
        std::lock_guard lock(m_tempMutex);
        m_tempControlQueue.remove(socket);
    }
}

void UploadBandwidthThrottler::removeFromAllQueues(ThrottledFileSocket* socket)
{
    if (!m_run.load())
        return;

    std::lock_guard lock(m_sendMutex);
    removeFromAllQueuesNoLock(socket);
    removeFromStandardListNoLock(socket);
}

void UploadBandwidthThrottler::removeFromAllQueues(ThrottledControlSocket* socket)
{
    std::lock_guard lock(m_sendMutex);
    removeFromAllQueuesNoLock(socket);
}

void UploadBandwidthThrottler::newUploadDataAvailable()
{
    signalWorkAvailable();
}

void UploadBandwidthThrottler::socketAvailable()
{
    if (!m_run.load())
        return;
    {
        std::lock_guard lock(m_wakeMutex);
        m_socketAvailable.store(true);
    }
    m_wakeCV.notify_all();
}

void UploadBandwidthThrottler::endThread()
{
    // m_run must go false under m_wakeMutex too, or the send loop can miss it and
    // sit out the full idle timeout before noticing shutdown.
    {
        std::lock_guard lock(m_wakeMutex);
        m_run.store(false);
    }
    m_wakeCV.notify_all();
    pause(false);

    if (isRunning())
        wait();
}

void UploadBandwidthThrottler::pause(bool paused)
{
    m_paused.store(paused);
    if (!paused)
        m_pauseCV.notify_all();
}

uint32 UploadBandwidthThrottler::getSlotLimit(uint32 currentUpSpeed) const
{
    // User-set target: plain division by its minimum rate (targetClientDataRate(true)),
    // no boost and no floors, same as UploadQueue::slotLadderAllows
    if (const uint32 userRate = thePrefs.uploadSlotTargetRate(); userRate != 0)
        return std::max(currentUpSpeed / (userRate * 1024 * 3 / 4),
                        static_cast<uint32>(MIN_UP_CLIENTS_ALLOWED));

    uint32 upPerClient = m_uploadQueue
        ? m_uploadQueue->targetClientDataRate(true)
        : 3u * 1024u;

    // eMule 2026 bandwidth: tiered upPerClient scaling for modern speeds. MFC default: single tier at >49 KB/s with /43 divisor.
    if (currentUpSpeed > 500 * 1024) {
        upPerClient += currentUpSpeed / 20;
        if (upPerClient > UPLOAD_CLIENT_MAXDATARATE)
            upPerClient = UPLOAD_CLIENT_MAXDATARATE;
    } else if (currentUpSpeed > 200 * 1024) {
        upPerClient += currentUpSpeed / 30;
        if (upPerClient > UPLOAD_CLIENT_MAXDATARATE)
            upPerClient = UPLOAD_CLIENT_MAXDATARATE;
    } else if (currentUpSpeed > 49 * 1024) {
        upPerClient += currentUpSpeed / 43;
        if (upPerClient > UPLOAD_CLIENT_MAXDATARATE)
            upPerClient = UPLOAD_CLIENT_MAXDATARATE;
    }

    // eMule 2026 bandwidth: higher slot floors for broadband. MFC default: max tier at >25 KB/s.
    if (currentUpSpeed > 200 * 1024)
        return std::max(currentUpSpeed / upPerClient, static_cast<uint32>(MIN_UP_CLIENTS_ALLOWED + 5));
    if (currentUpSpeed > 100 * 1024)
        return std::max(currentUpSpeed / upPerClient, static_cast<uint32>(MIN_UP_CLIENTS_ALLOWED + 4));
    if (currentUpSpeed > 25 * 1024)
        return std::max(currentUpSpeed / upPerClient, static_cast<uint32>(MIN_UP_CLIENTS_ALLOWED + 3));
    if (currentUpSpeed > 16 * 1024)
        return MIN_UP_CLIENTS_ALLOWED + 2;
    if (currentUpSpeed > 9 * 1024)
        return MIN_UP_CLIENTS_ALLOWED + 1;
    return MIN_UP_CLIENTS_ALLOWED;
}

void UploadBandwidthThrottler::run()
{
#ifdef Q_OS_WIN
    const HighResTimerScope timerScope;
#endif
    runInternal();
}

void UploadBandwidthThrottler::runInternal()
{
    int64 realBytesToSpend = 0;
    int64 foreignDebt = 0;   // noteForeignBytesSent, bytes × 1000, paid off the accrual
    std::vector<int> order;   // slots, least served first
    bool recentlySentData = false;


    uint64 lastLoopTick = getTickCount();
    uint64 lastTickReachedBandwidth = lastLoopTick;

    while (m_run.load()) {
        m_loopIterations.fetch_add(1, std::memory_order_relaxed);

        // Pause check
        if (m_paused.load()) {
            std::unique_lock lock(m_pauseMutex);
            m_pauseCV.wait(lock, [this] { return !m_paused.load() || !m_run.load(); });
            if (!m_run.load())
                break;
        }

        uint64 timeSinceLastLoop = getTickCount() - lastLoopTick;

        // Get current allowed data rate — prefer USS-aware value
        uint32 allowedDataRate = 0;
        if (theApp.lastCommonRouteFinder)
            allowedDataRate = theApp.lastCommonRouteFinder->getUpload();
        if (allowedDataRate == 0) {
            // USS not running or returned 0 — fall back to prefs. uploadLineKB(), not
            // maxUpload(): the raw pref stores "no limit" as 0, which would survive the
            // *1024 as 0 and starve every send loop below down to the 1 Hz trickle.
            allowedDataRate = thePrefs.uploadLineKB();
            if (allowedDataRate != UNLIMITED)
                allowedDataRate *= 1024;
        }
        // ED2K's slice while BitTorrent uploads too (daemon's BandwidthCoordinator)
        if (const uint32 budgetKB = thePrefs.ed2kUploadBudget(); budgetKB != UNLIMITED)
            allowedDataRate = static_cast<uint32>(
                std::min<uint64>(allowedDataRate, std::max<uint64>(1, budgetKB) * 1024));

        // Check busy level for slots
        uint32 nBusy = 0;
        uint32 nCanSend = 0;
        bool standardListEmpty = false;
        bool standardListIdle = false;   // slots, but nothing queued on any of them
        bool controlQueuesEmpty = false;

        {
            std::lock_guard lock(m_sendMutex);
            // Reset the flags BEFORE snapshotting the queues. Producers publish their
            // work and only then set the flag, so either the reset wins the race and
            // this snapshot may miss the work but the flag is set again (no block), or
            // the set wins and the push necessarily precedes this snapshot.
            m_dataAvailable.store(false);
            m_socketAvailable.store(false);

            uint32 currentDatarate = m_uploadQueue ? m_uploadQueue->datarate() : 0;
            int slotLimit = static_cast<int>(std::max(getSlotLimit(currentDatarate), 3u));
            int checkCount = std::min(static_cast<int>(m_standardOrder.size()), slotLimit);

            for (int i = checkCount - 1; i >= 0; --i) {
                ThrottledFileSocket* pSocket = m_standardOrder[static_cast<size_t>(i)].socket;
                if (pSocket && pSocket->hasQueues()) {
                    ++nCanSend;
                    nBusy += static_cast<uint32>(pSocket->isBusyExtensiveCheck());
                }
            }

            // Idleness test for the wait below. It keys off the *whole* standard list,
            // not nCanSend: nCanSend only scans the first slotLimit entries, while the
            // trickle / equal-bandwidth / full-priority loops all walk the full list.
            standardListEmpty = m_standardOrder.empty();
            standardListIdle = nCanSend == 0
                && std::ranges::none_of(m_standardOrder, [](const Slot& s) { return s.socket && s.socket->hasQueues(); });
            controlQueuesEmpty = m_controlQueue.empty();
            if (controlQueuesEmpty) {
                std::lock_guard tempLock(m_tempMutex);  // same nesting as the drain below
                controlQueuesEmpty = m_tempControlQueue.empty();
            }
        }

        // MFC guesses a limit here when none is set. Left out on purpose: it took blocked
        // sockets for a full line, so slow peers ratcheted it to 1 KB/s, and it counted
        // loops, which sleep long at a low rate, so it never came back (#254). The line
        // capacity is the ceiling instead (uploadLineKB).

        // eMule 2026 bandwidth: larger fragments for modern speeds reduce per-loop overhead.
        // MFC default: two tiers, threshold at 6 KB/s (minFrag 536 or 1300).
        uint32 minFragSize;
        uint32 doubleSendSize;
        if (allowedDataRate > 1024 * 1024) {
            minFragSize = 8000;
            doubleSendSize = 16000;
        } else if (allowedDataRate > 100 * 1024) {
            minFragSize = 4000;
            doubleSendSize = 8000;
        } else if (allowedDataRate < 6 * 1024) {
            doubleSendSize = minFragSize = 536;
        } else {
            minFragSize = 1300;
            doubleSendSize = minFragSize * 2;
        }

        constexpr uint32 kTimeBetweenUploadLoops = 1;
        uint32 sleepTime;
        if (allowedDataRate == UNLIMITED || realBytesToSpend >= 1000 || allowedDataRate == 0) {
            sleepTime = kTimeBetweenUploadLoops;
        } else {
            sleepTime = static_cast<uint32>(std::ceil((1000.0 - static_cast<double>(realBytesToSpend)) / static_cast<double>(allowedDataRate)));
            if (sleepTime < kTimeBetweenUploadLoops)
                sleepTime = kTimeBetweenUploadLoops;
        }

        // Idle cadence. MFC polls at 1 ms unconditionally (TIME_BETWEEN_UPLOAD_LOOPS,
        // srchybrid/UploadBandwidthThrottler.cpp:501); on macOS that trips the kernel
        // wakeup monitor, which allows 150 wakes/s sustained. Every producer now
        // signals m_wakeCV, so the long timeout is a safety net rather than the
        // delivery mechanism — it costs no latency. The 1 ms cadence is kept verbatim
        // the moment there is anything at all in the throttler.
        constexpr uint32 kIdleSleepMs = 100;
        // Slots without data: short enough that the slot statistics, read every 100 ms,
        // still see several loops.
        constexpr uint32 kIdleSlotsSleepMs = 10;

        if (timeSinceLastLoop < sleepTime) {
            auto dwSleep = static_cast<uint32>(sleepTime - timeSinceLastLoop);
            if (nCanSend == 0 && !recentlySentData) {
                // No active sockets and nothing sent recently — wait for new data.
                // std::max keeps the bandwidth pacing floor intact.
                if (standardListEmpty && controlQueuesEmpty)
                    dwSleep = std::max(dwSleep, kIdleSleepMs);
                else if (standardListIdle && controlQueuesEmpty)
                    dwSleep = std::max(dwSleep, kIdleSlotsSleepMs);
                std::unique_lock lock(m_wakeMutex);
                m_wakeCV.wait_for(lock, std::chrono::milliseconds(dwSleep),
                    [this] { return m_dataAvailable.load() || m_socketAvailable.load() || !m_run.load(); });
            } else if (nCanSend == nBusy && nCanSend > 0) {
                std::unique_lock lock(m_wakeMutex);
                m_wakeCV.wait_for(lock, std::chrono::milliseconds(dwSleep),
                    [this] { return m_socketAvailable.load() || !m_run.load(); });
            } else {
                sleepMs(dwSleep);
            }
        }

        if (!m_run.load())
            break;

        const uint64 thisLoopTick = getTickCount();
        timeSinceLastLoop = thisLoopTick - lastLoopTick;

        // Calculate how many bytes we can spend
        int64 bytesToSpend;
        if (allowedDataRate != UNLIMITED) {
            if (timeSinceLastLoop == 0) {
                bytesToSpend = realBytesToSpend / 1000;
            } else {
                if (timeSinceLastLoop >= sleepTime + SEC2MS(2))
                    timeSinceLastLoop = sleepTime + SEC2MS(2);

                const int64 dt = static_cast<int64>(timeSinceLastLoop);
                const int64 accrued = static_cast<int64>(allowedDataRate) * dt;
                // another engine's bytes on this line; at most 2 s of the line owed
                foreignDebt += static_cast<int64>(m_foreignBytesForBudget.exchange(0, std::memory_order_relaxed)) * 1000;
                foreignDebt = std::min<int64>(foreignDebt, static_cast<int64>(allowedDataRate) * 2000);
                // was: paid = min(debt, accrued): each 500 ms batch took the whole line until
                // paid, eD2K's slots got nothing, then a burst
                // eD2K's floor stays out of it; the rest pays a spread share of the debt
                const int64 floorRate = std::min<int64>(m_ownFloor.load(std::memory_order_relaxed),
                                                        static_cast<int64>(allowedDataRate) / 2);
                const int64 payable = std::max<int64>(0, accrued - floorRate * dt);
                const int64 spread = dt >= kForeignDebtSpreadMs
                    ? foreignDebt
                    : std::max<int64>(foreignDebt * dt / kForeignDebtSpreadMs, std::min<int64>(foreignDebt, 1000));
                const int64 paid = std::min({foreignDebt, payable, spread});
                foreignDebt -= paid;
                realBytesToSpend += accrued - paid;
                bytesToSpend = realBytesToSpend / 1000;
            }
        } else {
            realBytesToSpend = 0;
            foreignDebt = 0;   // unlimited: nothing to pay off
            m_foreignBytesForBudget.store(0, std::memory_order_relaxed);
            bytesToSpend = INT32_MAX;
        }

        lastLoopTick = thisLoopTick;

        if (bytesToSpend > 0 || allowedDataRate == 0) {
            std::lock_guard lock(m_sendMutex);

            // Move temp queues to main queues
            {
                std::lock_guard tempLock(m_tempMutex);
                while (!m_tempControlQueue.empty()) {
                    m_controlQueue.push_back(m_tempControlQueue.front());
                    m_tempControlQueue.pop_front();
                }
            }

            uint64 spentBytes = 0;
            uint64 spentOverhead = 0;
            bool bNeedMoreData = false;

            // Send control packets first
            while ((bytesToSpend > 0 && spentBytes < static_cast<uint64>(bytesToSpend)) ||
                   (allowedDataRate == 0 && spentBytes < 500)) {
                if (m_controlQueue.empty())
                    break;
                ThrottledControlSocket* socket = m_controlQueue.front();
                m_controlQueue.pop_front();

                if (socket) {
                    uint32 sendLimit = allowedDataRate > 0
                        ? static_cast<uint32>(bytesToSpend - static_cast<int64>(spentBytes))
                        : 1u;
                    SocketSentBytes sent = socket->sendControlData(sendLimit, minFragSize);
                    uint32 totalSent = sent.sentBytesStandardPackets + sent.sentBytesControlPackets;
                    spentBytes += totalSent;
                    spentOverhead += sent.sentBytesControlPackets;
                    // Re-queue if the socket still has unsent control data (e.g. the
                    // kernel buffer was full from data packets, or the byte budget ran
                    // out mid-drain). Ask the socket rather than inferring it from
                    // "sent 0 bytes": queueForSendingControlPacket() enqueues one entry
                    // per packet while sendControlData() drains the socket's whole
                    // queue, so every entry after the first legitimately sends nothing.
                    // Re-queueing on totalSent == 0 alone left m_controlQueue
                    // permanently non-empty, which kept this loop churning at 1 kHz and
                    // made throttler idleness undetectable. MFC drops the socket
                    // unconditionally (srchybrid/UploadBandwidthThrottler.cpp:588-593),
                    // which instead strands datagrams when the budget runs out.
                    if (!sent.success) {
                        m_controlQueue.push_back(socket);
                        break;
                    }
                    if (socket->hasControlQueue()) {
                        m_controlQueue.push_back(socket);
                        // No progress — let data packets drain and retry next loop.
                        if (totalSent == 0)
                            break;
                    }
                }
            }

            uint64 slotBytes = 0;
            const auto charge = [&](Slot& slot, uint32 bytes) {
                slot.served += bytes;
                slotBytes += bytes;
            };

            // Trickle: send to sockets that haven't sent in over 1 second
            int listSize = static_cast<int>(m_standardOrder.size());
            // Capped: all slots' trickle together within half the limit (report 25)
            const uint32 tricklePace = (allowedDataRate != UNLIMITED && allowedDataRate > 0 && listSize > 0)
                ? std::max<uint32>(1, allowedDataRate / 2 / static_cast<uint32>(listSize))
                : 0;
            for (int slotCounter = 0; slotCounter < listSize; ++slotCounter) {
                Slot& slot = m_standardOrder[static_cast<size_t>(slotCounter)];
                ThrottledFileSocket* socket = slot.socket;
                if (socket) {
                    if (!socket->isBusyQuickCheck() && thisLoopTick >= socket->getLastCalledSend() + SEC2MS(1)) {
                        uint32 neededBytes = socket->getNeededBytes(tricklePace);
                        if (neededBytes > 0) {
                            SocketSentBytes sent = socket->sendFileAndControlData(neededBytes, minFragSize);
                            uint32 lastSpent = sent.sentBytesControlPackets + sent.sentBytesStandardPackets;
                            spentBytes += lastSpent;
                            charge(slot, lastSpent);
                            spentOverhead += sent.sentBytesControlPackets;
                            if (sent.sentBytesStandardPackets > 0 && !socket->isEnoughFileDataQueued(EMBLOCKSIZE))
                                bNeedMoreData = true;
                            if (lastSpent > 0 && slotCounter < m_highestNumberOfFullyActivatedSlots)
                                m_highestNumberOfFullyActivatedSlots = slotCounter;
                        }
                    }
                }
            }

            // Equal bandwidth for all slots — use actual targetClientDataRate from UploadQueue
            uint32 targetDataRate = m_uploadQueue
                ? m_uploadQueue->targetClientDataRate(true)
                : 3u * 1024u;
            int maxSlot = std::min(listSize,
                static_cast<int>(allowedDataRate != UNLIMITED ? allowedDataRate / targetDataRate : static_cast<uint32>(listSize)));

            if (maxSlot > m_highestNumberOfFullyActivatedSlots)
                m_highestNumberOfFullyActivatedSlots = maxSlot;

            // was: round robin by turns; a slot that was full on its turn lost it. Now the least
            // served first, up to a second of its part made up
            const uint64 evenPart = (allowedDataRate != UNLIMITED && listSize > 0)
                ? allowedDataRate / static_cast<uint32>(listSize) : 0;
            sortByServedNoLock(std::max<uint64>(evenPart, uint64{doubleSendSize} * 4), order);

            for (const int index : order) {
                if (bytesToSpend <= 0 || spentBytes >= static_cast<uint64>(bytesToSpend))
                    break;
                if (index >= maxSlot)
                    continue;   // past what the line carries at the slot speed: trickle and surplus
                Slot& slot = m_standardOrder[static_cast<size_t>(index)];
                ThrottledFileSocket* socket = slot.socket;
                if (socket && !socket->isBusyQuickCheck()) {
                    uint32 sendAmount = std::min(
                        std::max(doubleSendSize, maxSlot > 0 ? static_cast<uint32>(bytesToSpend / maxSlot) : doubleSendSize),
                        static_cast<uint32>(bytesToSpend - static_cast<int64>(spentBytes)));
                    SocketSentBytes sent = socket->sendFileAndControlData(sendAmount, doubleSendSize);
                    if (sent.sentBytesStandardPackets > 0) {
                        spentBytes += sent.sentBytesStandardPackets;
                        if (!socket->isEnoughFileDataQueued(EMBLOCKSIZE))
                            bNeedMoreData = true;
                    }
                    spentBytes += sent.sentBytesControlPackets;
                    spentOverhead += sent.sentBytesControlPackets;
                    charge(slot, sent.sentBytesStandardPackets + sent.sentBytesControlPackets);
                }
            }

            // Full priority: remaining bandwidth first-come first-served, the least served
            // slot first, or slot 0 would take the surplus on every loop.
            if (bytesToSpend > 0 && spentBytes < static_cast<uint64>(bytesToSpend))
                sortByServedNoLock(std::max<uint64>(evenPart, uint64{doubleSendSize} * 4), order);
            for (int pos = 0;
                 pos < listSize && bytesToSpend > 0 && spentBytes < static_cast<uint64>(bytesToSpend);
                 ++pos) {
                Slot& slot = m_standardOrder[static_cast<size_t>(order[static_cast<size_t>(pos)])];
                ThrottledFileSocket* socket = slot.socket;
                if (socket && !socket->isBusyQuickCheck()) {
                    uint32 bytesToSpendTemp = static_cast<uint32>(bytesToSpend - static_cast<int64>(spentBytes));
                    SocketSentBytes sent = socket->sendFileAndControlData(
                        std::max(bytesToSpendTemp, doubleSendSize), doubleSendSize);
                    uint32 lastSpent = sent.sentBytesControlPackets + sent.sentBytesStandardPackets;
                    spentBytes += lastSpent;
                    charge(slot, lastSpent);
                    spentOverhead += sent.sentBytesControlPackets;
                    if (sent.sentBytesStandardPackets > 0 && !socket->isEnoughFileDataQueued(EMBLOCKSIZE))
                        bNeedMoreData = true;

                    // Position in the pass, not the slot index: it counts how many
                    // slots it took to spend the surplus.
                    if (pos >= m_highestNumberOfFullyActivatedSlots &&
                        (lastSpent < bytesToSpendTemp || lastSpent >= doubleSendSize))
                        m_highestNumberOfFullyActivatedSlots = pos + 1;
                }
            }

            // plus what sockets sent on their own threads meanwhile
            realBytesToSpend -= static_cast<int64>(
                spentBytes + m_outsideBytesForBudget.exchange(0, std::memory_order_relaxed)) * 1000;

            // Limit carry-over
            int64 newRealBytesToSpend = -(static_cast<int64>(listSize) + 1) * minFragSize * 1000;
            if (realBytesToSpend < newRealBytesToSpend) {
                realBytesToSpend = newRealBytesToSpend;
                lastTickReachedBandwidth = thisLoopTick;
            } else if (realBytesToSpend > 999) {
                realBytesToSpend = 999;
                if (thisLoopTick >= lastTickReachedBandwidth + std::max<uint64>(500, timeSinceLastLoop) * 2) {
                    m_highestNumberOfFullyActivatedSlots = listSize + 1;
                    lastTickReachedBandwidth = thisLoopTick;
                }
            } else {
                lastTickReachedBandwidth = thisLoopTick;
            }

            // Accumulate statistics
            m_slotBytesSent.fetch_add(slotBytes, std::memory_order_relaxed);
            m_sentBytesSinceLastCall += spentBytes;
            m_sentBytesOverheadSinceLastCall += spentOverhead;

            // Signal disk IO thread to prepare more data when buffers are running low
            if (bNeedMoreData && m_diskIOThread)
                m_diskIOThread->wakeUp();

            recentlySentData = (spentBytes > 0);
        } else {
            recentlySentData = false;
        }
    }

    // Cleanup on exit
    {
        std::lock_guard lock(m_sendMutex);
        std::lock_guard tempLock(m_tempMutex);
        m_tempControlQueue.clear();
        m_controlQueue.clear();
        m_standardOrder.clear();
    }
}

uint64 UploadBandwidthThrottler::mostServedNoLock() const
{
    uint64 most = 0;
    for (const Slot& s : m_standardOrder)
        most = std::max(most, s.served);
    return most;
}

void UploadBandwidthThrottler::sortByServedNoLock(uint64 catchUp, std::vector<int>& order)
{
    const uint64 most = mostServedNoLock();
    const uint64 least = most > catchUp ? most - catchUp : 0;
    order.resize(m_standardOrder.size());
    for (size_t i = 0; i < m_standardOrder.size(); ++i) {
        m_standardOrder[i].served = std::max(m_standardOrder[i].served, least);
        order[i] = static_cast<int>(i);
    }
    std::ranges::sort(order, [this](int a, int b) {
        const uint64 sa = m_standardOrder[static_cast<size_t>(a)].served;
        const uint64 sb = m_standardOrder[static_cast<size_t>(b)].served;
        return sa != sb ? sa < sb : a < b;
    });
}

void UploadBandwidthThrottler::signalWorkAvailable()
{
    if (!m_run.load())
        return;
    {
        // The store must happen under m_wakeMutex. The send loop holds that mutex
        // across both its predicate evaluation and its block, so this can no longer
        // slip in between the two and be lost.
        std::lock_guard lock(m_wakeMutex);
        m_dataAvailable.store(true);
    }
    // notify_all rather than notify_one: there is one waiter today, so the cost is
    // nil, and it stays correct if a second one is ever added.
    m_wakeCV.notify_all();
}

} // namespace eMule
