#include "pch.h"
/// @file UploadQueue.cpp
/// @brief Upload queue manager — port of MFC UploadQueue.cpp.
///
/// Upload slot allocation, waiting queue management, score-based selection,
/// data rate tracking, and session time-over checks.

#include "transfer/UploadQueue.h"
#include "transfer/UploadQueueStore.h"
#include "app/AppContext.h"
#include "transfer/UploadBandwidthThrottler.h"
#include "transfer/UploadDiskIOThread.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "net/ClientUDPSocket.h"
#include "net/LastCommonRouteFinder.h"
#include "transfer/DownloadQueue.h"
#include "files/Collection.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "net/EMSocket.h"
#include "net/Packet.h"
#include "prefs/Preferences.h"
#include "stats/Statistics.h"
#include "server/ServerConnect.h"
#include "utils/DiskPool.h"
#include "utils/Log.h"
#include "utils/SafeFile.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QPointer>
#include <QThreadPool>
#include <QFileInfo>



namespace eMule {

namespace {

/// The upload cap both slot gates work against, in KB/s; UNLIMITED when uncapped.
/// The line (lineCapKB) less what BitTorrent holds while it uploads too.
uint32 uploadCapKB()
{
    // ED2K's slice while BitTorrent uploads too; the throttler applies the same one
    return std::min(UploadQueue::lineCapKB(), thePrefs.ed2kUploadBudget());
}

} // namespace

UploadQueue::UploadQueue(QObject* parent)
    : QObject(parent)
    // MFC seeds this with GetTickCount() (srchybrid/UploadQueue.cpp:72) so the very first
    // score kick is allowed rather than deferred by 6 s.
    , m_removedClientByScore(getTickCount())
{
}

UploadQueue::~UploadQueue() = default;

// ===========================================================================
// setDiskIOThread — connect block-ready and error signals
// ===========================================================================

void UploadQueue::setDiskIOThread(UploadDiskIOThread* diskIO)
{
    if (m_diskIO) {
        disconnect(m_diskIO, nullptr, this, nullptr);
    }
    m_diskIO = diskIO;
    if (m_diskIO) {
        connect(m_diskIO, &UploadDiskIOThread::blockPacketsReady,
                this, &UploadQueue::onBlockPacketsReady,
                Qt::QueuedConnection);
        connect(m_diskIO, &UploadDiskIOThread::readError,
                this, &UploadQueue::onReadError,
                Qt::QueuedConnection);
    }
}

void UploadQueue::setSharedFileList(SharedFileList* sharedFiles)
{
    if (m_sharedFiles)
        disconnect(m_sharedFiles, nullptr, this, nullptr);
    m_sharedFiles = sharedFiles;
    if (m_sharedFiles) {
        connect(m_sharedFiles, &SharedFileList::fileRemoved,
                this, &UploadQueue::onSharedFileRemoved);
    }
}

// ===========================================================================
// onBlockPacketsReady — enqueue disk-read packets on the client's socket
// ===========================================================================

void UploadQueue::onBlockPacketsReady(UpDownClient* client, QByteArray fileId,
                                       quint64 startOffset, quint64 endOffset,
                                       QList<std::shared_ptr<Packet>> packets)
{
    // A read can land after its slot ended — pointer compare only, the client may be gone.
    if (!client || !isDownloading(client))
        return;
    if (thePrefs.logRawSocketPackets())
        logDebug([&]() -> QString { return QStringLiteral("onBlockPacketsReady: client=%1 packets=%2")
                     .arg(argStr(client->userName()),
                          argStr(packets.size())); });
    if (!client->socket() || fileId.size() != 16)
        return;

    // Queue → done, MFC srchybrid/UploadDiskIOThread.cpp:262. A block no longer pending was
    // flushed with an earlier slot; its data is not wanted any more.
    const auto* id = reinterpret_cast<const uint8*>(fileId.constData());
    if (!client->markBlockDone(id, startOffset, endOffset))
        return;

    // MFC's IO thread waits for the main thread to switch the file before reading a block
    // of another one (srchybrid/UploadDiskIOThread.cpp:204-211); the switch happens here.
    if (!followRequestedFile(client, id))
        return;

    auto* sock = client->socket();
    for (const auto& pkt : packets) {
        if (pkt) {
            // "Data put into upload buffers" — MFC srchybrid/UploadDiskIOThread.cpp:260-261.
            // Paired with m_curQueueSessionPayloadUp ("data actually transmitted"), the
            // difference is payloadInBuffer(): how the upload status tells a stalled slot
            // from a transferring one, and what startBlockReads() holds against its limit.
            client->addQueueSessionUploadAdded(pkt->statsPayload);

            // made for this slot alone: its buffer (up to 180 KiB) moves to the socket
            const uint32 payload = pkt->statsPayload;
            sock->sendPacket(std::make_unique<Packet>(std::move(*pkt)), false, payload);
        }
    }
    if (const KnownFile* file = m_sharedFiles ? m_sharedFiles->getFileByID(id) : nullptr)
        client->noteBlockQueuedForSend(id, file->fileSize(), startOffset, endOffset);

    client->startBlockReads();
}

// ===========================================================================
// onReadError — handle disk read failure for a client
// ===========================================================================

void UploadQueue::onReadError(UpDownClient* client, const QString& filePath,
                              const QByteArray& fileId, quint64 startOffset, quint64 endOffset)
{
    // Pointer compare first, the client may be gone.
    if (!client || std::ranges::find(m_uploadingList, client) == m_uploadingList.end())
        return;

    // Read from a path the file has left since (a download that completed and moved to
    // incoming): not an IO error, read it again from where it is now (emule-qt#81).
    if (fileId.size() == 16 && m_sharedFiles) {
        const auto* id = reinterpret_cast<const uint8*>(fileId.constData());
        if (const KnownFile* file = m_sharedFiles->getFileByID(id);
            file && (file->uploadReadsOnHold() || file->dataFilePath() != filePath)
            && client->requeueBlockRead(id, startOffset, endOffset))
        {
            client->startBlockReads();
            return;
        }
    }

    // Not MFC, which keeps offering a file that is gone until the user reloads: the
    // peer would queue up again, get a slot and fail the same way.
    QString served;
    if (const KnownFile* file = m_sharedFiles ? m_sharedFiles->getFileByID(servedFileId(client))
                                              : nullptr)
    {
        if (file->isPartFile()) {
            if (theApp.downloadQueue)
                theApp.downloadQueue->checkStorage();   // Temp unplugged?
        } else {
            served = file->filePath();
        }
    }

    // "IO/Other Error while creating data packet" — MFC srchybrid/UploadQueue.cpp:321-324.
    removeFromUploadQueue(client, QStringLiteral("IO error while creating data packet"));

    // Takes the file out of the share (or follows a move); onSharedFileRemoved() does the rest.
    // Looked at on a worker: the drive that just failed a read can hang the stat too.
    if (served.isEmpty())
        return;
    diskPool().start([self = QPointer<UploadQueue>(this), served] {
        if (QFileInfo::exists(served))
            return;
        postToMainThread([self, served] {
            if (self && self->m_sharedFiles)
                self->m_sharedFiles->rescanDirectory(QFileInfo(served).absolutePath());
            // the whole disk unplugged: its other folders too, and noted to come back
            if (self && self->m_sharedFiles)
                self->m_sharedFiles->checkFolders();
        });
    });
}

// ===========================================================================
// onSharedFileRemoved — a shared file is no longer offered
// ===========================================================================

void UploadQueue::onSharedFileRemoved(KnownFile* file)
{
    if (!file)
        return;

    // A reader keeps the file open; on POSIX a deleted one would go on being served
    // from its unlinked inode and hold its disk space.
    if (m_diskIO && !file->isPartFile())
        m_diskIO->releaseFile(file->filePath());

    const uint8* hash = file->fileHash();

    // MFC ends such a slot from its IO thread ("shared file not found",
    // srchybrid/UploadDiskIOThread.cpp:213-215 -> UploadQueue.cpp:321-324).
    //
    // Discarded improvement: OP_OUTOFPARTREQS + OP_FILEREQANSNOFIL here would let the
    // peer drop us as a source at once instead of timing out. Not sent, to stay with MFC,
    // which tells the peer nothing.
    const std::vector<UpDownClient*> uploading = m_uploadingList;
    for (UpDownClient* cur : uploading) {
        if (!md4equ(servedFileId(cur), hash))
            continue;
        if (thePrefs.logUlDlEvents()) {
            logDebug([&]() -> QString { return QStringLiteral("%1: uploaded file \"%2\" is no longer shared — "
                                    "removing from upload list").arg(cur->userName(), file->fileName()); });
        }
        removeFromUploadQueue(cur, QStringLiteral("Uploaded file no longer shared"));
    }

    // MFC drops these on its next slot pick (srchybrid/UploadQueue.cpp:121-125).
    const std::vector<UpDownClient*> waiting = m_waitingList;
    for (UpDownClient* cur : waiting) {
        if (!md4equ(cur->reqUpFileId(), hash))
            continue;
        cur->clearWaitStartTime();
        removeFromWaitingQueue(cur);
    }
}

// ===========================================================================
// Query methods
// ===========================================================================

bool UploadQueue::isOnUploadQueue(const UpDownClient* client) const
{
    return std::find(m_waitingList.begin(), m_waitingList.end(), client) != m_waitingList.end();
}

bool UploadQueue::isDownloading(const UpDownClient* client) const
{
    return std::find(m_uploadingList.begin(), m_uploadingList.end(), client) != m_uploadingList.end();
}

int UploadQueue::waitingUserCount() const
{
    return static_cast<int>(m_waitingList.size());
}

int UploadQueue::uploadQueueLength() const
{
    return static_cast<int>(m_uploadingList.size());
}

UpDownClient* UploadQueue::waitingClientByIP(uint32 ip) const
{
    for (auto* client : m_waitingList) {
        if (client->userAddress().toNetworkUint32() == ip)
            return client;
    }
    return nullptr;
}

UpDownClient* UploadQueue::waitingClientByIP_UDP(const Address& addr, uint16 udpPort,
                                                 bool* multipleIPs) const
{
    UpDownClient* sameIP = nullptr;
    UpDownClient* advertised = nullptr;
    uint32 matches = 0;
    uint32 advertisedMatches = 0;

    for (auto* client : m_waitingList) {
        if (addr.isNull())
            break;
        // or the IPv6 it said hello from before an IPv4 session (amule#2827)
        if (client->userAddress() != addr && client->helloIPv6() != addr) {
            // Not MFC: queued over IPv4, asks from the IPv6 it only advertised. Unproven,
            // so the port has to match too.
            if (client->userIPv6() == addr && client->udpPort() == udpPort) {
                advertised = client;
                ++advertisedMatches;
            }
            continue;
        }
        if (client->udpPort() == udpPort)
            return client;
        sameIP = client;
        ++matches;
    }

    // A proven address wins over an advertised one
    if (matches == 0) {
        sameIP = advertised;
        matches = advertisedMatches;
    }

    if (multipleIPs)
        *multipleIPs = matches > 1;

    return (matches == 1) ? sameIP : nullptr;
}

int UploadQueue::waitingPosition(const UpDownClient* client) const
{
    if (!isOnUploadQueue(client))
        return 0;

    uint64 myScore = client->queueScore();
    int rank = 1;
    for (const auto* other : m_waitingList) {
        if (other->queueScore() > myScore)
            ++rank;
    }
    return rank;
}

// ===========================================================================
// getAverageCombinedFilePrioAndCredit — MFC CUploadQueue (srchybrid/UploadQueue.cpp:678)
// ===========================================================================

float UploadQueue::getAverageCombinedFilePrioAndCredit()
{
    const uint64 curTick = getTickCount();

    // Two guards MFC does not have.
    //
    // Empty list: MFC divides by waitinglist.GetCount() unguarded and only survives it
    // because its single caller tests the soft limit first. Not depending on caller
    // ordering costs one comparison.
    //
    // First call: a zero stamp means "never computed".
    if (m_lastCalculatedAverageCombined == 0
        || curTick >= m_lastCalculatedAverageCombined + SEC2MS(5))
    {
        m_lastCalculatedAverageCombined = curTick;

        if (m_waitingList.empty()) {
            m_averageCombinedFilePrioAndCredit = 0.0f;
        } else {
            float sum = 0.0f;
            for (const auto* client : m_waitingList)
                sum += client->getCombinedFilePrioAndCredit();

            m_averageCombinedFilePrioAndCredit =
                sum / static_cast<float>(m_waitingList.size());
        }
    }

    return m_averageCombinedFilePrioAndCredit;
}

uint32 UploadQueue::targetClientDataRate(bool minRate) const
{
    // A user-set target replaces the slot-count formula
    if (const uint32 userRate = thePrefs.uploadSlotTargetRate(); userRate != 0) {
        const uint32 result = userRate * 1024;
        return minRate ? result * 3 / 4 : result;
    }

    uint32 openSlots = static_cast<uint32>(m_uploadingList.size());
    // 3 slots or less: 3 KiB/s; 4+: linear growth capped at UPLOAD_CLIENT_MAXDATARATE
    uint32 result;
    if (openSlots <= 3)
        result = 3 * 1024;
    else
        result = std::min(static_cast<uint32>(UPLOAD_CLIENT_MAXDATARATE), openSlots * 1024);

    return minRate ? result * 3 / 4 : result;
}

uint32 UploadQueue::averageUpTime() const
{
    return m_successfulUpCount > 0 ? (m_totalUploadTime / m_successfulUpCount) : 0;
}

// ===========================================================================
// Iteration
// ===========================================================================

void UploadQueue::forEachWaiting(const std::function<void(UpDownClient*)>& callback) const
{
    for (auto* client : m_waitingList)
        callback(client);
}

void UploadQueue::forEachUploading(const std::function<void(UpDownClient*)>& callback) const
{
    for (auto* client : m_uploadingList)
        callback(client);
}

// ===========================================================================
// findBestClientInQueue — MFC CUploadQueue::FindBestClientInQueue
// ===========================================================================

UpDownClient* UploadQueue::findBestClientInQueue()
{
    uint64 bestScore = 0;
    uint64 bestLowScore = 0;
    UpDownClient* newClient = nullptr;
    UpDownClient* lowClient = nullptr;
    // Per-family bests, tracked alongside the global one. The global best alone can't
    // serve the alternating policy: whichever family scores higher would win every
    // slot, which is exactly how a small IPv6 population gets starved.
    uint64 bestScoreV4 = 0;
    uint64 bestScoreV6 = 0;
    UpDownClient* bestV4 = nullptr;
    UpDownClient* bestV6 = nullptr;
    const uint64 curTick = getTickCount();
    // LowID we can only reach by callback; asked for only when the line has room (#150)
    const bool callbackSlot = callbackSlotAllowed(curTick);
    uint64 bestCallbackScore = 0;
    UpDownClient* callbackClient = nullptr;
    int unreachable = 0;     // for the log: how many LowIDs wait, how many a callback reaches
    int callbackable = 0;

    purgeStaleWaiters(curTick);
    const bool powerCapped = powerShareCapped(curTick);

    for (auto it = m_waitingList.begin(); it != m_waitingList.end(); ) {
        UpDownClient* cur = *it;

        // Natural send point for a queued OP_CHANGE_CLIENT_IP — we are touching this client
        // anyway, so telling it our new IPv6 costs no extra wakeup.
        cur->flushPendingIPChange();

        if (!mayTakeSlot(cur, curTick) || (powerCapped && cur->inPowerShareLane())) {
            ++it;
            continue;
        }

        // MFC srchybrid/UploadQueue.cpp:131, now behind the shared predicate so this site and
        // score()'s sysValue guard cannot drift apart. The predicate adds the IPv6 case:
        // tryToConnect() will dial a v6-reachable peer whose IPv4 side is Low-ID, so the
        // bare hasLowID() test used to hold exactly those peers back from a slot they could
        // have taken.
        const uint64 curScore = cur->queueScore();
        const bool connectable = cur->isReachableForSlot();

        if (connectable) {
            if (cur->isIPv6Connection()) {
                if (curScore > bestScoreV6) {
                    bestScoreV6 = curScore;
                    bestV6 = cur;
                }
            } else if (curScore > bestScoreV4) {
                bestScoreV4 = curScore;
                bestV4 = cur;
            }
        }

        if (callbackSlot && !connectable) {
            ++unreachable;
            if (cur->canCallBackForSlot()) {
                ++callbackable;
                if (curScore > bestCallbackScore && !m_callbackAsks.contains(cur->userAddress())) {
                    bestCallbackScore = curScore;
                    callbackClient = cur;
                }
            }
        }

        if (curScore > bestScore) {
            if (connectable) {
                bestScore = curScore;
                newClient = cur;
            } else if (!cur->addNextConnect()) {
                if (curScore > bestLowScore) {
                    bestLowScore = curScore;
                    lowClient = cur;
                }
            }
        }
        ++it;
    }

    // Low-ID deferral is compared against the global best, not the alternation winner,
    // so slot fairness never changes who gets flagged for the next-connect shortcut.
    if (lowClient && bestLowScore > bestScore)
        lowClient->setAddNextConnect(true);

    // Nobody reachable waits: ask the best LowID to call us. addUpNextClient() parks it
    // in Connecting; the slot goes live on connect, or is freed when the callback times out.
    if (!newClient && callbackClient) {
        m_lastCallbackSlot = curTick;
        m_callbackAsks[callbackClient->userAddress()] = CallbackAsk{curTick, false};
        logDebug([&]() -> QString {
            return QStringLiteral("Upload slot: line has room, asking LowID %1 to call back "
                                  "(%2 of %3 waiting LowIDs have a callback route)")
                .arg(argStr(callbackClient->userName()), argStr(callbackable), argStr(unreachable)); });
        return callbackClient;
    }

    // Alternate only when both families actually have a candidate — otherwise fall
    // through to the plain best, so a slot is never held back for an absent family.
    // Within one lane only: PowerShare and preempted clients go first whatever the family.
    if (thePrefs.separateIPv6Queue() && bestV4 && bestV6
        && bestV4->slotPreempted() == bestV6->slotPreempted()
        && bestV4->inPowerShareLane() == bestV6->inPowerShareLane())
        return m_lastSlotWasIPv6 ? bestV4 : bestV6;

    return newClient;
}

bool UploadQueue::mayTakeSlot(const UpDownClient* client, uint64 curTick) const
{
    // Just lost a slot for taking nothing from it: not its turn again yet.
    if (isSlotCoolingDown(client, curTick))
        return false;
    // ClientAnalyzer: our last uploads to it failed in a row; a slot only while it is
    // connected, so the next session has a chance (eMuleFuture UploadQueue.cpp:274).
    return !client->analyzerWantsLiveSocket() || (client->socket() && client->socket()->isConnected());
}

bool UploadQueue::powerShareCapped(uint64 curTick) const
{
    const auto held = powerShareSlotsHeld();
    if (held == 0)
        return false;
    const auto total = static_cast<std::ptrdiff_t>(m_uploadingList.size()) + 1;   // with the slot to give
    if (held < powerShareSlotsAllowed(total))
        return false;
    // Only for someone: no slot stays empty over it
    return std::ranges::any_of(m_waitingList, [&](const UpDownClient* c) {
        return !c->inPowerShareLane() && mayTakeSlot(c, curTick) && c->isReachableForSlot() && c->score(false) > 0;
    });
}

// ===========================================================================
// acceptNewClient — MFC CUploadQueue::AcceptNewClient
// ===========================================================================

bool UploadQueue::acceptNewClient(bool addOnNextConnect) const
{
    int curUploadSlots = static_cast<int>(m_uploadingList.size());
    // We allow ONE extra slot to accommodate lowID users, who get skipped when it was
    // actually their turn. MFC srchybrid/UploadQueue.cpp:388-391.
    if (addOnNextConnect && curUploadSlots > 0)
        --curUploadSlots;

    // ed3k's slots share this line (the daemon's BandwidthCoordinator): counted with ours
    return acceptNewClient(curUploadSlots + m_foreignSlots, m_datarate);
}

bool UploadQueue::acceptNewClient(int curUploadSlots, uint32 datarate) const
{
    const uint32 maxSpeed = uploadCapKB();
    // MFC's floor is 4 slots; at a low cap 3, as the ladder (report 25: more slots
    // than the limit carries). UNLIMITED is above it; 0 is USS not measured yet.
    const int minSlots = (maxSpeed > 0 && maxSpeed <= kLowCapMaxKB) ? 3 : 4;
    if (curUploadSlots < std::max(static_cast<int>(MIN_UP_CLIENTS_ALLOWED), minSlots))
        return true;
    if (curUploadSlots >= MAX_UP_CLIENTS_ALLOWED)
        return false;

    uint32 tgtRate = targetClientDataRate(false);

    if (slotRateRefuses(curUploadSlots, datarate) && !targetRateSlotsOpen(getTickCount()))
        return false;
    // MFC lets UNLIMITED * 1024 wrap and relies on the ~1.4M result being out of reach
    // (srchybrid/UploadQueue.cpp:410); say it outright instead.
    if (maxSpeed != UNLIMITED && static_cast<uint64>(curUploadSlots) >= uint64{maxSpeed} * 1024 / tgtRate)
        return false;

    // MFC's capacity test for an unlimited line (srchybrid/UploadQueue.cpp:413-416): an entered
    // capacity is in maxSpeed already (uploadLineKB), this is for the shipped default
    const uint32 capacity = thePrefs.maxGraphUploadRate();
    return maxSpeed != UNLIMITED || capacity == 0 || static_cast<uint64>(curUploadSlots) < uint64{capacity} * 1024 / tgtRate;
}

// ===========================================================================
// forceNewClient — MFC CUploadQueue::ForceNewClient
// ===========================================================================

bool UploadQueue::forceNewClient(bool allowEmptyWaitingQueue)
{
    if (!allowEmptyWaitingQueue && m_waitingList.empty())
        return false;

    int curUploadSlots = static_cast<int>(m_uploadingList.size());
    if (curUploadSlots < MIN_UP_CLIENTS_ALLOWED)
        return true;

    const uint64 curTick = getTickCount();
    if (curTick < m_lastStartUpload + SEC2MS(1) && m_datarate < 102400)
        return false;

    if (!acceptNewClient())
        return underfillAllowsSlot(curTick);

    // Past the rate test only thanks to targetRateSlotsOpen(): one per second at any rate,
    // a new slot needs time to show in it
    if (curTick < m_lastStartUpload + SEC2MS(1)
        && slotRateRefuses(curUploadSlots + m_foreignSlots, m_datarate)
        && targetRateSlotsOpen(curTick))
        return false;

    // USS veto — after the minimum slots, as MFC
    if (theApp.lastCommonRouteFinder && thePrefs.isDynUpEnabled()
        && !theApp.lastCommonRouteFinder->hasGivenUp()
        && !theApp.lastCommonRouteFinder->acceptNewClient())
        return false;

    // the minimum above is eD2K's own; the ladder counts ed3k's slots on the same line too
    if (slotLadderAllows(curUploadSlots + m_foreignSlots, m_datarate))
        return true;

    // The ladder said no, but the throttler saw more slots fully active than we have
    // open — that is evidence the line can carry another one anyway.
    if (m_highestNumberOfFullyActivatedSlotsSinceLastCall > static_cast<int>(m_uploadingList.size()))
        return true;
    return underfillAllowsSlot(curTick);
}

// ===========================================================================
// underfillAllowsSlot — extra slots while the peers, not the line, hold the rate down
// ===========================================================================

bool UploadQueue::underfillAllowsSlot(uint64 curTick) const
{
    if (m_underfillSince == 0 || curTick - m_underfillSince < kUnderfillSlotMs)
        return false;
    // one per second: a new slot needs time to ramp up before it shows in the rate
    if (curTick < m_lastStartUpload + SEC2MS(1))
        return false;
    // With extras open the line must stay underfilled for kUnderfillSlotGapMs after the
    // last one: each gets measured, the count stops near what the line needs, not at the cap
    const auto slotCount = static_cast<uint32>(m_uploadingList.size()) + static_cast<uint32>(m_foreignSlots);
    if (slotCount > ladderSlotCount(m_datarate)
        && curTick - std::max(m_underfillSince, m_lastExtraSlot) < kUnderfillSlotGapMs)
        return false;
    return underfillHasRoom();
}

// ===========================================================================
// slotRoomLeft — forceNewClient()'s verdict without its pacing
// ===========================================================================

bool UploadQueue::slotRoomLeft() const
{
    const int curUploadSlots = static_cast<int>(m_uploadingList.size());
    if (curUploadSlots < MIN_UP_CLIENTS_ALLOWED)
        return true;
    if (!acceptNewClient())
        return underfillHasRoom();
    if (theApp.lastCommonRouteFinder && thePrefs.isDynUpEnabled()
        && !theApp.lastCommonRouteFinder->hasGivenUp()
        && !theApp.lastCommonRouteFinder->acceptNewClient())
        return false;
    if (slotLadderAllows(curUploadSlots + m_foreignSlots, m_datarate))
        return true;
    if (m_highestNumberOfFullyActivatedSlotsSinceLastCall > curUploadSlots)
        return true;
    return underfillHasRoom();
}

// ===========================================================================
// slotLadderAllows — tail of MFC CUploadQueue::ForceNewClient
// ===========================================================================

bool UploadQueue::slotLadderAllows(int curUploadSlots, uint32 datarate) const
{
    return static_cast<uint32>(std::max(curUploadSlots, 0)) < ladderSlotCount(datarate);
}

uint32 UploadQueue::ladderSlotCount(uint32 datarate) const
{
    const uint32 maxSpeed = uploadCapKB();
    uint32 upPerClient = targetClientDataRate(false);

    // User-set target: no datarate boost and no broadband floors, they would override it
    if (thePrefs.uploadSlotTargetRate() != 0) {
        if (maxSpeed == UNLIMITED)
            return datarate / upPerClient;
        // 64-bit: the cap may come from USS and is not bounded like the pref
        const uint64 nMaxSlots = uint64{maxSpeed} * 1024 / upPerClient;
        return static_cast<uint32>(std::min<uint64>(std::max<uint64>(nMaxSlots, MIN_UP_CLIENTS_ALLOWED),
                                                     UINT32_MAX));
    }

    // eMule 2026 bandwidth: tiered upPerClient scaling matching getSlotLimit(). MFC default: single tier at >49 KB/s with /43 divisor.
    if (maxSpeed > 500) {
        upPerClient += datarate / 20;
        if (upPerClient > UPLOAD_CLIENT_MAXDATARATE)
            upPerClient = UPLOAD_CLIENT_MAXDATARATE;
    } else if (maxSpeed > 200) {
        upPerClient += datarate / 30;
        if (upPerClient > UPLOAD_CLIENT_MAXDATARATE)
            upPerClient = UPLOAD_CLIENT_MAXDATARATE;
    } else if (maxSpeed > 49) {
        upPerClient += datarate / 43;
        if (upPerClient > UPLOAD_CLIENT_MAXDATARATE)
            upPerClient = UPLOAD_CLIENT_MAXDATARATE;
    }

    if (maxSpeed == UNLIMITED)
        return datarate / upPerClient;

    // eMule 2026 bandwidth: higher slot floors for broadband. MFC default: max tier at >25 KB/s.
    const auto bySpeed = static_cast<uint32>(std::min<uint64>(uint64{maxSpeed} * 1024 / upPerClient, UINT32_MAX));
    uint32 nMaxSlots;
    if (maxSpeed > 200)
        nMaxSlots = std::max(bySpeed,
                             static_cast<uint32>(MIN_UP_CLIENTS_ALLOWED + 5));
    else if (maxSpeed > 100)
        nMaxSlots = std::max(bySpeed,
                             static_cast<uint32>(MIN_UP_CLIENTS_ALLOWED + 4));
    else if (maxSpeed > 25)
        nMaxSlots = std::max(bySpeed,
                             static_cast<uint32>(MIN_UP_CLIENTS_ALLOWED + 3));
    else if (maxSpeed > 16)
        nMaxSlots = MIN_UP_CLIENTS_ALLOWED + 2;
    else if (maxSpeed > 9)
        nMaxSlots = MIN_UP_CLIENTS_ALLOWED + 1;
    else
        nMaxSlots = MIN_UP_CLIENTS_ALLOWED;

    return nMaxSlots;
}

// ===========================================================================
// addUpNextClient — MFC CUploadQueue::AddUpNextClient
// ===========================================================================

bool UploadQueue::addUpNextClient(UpDownClient* directadd)
{
    UpDownClient* newClient = directadd;
    if (!newClient) {
        newClient = findBestClientInQueue();
        if (!newClient)
            return false;
    }

    removeFromWaitingQueue(newClient);

    // The client that just left is very likely the one that set the cached maximum, so
    // recompute before any checkForTimeOver() compares a slot holder against it — otherwise
    // the first tick after every promotion judges against a score nobody on the list has.
    // MFC srchybrid/UploadQueue.cpp:193-194.
    updateMaxClientScore(true);

    if (isDownloading(newClient))
        return false;

    // Only the collection bypass in addClientToQueue() hands us a client with this flag set,
    // and it always passes it as directadd. Reaching normal slot selection with the flag on
    // means it survived a slot it should have been cleared by. MFC ASSERT(0)s here
    // (srchybrid/UploadQueue.cpp:202-205); log and clear.
    if (!directadd && newClient->collectionUploadSlot()) {
        logDebug([&]() -> QString { return QStringLiteral("addUpNextClient: %1 reached normal slot selection still "
                                "holding a collection slot — clearing")
                     .arg(newClient->userName()); });
        newClient->setCollectionUploadSlot(false);
    }

    // Send accept upload request if connected
    EMSocket* sock = newClient->getFileUploadSocket();
    if (!sock || !sock->isConnected() || !newClient->checkHandshakeFinished()) {
        newClient->setUploadState(UploadState::Connecting);
        // MFC srchybrid/UploadQueue.cpp:210-211 bails here without inserting. Ignoring the
        // result — which this used to — opened a slot for a client nothing had dialled: it
        // sat in m_uploadingList with no socket until process() reaped it a tick later,
        // counted as a failed upload, and the slot was burnt in the meantime. Now the
        // client simply stays where removeFromWaitingQueue() left it and the slot stays
        // free for somebody reachable.
        if (!newClient->tryToConnect(true)) {
            newClient->setUploadState(UploadState::None);
            return false;
        }
        // The dial created (or replaced) the socket — MFC reads it after TryToConnect()
        sock = newClient->getFileUploadSocket();
    } else {
        auto packet = std::make_unique<Packet>(OP_ACCEPTUPLOADREQ, 0);
        newClient->sendPacket(std::move(packet));
        newClient->setUploadState(UploadState::Uploading);
    }

    // resetSessionUp() also zeroes the two queue-session payload counters, exactly as MFC's
    // ResetSessionUp() does (srchybrid/UpdownClient.h:255-259).
    newClient->resetSessionUp();

    // Dialled, but no socket: asked to call us back. Every such slot waits for the peer
    // (awaitsCallback), also one restored after a restart, which findBestClientInQueue()
    // never saw.
    if (!newClient->socket() && newClient->uploadState() == UploadState::Connecting) {
        const uint64 now = getTickCount();
        newClient->setCallbackSlotSince(now);
        m_callbackAsks[newClient->userAddress()] = CallbackAsk{now, false};
    }

    // Add to throttler
    if (m_throttler && sock)
        m_throttler->addToStandardList(static_cast<int>(m_uploadingList.size()), sock);

    m_uploadingList.push_back(newClient);
    newClient->setSlotNumber(static_cast<uint32>(m_uploadingList.size()));

    // Record the family on EVERY promotion, including the directadd paths (low-ID
    // reconnect, empty-queue fast path). Updating it only in findBestClientInQueue()
    // would let those paths silently desync the alternation.
    m_lastSlotWasIPv6 = newClient->isIPv6Connection();

    m_lastStartUpload = getTickCount();
    // above the ladder while underfilled: an extra slot, underfillAllowsSlot() paces the next
    if (m_underfillSince != 0 && m_uploadingList.size() + static_cast<std::size_t>(m_foreignSlots)
                                     > ladderSlotCount(m_datarate))
        m_lastExtraSlot = m_lastStartUpload;

    // Update statistics on the requested file
    if (m_sharedFiles) {
        KnownFile* reqFile = m_sharedFiles->getFileByID(newClient->reqUpFileId());
        if (reqFile)
            reqFile->statistic.addAccepted();
    }

    emit uploadStarted(newClient);
    return true;
}

// ===========================================================================
// addClientToQueue — MFC CUploadQueue::AddClientToQueue
// ===========================================================================

bool UploadQueue::lowIdAbuseGateRejects(const UpDownClient* client) const
{
    // Prevent Low ID callback abuse (MFC UploadQueue.cpp:525-546)
    // Reject clients we can never reach when our queue is already long.
    //
    // Separate from checkWaitingListAdmission() because of where MFC puts it: this runs
    // *before* the request counters, so a client rejected here does not get its asked-count
    // bumped, while a client rejected by the ban/duplicate gates does.
    return theApp.isConnected()
        && theApp.isFirewalled()
        && client->kadPort() == 0
        && client->downloadState() == DownloadState::None
        && !client->friendPtr()
        && theApp.serverConnect
        && !theApp.serverConnect->isLocalServer(client->serverAddress().toNetworkUint32(),
                                                client->serverPort())
        && static_cast<int>(m_waitingList.size()) > 50;
}

UploadQueue::QueueAdmission UploadQueue::checkWaitingListAdmission(UpDownClient* client,
                                                                   const char* context,
                                                                   bool evictDuplicates)
{
    if (client->isBanned()) {
        logDebug([&]() -> QString { return QStringLiteral("%1: rejected banned client %2")
                     .arg(QLatin1String(context), client->userName()); });
        return QueueAdmission::Rejected;
    }

    // ed3k §14.4: a dual peer already waiting or served on ed3k gets no 2nd place here
    if (servedOverEd3k(client)) {
        logDebug([&]() -> QString { return QStringLiteral("%1: rejected %2 — queued over ed3k already")
                     .arg(QLatin1String(context), client->userName()); });
        return QueueAdmission::Rejected;
    }

    // Check for duplicates and IP limits
    uint16 sameIPCount = 0;
    for (size_t i = 0; i < m_waitingList.size(); ) {
        UpDownClient* cur = m_waitingList[i];
        if (cur == client)
            return QueueAdmission::AlreadyQueued;
        if (client->compare(cur)) {
            // Same ip:port or user hash as a queued client. Track it regardless — MFC
            // keeps a record of every client that reaches this branch.
            if (theApp.clientList)
                theApp.clientList->addTrackClient(client);

            // Who keeps the place — MFC UploadQueue.cpp:577-602. The queued one if it
            // proved its identity; the newcomer if only it did; neither if nobody did,
            // since we cannot tell which is the squatter.
            // Leecher tab, as Xtreme (UploadQueue.cpp:1135-1164, IDS_SAMEUSERHASH)
            const auto logDuplicate = [client, cur](const QString& removed) {
                if (thePrefs.logBannedClients())
                    logLeecher(QStringLiteral("Client '%1' and '%2' have the same hash or IP - removed '%3'; %4")
                                   .arg(client->userName(), cur->userName(), removed, client->leecherLogInfo()));
            };
            if (!evictDuplicates || cur->hasPassedSecureIdent(false)) {
                logDuplicate(client->userName());
                return QueueAdmission::Rejected;
            }
            const bool newcomerIdentified = client->hasPassedSecureIdent(false);
            logDuplicate(newcomerIdentified ? cur->userName() : QStringLiteral("Both"));
            removeFromWaitingQueue(cur);
            if (!cur->socket())
                cur->disconnected(QStringLiteral("AddClientToQueue - same userhash"));
            if (!newcomerIdentified)
                return QueueAdmission::Rejected;
            continue;   // list shifted down; same index is the next client
        }
        if (client->userAddress() == cur->userAddress())
            ++sameIPCount;
        ++i;
    }

    if (sameIPCount >= 3) {
        logDebug([&]() -> QString { return QStringLiteral("%1: rejected %2 — 3+ clients from same IP")
                     .arg(QLatin1String(context), client->userName()); });
        return QueueAdmission::Rejected;
    }

    // Second, independent per-address gate (MFC UploadQueue.cpp:614). Unlike the loop
    // above it counts distinct TCP ports seen from the address over KEEPTRACK_TIME, not
    // clients queued right now, so it also catches a peer that keeps reconnecting from
    // fresh ports. IPv4 only — IPv6 has its own, stricter rule below.
    if (client->userAddress().isIPv4() && theApp.clientList
        && theApp.clientList->clientsFromIP(client->userAddress()) >= 3)
    {
        logDebug([&]() -> QString { return QStringLiteral("%1: rejected %2 — 3+ tracked clients from %3")
                     .arg(QLatin1String(context), client->userName(), ipstr(client->userAddress())); });
        return QueueAdmission::Rejected;
    }

    // IPv6: at most one client per address, counting active uploads as well as the
    // waiting list, and at most three per /64 — the IPv4 limit applied to the prefix a
    // subscriber owns, since a peer can take a fresh address inside it for every try.
    //
    // Gated on the address rather than isIPv6Connection() so the test and the comparison
    // below use the same value: a peer whose socket is v6 but whose userAddress is v4
    // would otherwise be compared against IPv4 addresses.
    if (client->userAddress().isIPv6()) {
        const Address& v6 = client->userAddress();
        const Address prefix = v6.peerKey();
        int samePrefix = 0;
        bool sameAddress = false;
        const auto count = [&](const UpDownClient* other) {
            if (other == client || !other->userAddress().isIPv6())
                return;
            if (other->userAddress() == v6)
                sameAddress = true;
            if (other->userAddress().peerKey() == prefix)
                ++samePrefix;
        };
        std::for_each(m_waitingList.begin(), m_waitingList.end(), count);
        std::for_each(m_uploadingList.begin(), m_uploadingList.end(), count);
        if (sameAddress || samePrefix >= 3) {
            logDebug([&]() -> QString { return QStringLiteral("%1: rejected %2 — IPv6 %3 %4")
                         .arg(QLatin1String(context), client->userName(), ipstr(v6),
                              sameAddress ? QStringLiteral("already queued or uploading")
                                          : QStringLiteral("has 3 clients in its /64")); });
            return QueueAdmission::Rejected;
        }
    }

    return QueueAdmission::Ok;
}

void UploadQueue::countFileRequest(const UpDownClient* client)
{
    if (!m_sharedFiles)
        return;

    if (KnownFile* reqFile = m_sharedFiles->getFileByID(client->reqUpFileId()))
        reqFile->statistic.addRequest();
}

bool UploadQueue::queueLimitRejects(const UpDownClient* client)
{
    // MFC srchybrid/UploadQueue.cpp:638-655. The queue limit in prefs is only a soft limit;
    // the hard limit is up to 25% higher so powershare and other high-ranking clients can
    // still get in after the soft limit has been reached.
    const int softQueueLimit = static_cast<int>(thePrefs.queueSize());
    const int hardQueueLimit = softQueueLimit + std::max(softQueueLimit, 800) / 4;

    const int waiting = static_cast<int>(m_waitingList.size());
    if (waiting < softQueueLimit)
        return false;

    if (waiting >= hardQueueLimit) {
        logDebug([&]() -> QString { return QStringLiteral("addClientToQueue: rejected %1 — hard queue limit %2 reached")
                     .arg(argStr(client->userName()),
                          argStr(hardQueueLimit)); });
        return true;
    }

    // Soft limit reached: a friend holding a friend slot always gets in. MFC's IsFriend()
    // is m_Friend != NULL, which is friendPtr() here.
    if (client->friendPtr() && client->friendSlot())
        return false;
    if (client->inPowerShareLane())
        return false;

    // ...and so does anyone wanting a higher-priority file, or carrying better credits,
    // than the average client already waiting.
    if (client->getCombinedFilePrioAndCredit() >= getAverageCombinedFilePrioAndCredit())
        return false;

    logDebug([&]() -> QString { return QStringLiteral("addClientToQueue: rejected %1 — soft queue limit %2 reached "
                            "and its rank %3 is below the queue average %4")
                 .arg(argStr(client->userName()),
                      argStr(softQueueLimit),
                      argStr(static_cast<double>(client->getCombinedFilePrioAndCredit())),
                      argStr(static_cast<double>(m_averageCombinedFilePrioAndCredit))); });
    return true;
}

bool UploadQueue::addClientToQueue(UpDownClient* client, bool ignoreTimeLimit)
{
    if (!client)
        return false;

    if (lowIdAbuseGateRejects(client))
        return false;

    client->incAskedCount();
    client->noteAnalyzerUploadRequest(getTickCount());   // before the stamp: reask interval
    // Back after an hour of silence: no wait for the absence. A slot holder was not away.
    if (!isDownloading(client))
        client->restartStaleWait();
    client->setLastUpRequest(getTickCount());
    // It asked us itself: fresh hello, fresh routes, so a new callback may be tried (#150).
    // Not while it is calling in for one.
    if (client->uploadState() != UploadState::Connecting)
        m_callbackAsks.erase(client->userAddress());

    if (!ignoreTimeLimit)
        client->addRequestCount(client->reqUpFileId());

    switch (checkWaitingListAdmission(client, "addClientToQueue", true)) {
    case QueueAdmission::Rejected:
        return false;
    case QueueAdmission::AlreadyQueued:
        // Already in queue — handle lowID reconnect
        if (client->addNextConnect() && acceptNewClient(true)) {
            client->setAddNextConnect(false);
            removeFromWaitingQueue(client);
            // MFC srchybrid/UploadQueue.cpp:566-570 counts this one, because the client is
            // being handed the slot it missed. The plain re-ask below is not a new request.
            countFileRequest(client);
            addUpNextClient(client);
        } else {
            client->sendRankingInfo();
        }
        return true;
    case QueueAdmission::Ok:
        break;
    }

    countFileRequest(client);

    // An eMule collection bypasses the queue. It is a few KB of index that the peer needs
    // before it can ask for anything real, so parking it behind a 5000-deep queue helps
    // nobody. MFC srchybrid/UploadQueue.cpp:627-637.
    //
    // Deliberately not gated on acceptNewClient()/forceNewClient(), exactly as in MFC: this
    // can push the slot count one over the configured limit, which the 50 KB size cap and
    // checkForTimeOver()'s enforcement keep bounded.
    KnownFile* reqFile = m_sharedFiles ? m_sharedFiles->getFileByID(client->reqUpFileId())
                                       : nullptr;
    //
    // MFC's guard here is client->IsDownloading() — the US_UPLOADING state. This uses the
    // uploading-*list* test instead, which is a strict superset: it also covers a client in
    // UploadState::Connecting, whose slot is allocated but not yet live. That closes a hole
    // MFC leaves open, because such a client already holds a slot and must not be handed a
    // collection bypass on top of it. The early-accept below makes the opposite choice, for
    // the reason given there.
    if (reqFile
        && Collection::hasCollectionExtension(reqFile->fileName())
        && reqFile->fileSize() < MAXPRIORITYCOLL_SIZE
        && !isDownloading(client)
        && client->socket() && client->socket()->isConnected())
    {
        client->setCollectionUploadSlot(true);
        // MFC calls RemoveFromWaitingQueue() here first; redundant for us, since
        // addUpNextClient() does it itself and this path is only reachable when
        // checkWaitingListAdmission() said Ok — i.e. the client is not on the list.
        addUpNextClient(client);
        return true;
    }

    // Not a collection request, so any slot this client still holds is an ordinary one.
    // MFC guards its setter with ASSERT(!IsDownloading() || bValue == m_bCollectionUploadSlot);
    // not ported, because a collection-slot holder that re-asks for a normal file reaches
    // exactly this line while uploading and would trip it.
    client->setCollectionUploadSlot(false);

    // Cap the list. MFC puts this after the admission gates and the request statistics but
    // before the already-downloading early-accept, so a peer over the limit cannot slip in
    // by asking for a second file while it downloads a first.
    if (queueLimitRejects(client))
        return false;

    // Already holding a live slot and probably just after a second file — acknowledge and
    // let it request parts. MFC srchybrid/UploadQueue.cpp:656.
    //
    // isUploadingToPeer(), MFC's IsDownloading(), and NOT the uploading-list test used by the
    // collection bypass above: a client still in UploadState::Connecting is on that list, so
    // the list test would send it OP_ACCEPTUPLOADREQ and then have addReqBlock() drop every
    // OP_REQUESTPARTS it makes in reply. Falling through to normal queueing instead is both
    // MFC's behaviour and the honest answer to the peer.
    if (client->isUploadingToPeer()) {
        auto packet = std::make_unique<Packet>(OP_ACCEPTUPLOADREQ, 0);
        client->sendPacket(std::move(packet));
        return true;
    }

    // If queue is empty and we can accept, add directly. A failed promotion falls back to
    // the waiting list rather than dropping the client: unreachability is only a reason not
    // to hand out a *slot*, and findBestClientInQueue() re-tests it on every pass — so the
    // peer keeps its place and gets promoted whenever it reconnects or its route appears.
    //
    // setWaitStartTime() stays inside the fast path. Hoisting it would restamp the wait
    // clock of every client that reaches this line, including one re-asking from the queue,
    // which silently resets its queue position on every request.
    bool promoted = false;
    if (m_waitingList.empty() && forceNewClient(true)) {
        client->setWaitStartTime();
        promoted = addUpNextClient(client);
    }
    if (!promoted) {
        m_waitingList.push_back(client);
        client->setUploadState(UploadState::OnUploadQueue);
        client->sendRankingInfo();
        emit clientAddedToQueue(client);
    }

    return true;
}

// ===========================================================================
// addRestoredClient — upload queue store load path
// ===========================================================================

bool UploadQueue::addRestoredClient(UpDownClient* client)
{
    if (!client)
        return false;

    // Same admission rules as a live request — a persisted record is untrusted input and
    // must not smuggle a banned or duplicate peer past the gates. AlreadyQueued cannot
    // happen for a freshly constructed object, so it counts as a rejection here.
    if (lowIdAbuseGateRejects(client))
        return false;
    // A restored entry has not identified itself yet, so it never evicts anybody.
    if (checkWaitingListAdmission(client, "addRestoredClient", false) != QueueAdmission::Ok)
        return false;
    // uploadqueue.met is untrusted input like any other; a restore must not push us past
    // the hard limit. In practice the queue is near-empty when the one-shot load fires.
    if (queueLimitRejects(client))
        return false;

    // Deliberately NOT addClientToQueue()'s tail: that promotes straight to an upload slot
    // when the waiting list is empty and a slot is free, which on a bulk restore would dial
    // one peer per free slot the instant we come online. Restored clients go on the waiting
    // list and wait their turn; the next process() promotes whoever earns a slot.
    //
    // Also skipped: incAskedCount()/addRequestCount() and countFileRequest() (a restore is
    // not a request — it must neither feed the flood counter nor inflate the per-file
    // "Requests" statistic) and sendRankingInfo() (no socket yet — it would no-op).
    m_waitingList.push_back(client);
    client->setUploadState(UploadState::OnUploadQueue);
    emit clientAddedToQueue(client);
    return true;
}

bool UploadQueue::addRestoredSlot(UpDownClient* client, uint32 carryMs, uint64 carryPayload)
{
    if (!client)
        return false;
    // Ban / duplicate gates only: the waiting-list caps are not for a slot it already held
    if (checkWaitingListAdmission(client, "addRestoredSlot", false) != QueueAdmission::Ok)
        return false;

    m_waitingList.push_back(client);
    client->setUploadState(UploadState::OnUploadQueue);
    emit clientAddedToQueue(client);

    if (static_cast<int>(m_uploadingList.size()) >= MAX_UP_CLIENTS_ALLOWED)
        return true;   // waits like the others
    if (addUpNextClient(client)) {
        // after the grant: addUpNextClient()'s resetSessionUp() clears any carry
        client->setSlotCarry(carryMs, carryPayload);
        logDebug([&]() -> QString {
            return QStringLiteral("Upload queue: resuming slot of %1 (%2 s, %3 bytes used before restart)")
                .arg(argStr(client->userName()), argStr(carryMs / 1000), argStr(carryPayload)); });
        return true;
    }
    // no dial: back on the waiting list, where addUpNextClient() took it from
    if (!isOnUploadQueue(client) && !isDownloading(client)) {
        m_waitingList.push_back(client);
        client->setUploadState(UploadState::OnUploadQueue);
        emit clientAddedToQueue(client);
    }
    return true;
}

// ===========================================================================
// Upload queue store — see transfer/UploadQueueStore.h
// ===========================================================================

void UploadQueue::processStore(const QString& path)
{
    m_store.process(this, path);
}

bool UploadQueue::saveStoreNow(const QString& path)
{
    return m_store.saveNow(this, path);
}

// ===========================================================================
// removeFromUploadQueue — MFC CUploadQueue::RemoveFromUploadQueue
// ===========================================================================

void UploadQueue::releaseUploadFile(const QString& path)
{
    if (m_diskIO)
        m_diskIO->releaseFile(path);
}

bool UploadQueue::removeFromUploadQueue(UpDownClient* client, const QString& reason)
{
    auto it = std::find(m_uploadingList.begin(), m_uploadingList.end(), client);
    if (it == m_uploadingList.end())
        return false;

    // MFC logs this under GetLogUlDlEvents (srchybrid/UploadQueue.cpp:706-715); here in the
    // verbose log, with what tells a stalled peer from one that stopped asking (emule-qt#58).
    if (thePrefs.verbose()) {
        logDebug([&]() -> QString { return QStringLiteral("Removing client from upload list: %1 Client: %2 %3")
                     .arg(reason.isEmpty() ? QStringLiteral("-") : reason,
                          client->dbgGetClientInfo(), client->upSlotDebugInfo()); });
    }

    m_uploadingList.erase(it);
    if (m_preemptClient == client)
        m_preemptClient = nullptr;
    client->setSlotPreempted(false);

    if (m_diskIO)
        m_diskIO->releaseClient(client);

    if (m_throttler && client->getFileUploadSocket())
        m_throttler->removeFromStandardList(client->getFileUploadSocket());

    if (client->sessionUp() > 0) {
        ++m_successfulUpCount;
        m_totalUploadTime += client->getUpStartTimeDelay() / 1000; // convert ms to seconds
    } else {
        ++m_failedUpCount;
    }
    client->noteAnalyzerUploadSession(client->sessionUp() > 0);

    // The file loses this peer's reported availability — MFC UploadQueue.cpp:734-736.
    if (KnownFile* uploadedFile = client->uploadFile())
        uploadedFile->updatePartsInfo();

    // Keep track of this client — it has now consumed an upload slot, which is what the
    // per-address queue gate in addClientToQueue counts.
    if (theApp.clientList)
        theApp.clientList->addTrackClient(client);

    client->setAddNextConnect(false);
    client->setUploadState(UploadState::None);
    client->setCollectionUploadSlot(false);

    // Block lists live as long as the slot — MFC deletes them with its UploadingToClient_Struct
    // (srchybrid/UploadQueue.cpp:723). Left over, they would dedup the next slot's requests.
    client->flushSendBlocks();

    m_highestNumberOfFullyActivatedSlotsSinceLastCall = 0;

    // Renumber remaining slots
    for (size_t i = 0; i < m_uploadingList.size(); ++i)
        m_uploadingList[i]->setSlotNumber(static_cast<uint32>(i + 1));

    emit uploadEnded(client);
    return true;
}

// ===========================================================================
// removeFromWaitingQueue — MFC CUploadQueue::RemoveFromWaitingQueue
// ===========================================================================

bool UploadQueue::removeFromWaitingQueue(UpDownClient* client)
{
    auto it = std::find(m_waitingList.begin(), m_waitingList.end(), client);
    if (it == m_waitingList.end())
        return false;

    m_waitingList.erase(it);
    client->setAddNextConnect(false);
    client->setUploadState(UploadState::None);
    emit clientRemovedFromQueue(client);
    return true;
}

void UploadQueue::attachUploadSocket(UpDownClient* client)
{
    if (!m_throttler || !client)
        return;
    const auto it = std::ranges::find(m_uploadingList, client);
    if (it == m_uploadingList.end())
        return;
    // addToStandardList drops a stale entry of the same socket first
    if (EMSocket* sock = client->getFileUploadSocket())
        m_throttler->addToStandardList(static_cast<int>(it - m_uploadingList.begin()), sock);
}

// ===========================================================================
// checkForTimeOver — MFC CUploadQueue::CheckForTimeOver
// ===========================================================================

bool UploadQueue::checkForTimeOver(const UpDownClient* client)
{
    if (m_waitingList.empty() || client->friendSlot())
        return false;

    // A collection slot is granted for one specific small collection and is worth keeping
    // only while the client is still on it. MFC srchybrid/UploadQueue.cpp:798-808.
    if (client->collectionUploadSlot()) {
        const KnownFile* reqFile = m_sharedFiles
                                 ? m_sharedFiles->getFileByID(client->reqUpFileId())
                                 : nullptr;
        if (!reqFile)
            return true;

        if (Collection::hasCollectionExtension(reqFile->fileName())
            && reqFile->fileSize() < MAXPRIORITYCOLL_SIZE)
        {
            return false;
        }

        if (thePrefs.logUlDlEvents()) {
            logDebug([&]() -> QString { return QStringLiteral("%1: upload session ended — client with a collection slot "
                                    "requested blocks from another file")
                         .arg(client->userName()); });
        }
        return true;
    }

    // MFC srchybrid/UploadQueue.cpp:809-836. The two limits are alternatives, not additions:
    // with transferFullChunks() on a session is bounded by how much it has *sent*, and with
    // it off by how long it has *held* the slot plus how well it still scores. Only the
    // first half was ported before, and ungated, so the time and score limits never applied.
    if (thePrefs.transferFullChunks()) {
        // Let the client have a fixed amount per session — but keep going if nobody else
        // needs the slot.
        if (client->slotSessionPayloadUp() > SESSIONMAXTRANS && !forceNewClient()
            && !(client->slotSessionPayloadUp() <= kSessionStretch * uint64{SESSIONMAXTRANS}
                 && keepsProductiveSlot(client))) {
            if (thePrefs.logUlDlEvents()) {
                logDebug([&]() -> QString { return QStringLiteral("%1: upload session ended — max transferred amount")
                             .arg(client->userName()); });
            }
            return true;
        }
        return false;
    }

    // Try to keep clients from downloading forever — again, only if the slot is wanted.
    if (client->slotSessionAgeMs() > SESSIONMAXTIME && !forceNewClient()
        && !(client->slotSessionAgeMs() <= kSessionStretch * uint64{SESSIONMAXTIME}
             && keepsProductiveSlot(client))) {
        if (thePrefs.logUlDlEvents()) {
            logDebug([&]() -> QString { return QStringLiteral("%1: upload session ended — max time %2 min")
                         .arg(argStr(client->userName()),
                              argStr(SESSIONMAXTIME / MIN2MS(1))); });
        }
        return true;
    }

    // Somebody waiting outscores the client holding this slot. score(true, true) is MFC's
    // GetScore(sysvalue, isdownloading): the system value zeroes a peer we cannot reach, and
    // the downloading flag freezes this client's base at the moment its slot went live, so a
    // long-running upload cannot outgrow the queue behind it.
    //
    // Within its lane: raw scores across lanes would have PowerShare waiters kick every
    // normal upload, and normal waiters kick PowerShare ones that get the slot right back.
    if (client->score(true, true) < (client->inPowerShareLane() ? m_maxPowerShareScore : m_maxScore)) {
        const uint64 curTick = getTickCount();
        if (curTick >= m_removedClientByScore) {
            if (thePrefs.logUlDlEvents()) {
                logDebug([&]() -> QString { return QStringLiteral("%1: upload session ended — score")
                             .arg(client->userName()); });
            }
            // Slots open at least 1 s apart and the max score is only recomputed every 5 s,
            // so 6 s guarantees the next kick judges against a fresh figure instead of
            // dropping the whole uploading list against one stale one.
            // MFC srchybrid/UploadQueue.cpp:829-834.
            m_removedClientByScore = curTick + SEC2MS(6);
            return true;
        }
    }

    return false;
}

// ===========================================================================
// updateMaxClientScore — MFC CUploadQueue::UpdateMaxClientScore (UploadQueue.cpp:781)
// ===========================================================================

void UploadQueue::updateMaxClientScore(bool force)
{
    // Only the score kick consumes this, and that branch is unreachable while full-chunk
    // transfers are on — so don't sweep the waiting list every 5 s for nothing. MFC gates
    // both of its call sites the same way (srchybrid/UploadQueue.cpp:193, Emule.cpp:992).
    if (thePrefs.transferFullChunks())
        return;

    const uint64 curTick = getTickCount();
    if (!force && m_lastCalculatedMaxScore != 0 && curTick < m_lastCalculatedMaxScore + SEC2MS(5))
        return;
    m_lastCalculatedMaxScore = curTick;

    m_maxScore = 0;
    m_maxPowerShareScore = 0;
    for (const auto* cur : m_waitingList) {
        uint64& best = cur->inPowerShareLane() ? m_maxPowerShareScore : m_maxScore;
        best = std::max(best, cur->score(true, false));
    }
}

// ===========================================================================
// updateActiveClientsInfo — MFC CUploadQueue::UpdateActiveClientsInfo
// ===========================================================================

/// USS on → the finder's live limit; USS off → thePrefs.uploadLineKB(): the limit, else
/// the line capacity, else the UNLIMITED sentinel every MFC-derived comparison expects.
///
/// Unlike MFC (srchybrid/UploadQueue.cpp:405) the finder pointer is null-checked — it is
/// only constructed by CoreSession, so anything driving the queue without one falls back
/// to prefs rather than crashing.
uint32 UploadQueue::lineCapKB()
{
    if (thePrefs.isDynUpEnabled() && theApp.lastCommonRouteFinder
        && !theApp.lastCommonRouteFinder->hasGivenUp())
        return theApp.lastCommonRouteFinder->getUpload() / 1024;
    return thePrefs.uploadLineKB();
}

uint32 UploadQueue::datarateOver(uint32 windowMs) const
{
    // Samples are bytes sent per process() call, with their ticks. Like
    // updateDatarates(), the oldest sample in the window only marks its start.
    if (m_averageDRList.size() < 2 || m_averageTickList.size() != m_averageDRList.size())
        return 0;
    const uint64 last = m_averageTickList.back();
    size_t first = m_averageTickList.size() - 1;
    uint64 bytes = 0;
    while (first > 0 && last - m_averageTickList[first] < windowMs) {
        bytes += m_averageDRList[first];
        --first;
    }
    const uint64 ms = last - m_averageTickList[first];
    return ms > 0 ? static_cast<uint32>(bytes * 1000 / ms) : 0;
}

uint32 UploadQueue::recentAverageDatarate() const
{
    if (m_recentAvgSamples.empty())
        return 0;
    const auto& [tick, bytes] = m_recentAvgSamples.front();
    const uint64 ms = getTickCount() - tick;
    if (ms < SEC2MS(30))
        return 0;
    return static_cast<uint32>((m_sentBytesTotal - bytes) * 1000 / ms);
}

void UploadQueue::updateDatarates()
{
    const uint64 curTick = getTickCount();

    if (curTick < m_lastCalculatedDataRateTick + 500)
        return;
    m_lastCalculatedDataRateTick = curTick;

    if (m_averageDRList.size() >= 2 && m_averageTickList.back() > m_averageTickList.front()) {
        const auto duration = static_cast<uint32>(m_averageTickList.back() - m_averageTickList.front());
        if (duration > 0) {
            m_datarate = static_cast<uint32>(
                (m_averageDRSum - m_averageDRList.front()) * 1000 / duration);
            if (m_averageFriendDRList.size() >= 2) {
                m_friendDatarate = static_cast<uint32>(
                    (m_averageFriendDRList.back() - m_averageFriendDRList.front()) * 1000 / duration);
            }
        }
    }
}

// ===========================================================================
// process — MFC CUploadQueue::Process (called ~100ms)
// ===========================================================================

// ---------------------------------------------------------------------------
// Dead-slot recycling
// ---------------------------------------------------------------------------

bool UploadQueue::isSlotCoolingDown(const UpDownClient* client, uint64 curTick) const
{
    if (m_slotCooldowns.empty() || !client)
        return false;
    const auto it = m_slotCooldowns.find(client->userAddress());
    return it != m_slotCooldowns.end() && curTick < it->second.until;
}

bool UploadQueue::callbackSlotAllowed(uint64 curTick)
{
    // sums, not differences: a stamp taken after curTick must not wrap to "long ago"
    std::erase_if(m_callbackAsks, [curTick](const auto& entry) {
        return curTick >= entry.second.askedAt
                              + (entry.second.failed ? kCallbackFailedRetryMs : kCallbackRetryMs);
    });
    if (m_lastCallbackSlot != 0 && curTick < m_lastCallbackSlot + kCallbackSlotMs)
        return false;
    // under the limit for a while (always, unlimited): recycleDeadSlots() keeps the stamp
    return m_underfillSince != 0 && curTick >= m_underfillSince + kUnderfillMs;
}

bool UploadQueue::awaitsCallback(const UpDownClient* client, uint64 curTick) const
{
    // process() reads curTick before addUpNextClient() stamps it: a later stamp is fresh
    return client->callbackSlotSince() != 0 && curTick < client->callbackSlotSince() + kCallbackWaitMs;
}

bool UploadQueue::requeueFailedCallback(UpDownClient* client, const QString& reason)
{
    const uint64 askedAt = client->callbackSlotSince();
    if (askedAt == 0 || !isDownloading(client))
        return false;
    m_callbackAsks[client->userAddress()] = CallbackAsk{askedAt, true};

    removeFromUploadQueue(client, reason);
    // Not MFC: MFC drops a peer whose connect failed. This one we dialled out of turn, it
    // is still waiting on its side and would lose its place for nothing. The wait time
    // lives in its credits, so the rank is kept.
    putBackInLine(client);
    return true;
}

int UploadQueue::reachableWaitingCount() const
{
    return static_cast<int>(std::ranges::count_if(m_waitingList, [this](const UpDownClient* c) {
        return c->isReachableForSlot()
            || (!m_callbackAsks.contains(c->userAddress()) && c->canCallBackForSlot());
    }));
}

bool UploadQueue::wellBelowLimit() const
{
    const uint32 capKB = uploadCapKB();
    return capKB != UNLIMITED
        && uint64{m_datarate} * 100 < uint64{capKB} * 1024 * kWellBelowLimitPercent;
}

// Rotating a slot that is taking data while the line has room costs throughput:
// the next peer starts from nothing, and nobody was short of bandwidth.
bool UploadQueue::keepsProductiveSlot(const UpDownClient* client) const
{
    if (m_underfillSince == 0 || uploadCapKB() == UNLIMITED)
        return false;
    if (getTickCount() - m_underfillSince < kUnderfillMs)
        return false;
    return client->upSlotActivity(client->getUpStartTimeDelay()) == UpDownClient::UpSlotActivity::Busy;
}

// ===========================================================================
// purgeStaleWaiters — MFC CUploadQueue::FindBestClientInQueue's purge, also on a timer
// ===========================================================================

void UploadQueue::purgeStaleWaiters(uint64 curTick)
{
    m_lastWaiterPurge = curTick;
    for (auto it = m_waitingList.begin(); it != m_waitingList.end(); ) {
        UpDownClient* cur = *it;
        // not heard from in MAX_PURGEQUEUETIME (1 h), or the file is no longer shared
        const bool stale = curTick >= cur->lastUpRequest() + MAX_PURGEQUEUETIME;
        const bool noFile = m_sharedFiles && !m_sharedFiles->getFileByID(cur->reqUpFileId());
        // §14.4: queued on ed3k meanwhile, served there only
        if (!stale && !noFile && !servedOverEd3k(cur)) {
            ++it;
            continue;
        }
        cur->clearWaitStartTime();
        cur->setSlotPreempted(false);
        it = m_waitingList.erase(it);
        cur->setUploadState(UploadState::None);
        cur->setAddNextConnect(false);
        emit clientRemovedFromQueue(cur);
    }
}

void UploadQueue::recycleDeadSlots(uint64 curTick)
{
    // A full line loses nothing to a dead slot: the others take up its share.
    const uint32 capKB = uploadCapKB();
    const bool underfilled = capKB == UNLIMITED
        || static_cast<uint64>(m_datarate) * 102 / 100 < static_cast<uint64>(capKB) * 1024;
    if (!underfilled) {
        m_underfillSince = 0;
        m_deadSlotSince.clear();
        return;
    }
    if (m_underfillSince == 0)
        m_underfillSince = curTick;

    std::erase_if(m_deadSlotSince, [this](const auto& entry) {
        return std::ranges::find(m_uploadingList, entry.first) == m_uploadingList.end();
    });

    UpDownClient* dead = nullptr;
    for (UpDownClient* cur : m_uploadingList) {
        if (!cur->socket() || cur->friendSlot() || cur->uploadState() != UploadState::Uploading
            || cur->upSlotActivity(cur->getUpStartTimeDelay()) == UpDownClient::UpSlotActivity::Busy) {
            m_deadSlotSince.erase(cur);
            continue;
        }
        const uint64 since = m_deadSlotSince.try_emplace(cur, curTick).first->second;
        if (!dead && curTick - since >= kDeadSlotMs)
            dead = cur;
    }
    if (!dead || curTick < m_underfillSince + kUnderfillMs)
        return;
    // A fast line opens a slot for the waiter instead: evicting there only swapped a peer
    // pausing between requests for a cooldown of up to 16 min (report 64: 7 slots on 500 Mbit).
    if (slotRoomLeft())
        return;

    // Only for someone: with nobody to take it, the slot is no use to anyone freed.
    // A LowID we can call back counts too: findBestClientInQueue() asks it when nobody
    // reachable waits. Without it a LowID-only queue held dead slots for the 160 s timeout.
    const bool replacement = std::ranges::any_of(m_waitingList, [&](const UpDownClient* c) {
        if (isSlotCoolingDown(c, curTick))
            return false;
        return c->isReachableForSlot()
            || (c->canCallBackForSlot() && !m_callbackAsks.contains(c->userAddress()));
    });
    if (!replacement)
        return;

    std::erase_if(m_slotCooldowns, [curTick](const auto& entry) {
        return curTick - entry.second.lastStrike > kSlotStrikeMemoryMs;
    });
    SlotCooldown& cooldown = m_slotCooldowns[dead->userAddress()];
    // a session that sent a part or more was worth its slot: no doubling for its pause
    if (dead->queueSessionPayloadUp() >= PARTSIZE)
        cooldown.strikes = 0;
    const uint64 wait = std::min<uint64>(uint64{kSlotCooldownMs} << std::min<uint32>(cooldown.strikes, 10),
                                         kSlotCooldownMaxMs);
    ++cooldown.strikes;
    cooldown.lastStrike = curTick;
    cooldown.until = curTick + wait;

    logDebug([&]() -> QString { return QStringLiteral("Upload slot of %1 is taking nothing — given to the next in line "
                            "(not chosen again for %2 s)")
                 .arg(argStr(dead->userName()), argStr(wait / 1000)); });
    m_deadSlotSince.erase(dead);
    if (removeFromUploadQueue(dead, QStringLiteral("Dead slot, given to the next in line")))
        dead->sendOutOfPartReqsAndAddToWaitingQueue();
}

void UploadQueue::preemptForPowerShare(uint64 curTick)
{
    const auto mayLose = [](const UpDownClient* c) {
        return c->uploadState() == UploadState::Uploading && c->socket() && !c->inPowerShareLane()
            && !c->friendSlot() && !c->collectionUploadSlot() && !c->slotPreempted();
    };
    const auto findWaiter = [&]() -> UpDownClient* {
        const auto total = static_cast<std::ptrdiff_t>(m_uploadingList.size());
        if (total < 2 || powerShareSlotsHeld() >= powerShareSlotsAllowed(total))
            return nullptr;
        UpDownClient* best = nullptr;
        uint64 bestScore = 0;
        for (UpDownClient* c : m_waitingList) {
            if (!c->inPowerShareLane() || !mayTakeSlot(c, curTick) || !c->isReachableForSlot())
                continue;
            if (const uint64 s = c->queueScore(); s > bestScore) {
                bestScore = s;
                best = c;
            }
        }
        return best;
    };

    UpDownClient* const waiter = findWaiter();
    if (!waiter || slotRoomLeft()) {
        m_preemptClient = nullptr;
        return;
    }

    if (!m_preemptClient || !mayLose(m_preemptClient)) {
        const auto newest = std::find_if(m_uploadingList.rbegin(), m_uploadingList.rend(), mayLose);
        m_preemptClient = newest != m_uploadingList.rend() ? *newest : nullptr;
        m_preemptSince = curTick;
        return;
    }
    if (curTick - m_preemptSince < kPreemptGraceMs)
        return;

    // The waiter first: if it can't be dialled nobody loses a slot for it.
    if (!addUpNextClient(waiter))
        return;
    UpDownClient* const loser = m_preemptClient;   // null: the dial ended its slot
    if (!loser || !removeFromUploadQueue(loser, QStringLiteral("Slot given to a PowerShare client")))
        return;
    loser->sendOutOfPartReqs();
    loser->setSlotPreempted(true);
    loser->setLastUpRequest(curTick);   // or a long slot counts as an hour of silence
    putBackInLine(loser);
    loser->sendRankingInfo();
}

void UploadQueue::process()
{
    const uint64 curTick = getTickCount();

    // Update active clients info from throttler
    if (m_throttler) {
        int tempHighest = m_throttler->getHighestNumberOfFullyActivatedSlotsSinceLastCallAndReset();
        m_highestNumberOfFullyActivatedSlotsSinceLastCall =
            std::min(tempHighest, static_cast<int>(m_uploadingList.size()) + 1);

        // Maintain active clients history (20-second window)
        while (!m_activeClientsTickList.empty() && curTick >= m_activeClientsTickList.front() + SEC2MS(20)) {
            m_activeClientsTickList.pop_front();
            if (!m_activeClientsList.empty()) {
                int removed = m_activeClientsList.front();
                m_activeClientsList.pop_front();
                if (removed > m_maxActiveClients)
                    m_maxActiveClients = removed;
            }
        }

        m_activeClientsList.push_back(m_highestNumberOfFullyActivatedSlotsSinceLastCall);
        m_activeClientsTickList.push_back(curTick);

        if (m_activeClientsList.size() > 1) {
            int tempMax = m_highestNumberOfFullyActivatedSlotsSinceLastCall;
            int tempMaxShort = m_highestNumberOfFullyActivatedSlotsSinceLastCall;
            for (size_t i = 0; i < m_activeClientsList.size(); ++i) {
                if (m_activeClientsList[i] > tempMax)
                    tempMax = m_activeClientsList[i];
                if (m_activeClientsList[i] > tempMaxShort &&
                    curTick < m_activeClientsTickList[i] + SEC2MS(10))
                    tempMaxShort = m_activeClientsList[i];
            }
            m_maxActiveClients = tempMax;
            m_maxActiveClientsShortTime = tempMaxShort;
        } else {
            m_maxActiveClients = m_highestNumberOfFullyActivatedSlotsSinceLastCall;
            m_maxActiveClientsShortTime = m_highestNumberOfFullyActivatedSlotsSinceLastCall;
        }
    }

    // MFC refreshes this from its 5 s application timer (srchybrid/Emule.cpp:992); this call
    // is self-throttled to the same cadence, so driving it from the ~100 ms tick is
    // equivalent without adding a timer of our own.
    updateMaxClientScore();

    // Not MFC: MFC purges only when it hands out a slot, so while the line is full gone
    // peers (a restored queue's offline ones above all) kept their place and filled the queue.
    if (curTick - m_lastWaiterPurge >= kWaiterPurgeMs) {
        dropSlotsServedOverEd3k();
        purgeStaleWaiters(curTick);
    }

    // Before the promotion below, so a freed slot is filled in the same pass.
    recycleDeadSlots(curTick);

    // Check if we should accept a new client
    // Nobody could take the slot: not again within a second unless the list changed
    if ((curTick >= m_noCandidateUntil || m_waitingList.size() != m_noCandidateWaiting) && forceNewClient()) {
        const std::size_t waiting = m_waitingList.size();
        const bool none = !addUpNextClient() && m_waitingList.size() == waiting;
        m_noCandidateUntil = none ? curTick + SEC2MS(1) : 0;
        m_noCandidateWaiting = waiting;
    }

    // After the promotion: a slot free anyway needs nobody to leave
    if (curTick - m_lastPreemptCheck >= kPreemptCheckMs) {
        m_lastPreemptCheck = curTick;
        preemptForPowerShare(curTick);
    }

    // Process each uploading client.
    //
    // Iterated over a snapshot because both removal paths below go through
    // removeFromUploadQueue(), which erases from m_uploadingList and so would invalidate an
    // iterator into the vector. MFC gets this for free — its CList walk has already advanced
    // past the node RemoveFromUploadQueue() unlinks (srchybrid/UploadQueue.cpp:308-361).
    const std::vector<UpDownClient*> uploadingSnapshot = m_uploadingList;
    for (UpDownClient* cur : uploadingSnapshot) {
        // Skip anything an earlier iteration's removal already took out.
        if (std::find(m_uploadingList.begin(), m_uploadingList.end(), cur) == m_uploadingList.end())
            continue;

        if (!cur->socket()) {
            // A callback slot has no socket until the peer calls in (#150); ClientList's
            // connect timeout frees it, this reaps it if that never comes
            if (awaitsCallback(cur, curTick)
                || requeueFailedCallback(cur, QStringLiteral("LowID did not call back")))
                continue;
            // Uploading to a client without a socket — MFC srchybrid/UploadQueue.cpp:315-318.
            removeFromUploadQueue(cur, QStringLiteral("Uploading to client without socket"));
            continue;
        }

        cur->updateUploadingStatisticsData();
        cur->noteSendBacklog(getTickCount());

        if (checkForTimeOver(cur)) {
            // "Completed transfer" — MFC srchybrid/UploadQueue.cpp:325-328.
            //
            // Both paths route through removeFromUploadQueue() rather than hand-rolling a
            // partial copy of it, which is what they used to do. The copies dropped
            // addTrackClient(), the m_totalUploadTime that averageUpTime() divides, the
            // collection-slot and add-next-connect flags and the slot renumbering, and the
            // no-socket one booked a failure even for a slot that had transferred fine.
            if (removeFromUploadQueue(cur, QStringLiteral("Completed transfer")))
                cur->sendOutOfPartReqsAndAddToWaitingQueue();
            continue;
        }

        // Send buffer grows with the slot's rate (1 MiB floor, 8 MiB cap)
        if (EMSocket* sock = cur->getFileUploadSocket())
            sock->useBigSendBuffer(cur->upDatarate());

        // Follow the file the peer is actually pulling. Reads are quick, so this mostly
        // fires from onBlockPacketsReady(); here it catches a block still waiting on disk.
        if (!cur->blockRequests().empty())
            followRequestedFile(cur, cur->blockRequests().front()->fileID.data());

        // The buffer drained since the last pass: read the next requested blocks.
        cur->startBlockReads();
    }

    // Save bandwidth data for rate calculation
    if (m_throttler) {
        uint64 sentBytes = m_throttler->getSentBytesSinceLastCallAndReset();
        m_averageDRList.push_back(sentBytes);
        m_averageDRSum += sentBytes;
        m_sentBytesTotal += sentBytes;
        if (m_recentAvgSamples.empty() || curTick >= m_recentAvgSamples.back().first + SEC2MS(5))
            m_recentAvgSamples.emplace_back(curTick, m_sentBytesTotal);
        while (m_recentAvgSamples.size() > 2
               && curTick >= m_recentAvgSamples[1].first + kRecentAvgWindowMs)
            m_recentAvgSamples.pop_front();

        // Discard overhead stat
        m_throttler->getSentBytesOverheadSinceLastCallAndReset();

        // The cumulative bytes sent to friends holding the friend slot, which
        // updateUploadingStatisticsData() feeds — MFC's theStats.sessionSentBytesToFriend
        // (srchybrid/UploadQueue.cpp:371).
        //
        // It has to be a monotonic running total, because updateDatarates() derives the rate
        // as back() - front() over this window. Summing sessionUp() across the current
        // uploading list instead — which is what this did — is not monotonic: the sum drops
        // the moment a friend-slot client leaves the list, the subtraction underflows uint64
        // and the reported friend datarate becomes a garbage multi-GB/s figure.
        const uint64 friendBytes = theApp.statistics
                                 ? theApp.statistics->sessionSentBytesToFriend() : 0;
        m_averageFriendDRList.push_back(friendBytes);
        m_averageTickList.push_back(curTick);

        // Keep no more than 30 seconds of data
        while (m_averageTickList.size() > 3 && !m_averageFriendDRList.empty() &&
               curTick >= m_averageTickList.front() + SEC2MS(30)) {
            m_averageDRSum -= m_averageDRList.front();
            m_averageDRList.pop_front();
            m_averageFriendDRList.pop_front();
            m_averageTickList.pop_front();
        }
    }

    updateDatarates();
}

// ===========================================================================
// onReaskFilePing — handle OP_REASKFILEPING from ClientUDPSocket
//
// MFC: CClientUDPSocket::ProcessPacket — OP_REASKFILEPING case
// Packet payload: <filehash 16>
// ===========================================================================

void UploadQueue::onReaskFilePing(const Endpoint& senderEP,
                                   const uint8* data, uint32 size)
{
    if (!data || size < 16)
        return;

    SafeMemFile in(data, size);
    uint8 fileHash[16];
    in.readHash16(fileHash);

    answerReask(senderEP, in, fileHash);
}

// ===========================================================================
// answerReask — MFC ClientUDPSocket.cpp:226-308 / ListenSocket.cpp:1453-1510
// ===========================================================================

void UploadQueue::answerReask(const Endpoint& replyTo, SafeMemFile& in,
                              const uint8* fileHash)
{
    if (!fileHash || !theApp.clientUDP)
        return;

    // Look up the requested file by hash
    KnownFile* reqFile = nullptr;
    if (theApp.sharedFileList)
        reqFile = theApp.sharedFileList->getFileByID(fileHash);

    if (!reqFile) {
        // Not in shared files — check incomplete downloads with >= 1 complete part
        if (theApp.downloadQueue) {
            auto* partFile = theApp.downloadQueue->fileByID(fileHash);
            if (partFile && static_cast<uint64>(partFile->completedSize()) >= PARTSIZE)
                reqFile = partFile;
        }
    }

    // Only the waiting queue, as MFC does: this answer is a queue rank, and a client we
    // know from somewhere else has none. Searching the whole client list also meant a
    // ping could re-queue a peer that had never asked over TCP.
    bool multipleIPs = false;
    UpDownClient* sender =
        waitingClientByIP_UDP(replyTo.address(), replyTo.port(), &multipleIPs);

    if (!reqFile) {
        auto pkt = std::make_unique<Packet>(OP_FILENOTFOUND, 0, OP_EMULEPROT);
        if (sender)
            theApp.clientUDP->sendPacket(std::move(pkt), replyTo,
                                          sender->shouldReceiveCryptUDPPackets(),
                                          sender->userHash(), false, 0);
        else
            theApp.clientUDP->sendPacket(std::move(pkt), replyTo,
                                          false, nullptr, false, 0);
        return;
    }

    if (!sender) {
        // We probably do have this peer queued but cannot identify it, so say nothing and
        // let it reconnect over TCP. Only a genuinely full queue is worth an answer, and
        // it goes out in the clear because we have no hash to key the obfuscation with.
        if (!multipleIPs && waitingUserCount() + 50 > static_cast<int>(thePrefs.queueSize())) {
            auto pkt = std::make_unique<Packet>(OP_QUEUEFULL, 0, OP_EMULEPROT);
            theApp.clientUDP->sendPacket(std::move(pkt), replyTo, false, nullptr, false, 0);
        }
        return;
    }

    // Still about the file it holds a queue place for? MFC ClientUDPSocket.cpp:255.
    if (!md4equ(fileHash, sender->reqUpFileId())) {
        logDebug([&]() -> QString { return QStringLiteral("answerReask: %1 asked about a file it is not queued for")
                     .arg(sender->userName()); });
        return;
    }

    sender->incAskedCount();
    sender->noteAnalyzerUploadRequest(getTickCount());   // before the stamp: reask interval
    sender->setLastUpRequest(getTickCount());

    // Refresh what it holds. UDP version 4 sends the whole extended info; version 3 only
    // the complete-source count (MFC ClientUDPSocket.cpp:258-274).
    if (sender->udpVer() > 3) {
        sender->processExtendedInfo(in, reqFile);
    } else if (sender->udpVer() > 2) {
        const uint16 previous = sender->upCompleteSourcesCount();
        const uint16 reported = in.readUInt16();
        sender->setUpCompleteSourcesCount(reported);
        if (previous != reported)
            reqFile->updatePartsInfo();
    }

    SafeMemFile dataOut;
    if (sender->udpVer() > 3) {
        if (reqFile->isPartFile())
            static_cast<PartFile*>(reqFile)->writePartStatus(dataOut);
        else
            dataOut.writeUInt16(0);
    }
    dataOut.writeUInt16(static_cast<uint16>(waitingPosition(sender)));

    auto response = std::make_unique<Packet>(dataOut, OP_EMULEPROT, OP_REASKACK);
    theApp.clientUDP->sendPacket(std::move(response), replyTo,
                                  sender->shouldReceiveCryptUDPPackets(),
                                  sender->userHash(), false, 0);
}

// ===========================================================================
// followRequestedFile — MFC CUploadQueue::Process (srchybrid/UploadQueue.cpp:339-358)
// ===========================================================================

bool UploadQueue::followRequestedFile(UpDownClient* client, const uint8* fileId)
{
    if (md4equ(fileId, client->reqUpFileId()))
        return true;

    if (KnownFile* file = m_sharedFiles ? m_sharedFiles->getFileByID(fileId) : nullptr) {
        client->setUploadFileID(file);
        return true;
    }

    if (thePrefs.logUlDlEvents()) {
        logDebug([&]() -> QString { return QStringLiteral("%1: requested file of a block request is not shared — "
                                "removing from upload list").arg(client->userName()); });
    }
    removeFromUploadQueue(client, QStringLiteral("Requested file of a block request not shared"));
    return false;
}

const uint8* UploadQueue::servedFileId(const UpDownClient* client)
{
    return client->blockRequests().empty() ? client->reqUpFileId()
                                           : client->blockRequests().front()->fileID.data();
}

bool UploadQueue::slotRateRefuses(int curUploadSlots, uint32 datarate) const
{
    return static_cast<uint32>(std::max(curUploadSlots, 0)) >= datarate / targetClientDataRate(true);
}

// Not MFC: its target is 3-25 KB/s, which slow peers reach. With a user target (12+) a few
// slow ones held the count at the floor for good, e.g. 4 of 13 slots at 113 of 3500 KB/s.
// Limit / target stays the maximum.
bool UploadQueue::targetRateSlotsOpen(uint64 curTick) const
{
    if (thePrefs.uploadSlotTargetRate() == 0 || thePrefs.isDynUpEnabled() || uploadCapKB() == UNLIMITED)
        return false;
    return m_underfillSince != 0 && curTick >= m_underfillSince + kUnderfillSlotMs;
}

bool UploadQueue::underfillHasRoom() const
{
    // USS sizes the line itself; unlimited has no "below the limit"
    if (!thePrefs.uploadUnderfillSlots() || thePrefs.isDynUpEnabled())
        return false;
    const uint32 capKB = uploadCapKB();
    if (capKB == UNLIMITED)
        return false;
    if (static_cast<uint64>(m_datarate) * 100 >= static_cast<uint64>(capKB) * 1024 * kUnderfillSlotPercent)
        return false;

    const auto slotCount = static_cast<uint32>(m_uploadingList.size()) + static_cast<uint32>(m_foreignSlots);
    const uint32 cap = std::min(2 * ladderSlotCount(m_datarate), static_cast<uint32>(MAX_UP_CLIENTS_ALLOWED));
    if (slotCount >= cap)
        return false;

    // Nearly all send buffers full: the line itself is the bottleneck, more slots would
    // not help. A slow peer fills its own buffer too, so some busy sockets are normal.
    size_t busy = 0;
    for (const UpDownClient* cur : m_uploadingList) {
        if (const EMSocket* sock = cur->getFileUploadSocket(); sock && sock->isBusyQuickCheck())
            ++busy;
    }
    return m_uploadingList.empty() || busy * 10 < m_uploadingList.size() * 9;
}

// ===========================================================================
// servedOverEd3k / dropSlotsServedOverEd3k (private)
// ===========================================================================

bool UploadQueue::servedOverEd3k(const UpDownClient* client) const
{
    if (!theApp.isEd3kUploadPeer)
        return false;
    // fallback without derived hash: public addresses only, a shared LAN/NAT IP proves nothing
    std::array<Address, 3> addrs;
    size_t n = 0;
    const auto add = [&](const Address& a) {
        if (a.isPublicIP() && std::ranges::find(addrs.begin(), addrs.begin() + n, a) == addrs.begin() + n)
            addrs[n++] = a;
    };
    if (const EMSocket* sock = client->socket())
        add(Address::fromQHostAddress(sock->peerAddress()));
    add(client->userAddress());
    add(client->userIPv6());
    return theApp.isEd3kUploadPeer(client->hasValidHash() ? client->userHash() : nullptr,
                                   client->reqUpFileId(), std::span<const Address>(addrs.data(), n));
}

void UploadQueue::dropSlotsServedOverEd3k()
{
    // §14.4 MUST: one network per peer; its ed3k place came after this eD2K slot. The idle
    // eD2K socket then times out unless we download from it.
    const std::vector<UpDownClient*> snapshot = m_uploadingList;
    for (UpDownClient* cur : snapshot) {
        if (!servedOverEd3k(cur))
            continue;
        logDebug([&]() -> QString { return QStringLiteral("eD2K slot of %1 ended: served over ed3k").arg(cur->userName()); });
        removeFromUploadQueue(cur, QStringLiteral("Served over ed3k"));
    }
}

std::ptrdiff_t UploadQueue::powerShareSlotsHeld() const
{
    return std::ranges::count_if(m_uploadingList, [](const UpDownClient* c) { return c->inPowerShareLane(); });
}

std::ptrdiff_t UploadQueue::powerShareSlotsAllowed(std::ptrdiff_t total)
{
    return std::clamp<std::ptrdiff_t>(
        total * static_cast<std::ptrdiff_t>(thePrefs.powerShareSlotPercent()) / 100, 1, total - 1);
}

void UploadQueue::putBackInLine(UpDownClient* client)
{
    if (isOnUploadQueue(client))
        return;
    m_waitingList.push_back(client);
    client->setUploadState(UploadState::OnUploadQueue);
    emit clientAddedToQueue(client);
}

} // namespace eMule
