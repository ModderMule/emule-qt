#pragma once

/// @file UploadQueue.h
/// @brief Upload queue manager — port of MFC CUploadQueue.
///
/// Manages upload slot allocation, waiting queue, data rate tracking,
/// and coordination between clients, throttler, and disk IO thread.

#include "net/Address.h"
#include "transfer/UploadQueueStore.h"
#include "utils/Types.h"

#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>

#include <algorithm>
#include <deque>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace eMule {

class KnownFile;
class Packet;
class SafeMemFile;
class SharedFileList;
class UpDownClient;
class UploadBandwidthThrottler;
class UploadDiskIOThread;

class UploadQueue : public QObject {
    Q_OBJECT
public:
    explicit UploadQueue(QObject* parent = nullptr);
    ~UploadQueue() override;

    UploadQueue(const UploadQueue&) = delete;
    UploadQueue& operator=(const UploadQueue&) = delete;

    // Lifecycle
    void process();

    // Queue management
    bool addClientToQueue(UpDownClient* client, bool ignoreTimeLimit = false);
    /// @param reason  for the verbose slot-end log, as MFC's pszReason
    bool removeFromUploadQueue(UpDownClient* client, const QString& reason = {});
    bool removeFromWaitingQueue(UpDownClient* client);
    /// A slot holder got its (new) socket: hand it to the throttler in slot order. A callback
    /// slot has none at grant time, an attach swaps it. No-op off the uploading list.
    void attachUploadSocket(UpDownClient* client);

    /// Put a client rebuilt from uploadqueue.met straight onto the waiting list.
    /// Unlike addClientToQueue() this never takes the empty-queue fast path, so restoring
    /// a saved queue does not dial a burst of peers — the next process() promotes whoever
    /// earns a slot. Returns false when the shared admission gates reject the client.
    bool addRestoredClient(UpDownClient* client);

    /// A client that held an upload slot when the store was saved: granted a slot again at
    /// once (dial + OP_ACCEPTUPLOADREQ, the normal grant), outside the slot count, with the
    /// slot time and payload it had used carried over. A dial that cannot start leaves it a
    /// plain waiter. Returns false when the admission gates reject the client.
    bool addRestoredSlot(UpDownClient* client, uint32 carryMs, uint64 carryPayload);

    /// One-shot load once we are online, then a self-throttled periodic save.
    /// Driven from CoreSession::onTimer()'s 1 s branch, like the clients.met/server.met
    /// autosaves. See transfer/UploadQueueStore.h for the policy.
    void processStore(const QString& path);

    /// Write the queue now, ignoring the resave timer — the clean-shutdown path.
    bool saveStoreNow(const QString& path);

    // Query
    [[nodiscard]] bool isOnUploadQueue(const UpDownClient* client) const;

    /// Whether this client is on the uploading list. MFC CUploadQueue::IsDownloading
    /// (srchybrid/UploadQueue.h:54) — the name is MFC's and means "the peer is downloading
    /// from us".
    ///
    /// A superset of UpDownClient::isUploadingToPeer(): addUpNextClient() pushes onto the
    /// list on both of its branches, so this is also true for a client still in
    /// UploadState::Connecting whose slot has not yet gone live. Pick per site — see the two
    /// commented decisions in addClientToQueue().
    [[nodiscard]] bool isDownloading(const UpDownClient* client) const;
    [[nodiscard]] int waitingUserCount() const;
    [[nodiscard]] int uploadQueueLength() const;
    [[nodiscard]] int waitingPosition(const UpDownClient* client) const;
    [[nodiscard]] UpDownClient* waitingClientByIP(uint32 ip) const;

    /// The waiting client at this UDP endpoint; failing that, the only waiting client at
    /// this IP, since a peer behind a rewriting NAT reaches us from a port it never
    /// advertised. Last, the only one advertising this IPv6 with this UDP port (not MFC).
    /// @p multipleIPs reports that several waiting clients share the IP, so
    /// they cannot be told apart. MFC CUploadQueue::GetWaitingClientByIP_UDP
    /// (srchybrid/UploadQueue.cpp:485), whose match counter counts every waiting client
    /// instead of the same-IP ones — with one waiter that answers pings from anywhere.
    [[nodiscard]] UpDownClient* waitingClientByIP_UDP(const Address& addr, uint16 udpPort,
                                                      bool* multipleIPs = nullptr) const;

    /// Answer a file re-ask for @p fileHash: OP_REASKACK with part status and queue rank,
    /// or OP_FILENOTFOUND / OP_QUEUEFULL. @p in must be positioned just after the hash,
    /// where the sender's extended info starts. Shared by the direct UDP ping and the
    /// buddy-relayed TCP callback, which MFC implements twice
    /// (ClientUDPSocket.cpp:226-308, ListenSocket.cpp:1453-1510).
    void answerReask(const Endpoint& replyTo, SafeMemFile& in, const uint8* fileHash);

    /// Mean UpDownClient::getCombinedFilePrioAndCredit() over the waiting list, recomputed
    /// at most once every 5 s. This is what decides "high ranking" for the soft queue
    /// limit — a client below the average is turned away once the queue passes
    /// thePrefs.queueSize(). MFC CUploadQueue::GetAverageCombinedFilePrioAndCredit
    /// (srchybrid/UploadQueue.cpp:678).
    ///
    /// Public where MFC has it private, so the soft-limit behaviour is directly assertable;
    /// acceptNewClient()/slotLadderAllows() are exposed for the same reason. Non-const: it
    /// refreshes the cache.
    [[nodiscard]] float getAverageCombinedFilePrioAndCredit();

    // Data rates
    void updateDatarates();
    [[nodiscard]] uint32 datarate() const { return m_datarate; }
    /// Bytes/s over the last @p windowMs (at least one sample interval), for the
    /// daemon's upload split; datarate() is MFC's 30 s average.
    [[nodiscard]] uint32 datarateOver(uint32 windowMs) const;
    /// Bytes/s over the last kRecentAvgWindowMs (few minutes), 0 = under 30 s of data.
    /// UL:DL ratio base when the upload is unlimited.
    [[nodiscard]] uint32 recentAverageDatarate() const;
    static constexpr uint64 kRecentAvgWindowMs = 3 * 60 * 1000;
    /// The upload line in KB/s before any split, UNLIMITED when uncapped: USS's live
    /// limit when on, else thePrefs.uploadLineKB().
    [[nodiscard]] static uint32 lineCapKB();
    [[nodiscard]] bool hasActiveUploads() const { return !m_uploadingList.empty(); }
    [[nodiscard]] uint32 friendDatarate() const { return m_friendDatarate; }

    /// Slots that were fully active over the last short window — MFC's
    /// GetActiveUploadsCount() (srchybrid/UploadQueue.h:63), which is what the
    /// statistics "Active uploads" series plots. Distinct from uploadQueueLength(),
    /// the current size of the uploading list.
    [[nodiscard]] int maxActiveClientsShortTime() const { return m_maxActiveClientsShortTime; }
    [[nodiscard]] uint32 targetClientDataRate(bool minRate) const;

    // Slot gating
    //
    // Both queries take the inputs they cannot otherwise be handed, the same way
    // UploadBandwidthThrottler::getSlotLimit(uint32 currentUpSpeed) does. The upload cap
    // itself is resolved internally (USS when dynUp is on, thePrefs.maxUploadLimit()
    // otherwise), so callers and tests exercise that selection rather than bypassing it.

    /// Whether another client may start downloading from us.
    /// MFC CUploadQueue::AcceptNewClient (srchybrid/UploadQueue.cpp:383).
    [[nodiscard]] bool acceptNewClient(bool addOnNextConnect = false) const;

    /// @param curUploadSlots  slot count to test against — the overload above passes
    ///                        m_uploadingList.size(), minus one for the lowID extra slot.
    /// @param datarate        current upload datarate in bytes/s.
    /// MFC CUploadQueue::AcceptNewClient(INT_PTR) (srchybrid/UploadQueue.cpp:397).
    [[nodiscard]] bool acceptNewClient(int curUploadSlots, uint32 datarate) const;

    /// Give the slot of a peer that is taking nothing to someone who is waiting.
    ///
    /// Only while the line is not full (rate + 2 % under the limit for kUnderfillMs,
    /// or no limit at all), no further slot may be opened (slotRoomLeft()), and a reachable client, or a LowID we can call back, is waiting. A slot counts as dead
    /// when the peer has had all we sent and asked for nothing for kDeadSlotMs, or has data queued and
    /// took none of it after the warm-up, or sent data has gone unacked for
    /// UpDownClient::kUnackedStuckMs (UpDownClient::upSlotActivity). Without this
    /// such a slot lasts until the socket times out: 40 s, 200 s early in the slot.
    ///
    /// The peer goes back on the waiting list the way a finished session does — no
    /// ban, it may simply be busy with another file — and its address is passed over
    /// for a slot for kSlotCooldownMs, doubling each time it happens again — unless the
    /// session it lost sent a part or more: then the doubling starts over.
    ///
    /// Slow is not dead, on purpose: a peer that takes data, however slowly, never loses
    /// its slot for its speed before it got its chunks, also on an underfilled line. Other
    /// mods swap slow peers for faster ones; we don't intend to.
    /// One slot per call. @p curTick is passed in so a test can move time.
    void recycleDeadSlots(uint64 curTick);
    /// Drop waiters not heard from in MAX_PURGEQUEUETIME, or whose file is gone. Run
    /// before each slot decision (MFC) and every kWaiterPurgeMs from process() (not MFC).
    void purgeStaleWaiters(uint64 curTick);
    static constexpr uint32 kWaiterPurgeMs = 10'000;
    /// The peer waits / holds a slot on ed3k and its file is shared there (§14.4).
    [[nodiscard]] bool servedOverEd3k(const UpDownClient* client) const;
    /// §14.4: ends eD2K slots of peers served over ed3k. Every kWaiterPurgeMs.
    void dropSlotsServedOverEd3k();
    [[nodiscard]] bool isSlotCoolingDown(const UpDownClient* client, uint64 curTick) const;
    /// #150: a LowID callback slot may be asked for now (line has room, pacing). Non-const:
    /// forgets addresses asked longer than kCallbackRetryMs ago.
    [[nodiscard]] bool callbackSlotAllowed(uint64 curTick);
    /// A Connecting slot handed out by callback, still within kCallbackWaitMs.
    [[nodiscard]] bool awaitsCallback(const UpDownClient* client, uint64 curTick) const;
    /// #150: a callback slot whose peer never called in. Frees the slot and puts the peer
    /// back on the waiting list with its wait time kept; its address is not asked again
    /// for kCallbackFailedRetryMs or until it asks us itself. False if @p client holds no
    /// callback slot.
    bool requeueFailedCallback(UpDownClient* client, const QString& reason);
    /// True while the line has been underfilled (known limit) for kUnderfillMs and
    /// this slot is taking data: its session limits stretch to kSessionStretch times.
    [[nodiscard]] bool keepsProductiveSlot(const UpDownClient* client) const;
    static constexpr uint64 kSessionStretch = 3;
    static constexpr uint32 kDeadSlotMs = 5'000;
    static constexpr uint32 kUnderfillMs = 2'000;
    static constexpr uint32 kSlotCooldownMs = 30'000;
    static constexpr uint32 kSlotCooldownMaxMs = 16 * 60 * 1000;
    static constexpr uint32 kSlotStrikeMemoryMs = 60 * 60 * 1000;
    /// emule-qt#150: a free line and only LowID peers waiting. The best one we can reach
    /// by callback gets the slot (Connecting until it calls in), one per kCallbackSlotMs,
    /// each address once per kCallbackRetryMs. MFC waits for the peer's next re-ask.
    static constexpr uint32 kCallbackSlotMs = 3'000;
    static constexpr uint32 kCallbackRetryMs = 10 * 60 * 1000;
    /// A failed callback means stale route info (moved server, dead buddy); the peer's
    /// own re-ask (~29 min) brings a fresh hello and clears this early.
    static constexpr uint32 kCallbackFailedRetryMs = 60 * 60 * 1000;
    /// A callback slot without a socket is kept this long: three 45 s connect timeouts
    /// (direct UDP, server, Kad buddy) and some slack.
    static constexpr uint32 kCallbackWaitMs = 145'000;

    /// Waiters we could give a slot now: dialable, or with a callback route not yet asked
    /// in vain. The others get one when they contact us.
    [[nodiscard]] int reachableWaitingCount() const;
    /// The rate is under kWellBelowLimitPercent of a known limit: peers, not the line, set it.
    [[nodiscard]] bool wellBelowLimit() const;
    static constexpr uint32 kWellBelowLimitPercent = 50;

    /// Whether this client's upload session should end now, freeing its slot.
    /// MFC CUploadQueue::CheckForTimeOver (srchybrid/UploadQueue.cpp:791). Public where MFC
    /// has it private, for the same reason as acceptNewClient()/slotLadderAllows(): the
    /// collection-slot rules it enforces are only directly assertable from outside.
    [[nodiscard]] bool checkForTimeOver(const UpDownClient* client);

    /// Refresh the cached best score on the waiting list, which checkForTimeOver() compares
    /// a slot holder against. MFC CUploadQueue::UpdateMaxClientScore
    /// (srchybrid/UploadQueue.cpp:781-789).
    ///
    /// Uses score(true, false) — the system value — so a Low-ID peer we cannot reach right
    /// now contributes 0 and cannot evict a client we *are* uploading to on the strength of
    /// a slot it could not accept.
    ///
    /// Self-throttled to MFC's 5 s cadence, since process() runs every ~100 ms. Pass
    /// @p force from the one site MFC refreshes out of band, addUpNextClient(), where the
    /// highest scorer has just left the list.
    void updateMaxClientScore(bool force = false);

    [[nodiscard]] uint64 maxClientScore() const { return m_maxScore; }

    /// PowerShare holds its share of the slots (thePrefs.powerShareSlotPercent(), always
    /// at least one, one kept for the rest) and a normal client could take the next one.
    [[nodiscard]] bool powerShareCapped(uint64 curTick) const;

    /// MorphXT's preemption (CUploadQueue::CheckForHighPrioClient): the line has no room
    /// for one more slot, a PowerShare client waits and its lane is under
    /// thePrefs.powerShareSlotPercent(): the newest normal upload is picked, and after
    /// kPreemptGraceMs its slot goes to the waiter. It gets the top of the queue, and its
    /// next slot is safe. Called off if a slot opens or the waiter leaves meanwhile.
    /// One slot at a time. @p curTick is passed in so a test can move time.
    void preemptForPowerShare(uint64 curTick);
    static constexpr uint32 kPreemptGraceMs = 10'000;
    static constexpr uint32 kPreemptCheckMs = 1'000;

    /// Upload slots of another network on the same line (ed3k, set by the daemon): counted
    /// with ours by acceptNewClient() and the slot ladder, not by the minimum. 0 = none.
    void setForeignSlots(int count) { m_foreignSlots = std::max(0, count); }
    [[nodiscard]] int foreignSlots() const { return m_foreignSlots; }

    /// Promote a client into an upload slot. @return false when the slot was NOT opened —
    /// either there was nobody to promote, or the dial failed. MFC CUploadQueue::AddUpNextClient
    /// (srchybrid/UploadQueue.cpp:181), which likewise refuses to insert into the uploading
    /// list when TryToConnect() fails.
    ///
    /// Public where MFC has it private, for the same reason as acceptNewClient() and
    /// checkForTimeOver(): "a slot is not opened for a peer we could not dial" is only
    /// directly assertable from outside.
    bool addUpNextClient(UpDownClient* directadd = nullptr);

    /// Whether the slot ladder justifies opening one more slot at this cap and datarate.
    /// Tail of MFC CUploadQueue::ForceNewClient (srchybrid/UploadQueue.cpp:432-455). The
    /// upPerClient divisors and slot floors are the deliberate "eMule 2026 bandwidth"
    /// divergence — MFC has a single /43 tier and tops out at MIN_UP_CLIENTS_ALLOWED+3.
    [[nodiscard]] bool slotLadderAllows(int curUploadSlots, uint32 datarate) const;
    /// Slot count the ladder allows at this cap and datarate.
    [[nodiscard]] uint32 ladderSlotCount(uint32 datarate) const;

    /// uploadUnderfillSlots: one more slot (up to twice the ladder count) while the rate
    /// stayed under kUnderfillSlotPercent of a known limit for kUnderfillSlotMs and fewer
    /// than 90 % of the slot sockets are full. With extras open, the line must also have
    /// stayed underfilled for kUnderfillSlotGapMs since the last extra. Public for tests.
    [[nodiscard]] bool underfillAllowsSlot(uint64 curTick) const;
    /// The slot rules would open another slot now, pacing aside: forceNewClient()
    /// without its timers. recycleDeadSlots() needs it false — with room left the
    /// waiter gets a slot of its own, no one has to give theirs up. Public for tests.
    [[nodiscard]] bool slotRoomLeft() const;
    static constexpr uint32 kUnderfillSlotMs = 5'000;
    static constexpr uint32 kUnderfillSlotPercent = 95;
    static constexpr uint32 kUnderfillSlotGapMs = 15'000;
    /// Cap (KB/s) up to which acceptNewClient's slot floor is 3, not MFC's 4; matches
    /// the ladder's MIN+1 tier.
    static constexpr uint32 kLowCapMaxKB = 16;

    // Stats
    [[nodiscard]] uint32 successfulUploadCount() const { return m_successfulUpCount; }
    [[nodiscard]] uint32 failedUploadCount() const { return m_failedUpCount; }
    [[nodiscard]] uint32 averageUpTime() const;
    [[nodiscard]] uint32 totalUploadTime() const { return m_totalUploadTime; }

    // Component access
    void setThrottler(UploadBandwidthThrottler* throttler) { m_throttler = throttler; }
    void setDiskIOThread(UploadDiskIOThread* diskIO);
    /// Call before renaming or deleting a shared file: upload readers let go of it.
    void releaseUploadFile(const QString& path);
    [[nodiscard]] UploadDiskIOThread* diskIOThread() const { return m_diskIO; }
    void setSharedFileList(SharedFileList* sharedFiles);

    // Iterate
    void forEachWaiting(const std::function<void(UpDownClient*)>& callback) const;
    void forEachUploading(const std::function<void(UpDownClient*)>& callback) const;

signals:
    void clientAddedToQueue(eMule::UpDownClient* client);
    void clientRemovedFromQueue(eMule::UpDownClient* client);
    void uploadStarted(eMule::UpDownClient* client);
    void uploadEnded(eMule::UpDownClient* client);

public slots:
    /// Handle OP_REASKFILEPING from ClientUDPSocket.
    void onReaskFilePing(const Endpoint& sender,
                         const uint8* data, uint32 size);

private slots:
    void onBlockPacketsReady(eMule::UpDownClient* client, QByteArray fileId,
                             quint64 startOffset, quint64 endOffset,
                             QList<std::shared_ptr<eMule::Packet>> packets);
    void onReadError(eMule::UpDownClient* client, const QString& filePath, const QByteArray& fileId,
                     quint64 startOffset, quint64 endOffset);
    /// A file left the share (deleted, unshared, cancelled): end its slots, drop its waiters.
    void onSharedFileRemoved(eMule::KnownFile* file);

private:
    /// The file a slot is being served from: its head block's, else the one it asked for.
    [[nodiscard]] static const uint8* servedFileId(const UpDownClient* client);

    /// MFC's rate test: the slots don't carry their minimum rate on average.
    [[nodiscard]] bool slotRateRefuses(int curUploadSlots, uint32 datarate) const;
    /// User target rate (uploadSlotTargetRate) and a known limit, missed for kUnderfillSlotMs:
    /// slots may grow to limit / target whatever the peers take.
    [[nodiscard]] bool targetRateSlotsOpen(uint64 curTick) const;
    /// underfillAllowsSlot() without its timers: below the limit, under the cap, line not busy.
    [[nodiscard]] bool underfillHasRoom() const;

    /// Point the client's upload file at the file a block request names — MFC
    /// srchybrid/UploadQueue.cpp:339-358. Removes the slot when that file is no longer
    /// shared; returns false then.
    bool followRequestedFile(UpDownClient* client, const uint8* fileId);

    /// Outcome of the shared waiting-list admission gates.
    enum class QueueAdmission {
        Ok,             ///< may be appended to the waiting list
        AlreadyQueued,  ///< this exact object is already waiting
        Rejected        ///< banned, duplicate, or over a per-address limit
    };

    /// The low-ID callback-abuse gate. Kept apart from checkWaitingListAdmission() because
    /// MFC runs it *before* the request counters, unlike the gates below.
    [[nodiscard]] bool lowIdAbuseGateRejects(const UpDownClient* client) const;

    /// Ban / duplicate / per-IP / IPv6 gates, shared by addClientToQueue() and
    /// addRestoredClient() so the two cannot drift. @p context only labels the log lines.
    /// @p evictDuplicates: a queued twin of @p client may lose its place (live requests).
    QueueAdmission checkWaitingListAdmission(UpDownClient* client, const char* context,
                                             bool evictDuplicates);

    /// Bump the per-file request counter on the file this client is asking for — MFC
    /// srchybrid/UploadQueue.cpp:625. Feeds the "Requests" figures in the Shared Files panel,
    /// the web UI's shared-file table and the all-time counter persisted in known.met.
    ///
    /// TODO: Maybe we should change this to count each request for a file only once and
    /// ignore re-asks. (MFC carries the same TODO at the call site.)
    void countFileRequest(const UpDownClient* client);

    /// The soft/hard queue-size cap — MFC CUploadQueue::AddClientToQueue
    /// (srchybrid/UploadQueue.cpp:638-655). thePrefs.queueSize() is only a *soft* limit:
    /// past it we still admit friends holding a friend slot and anyone scoring above
    /// getAverageCombinedFilePrioAndCredit(). The hard limit sits 25% higher and admits
    /// nobody.
    ///
    /// Deliberately not folded into checkWaitingListAdmission(): MFC runs this cap *after*
    /// the already-queued early-return, so a client re-asking from the queue still gets its
    /// ranking info when we are over the limit. Non-const: refreshes the average cache.
    [[nodiscard]] bool queueLimitRejects(const UpDownClient* client);

    // Slot management
    /// Not passed over for this slot round: no cooldown, no failing sessions.
    [[nodiscard]] bool mayTakeSlot(const UpDownClient* client, uint64 curTick) const;
    /// Slots PowerShare holds / may hold of @p total (2 or more).
    [[nodiscard]] std::ptrdiff_t powerShareSlotsHeld() const;
    [[nodiscard]] static std::ptrdiff_t powerShareSlotsAllowed(std::ptrdiff_t total);
    /// Back on the waiting list past the admission rules: we ended the slot out of turn.
    void putBackInLine(UpDownClient* client);
    UpDownClient* findBestClientInQueue();
    bool forceNewClient(bool allowEmptyWaitingQueue = false);


    // Lists
    std::vector<UpDownClient*> m_waitingList;
    std::vector<UpDownClient*> m_uploadingList;
    mutable QMutex m_mutex;

    /// Family of the most recently promoted client, driving the alternating slot
    /// assignment when thePrefs.separateIPv6Queue() is on. Only consulted when clients
    /// of both families are waiting.
    bool m_lastSlotWasIPv6 = false;

    // Data rate tracking
    std::deque<uint64> m_averageDRList;       // bandwidth samples
    std::deque<uint64> m_averageFriendDRList;  // friend bandwidth
    std::deque<uint64> m_averageTickList;       // timestamps
    uint64 m_averageDRSum = 0;
    uint32 m_datarate = 0;
    uint32 m_friendDatarate = 0;
    uint64 m_lastCalculatedDataRateTick = 0;
    // Few-minute average: (tick, cumulative sent bytes), one sample per 5 s
    std::deque<std::pair<uint64, uint64>> m_recentAvgSamples;
    uint64 m_sentBytesTotal = 0;

    // Active client tracking
    std::deque<int> m_activeClientsList;
    std::deque<uint64> m_activeClientsTickList;
    int m_maxActiveClients = 0;
    int m_maxActiveClientsShortTime = 0;
    int m_highestNumberOfFullyActivatedSlotsSinceLastCall = 0;

    // Stats
    uint32 m_successfulUpCount = 0;
    uint32 m_failedUpCount = 0;
    uint32 m_totalUploadTime = 0;   // seconds, successful sessions only
    uint64 m_lastStartUpload = 0;
    uint64 m_noCandidateUntil = 0;         ///< nobody waiting could take a slot: no scan until then
    std::size_t m_noCandidateWaiting = 0;  ///< ... with that many waiting
    uint64 m_lastWaiterPurge = 0;   // purgeStaleWaiters() timer

    /// Best score on the waiting list, refreshed by updateMaxClientScore() and read only by
    /// checkForTimeOver()'s score kick. Both are inert while thePrefs.transferFullChunks()
    /// is on, which is the default — MFC gates them the same way.
    uint64 m_maxScore = 0;
    uint64 m_maxPowerShareScore = 0;   // same, of the PowerShare lane
    int m_foreignSlots = 0;
    uint64 m_lastCalculatedMaxScore = 0;

    // preemptForPowerShare(): the upload about to give its slot up
    UpDownClient* m_preemptClient = nullptr;
    uint64 m_preemptSince = 0;
    uint64 m_lastPreemptCheck = 0;

    // Dead-slot recycling (recycleDeadSlots)
    uint64 m_underfillSince = 0;                              // 0: the line is full
    uint64 m_lastExtraSlot = 0;                               // last slot opened above the ladder
    std::unordered_map<UpDownClient*, uint64> m_deadSlotSince;   // slot -> first seen dead
    struct SlotCooldown {
        uint64 until = 0;
        uint64 lastStrike = 0;
        uint32 strikes = 0;
    };
    std::unordered_map<Address, SlotCooldown> m_slotCooldowns;
    // LowID callback slots (#150)
    uint64 m_lastCallbackSlot = 0;                          // 0: none yet
    struct CallbackAsk {
        uint64 askedAt = 0;
        bool failed = false;    // never called in: kCallbackFailedRetryMs, not kCallbackRetryMs
    };
    std::unordered_map<Address, CallbackAsk> m_callbackAsks;

    /// Earliest tick at which the score kick may fire again. MFC seeds it with the current
    /// tick and pushes it 6 s ahead on every kick (srchybrid/UploadQueue.cpp:833), so a
    /// batch of slots cannot all be dropped against one stale max score.
    uint64 m_removedClientByScore = 0;

    // 5 s cache behind getAverageCombinedFilePrioAndCredit(). A tick of 0 means "never
    // computed" — see the note there.
    uint64 m_lastCalculatedAverageCombined = 0;
    float m_averageCombinedFilePrioAndCredit = 0.0f;

    // Components (not owned)
    UploadBandwidthThrottler* m_throttler = nullptr;
    UploadDiskIOThread* m_diskIO = nullptr;
    SharedFileList* m_sharedFiles = nullptr;

    /// Held by value, mirroring PartFile's SourceSaver: the load-once flag and the resave
    /// timer belong to the queue's lifetime, and the queue is global so one instance is all
    /// there is.
    UploadQueueStore m_store;
};

} // namespace eMule
