/// @file tst_UploadQueue.cpp
/// @brief Tests for transfer/UploadQueue.

#include "TestFixtures.h"
#include "TestHelpers.h"
#include "transfer/UploadQueue.h"
#include "transfer/UploadQueueStore.h"
#include "transfer/UploadBandwidthThrottler.h"
#include "transfer/UploadDiskIOThread.h"
#include "app/AppContext.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/SharedFileList.h"
#include "friends/Friend.h"
#include "friends/FriendList.h"
#include "prefs/Preferences.h"
#include "net/Address.h"
#include "net/ClientReqSocket.h"
#include "net/EMSocket.h"
#include "net/LastCommonRouteFinder.h"
#include "utils/Opcodes.h"
#include "utils/TimeUtils.h"

#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>

using namespace eMule;
using namespace eMule::testing;

/// A LowID reached only by direct UDP callback. Needs thePrefs.udpPort() != 0.
void makeDirectCallbackPeer(UpDownClient* client)
{
    client->setUserIDHybrid(5);
    client->setConnectAddress(client->userAddress());
    client->setKadPort(4672);
    client->setDirectUDPCallbackSupport(true);
}

class tst_UploadQueue : public QObject {
    Q_OBJECT

private slots:
    void construction_empty();
    void addClientToQueue_basic();
    void addClientToQueue_duplicate();
    void addClientToQueue_twinKeepsThePlaceOnlyIfIdentified();
    void addClientToQueue_ipLimit();
    void removeFromWaitingQueue_basic();
    void removeFromUploadQueue_basic();
    void isDownloading_uploading();
    void waitingPosition_correct();
    void waitingClientByIP_UDP_exactThenUniqueIp();
    void updateDatarates_basic();
    void process_noop_empty();
    void targetClientDataRate_calculation();
    void waitingUserCount_correct();
    void uploadQueueLength_correct();
    void averageUpTime_zero();
    void forEachWaiting_iterates();
    void addClientToQueue_ipv6LimitIsOnePerAddress();
    void addClientToQueue_trackedClientsGate();
    void slotAssignment_alternatesBetweenFamilies();
    void process_flushesPendingIPChangeForWaitingClients();
    void purgeStaleWaiters_dropsSilentWaitersOnly();
    void ed3kPeer_servedOverEd3kOnly();
    void ed3kPeer_addressFallbackPublicOnly();

    // UploadState::Connecting must not be a dead end — MFC BaseClient.cpp:1558-1565, :1118-1120
    void connectingSlot_activatedByHandshake();
    void connectingSlot_registersWithThrottler();
    void connectingSlot_notGrantedASlot_staysConnecting();
    void connectingSlot_releasedOnDisconnect();

    // Slot gating — acceptNewClient, USS off (the cap comes from thePrefs)
    void acceptNewClient_slotFloorAndCeiling();
    void acceptNewClient_lowCapFloorIsThree();
    void lowIdCallbackSlot_whenLineHasRoom();
    void acceptNewClient_lowIdGetsOneExtraSlot();
    void acceptNewClient_countsForeignSlots();
    void acceptNewClient_datarateGate();
    void acceptNewClient_finiteLimitFromPrefs();
    void acceptNewClient_unlimitedSkipsTheLimitGate();
    void acceptNewClient_unlimitedCappedByGraphUploadRate();
    void acceptNewClient_finiteLimitIgnoresGraphUploadRate();

    // ...and USS on (the cap comes from LastCommonRouteFinder)
    void acceptNewClient_ussSuppliesTheLimit();
    void acceptNewClient_ussWithNoMeasurementBlocks();
    void acceptNewClient_ussWithoutFinderFallsBackToPrefs();

    // Scoring helpers behind the soft limit — MFC srchybrid/UploadClient.cpp:139-176
    void combinedPrioAndCredit_matchesMfcFormula();
    void filePrioAsNumber_veryHighMatchesMfc();
    void score_magnitudeUnchangedByCombinedRescale();

    // The queue average — MFC srchybrid/UploadQueue.cpp:678
    void average_isMeanOfWaitingList();
    void average_emptyQueueReturnsZero();
    void average_cachedForFiveSeconds();

    // Soft/hard queue limit — MFC srchybrid/UploadQueue.cpp:638-655
    void queueLimit_belowSoftLimitAdmitsEveryone();
    void queueLimit_softLimitRejectsBelowAverageClient();
    void queueLimit_softLimitAdmitsAboveAverageClient();
    void queueLimit_friendWithSlotBypassesSoftLimit();
    void queueLimit_hardLimitRejectsEvenFriends();
    void queueLimit_alreadyQueuedClientStillGetsRankingInfo();
    void queueLimit_appliesToRestoredClients();

    // Per-file request counter — MFC srchybrid/UploadQueue.cpp:625, :569
    void requestStatistic_countsEachQueueRequest();
    void requestStatistic_notCountedForRestoredClients();
    void requestStatistic_countedOnLowIdReconnectPromotion();

    // Collection priority slot — MFC srchybrid/UploadQueue.cpp:627-637, :798-808
    void collectionSlot_smallCollectionBypassesQueue();
    void collectionSlot_largeCollectionUsesNormalQueue();
    void endOfDownload_releasesOnlyForTheServedFile();
    void collectionSlot_bypassNeedsConnectedSocket();
    void collectionSlot_notGrantedToAClientAlreadyUploading();
    void collectionSlot_nonCollectionClearsFlag();
    void removeFromUploadQueue_flushesBlocks();
    void process_switchesUploadFileToHeadBlock();
    void onBlockPacketsReady_marksDoneAndDropsForEndedSlot();
    void blockReads_stopAtTheBufferLimit();
    void onBlockPacketsReady_followsTheBlocksFile();
    void checkForTimeOver_keepsSlotWhileOnCollection();
    void checkForTimeOver_endsSessionOnOtherFile();
    void checkForTimeOver_endsSessionWhenFileUnshared();
    void sharedFileRemoved_endsItsSlotsAndDropsItsWaiters();
    void readError_fileGoneFromDisk_leavesTheShare();
    void addUpNextClient_clearsStrayCollectionFlag();

    // score() no longer clamps at UINT32_MAX
    void score_noLongerSaturates();
    void score_friendSlotIsFlatAndNeedsAllThreeConjuncts();

    // The guards score() was missing against MFC srchybrid/UploadClient.cpp:182-233
    void score_creditSystemOffDropsTheRatio();
    void score_badIdentScoresZero();
    void score_bannedOrEvildoerScoresZero();
    void ban_endsWithTheIPEntry();
    void score_oldEmuleHalved();
    void score_underServedFileGetsAFixedBonus();
    void powerShare_goesAheadButShowsItsScore();
    void powerShare_keepsItsSlotShare();
    void powerShare_passesTheSoftLimit();
    void powerShare_scoreKickStaysInItsLane();
    void powerShare_preemptsTheNewestUpload();
    void powerShare_preemptionStaysWithinTheCap();
    void powerShare_preemptionCalledOff();
    void score_unreachableLowIdZeroOnlyForSysValue();

    // Score-based slot reclaim — MFC srchybrid/UploadQueue.cpp:781-836
    void updateMaxClientScore_ignoresUnreachablePeers();
    void checkForTimeOver_scoreKickThrottledToSixSeconds();
    void checkForTimeOver_sessionLimitsFollowTransferFullChunks();

    // Dead upload slots (recycleDeadSlots)
    void upSlotActivity_tellsIdleFromStalledFromBusy();
    void upSlotActivity_busyWhileThePeerIsStillReceiving();
    void upSlotActivity_stalledWhenUnackedStopsMoving();
    void upSlotActivity_busyWhileOurDiskReadIsOut();
    void uploadWait_requestAfterDebounceClearedByRequest();
    void deadSlot_goesToAWaitingClient();
    void deadSlot_staysWithoutSomeoneToTakeIt();
    void deadSlot_goesToALowIdWeCanCallBack();
    void deadSlot_keptWhileThePeerIsStillReceiving();
    void deadSlot_cooldownDoublesAndKeepsThePeerOutOfTheNextPick();
    void deadSlot_keptWhileTheLineHasRoomForAnotherSlot();
    void deadSlot_productiveSessionRestartsTheCooldown();
    void sessionLimit_waitsWhileTheSlotIsProductiveAndTheLineHasRoom();

    // A slot is never opened for a peer we could not dial
    void addUpNextClient_declinesWhenTheDialFails();
    void findBestClient_considersIpv6ReachableLowIdPeer();

    // Upload slots across a restart (upload queue store)
    void restoredSlot_grantedAtOnceWithCarriedBudget();
    void restoredSlot_undialableStaysAWaiter();
    void restoredSlot_lowIdWaitsForItsCallback();
    void restoredSlot_sameAddressCallbacksDoNotMix();
    void reachableWaiting_countsWhoCouldTakeASlot();
    void restoredSlot_savedWithItsBudget();

    // score()'s three base values — MFC srchybrid/UploadClient.cpp:208-227
    void score_uploadingClientUsesFrozenBase();
    void score_onlyBaseValueIgnoresFilePriority();
    void waitStartTime_clampsCollisionWhileUploading();
    void waitStartTime_notClampedWhenNotUploading();
    void waitTime_runsAgainAfterTheSlot();
    void staleWait_restartsAfterAnHourOfSilence();
    void staleWait_slotIsNotSilence();

    // MFC's IsDownloading() is the upload state, not the uploading list
    void alreadyUploading_connectingClientIsQueuedNotAccepted();

    // Slot gating — the forceNewClient ladder
    void slotLadder_flatFloorsBelowTheComputedTiers();
    void slotLadder_computedTiersScaleWithDatarate();
    void slotLadder_upPerClientCappedAtMaxDatarate();
    void slotLadder_unlimitedUsesTheDatarateDivisor();
    void slotLadder_ussSuppliesTheLimit();

    // Slot gating — user-set target rate per slot
    void slotTargetRate_replacesTheSlotCountFormula();
    void slotTargetRate_boundsTheLadderWithoutBoostOrFloors();
    void slotTargetRate_unlimitedDividesTheDatarate();
    void slotTargetRate_boundsAcceptNewClient();

    // Slot gating — extra slots while below the limit (uploadUnderfillSlots)
    void underfillSlots_upToTwiceTheLadderWhileBelowTheLimit();
    void underfillSlots_windowRestartsAfterEachExtra();
    void slotTargetRate_slowPeersDontHoldTheCountAtTheFloor();
};

namespace {

/// A queued peer: distinct user hash (so compare() doesn't fire) plus an address.
/// A peer identified by an address, and dialable.
///
/// The High ID matters: addUpNextClient() has to dial a client with no live socket, and
/// tryToConnect() now refuses a Low-ID peer that has no server, no buddy and no direct-UDP
/// route rather than silently failing — so a socketless Low-ID client can no longer be
/// handed a slot at all. Deriving the ID from the address is also what a real peer looks
/// like: an address we can dial *is* a High ID.
void setupClient(UpDownClient& c, const QString& ip, uint8 hashByte, uint16 port = 4662)
{
    const Address addr = Address::fromString(ip);
    c.setUserAddress(addr);
    c.setUserPort(port);
    // toUint32() is 0 for IPv6, which reads as Low-ID; a v6 peer carries its own IPv4 High
    // ID in practice, so give it one rather than leaving it undialable.
    c.setUserIDHybrid(addr.isIPv4() ? addr.toUint32() : 0x0A0A0A0Au);
    uint8 hash[16]{};
    std::memset(hash, hashByte, sizeof(hash));
    c.setUserHash(hash);
}

/// Point theApp.uploadQueue at a local queue for the duration of a scope.
///
/// UpDownClient::disconnected() resolves the queue through theApp, so tests that exercise
/// the Connecting lifecycle have to publish theirs. Doing it by hand leaves the global
/// dangling whenever a QVERIFY fails and returns early — and a later test then dereferences
/// a destroyed stack object, turning one test failure into a crash in an unrelated test.
class GlobalUploadQueue {
public:
    explicit GlobalUploadQueue(UploadQueue* queue) : m_prev(theApp.uploadQueue)
    {
        theApp.uploadQueue = queue;
    }
    ~GlobalUploadQueue() { theApp.uploadQueue = m_prev; }
    GlobalUploadQueue(const GlobalUploadQueue&) = delete;
    GlobalUploadQueue& operator=(const GlobalUploadQueue&) = delete;

private:
    UploadQueue* m_prev;
};

/// The same for theApp.clientList, for the same reason.
class GlobalClientList {
public:
    explicit GlobalClientList(ClientList* list) : m_prev(theApp.clientList)
    {
        theApp.clientList = list;
    }
    ~GlobalClientList() { theApp.clientList = m_prev; }
    GlobalClientList(const GlobalClientList&) = delete;
    GlobalClientList& operator=(const GlobalClientList&) = delete;

private:
    ClientList* m_prev;
};

/// theApp.sharedFileList for a scope: a failed QVERIFY returns early, and a later test
/// would read the destroyed list (a crash in an unrelated slot).
class GlobalSharedFileList {
public:
    explicit GlobalSharedFileList(SharedFileList* list) : m_prev(theApp.sharedFileList)
    {
        theApp.sharedFileList = list;
    }
    ~GlobalSharedFileList() { theApp.sharedFileList = m_prev; }
    GlobalSharedFileList(const GlobalSharedFileList&) = delete;
    GlobalSharedFileList& operator=(const GlobalSharedFileList&) = delete;

private:
    SharedFileList* m_prev;
};

/// Saves and restores every global the two slot gates read: the three preferences and the
/// USS finder. Without this a slot that leaves dynUpEnabled on would silently change the
/// verdict of every later slot in the binary.
class SlotGateGuard {
public:
    SlotGateGuard()
        : m_maxUpload(thePrefs.maxUpload())
        , m_maxGraph(thePrefs.maxGraphUploadRate())
        , m_slotRate(thePrefs.uploadSlotTargetRate())
        , m_dynUp(thePrefs.dynUpEnabled())
        , m_finder(theApp.lastCommonRouteFinder)
    {
    }
    ~SlotGateGuard()
    {
        theApp.lastCommonRouteFinder = m_finder;
        thePrefs.setDynUpEnabled(m_dynUp);
        thePrefs.setUploadSlotTargetRate(m_slotRate);
        thePrefs.setMaxGraphUploadRate(m_maxGraph);
        thePrefs.setMaxUpload(m_maxUpload);
    }

    SlotGateGuard(const SlotGateGuard&) = delete;
    SlotGateGuard& operator=(const SlotGateGuard&) = delete;

private:
    uint32 m_maxUpload;
    uint32 m_maxGraph;
    uint32 m_slotRate;
    bool m_dynUp;
    LastCommonRouteFinder* m_finder;
};

/// Run @p finder purely as a programmable source of getUpload().
///
/// setPrefs({enabled = false}) puts run() on its pass-through branch
/// (LastCommonRouteFinder.cpp:174-179), which stores maxUpload and nothing else — no
/// traceroute, no ICMP, no timing. UploadQueue only ever reads getUpload(), so pass-through
/// versus actively-measuring is invisible to the gates, and this is the only deterministic
/// way to hand them a chosen value: the active branch needs a real route to ping.
///
/// This doubles as a regression pin for that m_prefsReceived fix: before it, phase 0 burned
/// the full 180 s timeout before publishing anything and this would return false.
[[nodiscard]] bool startFinderReporting(LastCommonRouteFinder& finder, uint32 kbPerSec)
{
    USSParams params;
    params.enabled = false;
    params.maxUpload = kbPerSec;      // setPrefs converts KB/s → bytes/s
    finder.setPrefs(params);
    finder.start();

    const uint32 want = kbPerSec * 1024;
    QDeadlineTimer deadline(5000);
    while (finder.getUpload() != want && !deadline.hasExpired())
        QTest::qWait(10);
    return finder.getUpload() == want;
}

/// Scaffolding for the soft/hard queue limit and the queue average.
///
/// getCombinedFilePrioAndCredit() is 10 * scoreRatio * filePrioAsNumber(), and scoreRatio is
/// a flat 1.0 until a client has downloaded 1 MiB from us (ClientCredits.cpp:123). So with
/// fresh credits the combined value is purely a function of the requested file's upload
/// priority — 20 for Very Low, 180 for Very High — which is what makes the averages below
/// exact integers rather than something that has to be recomputed in the assertion.
class QueueRankEnv {
public:
    QueueRankEnv()
        : m_sharedFiles(&m_knownFiles)
        , m_prevShared(theApp.sharedFileList)
        , m_prevClients(theApp.clientList)
        , m_prevQueueSize(thePrefs.queueSize())
    {
        theApp.sharedFileList = &m_sharedFiles;
        theApp.clientList = nullptr;
        m_veryHigh = addFile(0xA1, kPrVeryHigh);
        m_veryLow  = addFile(0xB2, kPrVeryLow);
    }

    ~QueueRankEnv()
    {
        thePrefs.setQueueSize(m_prevQueueSize);
        theApp.clientList = m_prevClients;
        theApp.sharedFileList = m_prevShared;
    }

    QueueRankEnv(const QueueRankEnv&) = delete;
    QueueRankEnv& operator=(const QueueRankEnv&) = delete;

    [[nodiscard]] KnownFile* veryHigh() const { return m_veryHigh; }
    [[nodiscard]] KnownFile* veryLow() const { return m_veryLow; }

    /// Point the queue at this env's shared list. CoreSession does this once at startup
    /// (CoreSession.cpp:221); anything that reads UploadQueue::m_sharedFiles — the request
    /// counter, the collection bypass, checkForTimeOver() — is inert without it.
    void wire(UploadQueue& queue) { queue.setSharedFileList(&m_sharedFiles); }

    /// A shared file with an explicit name and size, which is what the collection rules
    /// key off. Priority is Normal, so it plays no part in these assertions.
    KnownFile* addNamedFile(uint8 hashByte, const QString& name, uint64 size)
    {
        return addFile(hashByte, kPrNormal, name, size);
    }

    /// Attach a genuinely connected socket — the collection bypass asks isConnected(), and
    /// EMSocket only reaches that state from its own connected handler, so a loopback pair
    /// is the honest way to get one (same recipe as tst_ClientList.cpp:501). Also marks the
    /// ed2k handshake done, so addUpNextClient() activates the slot in place rather than
    /// routing through tryToConnect(). Socket is env-owned.
    EMSocket* connectSocket(UpDownClient* client)
    {
        if (!m_sink.isListening() && !m_sink.listen(QHostAddress::LocalHost, 0))
            return nullptr;

        auto sock = std::make_unique<ClientReqSocket>();
        sock->connectToHost(QHostAddress::LocalHost, m_sink.serverPort());
        if (!sock->waitForConnected(5000) || !sock->isConnected())
            return nullptr;

        auto* raw = sock.get();
        m_sockets.push_back(std::move(sock));
        client->setSocket(raw);
        // A connected peer with no HELLO of ours outstanding counts as past the
        // handshake — including one that never sends an eMule info packet.
        client->setHelloAnswerPending(false);
        return raw;
    }

    /// A queued peer with its own credits and a requested file, owned by the env so the
    /// caller can hand out raw pointers freely. @p index drives both the user hash and the
    /// address, so every client is distinct for compare() and for the 3-per-IP gate.
    UpDownClient* makeClient(int index, KnownFile* file)
    {
        auto credits = std::make_unique<ClientCredits>(hashFor(static_cast<uint8>(0xC0 + (index & 0x1F))));
        auto client = std::make_unique<UpDownClient>();

        // 10.<hi>.<lo>.1 — a fresh address per client, so the per-IP gates never fire.
        client->setUserAddress(Address::fromString(
            QStringLiteral("10.%1.%2.1").arg((index >> 8) & 0xFF).arg(index & 0xFF)));
        client->setUserPort(static_cast<uint16>(4662 + index));

        uint8 hash[16]{};
        hash[0] = static_cast<uint8>(index & 0xFF);
        hash[1] = static_cast<uint8>((index >> 8) & 0xFF);
        hash[2] = 0x5A;
        client->setUserHash(hash);

        client->setCredits(credits.get());
        client->setUploadFileID(file);
        client->setReqUpFileId(file->fileHash());

        auto* raw = client.get();
        m_credits.push_back(std::move(credits));
        m_clients.push_back(std::move(client));
        return raw;
    }

    /// Occupy the free upload slots. addClientToQueue() promotes straight to a slot while
    /// the waiting list is empty (UploadQueue.cpp), so without this the clients under test
    /// would never reach the waiting list the limits are measured against.
    ///
    /// Each filler gets a real connected socket. addUpNextClient() only activates a slot in
    /// place for a client that is already connected; anything else it has to dial, and a
    /// socketless client with no server, no buddy and no direct-UDP support has no route —
    /// tryToConnect() now says so instead of silently failing, and the promotion is declined.
    /// A filler that lands on the waiting list rather than in a slot would quietly invalidate
    /// every count measured against it.
    void fillSlots(UploadQueue& queue)
    {
        for (int i = 0; i < MIN_UP_CLIENTS_ALLOWED; ++i) {
            auto* client = makeClient(9000 + i, m_veryLow);
            connectSocket(client);
            queue.addClientToQueue(client);
        }
    }

    /// @returns the clients now waiting, in insertion order.
    std::vector<UpDownClient*> fillWaitingList(UploadQueue& queue, int count, KnownFile* file)
    {
        std::vector<UpDownClient*> added;
        for (int i = 0; i < count; ++i) {
            auto* c = makeClient(i, file);
            if (queue.addClientToQueue(c))
                added.push_back(c);
        }
        return added;
    }

private:
    static const uint8* hashFor(uint8 byte)
    {
        static thread_local uint8 hash[16];
        std::memset(hash, byte, sizeof(hash));
        return hash;
    }

    KnownFile* addFile(uint8 hashByte, uint8 priority,
                       const QString& name = QString(), uint64 size = 0)
    {
        auto* file = new KnownFile();
        uint8 hash[16]{};
        std::memset(hash, hashByte, sizeof(hash));
        file->setFileHash(hash);
        file->setFileName(name.isEmpty() ? QStringLiteral("prio-%1.bin").arg(priority) : name);
        file->setFileSize(size);
        // Auto priority is on by default and setUploadFileID() -> addUploadingClient()
        // recomputes it from the uploader count (KnownFile.cpp:569), which would silently
        // overwrite the priority these tests are built on.
        file->setAutoUpPriority(false);
        file->setUpPriority(priority, /*save=*/false);
        // safeAddKFile takes ownership via the shared list.
        return m_sharedFiles.safeAddKFile(file) ? file : nullptr;
    }

    KnownFileList m_knownFiles;
    SharedFileList m_sharedFiles;
    SharedFileList* m_prevShared;
    ClientList* m_prevClients;
    uint32 m_prevQueueSize;
    KnownFile* m_veryHigh = nullptr;
    KnownFile* m_veryLow = nullptr;
    std::vector<std::unique_ptr<ClientCredits>> m_credits;
    QTcpServer m_sink;
    // Declared before m_clients so it outlives them: ~UpDownClient does not own its socket
    // but does touch client state on the way down.
    std::vector<std::unique_ptr<ClientReqSocket>> m_sockets;
    std::vector<std::unique_ptr<UpDownClient>> m_clients;
};

} // namespace

void tst_UploadQueue::construction_empty()
{
    UploadQueue queue;
    QCOMPARE(queue.waitingUserCount(), 0);
    QCOMPARE(queue.uploadQueueLength(), 0);
    QCOMPARE(queue.datarate(), uint32(0));
    QCOMPARE(queue.friendDatarate(), uint32(0));
    QCOMPARE(queue.successfulUploadCount(), uint32(0));
    QCOMPARE(queue.failedUploadCount(), uint32(0));
    QCOMPARE(queue.averageUpTime(), uint32(0));
}

void tst_UploadQueue::addClientToQueue_basic()
{
    UploadQueue queue;

    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    QSignalSpy addedSpy(&queue, &UploadQueue::clientAddedToQueue);

    UpDownClient client;
    // Set a unique IP so IP-limit doesn't trigger
    client.setUserAddress(Address::fromNetworkOrder(0x0A000001));

    bool added = queue.addClientToQueue(&client);
    QVERIFY(added);

    // Client should be in waiting queue (or uploaded directly if queue was empty)
    QVERIFY(queue.isOnUploadQueue(&client) || queue.isDownloading(&client));
}

void tst_UploadQueue::addClientToQueue_duplicate()
{
    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

    UpDownClient client;
    client.setUserAddress(Address::fromNetworkOrder(0x0A000001));

    queue.addClientToQueue(&client);
    // Adding the same client again should return true (already in queue)
    bool added = queue.addClientToQueue(&client);
    QVERIFY(added);

    // Should still have exactly 1 entry (not duplicated)
    QVERIFY(queue.waitingUserCount() <= 1);
}

void tst_UploadQueue::addClientToQueue_twinKeepsThePlaceOnlyIfIdentified()
{
    // Two clients under one user hash: the one that proved its identity keeps the place.
    // With no proof on either side both go — MFC srchybrid/UploadQueue.cpp:577-602.
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);

    int index = 140;
    const auto twins = [&] {
        auto* queued = env.makeClient(index++, env.veryHigh());
        auto* newcomer = env.makeClient(index++, env.veryHigh());
        newcomer->setUserHash(queued->userHash());
        return std::pair{queued, newcomer};
    };
    const auto identify = [](UpDownClient* c) {
        c->credits()->verified(c->connectAddress());
        QVERIFY(c->hasPassedSecureIdent(false));
    };

    {   // the queued one is identified: it stays
        auto [queued, newcomer] = twins();
        identify(queued);
        queue.addClientToQueue(queued);
        QVERIFY(queue.isOnUploadQueue(queued));
        queue.addClientToQueue(newcomer);
        QVERIFY(queue.isOnUploadQueue(queued));
        QVERIFY(!queue.isOnUploadQueue(newcomer));
    }
    {   // nobody is: both go
        auto [queued, newcomer] = twins();
        queue.addClientToQueue(queued);
        QVERIFY(queue.isOnUploadQueue(queued));
        queue.addClientToQueue(newcomer);
        QVERIFY(!queue.isOnUploadQueue(queued));
        QVERIFY(!queue.isOnUploadQueue(newcomer));
        QCOMPARE(queued->uploadState(), UploadState::None);
    }
    {   // only the newcomer is: it takes the place
        auto [queued, newcomer] = twins();
        identify(newcomer);
        queue.addClientToQueue(queued);
        QVERIFY(queue.isOnUploadQueue(queued));
        queue.addClientToQueue(newcomer);
        QVERIFY(!queue.isOnUploadQueue(queued));
        QVERIFY(queue.isOnUploadQueue(newcomer));
    }
}

void tst_UploadQueue::addClientToQueue_ipLimit()
{
    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

    // First, fill the minimum upload slots with different-IP clients
    // so that subsequent same-IP clients go to the waiting list
    UpDownClient filler1, filler2;
    filler1.setUserAddress(Address::fromNetworkOrder(0x0B000001));
    filler2.setUserAddress(Address::fromNetworkOrder(0x0B000002));
    uint8 fh1[16] = {0xF1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    uint8 fh2[16] = {0xF2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    filler1.setUserHash(fh1);
    filler2.setUserHash(fh2);
    queue.addClientToQueue(&filler1); // Goes to uploading (slot 1)
    queue.addClientToQueue(&filler2); // Goes to uploading (slot 2)

    // Now upload slots are full (MIN_UP_CLIENTS_ALLOWED = 2)
    // Create 4 clients with the same IP — they should go to the waiting list
    UpDownClient c1, c2, c3, c4;
    const uint32 sameIP = 0x0A000001;
    c1.setUserAddress(Address::fromNetworkOrder(sameIP));
    c2.setUserAddress(Address::fromNetworkOrder(sameIP));
    c3.setUserAddress(Address::fromNetworkOrder(sameIP));
    c4.setUserAddress(Address::fromNetworkOrder(sameIP));

    // Give each client a unique user hash so compare() doesn't trigger
    uint8 hash1[16] = {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    uint8 hash2[16] = {2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    uint8 hash3[16] = {3,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    uint8 hash4[16] = {4,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    c1.setUserHash(hash1);
    c2.setUserHash(hash2);
    c3.setUserHash(hash3);
    c4.setUserHash(hash4);

    queue.addClientToQueue(&c1);
    queue.addClientToQueue(&c2);
    queue.addClientToQueue(&c3);

    // The 4th from same IP should be rejected (limit is 3)
    bool added = queue.addClientToQueue(&c4);
    QVERIFY(!added);
}

void tst_UploadQueue::removeFromWaitingQueue_basic()
{
    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    QSignalSpy removedSpy(&queue, &UploadQueue::clientRemovedFromQueue);

    UpDownClient client;
    client.setUserAddress(Address::fromNetworkOrder(0x0A000001));

    queue.addClientToQueue(&client);

    if (queue.isOnUploadQueue(&client)) {
        bool removed = queue.removeFromWaitingQueue(&client);
        QVERIFY(removed);
        QVERIFY(!queue.isOnUploadQueue(&client));
        QVERIFY(removedSpy.count() > 0);
    }

    // Removing a client not in queue returns false
    UpDownClient other;
    QVERIFY(!queue.removeFromWaitingQueue(&other));
}

void tst_UploadQueue::removeFromUploadQueue_basic()
{
    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

    // Removing client that isn't uploading should return false
    UpDownClient client;
    QVERIFY(!queue.removeFromUploadQueue(&client));
}

void tst_UploadQueue::isDownloading_uploading()
{
    UploadQueue queue;
    UpDownClient client;

    QVERIFY(!queue.isDownloading(&client));
    QVERIFY(!queue.isOnUploadQueue(&client));
}

void tst_UploadQueue::waitingPosition_correct()
{
    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

    UpDownClient client;
    client.setUserAddress(Address::fromNetworkOrder(0x0A000001));

    // Not in queue — position should be 0
    QCOMPARE(queue.waitingPosition(&client), 0);

    queue.addClientToQueue(&client);

    if (queue.isOnUploadQueue(&client)) {
        int pos = queue.waitingPosition(&client);
        QVERIFY(pos >= 1);
    }
}

void tst_UploadQueue::waitingClientByIP_UDP_exactThenUniqueIp()
{
    // A re-ask is answered with a queue rank, so only a *waiting* client can be answered.
    // The port-less fallback exists because a peer behind a rewriting NAT reaches us from
    // a port it never advertised. MFC CUploadQueue::GetWaitingClientByIP_UDP.
    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

    const Address shared = Address::fromString(QStringLiteral("10.20.30.40"));
    const Address other = Address::fromString(QStringLiteral("10.20.30.41"));

    // Low-ID and socketless, so none of them is promoted into an upload slot and they all
    // stay on the waiting list.
    std::vector<std::unique_ptr<UpDownClient>> clients;
    auto addWaiting = [&](const Address& addr, uint16 port, uint16 udpPort, uint8 hashByte) {
        auto c = std::make_unique<UpDownClient>();
        c->setUserAddress(addr);
        c->setUserPort(port);
        c->setUDPPort(udpPort);
        uint8 hash[16]{};
        hash[0] = hashByte;
        hash[1] = 0xC4;
        c->setUserHash(hash);
        queue.addClientToQueue(c.get());
        auto* raw = c.get();
        clients.push_back(std::move(c));
        return raw;
    };

    auto* first = addWaiting(shared, 4662, 5001, 0x01);
    addWaiting(other, 4662, 5002, 0x02);
    QCOMPARE(queue.waitingUserCount(), 2);

    // Exact endpoint match.
    QCOMPARE(queue.waitingClientByIP_UDP(shared, 5001), first);

    // Port rewritten in flight: the only waiting client at that IP is still the answer.
    bool multipleIPs = true;
    QCOMPARE(queue.waitingClientByIP_UDP(shared, 9999, &multipleIPs), first);
    QVERIFY(!multipleIPs);

    // A second waiting client behind the same IP makes them indistinguishable, and MFC
    // then answers nobody rather than guessing.
    addWaiting(shared, 4663, 5003, 0x03);
    QVERIFY(queue.waitingClientByIP_UDP(shared, 9999, &multipleIPs) == nullptr);
    QVERIFY(multipleIPs);

    // An address nobody is waiting from.
    QVERIFY(queue.waitingClientByIP_UDP(
                Address::fromString(QStringLiteral("10.20.30.42")), 5001) == nullptr);
    QVERIFY(queue.waitingClientByIP_UDP(Address(), 5001) == nullptr);

    // Known by its IPv4 again, still found by the IPv6 it said hello from before (amule#2827).
    const Address v6 = Address::fromString(QStringLiteral("2001:db8::7"));
    first->noteHelloAddress(v6);
    first->noteHelloAddress(shared);
    QCOMPARE(queue.waitingClientByIP_UDP(v6, 5001), first);
    QCOMPARE(queue.waitingClientByIP_UDP(shared, 5001), first);

    // Only advertised: found with its UDP port, not by the address alone.
    const Address adv = Address::fromString(QStringLiteral("2001:db8::8"));
    auto* v4Peer = addWaiting(Address::fromString(QStringLiteral("10.20.30.43")), 4662, 5004, 0x04);
    v4Peer->setUserIPv6(adv);
    QCOMPARE(queue.waitingClientByIP_UDP(adv, 5004, &multipleIPs), v4Peer);
    QVERIFY(!multipleIPs);
    QVERIFY(queue.waitingClientByIP_UDP(adv, 9999) == nullptr);

    // Two claim the same endpoint: nobody.
    auto* claimer = addWaiting(Address::fromString(QStringLiteral("10.20.30.44")), 4662, 5004, 0x05);
    claimer->setUserIPv6(adv);
    QVERIFY(queue.waitingClientByIP_UDP(adv, 5004, &multipleIPs) == nullptr);
    QVERIFY(multipleIPs);

    // One that really said hello from there wins over the claim.
    v4Peer->noteHelloAddress(adv);
    QCOMPARE(queue.waitingClientByIP_UDP(adv, 5004), v4Peer);

    for (auto& c : clients)
        queue.removeFromWaitingQueue(c.get());
}

void tst_UploadQueue::updateDatarates_basic()
{
    UploadQueue queue;

    // Without throttler, updateDatarates should be a no-op
    queue.updateDatarates();
    QCOMPARE(queue.datarate(), uint32(0));
    QCOMPARE(queue.friendDatarate(), uint32(0));
}

void tst_UploadQueue::process_noop_empty()
{
    UploadQueue queue;

    // Process with empty queue shouldn't crash
    queue.process();
    queue.process();
    queue.process();

    QCOMPARE(queue.waitingUserCount(), 0);
    QCOMPARE(queue.uploadQueueLength(), 0);
}

void tst_UploadQueue::targetClientDataRate_calculation()
{
    UploadQueue queue;

    // With 0 uploading clients: 3 KiB/s
    uint32 rate = queue.targetClientDataRate(false);
    QCOMPARE(rate, uint32(3 * 1024));

    // Min rate should be 3/4 of normal rate
    uint32 minRate = queue.targetClientDataRate(true);
    QCOMPARE(minRate, rate * 3 / 4);
}

void tst_UploadQueue::waitingUserCount_correct()
{
    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

    QCOMPARE(queue.waitingUserCount(), 0);

    UpDownClient c1, c2;
    c1.setUserAddress(Address::fromNetworkOrder(0x0A000001));
    c2.setUserAddress(Address::fromNetworkOrder(0x0A000002));

    uint8 hash1[16] = {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    uint8 hash2[16] = {2,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    c1.setUserHash(hash1);
    c2.setUserHash(hash2);

    queue.addClientToQueue(&c1);
    queue.addClientToQueue(&c2);

    // Clients may go to waiting or uploading depending on slot logic
    int total = queue.waitingUserCount() + queue.uploadQueueLength();
    QVERIFY(total >= 1);
}

void tst_UploadQueue::uploadQueueLength_correct()
{
    UploadQueue queue;
    QCOMPARE(queue.uploadQueueLength(), 0);
}

void tst_UploadQueue::averageUpTime_zero()
{
    UploadQueue queue;
    // With 0 successful uploads, average time should be 0
    QCOMPARE(queue.averageUpTime(), uint32(0));
}

void tst_UploadQueue::forEachWaiting_iterates()
{
    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

    UpDownClient c1;
    c1.setUserAddress(Address::fromNetworkOrder(0x0A000001));
    uint8 hash1[16] = {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    c1.setUserHash(hash1);

    queue.addClientToQueue(&c1);

    int count = 0;
    queue.forEachWaiting([&count](UpDownClient*) { ++count; });
    queue.forEachUploading([&count](UpDownClient*) { ++count; });

    // At least one client was added somewhere
    if (queue.waitingUserCount() + queue.uploadQueueLength() > 0)
        QVERIFY(count > 0);
}

// IPv6 gets a stricter rule than IPv4's "3 per address": exactly one client per
// address, counting active uploads as well as the waiting list. Exact 128-bit match —
// no prefix logic, since a whole /64 legitimately belongs to one subscriber.
void tst_UploadQueue::addClientToQueue_ipv6LimitIsOnePerAddress()
{
    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

    const QString v6 = QStringLiteral("2606:4700::1");

    UpDownClient first;
    setupClient(first, v6, 0x11);
    QVERIFY(queue.addClientToQueue(&first));
    QVERIFY(queue.isOnUploadQueue(&first) || queue.isDownloading(&first));

    // Same IPv6, different port and hash → refused, wherever the first one landed
    // (waiting list or an upload slot).
    UpDownClient second;
    setupClient(second, v6, 0x22, 4663);
    QVERIFY(!queue.addClientToQueue(&second));
    QVERIFY(!queue.isOnUploadQueue(&second));

    // Another address in the same /64 is taken — up to the IPv4 limit of three for the
    // prefix, which is what one subscriber owns and can hop around in.
    UpDownClient sameSubnet, third, fourth, otherPrefix;
    setupClient(sameSubnet, QStringLiteral("2606:4700::2"), 0x33, 4664);
    QVERIFY(queue.addClientToQueue(&sameSubnet));
    setupClient(third, QStringLiteral("2606:4700::dead:beef:3"), 0x34, 4667);
    QVERIFY(queue.addClientToQueue(&third));
    setupClient(fourth, QStringLiteral("2606:4700::4"), 0x35, 4668);
    QVERIFY2(!queue.addClientToQueue(&fourth), "a fourth client from one /64 was queued");
    setupClient(otherPrefix, QStringLiteral("2606:4700:0:1::4"), 0x36, 4669);
    QVERIFY(queue.addClientToQueue(&otherPrefix));

    // IPv4 keeps its own, looser rule: three from one address are still accepted.
    UpDownClient v4a, v4b;
    setupClient(v4a, QStringLiteral("10.20.30.40"), 0x44, 4665);
    setupClient(v4b, QStringLiteral("10.20.30.40"), 0x55, 4666);
    QVERIFY(queue.addClientToQueue(&v4a));
    QVERIFY(queue.addClientToQueue(&v4b));
}

// The second per-address gate (MFC UploadQueue.cpp:614) counts DISTINCT TCP ports seen
// from an IPv4 address over KEEPTRACK_TIME — not clients queued right now — so a peer
// that keeps reconnecting from fresh ports locks itself out.
void tst_UploadQueue::addClientToQueue_trackedClientsGate()
{
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);

    UploadQueue queue;
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

    const QString ip = QStringLiteral("10.20.30.40");

    // Three distinct ports from one address, recorded as if they had each held a slot.
    std::vector<std::unique_ptr<UpDownClient>> seen;
    for (int i = 0; i < 3; ++i) {
        auto c = std::make_unique<UpDownClient>();
        setupClient(*c, ip, static_cast<uint8>(0xA0 + i), static_cast<uint16>(5000 + i));
        clientList.addTrackClient(c.get());
        seen.push_back(std::move(c));
    }
    QCOMPARE(clientList.clientsFromIP(Address::fromString(ip)), 3);

    // Re-recording an already-known port updates in place rather than growing the list.
    clientList.addTrackClient(seen.front().get());
    QCOMPARE(clientList.clientsFromIP(Address::fromString(ip)), 3);

    // A fourth client from that address is now refused — even though the queue itself
    // is empty and the three tracked clients are long gone.
    UpDownClient fourth;
    setupClient(fourth, ip, 0xB0, 5003);
    QVERIFY(!queue.addClientToQueue(&fourth));
    QVERIFY(!queue.isOnUploadQueue(&fourth));

    // A different address is untouched.
    UpDownClient other;
    setupClient(other, QStringLiteral("10.20.30.41"), 0xC0, 5004);
    QVERIFY(queue.addClientToQueue(&other));

    // The gate is IPv4-only: an IPv6 address with three tracked ports still gets in,
    // because IPv6 is governed by the 1-per-address rule instead.
    const QString v6 = QStringLiteral("2606:4700::5");
    std::vector<std::unique_ptr<UpDownClient>> seenV6;
    for (int i = 0; i < 3; ++i) {
        auto c = std::make_unique<UpDownClient>();
        setupClient(*c, v6, static_cast<uint8>(0xD0 + i), static_cast<uint16>(6000 + i));
        clientList.addTrackClient(c.get());
        seenV6.push_back(std::move(c));
    }
    QCOMPARE(clientList.clientsFromIP(Address::fromString(v6)), 3);

    UpDownClient v6client;
    setupClient(v6client, v6, 0xE0, 6003);
    QVERIFY(queue.addClientToQueue(&v6client));
}

// emule-qt#150: a free line and only LowID peers waiting. MFC leaves the slots empty
// until one re-asks; the best one we can reach by callback is now dialled and holds the
// slot in Connecting. One without any route is never picked.
void tst_UploadQueue::lowIdCallbackSlot_whenLineHasRoom()
{
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);   // unlimited: the line always has room
    thePrefs.setMaxGraphUploadRate(0);
    const uint16 oldUdp = thePrefs.udpPort();
    const auto restoreUdp = qScopeGuard([&] { thePrefs.setUdpPort(oldUdp); });
    thePrefs.setUdpPort(4672);

    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    GlobalSharedFileList sharedGuard(&sharedFiles);
    uint8 fileHash[16];
    std::memset(fileHash, 0x78, sizeof(fileHash));
    auto* file = new KnownFile();
    file->setFileHash(fileHash);
    file->setFileName(QStringLiteral("shared.bin"));
    QVERIFY(sharedFiles.safeAddKFile(file));

    UploadQueue queue;
    GlobalUploadQueue queueGuard(&queue);

    const auto lowId = [&](UpDownClient& c, const QString& ip, uint8 hashByte, ClientCredits& cr) {
        setupClient(c, ip, hashByte, 4000);
        c.setUserIDHybrid(5);   // LowID
        c.setCredits(&cr);
        c.setUploadFileID(file);
        c.setReqUpFileId(fileHash);
        c.restoreWaitStartTime(SEC2MS(60));
    };
    uint8 h1[16]{};
    std::memset(h1, 0xC1, sizeof(h1));
    uint8 h2[16]{};
    std::memset(h2, 0xC2, sizeof(h2));
    ClientCredits cr1(h1);
    ClientCredits cr2(h2);
    UpDownClient noRoute;
    lowId(noRoute, QStringLiteral("172.31.0.2"), 0xC1, cr1);
    UpDownClient viaUdp;
    lowId(viaUdp, QStringLiteral("172.31.0.3"), 0xC2, cr2);
    viaUdp.setConnectAddress(Address::fromString(QStringLiteral("172.31.0.3")));
    viaUdp.setKadPort(4672);
    viaUdp.setDirectUDPCallbackSupport(true);
    viaUdp.restoreWaitStartTime(SEC2MS(30));   // scores below noRoute: the route decides

    QVERIFY(!noRoute.canCallBackForSlot());
    QVERIFY(viaUdp.canCallBackForSlot());
    QVERIFY(noRoute.score(false) > viaUdp.score(false));
    QVERIFY(queue.addClientToQueue(&noRoute));
    QVERIFY(queue.addClientToQueue(&viaUdp));
    QCOMPARE(queue.waitingUserCount(), 2);

    // the line must have had room for kUnderfillMs first
    queue.process();
    QCOMPARE(queue.uploadQueueLength(), 0);
    QTest::qWait(UploadQueue::kUnderfillMs + 100);
    queue.process();
    QCOMPARE(queue.uploadQueueLength(), 1);
    QVERIFY(queue.isDownloading(&viaUdp));
    QCOMPARE(viaUdp.uploadState(), UploadState::Connecting);
    QCOMPARE(queue.waitingUserCount(), 1);   // noRoute still waits

    // It never calls in: back on the waiting list, rank kept, object kept
    const uint64 waitStart = viaUdp.waitStartTime();
    QVERIFY(!viaUdp.disconnected(QStringLiteral("Connection try timeout")));
    QCOMPARE(queue.uploadQueueLength(), 0);
    QCOMPARE(queue.waitingUserCount(), 2);
    QCOMPARE(viaUdp.uploadState(), UploadState::OnUploadQueue);
    QCOMPARE(viaUdp.waitStartTime(), waitStart);

    // ...and is not asked again while its route info is stale
    QTest::qWait(UploadQueue::kCallbackSlotMs + 100);
    queue.process();
    QCOMPARE(queue.uploadQueueLength(), 0);

    // until it asks us itself: a fresh hello clears the mark. A real re-ask comes on a
    // live socket; without one the add-next-connect shortcut would dial it here instead.
    viaUdp.setAddNextConnect(false);
    QVERIFY(queue.addClientToQueue(&viaUdp));
    QTest::qWait(UploadQueue::kCallbackSlotMs + 100);
    queue.process();
    QVERIFY(queue.isDownloading(&viaUdp));
    QCOMPARE(viaUdp.uploadState(), UploadState::Connecting);

    queue.removeFromUploadQueue(&viaUdp);
    queue.removeFromWaitingQueue(&noRoute);
}

// With separateIPv6Queue on and clients of both families waiting, each freed slot goes
// to the family that did NOT get the previous one. Without it the higher-scoring family
// wins every slot, which is how a small IPv6 population gets starved indefinitely.
//
// score() needs real scaffolding to be non-zero (shared upload file + credits carrying a
// wait start time), otherwise every candidate scores 0 and nobody is ever selected.
void tst_UploadQueue::slotAssignment_alternatesBetweenFamilies()
{
    const auto restoreSeparate = qScopeGuard([] { thePrefs.setSeparateIPv6Queue(false); });   // the default
    KnownFileList knownFiles;
    SharedFileList sharedFiles(&knownFiles);
    GlobalSharedFileList sharedGuard(&sharedFiles);

    uint8 fileHash[16];
    std::memset(fileHash, 0x77, sizeof(fileHash));
    auto* file = new KnownFile();
    file->setFileHash(fileHash);
    file->setFileName(QStringLiteral("shared.bin"));
    QVERIFY(sharedFiles.safeAddKFile(file));

    // Runs one full scenario and reports the family of each promotion, in order.
    const auto runScenario = [&](bool separateQueue) {
        thePrefs.setSeparateIPv6Queue(separateQueue);

        UploadQueue queue;
        qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");

        // Close addClientToQueue()'s empty-queue fast path, or the first real client would
        // be promoted on the spot and selection would have nothing to choose between.
        //
        // One unpromotable peer does it, and unlike a filler that takes a real slot it
        // leaves every slot free for the clients under test: Low-ID with no socket and no
        // callback route, so addUpNextClient() declines to promote it and
        // findBestClientInQueue() skips it, and it simply sits on the waiting list.
        UpDownClient blocker;
        setupClient(blocker, QStringLiteral("172.31.0.1"), 0xF1, 4000);
        blocker.setUserIDHybrid(0);
        queue.addClientToQueue(&blocker);
        if (queue.waitingUserCount() != 1)
            return std::vector<bool>{};

        std::vector<std::unique_ptr<UpDownClient>> clients;
        std::vector<std::unique_ptr<ClientCredits>> credits;

        // Two of each family, the IPv4 pair queued first so it accrues the longer wait
        // and the higher score. On plain score ordering both v4 clients are promoted
        // before either v6 one — which is exactly what the pref is meant to change.
        const QStringList addrs = {
            QStringLiteral("10.20.30.40"), QStringLiteral("10.20.30.41"),
            QStringLiteral("2606:4700::1"), QStringLiteral("2606:4700::2"),
        };
        for (int i = 0; i < addrs.size(); ++i) {
            auto c = std::make_unique<UpDownClient>();
            setupClient(*c, addrs.at(i), static_cast<uint8>(0x10 + i),
                        static_cast<uint16>(4662 + i));
            // A HighID: findBestClientInQueue only considers a low-ID client when it has
            // a live socket, and these have none. A dual-stack peer connected to us over
            // IPv6 still carries its IPv4 HighID, so this holds for the v6 pair too.
            c->setUserIDHybrid(0x0A141E28u + static_cast<uint32>(i));

            uint8 credHash[16]{};
            std::memset(credHash, static_cast<uint8>(0x10 + i), sizeof(credHash));
            auto cr = std::make_unique<ClientCredits>(credHash);
            c->setCredits(cr.get());
            c->setUploadFileID(file);
            c->setReqUpFileId(fileHash);
            // Backdated rather than setWaitStartTime(), which means "now": score() applies
            // MFC's filePrioAsNumber()/10 to a base measured in milliseconds, so a client
            // that started waiting this instant scores a fraction and truncates to 0 — and
            // findBestClientInQueue() never selects a zero. Descending, so the IPv4 pair
            // still carries the longer wait and the higher score.
            c->restoreWaitStartTime(SEC2MS(60) - static_cast<uint32>(i) * 1000u);

            credits.push_back(std::move(cr));
            clients.push_back(std::move(c));
        }

        std::vector<bool> promotedV6;
        // Every client must actually score above zero, or selection can't run at all.
        for (const auto& c : clients) {
            if (c->score(false) == 0)
                return promotedV6;   // caller's QVERIFY on the size will report this
        }

        for (const auto& c : clients)
            queue.addClientToQueue(c.get());
        if (queue.waitingUserCount() != static_cast<int>(clients.size()) + 1)
            return promotedV6;

        // forceNewClient() throttles promotions to one per second while the slots stay
        // occupied, so each pass has to wait the throttle out.
        QSignalSpy startedSpy(&queue, &UploadQueue::uploadStarted);
        for (size_t i = 0; i < clients.size() && promotedV6.size() < clients.size(); ++i) {
            QTest::qWait(1100);
            const auto before = startedSpy.count();
            queue.process();
            for (auto j = before; j < startedSpy.count(); ++j) {
                if (auto* c = startedSpy.at(j).at(0).value<eMule::UpDownClient*>())
                    promotedV6.push_back(c->isIPv6Connection());
            }
        }
        return promotedV6;
    };

    // --- Pref ON: families alternate ---
    const std::vector<bool> withPref = runScenario(true);
    QVERIFY2(withPref.size() >= 3, "expected at least three promotions to observe alternation");

    // Consecutive promotions must not come from the same family while both are waiting.
    // The tail may repeat once one family is exhausted — that is the no-wasted-slot rule.
    for (size_t i = 1; i < std::min(withPref.size(), size_t{3}); ++i) {
        QVERIFY2(withPref[i] != withPref[i - 1],
                 qPrintable(QStringLiteral("promotion %1 repeated family %2")
                                .arg(i).arg(withPref[i] ? "v6" : "v4")));
    }

    // --- Pref OFF: plain score ordering, so the longer-waiting v4 pair goes first ---
    // This is what makes the assertion above meaningful rather than vacuous: the same
    // scenario must produce a different, non-alternating order.
    const std::vector<bool> withoutPref = runScenario(false);
    QVERIFY(withoutPref.size() >= 3);
    QVERIFY2(withoutPref[0] == withoutPref[1],
             "with the pref off the two highest-scoring clients share a family, "
             "so alternation must not happen");
    QVERIFY(withoutPref != withPref);

}

// The upload-side send point for a queued OP_CHANGE_CLIENT_IP: findBestClientInQueue()
// walks the waiting list anyway, so telling those peers our new IPv6 costs no extra
// wakeup. Two things are pinned here — that the walk really does flush, and that a client
// purged as stale is skipped, because the purge `continue`s above the flush.
void tst_UploadQueue::process_flushesPendingIPChangeForWaitingClients()
{
    IPv6AdvertiseGuard guard;
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);

    UploadQueue queue;   // deliberately no shared file list — the noFile purge stays off

    // Occupy the free slots, or addClientToQueue promotes directly and nothing ever
    // reaches the waiting list. Same trick as slotAssignment_alternatesBetweenFamilies.
    UpDownClient filler1, filler2;
    setupClient(filler1, QStringLiteral("172.31.0.1"), 0xF1, 4000);
    setupClient(filler2, QStringLiteral("172.31.0.2"), 0xF2, 4001);
    QVERIFY(queue.addClientToQueue(&filler1));
    QVERIFY(queue.addClientToQueue(&filler2));

    QTcpServer freshServer;
    UpDownClient fresh;
    setupClient(fresh, QStringLiteral("10.20.30.40"), 0x21, 4662);
    QTcpSocket* freshPeer = wireLoopbackSocket(freshServer, fresh);
    QVERIFY(freshPeer != nullptr);
    feedIPv6CapableHello(fresh, 0x21);

    QTcpServer staleServer;
    UpDownClient stale;
    setupClient(stale, QStringLiteral("10.20.30.41"), 0x22, 4663);
    QTcpSocket* stalePeer = wireLoopbackSocket(staleServer, stale);
    QVERIFY(stalePeer != nullptr);
    feedIPv6CapableHello(stale, 0x22);

    QVERIFY(queue.addClientToQueue(&fresh));
    QVERIFY(queue.addClientToQueue(&stale));
    QCOMPARE(queue.waitingUserCount(), 2);

    // addClientToQueue stamps lastUpRequest, so the purge has to be armed afterwards.
    stale.setLastUpRequest(0);

    // Drain the ranking info both peers were sent when they queued up.
    QCoreApplication::processEvents();
    freshPeer->readAll();
    stalePeer->readAll();

    fresh.markSendIPPending();
    stale.markSendIPPending();

    QTest::qWait(1100);          // forceNewClient() throttles promotions to one per second
    queue.process();

    QDeadlineTimer deadline(2000);
    while (freshPeer->bytesAvailable() < 22 && !deadline.hasExpired()) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        freshPeer->waitForReadyRead(10);
    }
    const QByteArray raw = freshPeer->readAll();
    QVERIFY2(raw.size() >= 22, "the waiting client was walked but never told our new IPv6");
    // First frame only: a client that also wins the slot is sent OP_ACCEPTUPLOADREQ right
    // after, and the IP change is what has to come out of the walk itself.
    QCOMPARE(static_cast<uint8>(raw[0]), static_cast<uint8>(OP_EDONKEYPROT));
    QCOMPARE(static_cast<uint8>(raw[5]), static_cast<uint8>(OP_CHANGE_CLIENT_IP));

    // The purge `continue`s above the flush, so the stale client's flag is still armed —
    // it was never even offered the notice — and nothing reached its socket.
    QVERIFY2(stale.sendIPPending(), "a purged client must be skipped before the flush");
    QVERIFY(!waitForBytes(stalePeer, 1, 300));

    // The stale client left the queue; the fresh one is still on it. Neither is promoted —
    // with no credits and no upload file it scores 0 — which is the point: the flush comes
    // out of the walk itself, not out of winning the slot.
    QCOMPARE(queue.waitingUserCount(), 1);

    fresh.setSocket(nullptr);
    stale.setSocket(nullptr);
    freshPeer->close();
    stalePeer->close();
    QCoreApplication::processEvents();
}

// The timer purge: a waiter silent for MAX_PURGEQUEUETIME leaves the queue without a slot
// decision; one heard from just inside the hour stays.
void tst_UploadQueue::purgeStaleWaiters_dropsSilentWaitersOnly()
{
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);

    UploadQueue queue;   // no shared file list — the noFile purge stays off

    // occupy the free slots so the next two land on the waiting list
    UpDownClient filler1, filler2;
    setupClient(filler1, QStringLiteral("172.31.0.1"), 0xF1, 4000);
    setupClient(filler2, QStringLiteral("172.31.0.2"), 0xF2, 4001);
    QVERIFY(queue.addClientToQueue(&filler1));
    QVERIFY(queue.addClientToQueue(&filler2));

    UpDownClient fresh, stale;
    setupClient(fresh, QStringLiteral("10.20.30.40"), 0x21, 4662);
    setupClient(stale, QStringLiteral("10.20.30.41"), 0x22, 4663);
    QVERIFY(queue.addClientToQueue(&fresh));
    QVERIFY(queue.addClientToQueue(&stale));
    QCOMPARE(queue.waitingUserCount(), 2);

    const uint64 now = getTickCount() + MAX_PURGEQUEUETIME;   // room to step back an hour
    fresh.setLastUpRequest(now - MAX_PURGEQUEUETIME + 1);
    stale.setLastUpRequest(now - MAX_PURGEQUEUETIME);

    queue.purgeStaleWaiters(now);

    QCOMPARE(queue.waitingUserCount(), 1);
    QVERIFY(queue.isOnUploadQueue(&fresh));
    QVERIFY(!queue.isOnUploadQueue(&stale));
    QCOMPARE(stale.uploadState(), UploadState::None);
}

// ed3k §14.4 MUST: a dual peer queued / served on ed3k loses its eD2K slot and place and
// gets no new one
void tst_UploadQueue::ed3kPeer_servedOverEd3kOnly()
{
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);
    UploadQueue queue;

    UpDownClient slotPeer, filler;
    setupClient(slotPeer, QStringLiteral("172.31.0.1"), 0xF1, 4000);
    setupClient(filler, QStringLiteral("172.31.0.2"), 0xF2, 4001);
    QVERIFY(queue.addClientToQueue(&slotPeer));
    QVERIFY(queue.addClientToQueue(&filler));
    QVERIFY(queue.isDownloading(&slotPeer));

    UpDownClient waiter, plain, latecomer;
    setupClient(waiter, QStringLiteral("10.20.30.40"), 0x21, 4662);
    setupClient(plain, QStringLiteral("10.20.30.41"), 0x22, 4663);
    setupClient(latecomer, QStringLiteral("10.20.30.42"), 0x23, 4664);
    QVERIFY(queue.addClientToQueue(&waiter));
    QVERIFY(queue.addClientToQueue(&plain));

    const auto prev = theApp.isEd3kUploadPeer;
    theApp.isEd3kUploadPeer = [](const uint8* hash, const uint8*, std::span<const Address>) {
        return hash[0] == 0xF1 || hash[0] == 0x21 || hash[0] == 0x23;
    };
    queue.dropSlotsServedOverEd3k();
    queue.purgeStaleWaiters(getTickCount());
    const bool latecomerAdded = queue.addClientToQueue(&latecomer);
    theApp.isEd3kUploadPeer = prev;

    QVERIFY(!queue.isDownloading(&slotPeer));
    QVERIFY(queue.isDownloading(&filler));
    QVERIFY(!queue.isOnUploadQueue(&waiter));
    QVERIFY(queue.isOnUploadQueue(&plain));
    QVERIFY(!latecomerAdded);
    QVERIFY(!queue.isOnUploadQueue(&latecomer));
}

// §14.4 without derived hash: the hook gets the peer's public addresses only, a LAN one none
void tst_UploadQueue::ed3kPeer_addressFallbackPublicOnly()
{
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);
    UploadQueue queue;

    UpDownClient pub, lan;
    setupClient(pub, QStringLiteral("93.184.216.34"), 0x31, 4662);
    setupClient(lan, QStringLiteral("10.20.30.50"), 0x32, 4663);
    const Address queuedOnEd3k = Address::fromString(QStringLiteral("93.184.216.34"));

    std::vector<Address> lanSeen{Address::fromString(QStringLiteral("1.2.3.4"))};
    const auto prev = theApp.isEd3kUploadPeer;
    theApp.isEd3kUploadPeer = [&](const uint8* hash, const uint8*, std::span<const Address> addrs) {
        if (hash && hash[0] == 0x32)
            lanSeen.assign(addrs.begin(), addrs.end());
        return std::ranges::find(addrs, queuedOnEd3k) != addrs.end();
    };
    const bool pubAdded = queue.addClientToQueue(&pub);
    const bool lanAdded = queue.addClientToQueue(&lan);
    theApp.isEd3kUploadPeer = prev;

    QVERIFY(!pubAdded);
    QVERIFY(!queue.isOnUploadQueue(&pub));
    QVERIFY(lanAdded);
    QVERIFY(queue.isOnUploadQueue(&lan) || queue.isDownloading(&lan));
    QVERIFY(lanSeen.empty());
}

// ---------------------------------------------------------------------------
// UploadState::Connecting lifecycle
// ---------------------------------------------------------------------------

void tst_UploadQueue::connectingSlot_activatedByHandshake()
{
    // The bug this pins: addUpNextClient() puts a client that still has to be dialled
    // into UploadState::Connecting AND onto the uploading list, but nothing ever moved
    // it on to Uploading. The peer was never sent OP_ACCEPTUPLOADREQ, never started
    // downloading, and the slot stayed occupied for the life of the client.
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);

    UploadQueue queue;
    GlobalUploadQueue queueGuard(&queue);   // block (b) resolves the queue through theApp

    UpDownClient client;
    setupClient(client, QStringLiteral("10.0.0.1"), 0x11);

    // An empty waiting queue promotes straight to a slot; with no socket, that promotion
    // takes addUpNextClient()'s "must connect first" branch.
    QVERIFY(queue.addClientToQueue(&client));
    QCOMPARE(client.uploadState(), UploadState::Connecting);
    QVERIFY2(queue.isDownloading(&client),
             "the slot is granted up-front; that is what makes it a leak if never activated");

    client.onHandshakeCompleted();

    QCOMPARE(client.uploadState(), UploadState::Uploading);

    queue.removeFromUploadQueue(&client);
}

void tst_UploadQueue::connectingSlot_registersWithThrottler()
{
    // The socket of a dialled slot only exists after tryToConnect(). Reading it before
    // the dial left it out of the throttler's standard list — the only place file data
    // is sent from — so the peer got its accept and then nothing.
    // MFC UploadQueue.cpp:170 reads GetFileUploadSocket() after TryToConnect().
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);

    UploadBandwidthThrottler throttler;   // never started: only the list is looked at
    theApp.uploadBandwidthThrottler = &throttler;   // ~EMSocket deregisters through this
    const auto restoreThrottler = qScopeGuard([] { theApp.uploadBandwidthThrottler = nullptr; });

    {
        UploadQueue queue;
        GlobalUploadQueue queueGuard(&queue);
        queue.setThrottler(&throttler);

        UpDownClient client;
        setupClient(client, QStringLiteral("10.0.0.1"), 0x13);

        QVERIFY(queue.addClientToQueue(&client));
        QCOMPARE(client.uploadState(), UploadState::Connecting);
        QVERIFY(client.getFileUploadSocket() != nullptr);
        QCOMPARE(throttler.standardListSize(), 1);

        queue.removeFromUploadQueue(&client);
        QCOMPARE(throttler.standardListSize(), 0);
    }
}

void tst_UploadQueue::connectingSlot_notGrantedASlot_staysConnecting()
{
    // The UploadQueue::isDownloading() guard is load-bearing: without it any client that
    // happened to be in Connecting would promote itself to Uploading on handshake,
    // bypassing the queue entirely. MFC guards the same way (BaseClient.cpp:1558).
    UploadQueue queue;
    GlobalUploadQueue queueGuard(&queue);

    UpDownClient client;
    setupClient(client, QStringLiteral("10.0.0.2"), 0x22);
    client.setUploadState(UploadState::Connecting);
    QVERIFY(!queue.isDownloading(&client));   // never granted a slot

    client.onHandshakeCompleted();

    QCOMPARE(client.uploadState(), UploadState::Connecting);
}

void tst_UploadQueue::connectingSlot_releasedOnDisconnect()
{
    // ...and a connect that never completes has to give the slot back, or making
    // Connecting a consumed state just moves the leak. MFC BaseClient.cpp:1118-1120
    // removes for Connecting as well as Uploading.
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);

    UploadQueue queue;
    GlobalUploadQueue queueGuard(&queue);

    UpDownClient client;
    setupClient(client, QStringLiteral("10.0.0.3"), 0x33);

    QVERIFY(queue.addClientToQueue(&client));
    QCOMPARE(client.uploadState(), UploadState::Connecting);
    QCOMPARE(queue.uploadQueueLength(), 1);

    client.disconnected(QStringLiteral("connect timed out"));

    QCOMPARE(client.uploadState(), UploadState::None);
    QVERIFY2(!queue.isDownloading(&client), "a failed connect must release the upload slot");
    QCOMPARE(queue.uploadQueueLength(), 0);

    theApp.uploadQueue = nullptr;
    theApp.clientList = nullptr;
}

// ---------------------------------------------------------------------------
// Slot gating — acceptNewClient
//
// Every slot below drives a fresh, EMPTY UploadQueue, which pins
// targetClientDataRate(false) == 3072 and (true) == 2304 (the `openSlots <= 3` branch of
// UploadQueue.cpp:139-150). All the expected slot counts are computed from that pair, so
// the first test asserts it explicitly rather than leaving it implicit everywhere else.
//
// The slot count and the datarate are passed in rather than built up on the queue: the
// datarate only moves when real bytes flow through the throttler, and with m_datarate == 0
// the `curUploadSlots >= datarate / minTgtRate` gate short-circuits before any of the
// interesting logic. That is why the parameterised overload exists — MFC has it too
// (srchybrid/UploadQueue.h:99).
// ---------------------------------------------------------------------------

void tst_UploadQueue::acceptNewClient_slotFloorAndCeiling()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);            // unlimited
    thePrefs.setMaxGraphUploadRate(0);

    UploadQueue queue;
    QCOMPARE(queue.targetClientDataRate(false), 3072u);
    QCOMPARE(queue.targetClientDataRate(true), 2304u);

    // Below max(MIN_UP_CLIENTS_ALLOWED, 4) nothing else is consulted — not even a zero
    // datarate, which every gate below the floor would refuse.
    QVERIFY(queue.acceptNewClient(3, 0));

    // ...and at MAX_UP_CLIENTS_ALLOWED nothing rescues it, however much headroom there is.
    QVERIFY(!queue.acceptNewClient(MAX_UP_CLIENTS_ALLOWED, 10'000'000));
}

// Report 25: MFC's floor of 4 slots is more than a low cap carries; up to 16 KB/s it is 3
void tst_UploadQueue::acceptNewClient_lowCapFloorIsThree()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxGraphUploadRate(0);
    UploadQueue queue;

    // datarate 0: only the floor lets a slot through
    thePrefs.setMaxUpload(12);
    QVERIFY(queue.acceptNewClient(2, 0));
    QVERIFY(!queue.acceptNewClient(3, 0));
    thePrefs.setMaxUpload(UploadQueue::kLowCapMaxKB);
    QVERIFY(!queue.acceptNewClient(3, 0));
    thePrefs.setMaxUpload(UploadQueue::kLowCapMaxKB + 1);
    QVERIFY(queue.acceptNewClient(3, 0));
    QVERIFY(!queue.acceptNewClient(4, 0));
}

// The one extra slot lowID users get: they are skipped when it was actually their turn,
// so the gate is re-asked with one slot discounted. MFC srchybrid/UploadQueue.cpp:388-391.
// ed3k's slots on the same line count with ours: at the floor with them, no new slot.
void tst_UploadQueue::acceptNewClient_countsForeignSlots()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(250);
    thePrefs.setMaxGraphUploadRate(0);

    UploadQueue queue;
    QCOMPARE(queue.uploadQueueLength(), 0);
    QVERIFY(queue.acceptNewClient(false));   // under the floor
    queue.setForeignSlots(4);
    QCOMPARE(queue.foreignSlots(), 4);
    QVERIFY(!queue.acceptNewClient(false));  // at the floor with ed3k's, datarate 0
    queue.setForeignSlots(-3);
    QCOMPARE(queue.foreignSlots(), 0);
    QVERIFY(queue.acceptNewClient(false));
}

void tst_UploadQueue::acceptNewClient_lowIdGetsOneExtraSlot()
{
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(250);          // 83-slot ladder, so promotion is not what blocks
    thePrefs.setMaxGraphUploadRate(0);

    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);

    UploadQueue queue;
    GlobalUploadQueue queueGuard(&queue);

    // Fill the uploading list to exactly the floor. Each client is socketless, so it lands
    // in UploadState::Connecting and stays on the list as long as process() is not called.
    UpDownClient clients[4];
    for (int i = 0; i < 4; ++i) {
        setupClient(clients[i], QStringLiteral("10.40.0.%1").arg(i + 1),
                    static_cast<uint8>(0xA0 + i));
        // forceNewClient() throttles promotions to one per second once the first two free
        // slots are gone, so promotions 3 and 4 have to wait it out.
        if (i >= 2)
            QTest::qWait(1100);
        QVERIFY(queue.addClientToQueue(&clients[i]));
    }
    QCOMPARE(queue.uploadQueueLength(), 4);

    // At the floor the real datarate (still 0) refuses another slot...
    QVERIFY(!queue.acceptNewClient(false));
    // ...but discounting the lowID slot drops the count back under the floor.
    QVERIFY(queue.acceptNewClient(true));

    for (auto& c : clients)
        queue.removeFromUploadQueue(&c);
}

void tst_UploadQueue::acceptNewClient_datarateGate()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);            // UNLIMITED — skips the cap gate below it
    thePrefs.setMaxGraphUploadRate(0);   // ...and the tail clause

    UploadQueue queue;

    // minTgtRate is 2304 B/s, so the measured datarate has to buy strictly more than the
    // slots already open. Exactly ten slots' worth is not enough for an eleventh.
    QVERIFY(!queue.acceptNewClient(10, 10 * 2304));
    QVERIFY(queue.acceptNewClient(10, 11 * 2304));
}

void tst_UploadQueue::acceptNewClient_finiteLimitFromPrefs()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(30);
    thePrefs.setMaxGraphUploadRate(0);

    UploadQueue queue;

    // 30 KB/s at 3072 B/s per client = 10 slots. The datarate is far above what the gate
    // above needs (10'000'000 / 2304 = 4340 slots), so this pins the cap gate alone.
    QVERIFY(!queue.acceptNewClient(10, 10'000'000));
    QVERIFY(queue.acceptNewClient(9, 10'000'000));
}

// Regression pin for the maxUpload sentinel fix. eMuleQt stores "no limit" as a raw 0;
// reading that instead of maxUploadLimit()'s UNLIMITED turned this gate into
// `curUploadSlots >= 0`, hard-capping an unlimited upload at 4 slots.
void tst_UploadQueue::acceptNewClient_unlimitedSkipsTheLimitGate()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);
    thePrefs.setMaxGraphUploadRate(0);

    UploadQueue queue;
    QVERIFY2(queue.acceptNewClient(100, 10'000'000),
             "an unlimited upload limit must skip the cap gate, not derive a zero cap");
}

// The tail clause restored from MFC srchybrid/UploadQueue.cpp:413-416: unlimited is still
// bounded by the configured line capacity. eMuleQt had dropped it for a bare `return true`.
void tst_UploadQueue::acceptNewClient_unlimitedCappedByGraphUploadRate()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);
    thePrefs.setMaxGraphUploadRate(250);

    UploadQueue queue;

    // 250 KB/s at 3072 B/s per client = 83 slots.
    QVERIFY(!queue.acceptNewClient(83, 10'000'000));
    QVERIFY(queue.acceptNewClient(82, 10'000'000));

    // 0 means "line capacity unknown" here — MFC uses UNLIMITED for that state and falls
    // back to an estimate, but there is no maxGraphUploadRateEstimated in this port, so 0
    // simply lifts the cap.
    thePrefs.setMaxGraphUploadRate(0);
    QVERIFY(queue.acceptNewClient(100, 10'000'000));
}

// ...and the mirror image: the tail clause only ever binds an UNLIMITED cap, because a
// finite one has already been enforced by the gate above it. Capping it again by the line
// capacity would cap it twice.
//
// Written USS-off deliberately, even though it is the USS case that motivates it. With USS
// on the cap is getUpload()/1024, which cannot reach UINT32_MAX, so `maxSpeed != UNLIMITED`
// is *always* true there and the tail clause can never bind — which in turn makes that
// clause's `|| thePrefs.dynUpEnabled()` disjunct unreachable. The same holds in MFC
// (srchybrid/UploadQueue.cpp:405,414); the disjunct is kept for fidelity, not for effect.
// A USS-on version of this test would assert a value that two independent disjuncts both
// produce, so no change to the clause could ever fail it.
void tst_UploadQueue::acceptNewClient_finiteLimitIgnoresGraphUploadRate()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(300);          // finite → 100 slots
    thePrefs.setMaxGraphUploadRate(1);   // 1 KB/s → 0 slots, if it were applied as well

    UploadQueue queue;
    QVERIFY(queue.acceptNewClient(50, 10'000'000));
    QVERIFY(!queue.acceptNewClient(100, 10'000'000));   // still capped by its own limit
}

// ---------------------------------------------------------------------------
// ...the same gate with USS enabled, where the cap comes from the finder instead.
//
// Not covered, and not coverable here: forceNewClient()'s USS veto
// (`!theApp.lastCommonRouteFinder->acceptNewClient()`). That flag is only cleared inside
// the active ping loop (LastCommonRouteFinder.cpp:487), which needs a real route to
// traceroute and ping; faking it would mean making the finder's accessors virtual.
// ---------------------------------------------------------------------------

void tst_UploadQueue::acceptNewClient_ussSuppliesTheLimit()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(true);
    thePrefs.setMaxGraphUploadRate(0);

    UploadQueue queue;

    // Prefs would allow 1000 KB/s → 333 slots. The finder says 30 KB/s → 10.
    thePrefs.setMaxUpload(1000);
    LastCommonRouteFinder slow;
    QVERIFY(startFinderReporting(slow, 30));
    theApp.lastCommonRouteFinder = &slow;

    QVERIFY2(!queue.acceptNewClient(10, 10'000'000),
             "with USS on the finder's limit must win, not the (larger) prefs limit");
    QVERIFY(queue.acceptNewClient(9, 10'000'000));

    // ...and the other way round, so neither direction can pass by accident: prefs would
    // allow only 3 slots, the finder 100.
    thePrefs.setMaxUpload(10);
    LastCommonRouteFinder fast;
    QVERIFY(startFinderReporting(fast, 300));
    theApp.lastCommonRouteFinder = &fast;

    QVERIFY2(queue.acceptNewClient(50, 10'000'000),
             "with USS on the finder's limit must win, not the (smaller) prefs limit");
}

void tst_UploadQueue::acceptNewClient_ussWithNoMeasurementBlocks()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(true);
    thePrefs.setMaxUpload(0);            // would be UNLIMITED if prefs were consulted
    thePrefs.setMaxGraphUploadRate(0);

    LastCommonRouteFinder idle;          // never started, so nothing was ever published
    QCOMPARE(idle.getUpload(), 0u);
    theApp.lastCommonRouteFinder = &idle;

    UploadQueue queue;

    // USS on with nothing measured yet is a cap of 0 KB/s, and that blocks every slot
    // above the floor. Deliberately distinct from the unlimited case above: maxUpload is
    // 0 in both, but with USS on the prefs value is never read.
    QVERIFY(!queue.acceptNewClient(10, 10'000'000));
    QVERIFY(queue.acceptNewClient(3, 10'000'000));   // the floor still wins
}

// eMuleQt null-checks the finder where MFC dereferences it unconditionally
// (srchybrid/UploadQueue.cpp:405). Anything driving the queue without a CoreSession — this
// test binary included — takes that path.
void tst_UploadQueue::acceptNewClient_ussWithoutFinderFallsBackToPrefs()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(true);
    thePrefs.setMaxUpload(30);
    thePrefs.setMaxGraphUploadRate(0);
    theApp.lastCommonRouteFinder = nullptr;

    UploadQueue queue;

    // Same 10-slot cap as acceptNewClient_finiteLimitFromPrefs: the prefs limit was used.
    QVERIFY(!queue.acceptNewClient(10, 10'000'000));
    QVERIFY(queue.acceptNewClient(9, 10'000'000));
}

// ---------------------------------------------------------------------------
// Slot gating — the forceNewClient ladder
//
// Same empty-queue setup as above, so upPerClient starts at targetClientDataRate(false)
// == 3072 everywhere. The divisors (/20, /30, /43) and the MIN_UP_CLIENTS_ALLOWED+5/+4/+3
// floors are the deliberate "eMule 2026 bandwidth" divergence; MFC has one /43 tier and
// stops at +3, so these numbers cannot be checked against srchybrid — they are pinned here
// so a later edit to the ladder has to be a deliberate one.
// ---------------------------------------------------------------------------

void tst_UploadQueue::slotLadder_flatFloorsBelowTheComputedTiers()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxGraphUploadRate(0);

    UploadQueue queue;

    // With no datarate measured, none of the tier bumps apply and upPerClient stays 3072.
    // Each pair is (floor - 1) → allowed, floor → refused.
    struct { uint32 maxUploadKB; int floor; } cases[] = {
        {   9, MIN_UP_CLIENTS_ALLOWED     },   // ≤9 KB/s: the bare minimum, 2
        {  10, MIN_UP_CLIENTS_ALLOWED + 1 },   // >9:  3
        {  17, MIN_UP_CLIENTS_ALLOWED + 2 },   // >16: 4
        {  30, 10 },                           // >25: max(30*1024/3072, 5)  = 10
        { 150, 50 },                           // >100: max(150*1024/3072, 6) = 50
    };

    for (const auto& c : cases) {
        thePrefs.setMaxUpload(c.maxUploadKB);
        QVERIFY2(queue.slotLadderAllows(c.floor - 1, 0),
                 qPrintable(QStringLiteral("%1 KB/s should justify %2 slots")
                                .arg(c.maxUploadKB).arg(c.floor)));
        QVERIFY2(!queue.slotLadderAllows(c.floor, 0),
                 qPrintable(QStringLiteral("%1 KB/s should stop at %2 slots")
                                .arg(c.maxUploadKB).arg(c.floor)));
    }
}

// The three upPerClient divisors. Each case is chosen so the two divisors it is NOT using
// would give a different answer at the asserted boundary, so a mis-tiered edit fails here.
void tst_UploadQueue::slotLadder_computedTiersScaleWithDatarate()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxGraphUploadRate(0);

    UploadQueue queue;

    // >49 KB/s → /43. upPerClient = 3072 + 430'000/43 = 13'072;
    //   max(60*1024 / 13'072, 5) = max(4, 5) = 5.   (Without the bump it would be 20.)
    thePrefs.setMaxUpload(60);
    QVERIFY(queue.slotLadderAllows(4, 430'000));
    QVERIFY(!queue.slotLadderAllows(5, 430'000));

    // >200 KB/s → /30. upPerClient = 3072 + 300'000/30 = 13'072;
    //   max(300*1024 / 13'072, 7) = 23.   (/43 would give 30, /20 would give 17.)
    thePrefs.setMaxUpload(300);
    QVERIFY(queue.slotLadderAllows(22, 300'000));
    QVERIFY(!queue.slotLadderAllows(23, 300'000));

    // >500 KB/s → /20. upPerClient = 3072 + 205'000/20 = 13'322;
    //   max(600*1024 / 13'322, 7) = 46.   (/30 would give 62.)
    thePrefs.setMaxUpload(600);
    QVERIFY(queue.slotLadderAllows(45, 205'000));
    QVERIFY(!queue.slotLadderAllows(46, 205'000));
}

void tst_UploadQueue::slotLadder_upPerClientCappedAtMaxDatarate()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxGraphUploadRate(0);
    thePrefs.setMaxUpload(2000);

    UploadQueue queue;

    // 3072 + 4'000'000/20 = 203'072, which is above UPLOAD_CLIENT_MAXDATARATE and so gets
    // clamped to 131'072 — raising the ladder from max(2'048'000/203'072, 7) = 10 slots to
    // max(2'048'000/131'072, 7) = 15. Slot 12 is inside that gap, so it only passes if the
    // clamp is applied.
    QCOMPARE(uint32(UPLOAD_CLIENT_MAXDATARATE), 131'072u);
    QVERIFY2(queue.slotLadderAllows(12, 4'000'000),
             "upPerClient must be clamped at UPLOAD_CLIENT_MAXDATARATE");
    QVERIFY(queue.slotLadderAllows(14, 4'000'000));
    QVERIFY(!queue.slotLadderAllows(15, 4'000'000));
}

// Second regression pin for the maxUpload sentinel fix. Unlimited takes a wholly different
// branch here — slots are derived from the measured datarate rather than from a cap. With
// the raw 0 the ladder instead fell all the way through to nMaxSlots = MIN_UP_CLIENTS_ALLOWED,
// so an unlimited upload was pinned to 2 slots.
void tst_UploadQueue::slotLadder_unlimitedUsesTheDatarateDivisor()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);
    thePrefs.setMaxGraphUploadRate(0);

    UploadQueue queue;

    // UNLIMITED is > 500, so upPerClient = 3072 + 1'000'000/20 = 53'072, and the ladder is
    // the measured datarate divided by that: 1'000'000 / 53'072 = 18.
    QVERIFY2(queue.slotLadderAllows(17, 1'000'000),
             "unlimited must derive its slot count from the datarate, not fall to the minimum");
    QVERIFY(!queue.slotLadderAllows(18, 1'000'000));
}

void tst_UploadQueue::slotTargetRate_replacesTheSlotCountFormula()
{
    SlotGateGuard guard;
    UploadQueue queue;

    thePrefs.setUploadSlotTargetRate(0);
    QCOMPARE(queue.targetClientDataRate(false), 3u * 1024u);

    thePrefs.setUploadSlotTargetRate(20);
    QCOMPARE(queue.targetClientDataRate(false), 20u * 1024u);
    QCOMPARE(queue.targetClientDataRate(true), 15u * 1024u);

    // Setter keeps 0, raises to the min; above the slider allowed (YAML), up to the overflow guard
    thePrefs.setUploadSlotTargetRate(5);
    QCOMPARE(thePrefs.uploadSlotTargetRate(), Preferences::kMinUploadSlotTargetRate);
    thePrefs.setUploadSlotTargetRate(1000);
    QCOMPARE(thePrefs.uploadSlotTargetRate(), 1000u);
    thePrefs.setUploadSlotTargetRate(UINT32_MAX);
    QCOMPARE(thePrefs.uploadSlotTargetRate(), Preferences::kMaxUploadSlotTargetRate);
}

void tst_UploadQueue::slotTargetRate_boundsTheLadderWithoutBoostOrFloors()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxGraphUploadRate(0);
    thePrefs.setMaxUpload(200);

    UploadQueue queue;

    // Automatic: 3072 + 200'000/43 = 7'723 → max(204'800 / 7'723, 6) = 26 slots.
    thePrefs.setUploadSlotTargetRate(0);
    QVERIFY(queue.slotLadderAllows(10, 200'000));

    // 20 KiB/s: 204'800 / 20'480 = 10 slots, whatever the datarate.
    thePrefs.setUploadSlotTargetRate(20);
    QVERIFY(queue.slotLadderAllows(9, 200'000));
    QVERIFY(!queue.slotLadderAllows(10, 200'000));

    // 250 KB/s at 100 per slot is 2 slots; the automatic floor there is MIN + 5.
    thePrefs.setMaxUpload(250);
    thePrefs.setUploadSlotTargetRate(100);
    QVERIFY(queue.slotLadderAllows(1, 250'000));
    QVERIFY(!queue.slotLadderAllows(2, 250'000));

    // A target above the limit still leaves MIN_UP_CLIENTS_ALLOWED.
    thePrefs.setMaxUpload(50);
    thePrefs.setUploadSlotTargetRate(256);
    QVERIFY(queue.slotLadderAllows(MIN_UP_CLIENTS_ALLOWED - 1, 50'000));
    QVERIFY(!queue.slotLadderAllows(MIN_UP_CLIENTS_ALLOWED, 50'000));

    // 256 is above UPLOAD_CLIENT_MAXDATARATE and must not be cut to it:
    // 1'024'000 / 262'144 = 3 slots (7 if clamped to 128).
    thePrefs.setMaxUpload(1000);
    QVERIFY(queue.slotLadderAllows(2, 1'000'000));
    QVERIFY(!queue.slotLadderAllows(3, 1'000'000));
}

void tst_UploadQueue::slotTargetRate_unlimitedDividesTheDatarate()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);
    thePrefs.setMaxGraphUploadRate(0);
    thePrefs.setUploadSlotTargetRate(50);

    UploadQueue queue;

    // 1'000'000 / 51'200 = 19
    QVERIFY(queue.slotLadderAllows(18, 1'000'000));
    QVERIFY(!queue.slotLadderAllows(19, 1'000'000));
}

void tst_UploadQueue::slotTargetRate_boundsAcceptNewClient()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxGraphUploadRate(1000);
    thePrefs.setMaxUpload(200);
    thePrefs.setUploadSlotTargetRate(20);

    UploadQueue queue;

    // Limit gate: 204'800 / 20'480 = 10. Datarate high enough not to be the gate.
    QVERIFY(queue.acceptNewClient(9, 1'000'000));
    QVERIFY(!queue.acceptNewClient(10, 1'000'000));

    // Datarate gate uses the 3/4 minimum: 100'000 / 15'360 = 6.
    QVERIFY(queue.acceptNewClient(5, 100'000));
    QVERIFY(!queue.acceptNewClient(6, 100'000));
}

void tst_UploadQueue::slotLadder_ussSuppliesTheLimit()
{
    SlotGateGuard guard;
    thePrefs.setDynUpEnabled(true);
    thePrefs.setMaxGraphUploadRate(0);
    thePrefs.setMaxUpload(10);           // prefs alone would allow 3 slots

    LastCommonRouteFinder finder;
    QVERIFY(startFinderReporting(finder, 300));
    theApp.lastCommonRouteFinder = &finder;

    UploadQueue queue;

    // 300 KB/s with no datarate measured: max(300*1024 / 3072, 7) = 100 slots.
    QVERIFY2(queue.slotLadderAllows(50, 0),
             "the ladder must read the finder's limit, not the (much smaller) prefs limit");
    QVERIFY(queue.slotLadderAllows(99, 0));
    QVERIFY(!queue.slotLadderAllows(100, 0));
}

// ===========================================================================
// Scoring helpers behind the soft limit
// ===========================================================================

void tst_UploadQueue::combinedPrioAndCredit_matchesMfcFormula()
{
    QueueRankEnv env;

    UpDownClient noCredits;
    noCredits.setUploadFileID(env.veryHigh());
    QVERIFY2(qFuzzyIsNull(noCredits.getCombinedFilePrioAndCredit()),
             "MFC returns 0.0f for a client with no credits (a URL client), not the bare "
             "file priority — anything else drags the queue average towards a value the "
             "client itself can never reach");

    uint8 credHash[16];
    std::memset(credHash, 0x42, sizeof(credHash));
    ClientCredits credits(credHash);

    UpDownClient noFile;
    noFile.setCredits(&credits);
    QVERIFY2(qFuzzyIsNull(noFile.getCombinedFilePrioAndCredit()),
             "filePrioAsNumber() is 0 without a requested file, so the product is 0");

    // 10 (MFC's scale factor) * 1.0 (fresh credits) * 7 (Normal priority).
    UpDownClient normal;
    normal.setCredits(&credits);
    KnownFile normalFile;
    normalFile.setAutoUpPriority(false);
    normalFile.setUpPriority(kPrNormal, /*save=*/false);
    normal.setUploadFileID(&normalFile);
    QCOMPARE(normal.getCombinedFilePrioAndCredit(), 70.0f);
}

void tst_UploadQueue::filePrioAsNumber_veryHighMatchesMfc()
{
    uint8 credHash[16];
    std::memset(credHash, 0x43, sizeof(credHash));
    ClientCredits credits(credHash);

    UpDownClient client;
    client.setCredits(&credits);
    KnownFile file;
    file.setAutoUpPriority(false);
    client.setUploadFileID(&file);

    // srchybrid/UploadClient.cpp:158-175 verbatim.
    const struct { uint8 prio; float combined; } cases[] = {
        { kPrVeryLow,   20.0f },
        { kPrLow,       60.0f },
        { kPrNormal,    70.0f },
        { kPrHigh,      90.0f },
        { kPrVeryHigh, 180.0f },   // MFC weighs Release at 18, i.e. double High — not 10
    };
    for (const auto& c : cases) {
        file.setUpPriority(c.prio, /*save=*/false);
        QVERIFY2(qFuzzyCompare(client.getCombinedFilePrioAndCredit(), c.combined),
                 qPrintable(QStringLiteral("priority %1 gave %2, expected %3")
                                .arg(c.prio)
                                .arg(static_cast<double>(client.getCombinedFilePrioAndCredit()))
                                .arg(static_cast<double>(c.combined))));
    }
}

void tst_UploadQueue::score_magnitudeUnchangedByCombinedRescale()
{
    // getCombinedFilePrioAndCredit() carries MFC's 10x scale factor; score() divides it back
    // out. This pins that the two stay in step — if either side is ever changed alone, every
    // score in the queue silently moves by an order of magnitude and the UINT32_MAX clamp in
    // score() starts truncating long-waiting clients into ties.
    QueueRankEnv env;
    auto* client = env.makeClient(1, env.veryHigh());

    // restoreWaitStartTime() is the only way to put a known elapsed time on the clock —
    // setWaitStartTime() always means "now", which would make this assertion a race.
    client->restoreWaitStartTime(60'000);

    // 60 s in ms * scoreRatio 1.0 * filePrioAsNumber 18/10, which is MFC's
    // `fBaseValue *= GetFilePrioAsNumber() / 10.0f` (srchybrid/UploadClient.cpp:227) with
    // this port's millisecond base substituted for MFC's seconds.
    const uint64 expected = 60'000ull * 18ull / 10ull;
    const uint64 actual = client->score(false);
    QVERIFY2(actual > expected - 5'000 && actual < expected + 5'000,
             qPrintable(QStringLiteral("score %1 is not within a few ms of %2")
                            .arg(actual).arg(expected)));
}

// ===========================================================================
// getAverageCombinedFilePrioAndCredit
// ===========================================================================

void tst_UploadQueue::average_isMeanOfWaitingList()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);        // well clear of the limits under test elsewhere

    UploadQueue queue;
    env.fillSlots(queue);

    for (int i = 0; i < 3; ++i)
        QVERIFY(queue.addClientToQueue(env.makeClient(i, env.veryHigh())));
    QVERIFY(queue.addClientToQueue(env.makeClient(3, env.veryLow())));
    QCOMPARE(queue.waitingUserCount(), 4);

    // (180 + 180 + 180 + 20) / 4
    QCOMPARE(queue.getAverageCombinedFilePrioAndCredit(), 140.0f);
}

void tst_UploadQueue::average_emptyQueueReturnsZero()
{
    UploadQueue queue;
    // MFC divides by waitinglist.GetCount() unguarded here; the port must not.
    QCOMPARE(queue.getAverageCombinedFilePrioAndCredit(), 0.0f);
}

void tst_UploadQueue::average_cachedForFiveSeconds()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.fillSlots(queue);

    std::vector<UpDownClient*> waiting;
    for (int i = 0; i < 3; ++i) {
        auto* c = env.makeClient(i, env.veryHigh());
        QVERIFY(queue.addClientToQueue(c));
        waiting.push_back(c);
    }
    auto* low = env.makeClient(3, env.veryLow());
    QVERIFY(queue.addClientToQueue(low));

    QCOMPARE(queue.getAverageCombinedFilePrioAndCredit(), 140.0f);

    // Drop every Very High client. The true mean is now 20, but MFC recomputes at most once
    // every 5 s and we deliberately kept that — a queue-wide walk per admission would be
    // O(n) on a 5000-deep list.
    for (auto* c : waiting)
        QVERIFY(queue.removeFromWaitingQueue(c));
    QCOMPARE(queue.waitingUserCount(), 1);

    QVERIFY2(qFuzzyCompare(queue.getAverageCombinedFilePrioAndCredit(), 140.0f),
             "the 5 s cache must still be serving the old average");
}

// ===========================================================================
// Soft / hard queue limit
// ===========================================================================

void tst_UploadQueue::queueLimit_belowSoftLimitAdmitsEveryone()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(10);

    UploadQueue queue;
    env.fillSlots(queue);

    // Nine waiting is under the soft limit, so even the lowest-ranking client gets in.
    QCOMPARE(static_cast<int>(env.fillWaitingList(queue, 9, env.veryLow()).size()), 9);
    QCOMPARE(queue.waitingUserCount(), 9);
}

void tst_UploadQueue::queueLimit_softLimitRejectsBelowAverageClient()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(4);          // soft 4, hard 4 + 800/4 = 204

    UploadQueue queue;
    env.fillSlots(queue);

    for (int i = 0; i < 3; ++i)
        QVERIFY(queue.addClientToQueue(env.makeClient(i, env.veryHigh())));
    QVERIFY(queue.addClientToQueue(env.makeClient(3, env.veryLow())));
    QCOMPARE(queue.waitingUserCount(), 4);   // average is now 140

    auto* applicant = env.makeClient(100, env.veryLow());   // combined 20
    QVERIFY2(!queue.addClientToQueue(applicant),
             "at the soft limit a client below the queue average must be turned away");
    QCOMPARE(queue.waitingUserCount(), 4);
    QVERIFY(!queue.isOnUploadQueue(applicant));
}

void tst_UploadQueue::queueLimit_softLimitAdmitsAboveAverageClient()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(4);

    UploadQueue queue;
    env.fillSlots(queue);

    for (int i = 0; i < 3; ++i)
        QVERIFY(queue.addClientToQueue(env.makeClient(i, env.veryHigh())));
    QVERIFY(queue.addClientToQueue(env.makeClient(3, env.veryLow())));
    QCOMPARE(queue.waitingUserCount(), 4);

    // 180 >= the 140 average: this is the powershare/high-credit case the soft limit exists
    // to keep letting through.
    auto* applicant = env.makeClient(100, env.veryHigh());
    QVERIFY(queue.addClientToQueue(applicant));
    QCOMPARE(queue.waitingUserCount(), 5);
    QVERIFY(queue.isOnUploadQueue(applicant));
}

void tst_UploadQueue::queueLimit_friendWithSlotBypassesSoftLimit()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(4);

    UploadQueue queue;
    env.fillSlots(queue);

    for (int i = 0; i < 3; ++i)
        QVERIFY(queue.addClientToQueue(env.makeClient(i, env.veryHigh())));
    QVERIFY(queue.addClientToQueue(env.makeClient(3, env.veryLow())));
    QCOMPARE(queue.waitingUserCount(), 4);

    Friend buddy;

    // A friend without a reserved slot is just another client — MFC needs both.
    auto* plainFriend = env.makeClient(100, env.veryLow());
    plainFriend->setFriendPtr(&buddy);
    QVERIFY2(!queue.addClientToQueue(plainFriend),
             "IsFriend() alone must not bypass the soft limit");

    auto* slotFriend = env.makeClient(101, env.veryLow());
    slotFriend->setFriendPtr(&buddy);
    slotFriend->setFriendSlot(true);
    QVERIFY(queue.addClientToQueue(slotFriend));
    QVERIFY(queue.isOnUploadQueue(slotFriend));
}

void tst_UploadQueue::queueLimit_hardLimitRejectsEvenFriends()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(4);          // hard limit = 4 + max(4, 800)/4 = 204

    UploadQueue queue;
    env.fillSlots(queue);

    // Every one of these is Very High, so none is ever below the average and the soft limit
    // never fires — the list can only be stopped by the hard limit.
    QCOMPARE(static_cast<int>(env.fillWaitingList(queue, 204, env.veryHigh()).size()), 204);
    QCOMPARE(queue.waitingUserCount(), 204);

    Friend buddy;
    auto* applicant = env.makeClient(300, env.veryHigh());
    applicant->setFriendPtr(&buddy);
    applicant->setFriendSlot(true);
    QVERIFY2(!queue.addClientToQueue(applicant),
             "the hard limit admits nobody — not a friend with a slot, not a top-ranking "
             "client");
    QCOMPARE(queue.waitingUserCount(), 204);
}

void tst_UploadQueue::queueLimit_alreadyQueuedClientStillGetsRankingInfo()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(4);

    UploadQueue queue;
    env.fillSlots(queue);

    const auto waiting = env.fillWaitingList(queue, 4, env.veryLow());
    QCOMPARE(static_cast<int>(waiting.size()), 4);

    // MFC runs the cap *after* the already-queued early-return, so a client re-asking from
    // a queue that is at its limit is answered rather than dropped.
    QVERIFY2(queue.addClientToQueue(waiting.front()),
             "a re-ask from an already-queued client must not hit the cap");
    QCOMPARE(queue.waitingUserCount(), 4);
    QVERIFY(queue.isOnUploadQueue(waiting.front()));
}

void tst_UploadQueue::queueLimit_appliesToRestoredClients()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(4);

    UploadQueue queue;
    env.fillSlots(queue);
    QCOMPARE(static_cast<int>(env.fillWaitingList(queue, 204, env.veryHigh()).size()), 204);

    // uploadqueue.met is untrusted input like any other packet; a restore must not push the
    // queue past the hard limit.
    auto* restored = env.makeClient(300, env.veryHigh());
    QVERIFY(!queue.addRestoredClient(restored));
    QCOMPARE(queue.waitingUserCount(), 204);
}

// ===========================================================================
// Per-file request counter — MFC srchybrid/UploadQueue.cpp:625, :569
// ===========================================================================

void tst_UploadQueue::requestStatistic_countsEachQueueRequest()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);          // occupies the slots using the Very Low file

    KnownFile* file = env.veryHigh();
    QCOMPARE(file->statistic.requests(), 0u);
    QCOMPARE(file->statistic.allTimeRequests(), 0u);

    QVERIFY(queue.addClientToQueue(env.makeClient(1, file)));
    QCOMPARE(file->statistic.requests(), 1u);
    QCOMPARE(file->statistic.allTimeRequests(), 1u);

    QVERIFY(queue.addClientToQueue(env.makeClient(2, file)));
    QCOMPARE(file->statistic.requests(), 2u);
    QCOMPARE(file->statistic.allTimeRequests(), 2u);

    // The slot fillers asked for the other file, and are counted against it — the counter
    // is per requested file, not per queue.
    QCOMPARE(env.veryLow()->statistic.requests(), uint32(MIN_UP_CLIENTS_ALLOWED));
}

void tst_UploadQueue::requestStatistic_notCountedForRestoredClients()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);

    KnownFile* file = env.veryHigh();
    QVERIFY(queue.addRestoredClient(env.makeClient(1, file)));
    QCOMPARE(queue.waitingUserCount(), 1);

    // A restore replays a queue we already had; counting it would inflate the figure by the
    // whole waiting list on every start.
    QCOMPARE(file->statistic.requests(), 0u);
    QCOMPARE(file->statistic.allTimeRequests(), 0u);
}

void tst_UploadQueue::requestStatistic_countedOnLowIdReconnectPromotion()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);

    KnownFile* file = env.veryHigh();
    auto* client = env.makeClient(1, file);
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(file->statistic.requests(), 1u);

    // Re-asking from the queue is not a new request — MFC only counts the branch that
    // actually hands over the missed slot.
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(file->statistic.requests(), 1u);

    // ...which is the one a low-ID client reaches when it reconnects with a slot free.
    client->setAddNextConnect(true);
    QVERIFY(queue.acceptNewClient(true));
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(file->statistic.requests(), 2u);
}

// ===========================================================================
// Collection priority slot — MFC srchybrid/UploadQueue.cpp:627-637, :798-808
// ===========================================================================

void tst_UploadQueue::collectionSlot_smallCollectionBypassesQueue()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    // A waiting list the collection request has to jump over, so the assertion below is not
    // just the ordinary empty-queue fast path.
    env.fillWaitingList(queue, 3, env.veryHigh());
    QCOMPARE(queue.waitingUserCount(), 3);

    KnownFile* coll = env.addNamedFile(0xC3, QStringLiteral("albums.emulecollection"), 1024);
    QVERIFY(coll);

    auto* client = env.makeClient(50, coll);
    env.connectSocket(client);

    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(client->collectionUploadSlot());
    QVERIFY(queue.isDownloading(client));       // i.e. it is on the uploading list
    QCOMPARE(queue.waitingUserCount(), 3);      // and it never joined the waiting list
}

// R12: OP_END_OF_DOWNLOAD ends the slot only when it names the file being served
// (MFC srchybrid/ListenSocket.cpp:549-557).
void tst_UploadQueue::endOfDownload_releasesOnlyForTheServedFile()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    theApp.uploadQueue = &queue;
    const auto restore = qScopeGuard([] { theApp.uploadQueue = nullptr; });

    auto* client = env.makeClient(60, env.veryHigh());
    env.connectSocket(client);
    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(queue.isDownloading(client));

    const auto deliver = [client](const QByteArray& payload) {
        QVERIFY(QMetaObject::invokeMethod(
            client, "onPacketForClient", Qt::DirectConnection,
            Q_ARG(const uint8*, reinterpret_cast<const uint8*>(payload.constData())),
            Q_ARG(uint32, static_cast<uint32>(payload.size())),
            Q_ARG(uint8, uint8(OP_END_OF_DOWNLOAD)), Q_ARG(uint8, uint8(OP_EDONKEYPROT))));
    };

    deliver(QByteArray(16, '\x99'));     // some other file
    QVERIFY(queue.isDownloading(client));
    deliver(QByteArray(4, '\x99'));      // too short to name a file
    QVERIFY(queue.isDownloading(client));

    deliver(QByteArray(reinterpret_cast<const char*>(env.veryHigh()->fileHash()), 16));
    QVERIFY(!queue.isDownloading(client));
}

void tst_UploadQueue::collectionSlot_largeCollectionUsesNormalQueue()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);

    // One byte over MAXPRIORITYCOLL_SIZE. The bypass exists for an index small enough that
    // serving it costs nothing; a big one is an ordinary upload.
    KnownFile* coll = env.addNamedFile(0xC4, QStringLiteral("huge.emulecollection"),
                                       MAXPRIORITYCOLL_SIZE);
    QVERIFY(coll);

    auto* client = env.makeClient(51, coll);
    env.connectSocket(client);

    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(!client->collectionUploadSlot());
    QVERIFY(!queue.isDownloading(client));
    QCOMPARE(queue.waitingUserCount(), 1);
}

void tst_UploadQueue::collectionSlot_bypassNeedsConnectedSocket()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);

    KnownFile* coll = env.addNamedFile(0xC5, QStringLiteral("albums.emulecollection"), 1024);
    QVERIFY(coll);

    // No socket: the slot would be granted to a peer we cannot send to, and the client
    // would sit in Connecting holding it.
    auto* client = env.makeClient(52, coll);
    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(!client->collectionUploadSlot());
    QCOMPARE(queue.waitingUserCount(), 1);
}

void tst_UploadQueue::collectionSlot_notGrantedToAClientAlreadyUploading()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);

    // A peer that already holds an upload slot and then asks for a collection as a second
    // file. MFC's guard here is IsDownloading() — its own name for "is uploading from us" —
    // so it must be the queue's uploading-list test or UpDownClient::isUploadingToPeer(),
    // never isDownloadingFromPeer(), which in this port means the opposite.
    KnownFile* coll = env.addNamedFile(0xC9, QStringLiteral("albums.emulecollection"), 1024);
    QVERIFY(coll);

    auto* client = env.makeClient(58, env.veryHigh());
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));    // empty waiting list -> straight to a slot
    QVERIFY(queue.isDownloading(client));

    client->setUploadFileID(coll);
    client->setReqUpFileId(coll->fileHash());
    QVERIFY(queue.addClientToQueue(client));

    // It keeps the ordinary slot it already had; granting a collection slot on top would
    // relabel a live session and let checkForTimeOver() judge it by the wrong rules.
    QVERIFY(!client->collectionUploadSlot());
    QCOMPARE(queue.uploadQueueLength(), 1);
}

void tst_UploadQueue::collectionSlot_nonCollectionClearsFlag()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);

    auto* client = env.makeClient(53, env.veryHigh());
    env.connectSocket(client);
    client->setCollectionUploadSlot(true);      // as if a previous request had granted one

    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(!client->collectionUploadSlot());
}

void tst_UploadQueue::checkForTimeOver_keepsSlotWhileOnCollection()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    env.fillWaitingList(queue, 1, env.veryHigh());   // non-empty, or the check exits early

    KnownFile* coll = env.addNamedFile(0xC6, QStringLiteral("albums.emulecollection"), 1024);
    auto* client = env.makeClient(54, coll);
    env.connectSocket(client);
    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(client->collectionUploadSlot());

    QVERIFY(!queue.checkForTimeOver(client));
}

void tst_UploadQueue::checkForTimeOver_endsSessionOnOtherFile()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    env.fillWaitingList(queue, 1, env.veryHigh());

    KnownFile* coll = env.addNamedFile(0xC7, QStringLiteral("albums.emulecollection"), 1024);
    auto* client = env.makeClient(55, coll);
    env.connectSocket(client);
    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(client->collectionUploadSlot());

    // The peer swings its request onto a normal file while still holding the priority slot.
    client->setReqUpFileId(env.veryHigh()->fileHash());
    QVERIFY(queue.checkForTimeOver(client));
}

void tst_UploadQueue::checkForTimeOver_endsSessionWhenFileUnshared()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    env.fillWaitingList(queue, 1, env.veryHigh());

    KnownFile* coll = env.addNamedFile(0xC8, QStringLiteral("albums.emulecollection"), 1024);
    auto* client = env.makeClient(56, coll);
    env.connectSocket(client);
    QVERIFY(queue.addClientToQueue(client));

    uint8 gone[16]{};
    std::memset(gone, 0xEE, sizeof(gone));
    client->setReqUpFileId(gone);
    QVERIFY(queue.checkForTimeOver(client));
}

void tst_UploadQueue::addUpNextClient_clearsStrayCollectionFlag()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);

    // Waiting, flagged, and reached by ordinary slot selection rather than by the bypass —
    // the state MFC asserts can never happen. addRestoredClient() is the one entry point
    // that puts a client on the waiting list without promoting it, which is what lets
    // process() do the picking.
    auto* client = env.makeClient(57, env.veryHigh());
    QVERIFY(queue.addRestoredClient(client));
    client->restoreWaitStartTime(60'000);   // findBestClientInQueue() ignores a zero score
    // ...and purges anything whose last request is older than MAX_PURGEQUEUETIME, which a
    // default-constructed lastUpRequest of 0 always is against a boot-relative tick clock.
    client->setLastUpRequest(getTickCount());
    // A low-ID client with no socket is not "connectable", so it would be held back for the
    // next-connect shortcut instead of being picked.
    QVERIFY(env.connectSocket(client));
    client->setCollectionUploadSlot(true);

    QSignalSpy startedSpy(&queue, &UploadQueue::uploadStarted);
    queue.process();
    QCOMPARE(startedSpy.count(), 1);
    QVERIFY(!client->collectionUploadSlot());
}

// ===========================================================================
// score() range
// ===========================================================================

void tst_UploadQueue::score_noLongerSaturates()
{
    QueueRankEnv env;
    auto* a = env.makeClient(1, env.veryHigh());
    auto* b = env.makeClient(2, env.veryHigh());

    // score() used to clamp into uint32, which pinned every long-waiting client at
    // UINT32_MAX and then compared them equal forever — silently handing slot selection
    // back to insertion order. Ordinary waiting clients, no friend slot: the point is the
    // 64-bit return type, not any bonus.
    //
    // The waits are deliberately extreme. With MFC's filePrioAsNumber()/10 the crossover
    // sits near 27 days for a Very High file at a 1.0 credit ratio, so anything shorter
    // would pass under a uint32 return too and prove nothing.
    constexpr uint32 kLongWait = 700u * 60u * 60u * 1000u;   // ~29 days, still inside uint32
    a->restoreWaitStartTime(kLongWait);
    b->restoreWaitStartTime(kLongWait + 60'000u);            // one minute longer

    QVERIFY(a->score(false) > UINT32_MAX);
    QVERIFY2(b->score(false) > a->score(false),
             "the peer that waited a minute longer must still outrank the other");
}

void tst_UploadQueue::score_friendSlotIsFlatAndNeedsAllThreeConjuncts()
{
    QueueRankEnv env;
    FriendList friends;
    auto* prevFriends = theApp.friendList;
    theApp.friendList = &friends;
    const auto restore = qScopeGuard([&] { theApp.friendList = prevFriends; });

    // A friend slot is only worth MFC's flat maximum for a client that satisfies all three
    // of IsFriend() && GetFriendSlot() && !HasLowID() (srchybrid/UploadClient.cpp:199-200).
    // Every case below drops exactly one conjunct.
    auto* full = env.makeClient(90, env.veryHigh());
    full->setUserIDHybrid(0x0A141E28u);                  // HighID
    full->restoreWaitStartTime(60'000);
    auto* f = friends.addFriend(full->userHash(), full->userAddress(), full->userPort(),
                                QStringLiteral("buddy"), true);
    QVERIFY(f);
    f->setFriendSlot(true);
    // addFriend() links a connected client itself; this env has no ClientList, so link here.
    f->setLinkedClient(full);
    QVERIFY(full->friendSlot());
    QCOMPARE(full->friendPtr(), f);

    QCOMPARE(full->score(false), UpDownClient::kFriendSlotScore);

    // Flat: it does not move with the wait, and two such clients tie. That is MFC's shape —
    // the multiplier this replaced kept them ordered.
    auto* second = env.makeClient(91, env.veryHigh());
    second->setUserIDHybrid(0x0A141E29u);
    second->restoreWaitStartTime(8u * 60u * 60u * 1000u);
    auto* f2 = friends.addFriend(second->userHash(), second->userAddress(), second->userPort(),
                                 QStringLiteral("buddy2"), true);
    QVERIFY(f2);
    f2->setLinkedClient(second);
    f2->setFriendSlot(true);
    QCOMPARE(second->score(false), full->score(false));

    // ...and it applies on every path, including the system value the score kick uses.
    // The old multiplier sat inside `!sysValue`, so a friend contributed nothing there.
    QCOMPARE(full->score(true, false, false), UpDownClient::kFriendSlotScore);
    QCOMPARE(full->score(false, false, true), UpDownClient::kFriendSlotScore);

    // Drop the slot flag.
    auto* noSlot = env.makeClient(92, env.veryHigh());
    noSlot->setUserIDHybrid(0x0A141E2Au);
    noSlot->restoreWaitStartTime(60'000);
    auto* f3 = friends.addFriend(noSlot->userHash(), noSlot->userAddress(), noSlot->userPort(),
                                 QStringLiteral("buddy3"), true);
    QVERIFY(f3);
    f3->setLinkedClient(noSlot);
    QVERIFY(!noSlot->friendSlot());
    QVERIFY(noSlot->score(false) < UpDownClient::kFriendSlotScore);

    // Drop the friend link but keep the flag — the case the port could actually reach
    // before Friend::setLinkedClient() existed, and the reason IsFriend() is load-bearing.
    auto* orphan = env.makeClient(93, env.veryHigh());
    orphan->setUserIDHybrid(0x0A141E2Bu);
    orphan->restoreWaitStartTime(60'000);
    orphan->setFriendSlot(true);
    QVERIFY(!orphan->friendPtr());
    QVERIFY2(orphan->score(false) < UpDownClient::kFriendSlotScore,
             "a friend slot on a client that is not a friend must not win the queue");

    // Drop HighID: a peer we cannot dial gets no priority slot.
    auto* lowId = env.makeClient(94, env.veryHigh());
    lowId->restoreWaitStartTime(60'000);
    QVERIFY(lowId->hasLowID());
    auto* f4 = friends.addFriend(lowId->userHash(), lowId->userAddress(), lowId->userPort(),
                                 QStringLiteral("buddy4"), true);
    QVERIFY(f4);
    f4->setLinkedClient(lowId);
    f4->setFriendSlot(true);
    QVERIFY(lowId->friendSlot());
    QVERIFY2(lowId->score(false) < UpDownClient::kFriendSlotScore,
             "a Low-ID friend must not hold the priority slot");
}

// ===========================================================================
// score()'s three base values — MFC srchybrid/UploadClient.cpp:208-227
// ===========================================================================

void tst_UploadQueue::score_uploadingClientUsesFrozenBase()
{
    QueueRankEnv env;
    auto* client = env.makeClient(80, env.veryHigh());
    client->restoreWaitStartTime(60'000);

    // The isDownloading argument is MFC's sense: this peer is downloading *from us*. The
    // slot going live is what freezes the base, so the state has to be set for real.
    client->setUploadState(UploadState::Uploading);
    QVERIFY(client->isUploadingToPeer());

    // 60 s of waiting plus the 30 min bonus that applies inside the first 15 min of the
    // upload, times filePrioAsNumber()/10 — 1.8 for a Very High file at a 1.0 credit ratio.
    const uint64 expected = (60'000ull + MIN2MS(30)) * 18ull / 10ull;
    const uint64 uploading = client->score(false, true, false);
    QVERIFY2(uploading > expected - 100'000 && uploading < expected + 100'000,
             qPrintable(QStringLiteral("score %1 is not near %2").arg(uploading).arg(expected)));

    // And it is a different figure from the waiting base, which is the whole point of the
    // flag — passing isDownloadingFromPeer() here would have selected the wrong one.
    QVERIFY(uploading > client->score(false, false, false));

    // Frozen: m_uploadTime does not move, so this base cannot grow with the clock the way
    // the waiting base does. That is what stops a client downloading forever.
    const uint64 waitingBefore = client->score(false, false, false);
    QTest::qWait(80);
    QCOMPARE(client->score(false, true, false), uploading);
    QVERIFY2(client->score(false, false, false) > waitingBefore,
             "the waiting base must still be climbing, or this test proves nothing");
}

void tst_UploadQueue::score_onlyBaseValueIgnoresFilePriority()
{
    QueueRankEnv env;
    auto* high = env.makeClient(81, env.veryHigh());
    auto* low  = env.makeClient(82, env.veryLow());
    high->restoreWaitStartTime(60'000);
    low->restoreWaitStartTime(60'000);

    // MFC's "Rating" (ClientDetailDialog.cpp:159) is a fixed base times the credit ratio,
    // with no file priority — SEC2MS(100) * 1.0 for fresh credits. Before this it reused the
    // full queue score, so Client Details showed Rating and Score as the same number.
    QCOMPARE(high->score(false, false, true), uint64{SEC2MS(100)});
    QCOMPARE(low->score(false, false, true), high->score(false, false, true));

    // The full score does depend on priority: 1.8 for Very High against 0.2 for Very Low.
    QVERIFY(high->score(false) > low->score(false));
    QVERIFY(high->score(false) != high->score(false, false, true));
}

void tst_UploadQueue::waitStartTime_clampsCollisionWhileUploading()
{
    QueueRankEnv env;
    auto* client = env.makeClient(83, env.veryHigh());
    client->restoreWaitStartTime(60'000);

    client->setUploadState(UploadState::Uploading);   // stamps m_uploadTime = now
    QTest::qWait(40);

    // Push the secure wait start past the upload start, which is what a hash collision
    // between two clients with an invalid secure ident does. Unclamped, score()'s uploading
    // branch computes m_uploadTime - waitStartTime() in uint32 and wraps to ~4.29e9, which
    // times the file priority would out-rank every honest client by four orders of
    // magnitude. MFC srchybrid/UploadClient.cpp:665-672.
    client->restoreWaitStartTime(0);

    // Clamped to m_uploadTime - 1, so the base is 1 ms plus the 30 min bonus.
    const uint64 expected = (1ull + MIN2MS(30)) * 18ull / 10ull;
    const uint64 score = client->score(false, true, false);
    QVERIFY2(score > expected - 100'000 && score < expected + 100'000,
             qPrintable(QStringLiteral("score %1 is not near %2 — the collision wrapped")
                            .arg(score).arg(expected)));
}

void tst_UploadQueue::waitStartTime_notClampedWhenNotUploading()
{
    QueueRankEnv env;
    auto* client = env.makeClient(84, env.veryHigh());
    client->restoreWaitStartTime(60'000);

    // m_uploadTime is 0 for a client that never held a slot, so a guard that forgot to test
    // the upload state would clamp every one of them to 0 - 1 == UINT64_MAX.
    QVERIFY(!client->isUploadingToPeer());
    QVERIFY(client->waitStartTime() != 0);
    QVERIFY(client->waitStartTime() != UINT64_MAX);

    const uint32 waited = client->getWaitTimeDelay();
    QVERIFY2(waited > 59'000 && waited < 65'000,
             qPrintable(QStringLiteral("waited %1 ms, expected about 60000").arg(waited)));
}

// m_uploadTime outlives the slot: the shown (and stored) wait stood still from then on.
void tst_UploadQueue::waitTime_runsAgainAfterTheSlot()
{
    QueueRankEnv env;
    auto* client = env.makeClient(85, env.veryHigh());
    client->restoreWaitStartTime(60'000);

    client->setUploadState(UploadState::Uploading);
    const uint32 atGrant = client->getWaitTimeDelay();
    QTest::qWait(50);
    QCOMPARE(client->getWaitTimeDelay(), atGrant);   // frozen while uploading (MFC)

    client->setUploadState(UploadState::OnUploadQueue);
    QVERIFY(client->getWaitTimeDelay() >= atGrant + 40);
}

// Outside the queue nothing purges the wait: the next request decides by the last one.
void tst_UploadQueue::staleWait_restartsAfterAnHourOfSilence()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    env.fillWaitingList(queue, 1, env.veryHigh());   // no direct grant, which restamps the wait

    constexpr uint32 kWait = 3 * MAX_PURGEQUEUETIME;
    const auto ask = [&](int index, uint64 silentMs) {
        auto* client = env.makeClient(index, env.veryHigh());
        client->restoreWaitStartTime(kWait);
        client->setLastUpRequest(getTickCount() - silentMs);
        return queue.addClientToQueue(client) ? client : nullptr;
    };

    auto* away = ask(86, MAX_PURGEQUEUETIME);
    QVERIFY(away);
    QVERIFY(queue.isOnUploadQueue(away));
    QVERIFY(away->getWaitTimeDelay() < 5000);

    auto* back = ask(87, MAX_PURGEQUEUETIME - 60'000);
    QVERIFY(back);
    QVERIFY(queue.isOnUploadQueue(back));
    QVERIFY(back->getWaitTimeDelay() >= kWait);
}

// A slot longer than an hour: the last request is old, the peer was never away.
void tst_UploadQueue::staleWait_slotIsNotSilence()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    env.fillWaitingList(queue, 1, env.veryHigh());

    constexpr uint32 kWait = 3 * MAX_PURGEQUEUETIME;
    auto* client = env.makeClient(88, env.veryHigh());
    client->restoreWaitStartTime(kWait);
    client->setUploadState(UploadState::Uploading);
    client->setLastUpRequest(getTickCount() - 2 * MAX_PURGEQUEUETIME);
    client->setUploadState(UploadState::None);   // slot over

    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(client->getWaitTimeDelay() >= kWait);
}

// ===========================================================================
// The already-uploading early accept — MFC srchybrid/UploadQueue.cpp:656
// ===========================================================================

void tst_UploadQueue::alreadyUploading_connectingClientIsQueuedNotAccepted()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);

    auto* slotHolder = env.makeClient(85, env.veryHigh());
    QVERIFY(env.connectSocket(slotHolder));
    QVERIFY(queue.addClientToQueue(slotHolder));
    QVERIFY2(queue.isDownloading(slotHolder), "the empty-queue fast path should grant a slot");

    // Get somebody onto the waiting list, so the empty-queue fast path is out of the way and
    // the branch under test is the only thing deciding where slotHolder lands.
    env.fillWaitingList(queue, 4, env.veryLow());
    QVERIFY(queue.waitingUserCount() > 0);

    // Its slot is allocated but the connection has not come up: on the uploading list, so
    // UploadQueue::isDownloading() says yes, while the state MFC actually tests says no.
    slotHolder->setUploadState(UploadState::Connecting);
    QVERIFY(queue.isDownloading(slotHolder));
    QVERIFY(!slotHolder->isUploadingToPeer());

    // Re-asking for a second file must not be short-circuited into an OP_ACCEPTUPLOADREQ:
    // addReqBlock() drops every part request from a client that is not Uploading, so the
    // accept would be a promise we go on to break. Queue it instead, as MFC does.
    const int before = queue.waitingUserCount();
    QSignalSpy queued(&queue, &UploadQueue::clientAddedToQueue);
    QVERIFY(queue.addClientToQueue(slotHolder));

    QCOMPARE(queue.waitingUserCount(), before + 1);
    QCOMPARE(slotHolder->uploadState(), UploadState::OnUploadQueue);
    QCOMPARE(queued.count(), 1);
}


// ===========================================================================
// The guards score() was missing — MFC srchybrid/UploadClient.cpp:182-233
// ===========================================================================

void tst_UploadQueue::score_creditSystemOffDropsTheRatio()
{
    QueueRankEnv env;
    const bool savedCredit = thePrefs.useCreditSystem();
    const auto restore = qScopeGuard([&] { thePrefs.setUseCreditSystem(savedCredit); });

    auto* client = env.makeClient(120, env.veryHigh());
    client->restoreWaitStartTime(60'000);

    // Earn a ratio worth more than 1.0: scoreRatio is min(2*down/up, sqrt(down/1MB + 2), ...)
    // and needs at least 1 MiB downloaded from us before it moves at all (ClientCredits.cpp:123).
    client->credits()->addDownloaded(20u * 1024u * 1024u, client->userAddress());
    client->credits()->addUploaded(1024u * 1024u, client->userAddress());
    const float ratio = client->credits()->scoreRatio(client->userAddress());
    QVERIFY2(ratio > 1.5f, "the fixture must actually earn a ratio, or this proves nothing");

    thePrefs.setUseCreditSystem(true);
    const uint64 withCredit = client->score(false);

    thePrefs.setUseCreditSystem(false);
    const uint64 withoutCredit = client->score(false);

    // GetScore is the preference's only consumer in MFC too, so without the gate the
    // Options checkbox would change nothing anywhere in the program.
    QVERIFY2(withCredit > withoutCredit,
             "\"use credit system\" must actually change the queue score");
    QCOMPARE(withoutCredit, static_cast<uint64>(60'000ull * 18ull / 10ull));
}

void tst_UploadQueue::score_badIdentScoresZero()
{
    QueueRankEnv env;
    auto* client = env.makeClient(121, env.veryHigh());
    client->restoreWaitStartTime(60'000);
    QVERIFY(client->score(false) > 0);

    // Identified against a different address than the one it is talking from: the signature
    // belongs to somebody else. MFC srchybrid/UploadClient.cpp:196-197.
    client->credits()->verified(
        Address::fromNetworkOrder(client->userAddress().toNetworkUint32() + 1));
    QCOMPARE(client->credits()->currentIdentState(client->userAddress()),
             IdentState::IdBadGuy);

    QCOMPARE(client->score(false), uint64{0});
}

void tst_UploadQueue::ban_endsWithTheIPEntry()
{
    // The ban is the 2 h IP entry. The upload state left on the object must not keep the
    // peer out once the entry is gone — it used to, for as long as the object lived.
    QueueRankEnv env;
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);

    auto* client = env.makeClient(131, env.veryHigh());
    client->restoreWaitStartTime(60'000);
    QVERIFY(!client->connectAddress().isNull());

    client->ban(QStringLiteral("test"));
    QVERIFY(client->isBanned());
    QCOMPARE(client->score(false), uint64{0});

    clientList.removeBannedClient(client->connectAddress());      // the entry ran out
    QCOMPARE(client->uploadState(), UploadState::Banned);
    QVERIFY(!client->isBanned());
    QVERIFY(client->score(false) > 0);

    // A repeat offence bans again although the state never left Banned.
    client->ban(QStringLiteral("again"));
    QVERIFY(client->isBanned());

    // unBan() lifts an IP ban whatever state the object is in.
    client->setUploadState(UploadState::None);
    QVERIFY(client->isBanned());
    client->unBan();
    QVERIFY(!client->isBanned());
}

void tst_UploadQueue::score_bannedOrEvildoerScoresZero()
{
    QueueRankEnv env;

    auto* banned = env.makeClient(122, env.veryHigh());
    banned->restoreWaitStartTime(60'000);
    QVERIFY(banned->score(false) > 0);
    banned->setUploadState(UploadState::Banned);
    QCOMPARE(banned->score(false), uint64{0});

    // The IP-ban half of isBanned(), which the bare upload-state test used to miss — this is
    // the same test checkWaitingListAdmission() already applies when the peer asks.
    ClientList clientList;
    GlobalClientList clientListGuard(&clientList);
    auto* ipBanned = env.makeClient(123, env.veryHigh());
    ipBanned->restoreWaitStartTime(60'000);
    QVERIFY(ipBanned->score(false) > 0);
    clientList.addBannedClient(ipBanned->userAddress());
    QVERIFY(ipBanned->isBanned());
    QCOMPARE(ipBanned->score(false), uint64{0});

    // gplEvildoer()'s only reader. It was set by checkForGPLEvildoer() and consulted nowhere.
    auto* evildoer = env.makeClient(124, env.veryHigh());
    evildoer->restoreWaitStartTime(60'000);
    QVERIFY(evildoer->score(false) > 0);
    evildoer->setGPLEvildoer(true);
    QCOMPARE(evildoer->score(false), uint64{0});
}

void tst_UploadQueue::powerShare_goesAheadButShowsItsScore()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    KnownFile* power = env.addNamedFile(0xE1, QStringLiteral("power.bin"), 1000);
    auto* longWait = env.makeClient(150, env.veryHigh());
    auto* wanted = env.makeClient(151, power);
    auto* banned = env.makeClient(152, power);
    QVERIFY(queue.addClientToQueue(longWait));
    QVERIFY(queue.addClientToQueue(wanted));
    QVERIFY(env.connectSocket(longWait) != nullptr);
    QVERIFY(env.connectSocket(wanted) != nullptr);
    longWait->restoreWaitStartTime(5'000'000);
    wanted->restoreWaitStartTime(60'000);
    banned->restoreWaitStartTime(60'000);

    QCOMPARE(queue.waitingPosition(wanted), 2);
    QCOMPARE(wanted->queueScore(), wanted->score(false));
    const uint64 plain = wanted->score(false);
    power->setPowerShareOverride(static_cast<int>(PowerShareMode::On));
    QVERIFY(wanted->inPowerShareLane());
    QVERIFY2(wanted->score(false) < plain + 10'000, "the shown score is the plain one");
    QVERIFY(wanted->queueScore() > longWait->queueScore());
    QVERIFY(wanted->queueScore() < UpDownClient::kFriendSlotScore);
    QCOMPARE(queue.waitingPosition(wanted), 1);

    // bans win over it
    banned->setGPLEvildoer(true);
    QVERIFY(!banned->inPowerShareLane());
    QCOMPARE(banned->queueScore(), uint64{0});

    QVERIFY(queue.addUpNextClient());
    QVERIFY(queue.isDownloading(wanted));
    QVERIFY(!queue.isDownloading(longWait));
}

void tst_UploadQueue::powerShare_keepsItsSlotShare()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const uint32 saved = thePrefs.powerShareSlotPercent();
    const auto restore = qScopeGuard([&] { thePrefs.setPowerShareSlotPercent(saved); });
    thePrefs.setPowerShareSlotPercent(50);
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);   // two normal slots
    KnownFile* power = env.addNamedFile(0xE2, QStringLiteral("power.bin"), 1000);
    power->setPowerShareOverride(static_cast<int>(PowerShareMode::On));
    std::vector<UpDownClient*> wanting;
    for (int i = 0; i < 4; ++i) {
        auto* c = env.makeClient(160 + i, power);
        QVERIFY(queue.addClientToQueue(c));
        QVERIFY(env.connectSocket(c) != nullptr);
        c->restoreWaitStartTime(60'000);
        wanting.push_back(c);
    }
    auto* normal = env.makeClient(170, env.veryLow());
    QVERIFY(queue.addClientToQueue(normal));
    QVERIFY(env.connectSocket(normal) != nullptr);
    normal->restoreWaitStartTime(1'000);
    const auto held = [&] {
        return std::ranges::count_if(wanting, [&](UpDownClient* c) { return queue.isDownloading(c); });
    };

    // slots 3 and 4: one of three, two of four are PowerShare's
    QVERIFY(queue.addUpNextClient());
    QVERIFY(queue.addUpNextClient());
    QCOMPARE(held(), 2);
    // slot 5: half of five is two, so it goes to the one who waits the shortest
    QVERIFY(queue.powerShareCapped(getTickCount()));
    QVERIFY(queue.addUpNextClient());
    QVERIFY(queue.isDownloading(normal));
    QCOMPARE(held(), 2);
    // nobody else waits: no slot stays empty
    QVERIFY(!queue.powerShareCapped(getTickCount()));
    QVERIFY(queue.addUpNextClient());
    QCOMPARE(held(), 3);
}

void tst_UploadQueue::powerShare_passesTheSoftLimit()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    thePrefs.setQueueSize(5);
    env.fillWaitingList(queue, 5, env.veryHigh());
    auto* rejected = env.makeClient(180, env.veryLow());
    QVERIFY(!queue.addClientToQueue(rejected));
    env.veryLow()->setPowerShareOverride(static_cast<int>(PowerShareMode::On));
    auto* admitted = env.makeClient(181, env.veryLow());
    QVERIFY(queue.addClientToQueue(admitted));
}

void tst_UploadQueue::powerShare_scoreKickStaysInItsLane()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const bool savedChunks = thePrefs.transferFullChunks();
    const auto restore = qScopeGuard([&] { thePrefs.setTransferFullChunks(savedChunks); });
    thePrefs.setTransferFullChunks(false);
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    KnownFile* power = env.addNamedFile(0xE3, QStringLiteral("power.bin"), 1000);
    power->setPowerShareOverride(static_cast<int>(PowerShareMode::On));
    auto* waiting = env.makeClient(190, power);
    QVERIFY(queue.addClientToQueue(waiting));
    QVERIFY(env.connectSocket(waiting) != nullptr);
    waiting->restoreWaitStartTime(10u * 60u * 1000u);
    queue.updateMaxClientScore(true);

    // A PowerShare waiter gets the next slot, it does not end a normal upload
    std::vector<UpDownClient*> holders;
    queue.forEachUploading([&](UpDownClient* c) { holders.push_back(c); });
    QVERIFY(!holders.empty());
    QVERIFY(holders.front()->score(true, true) < waiting->score(true, false));
    QVERIFY(!queue.checkForTimeOver(holders.front()));

    // The same waiter without PowerShare does
    power->setPowerShareOverride(static_cast<int>(PowerShareMode::Off));
    queue.updateMaxClientScore(true);
    QVERIFY(queue.checkForTimeOver(holders.front()));
}

// Two normal uploads on a full line and a PowerShare client waiting.
void tst_UploadQueue::powerShare_preemptsTheNewestUpload()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);
    thePrefs.setUploadSlotTargetRate(50);   // ladder: 2 slots
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    std::vector<UpDownClient*> holders;
    queue.forEachUploading([&](UpDownClient* c) { holders.push_back(c); });
    QCOMPARE(holders.size(), std::size_t{2});
    UpDownClient* oldest = holders.front();
    UpDownClient* newest = holders.back();
    newest->restoreWaitStartTime(1'000);

    KnownFile* power = env.addNamedFile(0xE4, QStringLiteral("power.bin"), 1000);
    power->setPowerShareOverride(static_cast<int>(PowerShareMode::On));
    const auto enqueue = [&](int index, KnownFile* file, uint32 waitMs) {
        auto* c = env.makeClient(index, file);
        const bool ok = queue.addClientToQueue(c) && env.connectSocket(c);
        c->restoreWaitStartTime(waitMs);
        return ok ? c : nullptr;
    };
    auto* normal = enqueue(200, env.veryHigh(), 5'000'000);
    auto* wanted = enqueue(201, power, 60'000);
    auto* wanted2 = enqueue(202, power, 50'000);
    QVERIFY(normal && wanted && wanted2);
    QVERIFY(!queue.slotRoomLeft());

    const uint64 t0 = getTickCount();
    queue.preemptForPowerShare(t0);
    queue.preemptForPowerShare(t0 + UploadQueue::kPreemptGraceMs - 1);
    QVERIFY(queue.isDownloading(newest));
    QVERIFY(!queue.isDownloading(wanted));

    queue.preemptForPowerShare(t0 + UploadQueue::kPreemptGraceMs);
    QVERIFY(queue.isDownloading(wanted));
    QVERIFY(queue.isDownloading(oldest));
    QCOMPARE(queue.uploadQueueLength(), 2);
    // top of the queue: before the longest wait and before PowerShare
    QCOMPARE(newest->uploadState(), UploadState::OnUploadQueue);
    QCOMPARE(queue.waitingPosition(newest), 1);
    QCOMPARE(queue.waitingPosition(wanted2), 2);
    QCOMPARE(queue.waitingPosition(normal), 3);

    // the next slot is its own, and PowerShare can't take that one
    QVERIFY(queue.addUpNextClient());
    QVERIFY(queue.isDownloading(newest));
    QVERIFY(queue.removeFromUploadQueue(oldest));
    thePrefs.setPowerShareSlotPercent(100);
    const auto restore = qScopeGuard([] { thePrefs.setPowerShareSlotPercent(75); });
    queue.preemptForPowerShare(t0 + 20'000);
    queue.preemptForPowerShare(t0 + 40'000);
    QVERIFY(queue.isDownloading(newest));
    // over with that slot
    QVERIFY(queue.removeFromUploadQueue(newest));
    QVERIFY(!newest->slotPreempted());
}

void tst_UploadQueue::powerShare_preemptionStaysWithinTheCap()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);
    thePrefs.setUploadSlotTargetRate(25);   // ladder: 4 slots
    const uint32 saved = thePrefs.powerShareSlotPercent();
    const auto restore = qScopeGuard([&] { thePrefs.setPowerShareSlotPercent(saved); });
    thePrefs.setPowerShareSlotPercent(50);
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    for (int i = 0; i < 2; ++i) {
        auto* c = env.makeClient(210 + i, env.veryLow());
        QVERIFY(env.connectSocket(c));
        QVERIFY(queue.addUpNextClient(c));
    }
    KnownFile* power = env.addNamedFile(0xE5, QStringLiteral("power.bin"), 1000);
    power->setPowerShareOverride(static_cast<int>(PowerShareMode::On));
    std::vector<UpDownClient*> wanting;
    for (int i = 0; i < 4; ++i) {
        auto* c = env.makeClient(220 + i, power);
        QVERIFY(queue.addClientToQueue(c));
        QVERIFY(env.connectSocket(c));
        c->restoreWaitStartTime(60'000);
        wanting.push_back(c);
    }
    QVERIFY(!queue.slotRoomLeft());

    const uint64 t0 = getTickCount();
    for (uint64 t = 0; t <= 120'000; t += 1'000)
        queue.preemptForPowerShare(t0 + t);
    QCOMPARE(queue.uploadQueueLength(), 4);
    QCOMPARE(std::ranges::count_if(wanting, [&](UpDownClient* c) { return queue.isDownloading(c); }), 2);
}

void tst_UploadQueue::powerShare_preemptionCalledOff()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);
    thePrefs.setUploadSlotTargetRate(50);
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    KnownFile* power = env.addNamedFile(0xE6, QStringLiteral("power.bin"), 1000);
    power->setPowerShareOverride(static_cast<int>(PowerShareMode::On));
    auto* wanted = env.makeClient(230, power);
    QVERIFY(queue.addClientToQueue(wanted));
    QVERIFY(env.connectSocket(wanted));
    wanted->restoreWaitStartTime(60'000);

    QSignalSpy ended(&queue, &UploadQueue::uploadEnded);
    const uint64 t0 = getTickCount();
    queue.preemptForPowerShare(t0);
    // room for a slot of its own: nobody has to leave, and the grace starts over
    thePrefs.setUploadSlotTargetRate(10);
    QVERIFY(queue.slotRoomLeft());
    queue.preemptForPowerShare(t0 + 5'000);
    thePrefs.setUploadSlotTargetRate(50);
    queue.preemptForPowerShare(t0 + 11'000);
    QCOMPARE(ended.count(), 0);
    // no longer PowerShare
    power->setPowerShareOverride(static_cast<int>(PowerShareMode::Off));
    queue.preemptForPowerShare(t0 + 30'000);
    QCOMPARE(ended.count(), 0);
}

// A file we have uploaded less than half of once ranks its requesters 50 points up.
void tst_UploadQueue::score_underServedFileGetsAFixedBonus()
{
    QueueRankEnv env;
    KnownFile* file = env.addNamedFile(0xD1, QStringLiteral("fresh.bin"), 1000);
    auto* client = env.makeClient(131, file);
    client->restoreWaitStartTime(60'000);

    const auto bonus = static_cast<uint64>(UpDownClient::kUnderServedBonus);
    const uint64 plain = 60'000ull * 7ull / 10ull;   // Normal priority

    QCOMPARE(file->allTimeUploadRatio(), 0.0);
    QCOMPARE(client->score(false), plain + bonus);

    file->statistic.setAllTimeTransferred(499);
    QCOMPARE(client->score(false), plain + bonus);

    file->statistic.setAllTimeTransferred(500);
    QCOMPARE(client->score(false), plain);

    // The rating is the credit ratio alone; the file does not enter it.
    file->statistic.setAllTimeTransferred(0);
    QCOMPARE(client->score(false, false, /*onlyBaseValue=*/true), uint64{100'000});
}

void tst_UploadQueue::score_oldEmuleHalved()
{
    QueueRankEnv env;
    auto* old = env.makeClient(125, env.veryHigh());
    auto* current = env.makeClient(126, env.veryHigh());
    old->restoreWaitStartTime(60'000);
    current->restoreWaitStartTime(60'000);

    // MFC srchybrid/UploadClient.cpp:230-231. 0x19 is eMule 0.25 and older.
    current->setEmuleVersion(0x1A);
    QCOMPARE(current->score(false), static_cast<uint64>(60'000ull * 18ull / 10ull));

    old->setEmuleVersion(0x19);
    QCOMPARE(old->score(false), current->score(false) / 2);

    // A client that never identified itself at all is not penalised: m_emuleVersion 0 with
    // the default Unknown software fails both halves of MFC's disjunction.
    auto* unknown = env.makeClient(127, env.veryHigh());
    unknown->restoreWaitStartTime(60'000);
    QCOMPARE(unknown->emuleVersion(), uint8{0});
    QCOMPARE(unknown->score(false), current->score(false));
}

void tst_UploadQueue::score_unreachableLowIdZeroOnlyForSysValue()
{
    QueueRankEnv env;
    auto* client = env.makeClient(128, env.veryHigh());
    client->restoreWaitStartTime(60'000);
    QVERIFY(client->hasLowID());
    QVERIFY(!client->isReachableForSlot());

    // The plain queue score must keep its value — a Low-ID peer holds its place in the
    // queue while it waits for its own reconnect. Only the system value zeroes it, which is
    // what stops it evicting a client we are actually uploading to.
    QVERIFY(client->score(false) > 0);
    QCOMPARE(client->score(true), uint64{0});

    // ...and it recovers the moment it is reachable.
    QVERIFY(env.connectSocket(client) != nullptr);
    QVERIFY(client->isReachableForSlot());
    QVERIFY(client->score(true) > 0);
}

// ===========================================================================
// Score-based slot reclaim — MFC srchybrid/UploadQueue.cpp:781-836
// ===========================================================================

void tst_UploadQueue::updateMaxClientScore_ignoresUnreachablePeers()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const bool savedChunks = thePrefs.transferFullChunks();
    const auto restore = qScopeGuard([&] { thePrefs.setTransferFullChunks(savedChunks); });
    thePrefs.setTransferFullChunks(false);      // the branch that consumes the max score

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);

    // The best scorer on the list is unreachable, so it must not set the bar that a client
    // holding a slot is judged against — it could not accept the slot it would win.
    auto* unreachable = env.makeClient(130, env.veryHigh());
    auto* reachable   = env.makeClient(131, env.veryHigh());
    QVERIFY(queue.addClientToQueue(unreachable));
    QVERIFY(queue.addClientToQueue(reachable));
    unreachable->restoreWaitStartTime(10u * 60u * 1000u);   // by far the longest wait
    reachable->restoreWaitStartTime(60'000);
    QVERIFY(env.connectSocket(reachable) != nullptr);

    QVERIFY(unreachable->score(false) > reachable->score(false));

    queue.updateMaxClientScore(true);
    QCOMPARE(queue.maxClientScore(), reachable->score(true, false));
    QVERIFY(queue.maxClientScore() < unreachable->score(false));
}

void tst_UploadQueue::checkForTimeOver_scoreKickThrottledToSixSeconds()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const bool savedChunks = thePrefs.transferFullChunks();
    const auto restore = qScopeGuard([&] { thePrefs.setTransferFullChunks(savedChunks); });
    thePrefs.setTransferFullChunks(false);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);

    // Somebody waiting outscores the two clients holding slots by a wide margin.
    auto* waiting = env.makeClient(132, env.veryHigh());
    QVERIFY(queue.addClientToQueue(waiting));
    QVERIFY(env.connectSocket(waiting) != nullptr);
    waiting->restoreWaitStartTime(10u * 60u * 1000u);
    queue.updateMaxClientScore(true);
    QVERIFY(queue.maxClientScore() > 0);

    std::vector<UpDownClient*> holders;
    queue.forEachUploading([&](UpDownClient* c) { holders.push_back(c); });
    QCOMPARE(holders.size(), size_t{2});
    for (auto* h : holders)
        QVERIFY2(h->score(true, true) < queue.maxClientScore(), "the fixture must be outscored");

    // The first is kicked...
    QVERIFY(queue.checkForTimeOver(holders[0]));
    // ...but the second is not, or one stale max score would empty the whole uploading list.
    // MFC pushes the next kick 6 s out (srchybrid/UploadQueue.cpp:829-834).
    QVERIFY2(!queue.checkForTimeOver(holders[1]),
             "a second slot must not be dropped against the same max score");
}

void tst_UploadQueue::checkForTimeOver_sessionLimitsFollowTransferFullChunks()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const bool savedChunks = thePrefs.transferFullChunks();
    const auto restore = qScopeGuard([&] { thePrefs.setTransferFullChunks(savedChunks); });

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    // Something waiting, or checkForTimeOver() returns false before reaching either limit.
    env.fillWaitingList(queue, 3, env.veryLow());

    std::vector<UpDownClient*> holders;
    queue.forEachUploading([&](UpDownClient* c) { holders.push_back(c); });
    QVERIFY(!holders.empty());
    auto* holder = holders.front();

    // MFC gates the two session limits on the preference, as alternatives (UploadQueue.cpp:809).
    // Only the transferred-amount half was ported, and it ran regardless of the setting.
    thePrefs.setTransferFullChunks(true);
    QVERIFY2(!queue.checkForTimeOver(holder), "nothing transferred yet, so no limit applies");

    thePrefs.setTransferFullChunks(false);
    // With full chunks off the time limit applies instead — SESSIONMAXTIME is an hour, and
    // this slot is seconds old, so it stays. The point is that the branch is reachable.
    QVERIFY(holder->getUpStartTimeDelay() < SESSIONMAXTIME);
    queue.updateMaxClientScore(true);
    QVERIFY2(holder->score(true, true) >= queue.maxClientScore(),
             "the Very Low waiting list must not outscore the holder, or this tests the kick");
    QVERIFY(!queue.checkForTimeOver(holder));
}

// ===========================================================================
// A slot is never opened for a peer we could not dial
// ===========================================================================

void tst_UploadQueue::addUpNextClient_declinesWhenTheDialFails()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);

    // Low-ID, no socket, no server, no buddy, no direct-UDP support: there is no route to
    // this peer at all, so tryToConnect() fails and the slot must stay free. It used to be
    // pushed onto the uploading list regardless, where process() reaped it a tick later —
    // counting a failed upload and burning the slot in between.
    auto* unreachable = env.makeClient(140, env.veryHigh());
    QVERIFY(unreachable->hasLowID());
    QVERIFY(!queue.addUpNextClient(unreachable));
    QCOMPARE(queue.uploadQueueLength(), 0);
    QCOMPARE(unreachable->uploadState(), UploadState::None);

    // addClientToQueue() therefore falls back to the waiting list rather than losing it:
    // unreachability is a reason not to hand out a *slot*, not to forget the peer.
    QVERIFY(queue.addClientToQueue(unreachable));
    QCOMPARE(queue.uploadQueueLength(), 0);
    QCOMPARE(queue.waitingUserCount(), 1);
    QCOMPARE(unreachable->uploadState(), UploadState::OnUploadQueue);

    // A connected peer still gets its slot in place, with no dial involved.
    auto* connected = env.makeClient(141, env.veryHigh());
    QVERIFY(env.connectSocket(connected) != nullptr);
    QVERIFY(queue.addUpNextClient(connected));
    QCOMPARE(queue.uploadQueueLength(), 1);
    QCOMPARE(connected->uploadState(), UploadState::Uploading);
}

// ===========================================================================
// Upload slots across a restart
// ===========================================================================

void tst_UploadQueue::restoredSlot_grantedAtOnceWithCarriedBudget()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const bool savedChunks = thePrefs.transferFullChunks();
    const auto restore = qScopeGuard([&] { thePrefs.setTransferFullChunks(savedChunks); });

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    env.fillWaitingList(queue, 3, env.veryLow());
    const int before = queue.uploadQueueLength();

    // every slot is taken: the one it held before the restart is granted all the same
    auto* holder = env.makeClient(160, env.veryHigh());
    QVERIFY(env.connectSocket(holder) != nullptr);
    QVERIFY(queue.addRestoredSlot(holder, SESSIONMAXTIME + 60'000, SESSIONMAXTRANS + 1));
    QCOMPARE(queue.uploadQueueLength(), before + 1);
    QCOMPARE(holder->uploadState(), UploadState::Uploading);
    QCOMPARE(queue.waitingUserCount(), 3);

    // the slot's own age is fresh, the session limits see the carry
    QVERIFY(holder->getUpStartTimeDelay() < 60'000);
    QVERIFY(holder->slotSessionAgeMs() > SESSIONMAXTIME);
    QVERIFY(holder->slotSessionPayloadUp() > SESSIONMAXTRANS);
    thePrefs.setTransferFullChunks(false);
    QVERIFY2(queue.checkForTimeOver(holder), "time used before the restart counts");
    thePrefs.setTransferFullChunks(true);
    QVERIFY2(queue.checkForTimeOver(holder), "payload sent before the restart counts");

    // the next slot starts from nothing again
    holder->resetSessionUp();
    QCOMPARE(holder->slotCarryMs(), 0u);
    QCOMPARE(holder->slotSessionPayloadUp(), uint64{0});
}

void tst_UploadQueue::restoredSlot_undialableStaysAWaiter()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    UploadQueue queue;
    env.wire(queue);

    // Low-ID without any route: no dial, so no slot — but it keeps its place
    auto* unreachable = env.makeClient(161, env.veryHigh());
    QVERIFY(unreachable->hasLowID());
    QVERIFY(queue.addRestoredSlot(unreachable, 60'000, 1000));
    QCOMPARE(queue.uploadQueueLength(), 0);
    QCOMPARE(queue.waitingUserCount(), 1);
    QCOMPARE(unreachable->uploadState(), UploadState::OnUploadQueue);
}

// Its socket comes only when it calls in: the next process() dropped slot and queue place.
void tst_UploadQueue::restoredSlot_lowIdWaitsForItsCallback()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const uint16 oldUdp = thePrefs.udpPort();
    const auto restoreUdp = qScopeGuard([&] { thePrefs.setUdpPort(oldUdp); });
    thePrefs.setUdpPort(4672);

    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    auto* lowId = env.makeClient(164, env.veryHigh());
    makeDirectCallbackPeer(lowId);
    lowId->setLastUpRequest(getTickCount());
    QVERIFY(queue.addRestoredSlot(lowId, 60'000, 1000));
    QVERIFY(queue.isDownloading(lowId));
    QVERIFY(!lowId->socket());

    queue.process();
    QVERIFY2(queue.isDownloading(lowId), "the slot waits for the callback");
    QCOMPARE(lowId->uploadState(), UploadState::Connecting);
    QVERIFY(queue.awaitsCallback(lowId, getTickCount()));
    QVERIFY(!queue.awaitsCallback(lowId, getTickCount() + UploadQueue::kCallbackWaitMs));

    // never calls in: a waiter again, not asked a second time
    QVERIFY(!lowId->disconnected(QStringLiteral("Connection try timeout")));
    QCOMPARE(queue.uploadQueueLength(), 0);
    QCOMPARE(queue.waitingUserCount(), 1);
    QCOMPARE(lowId->uploadState(), UploadState::OnUploadQueue);
    QCOMPARE(lowId->callbackSlotSince(), uint64{0});
    QCOMPARE(queue.reachableWaitingCount(), 0);
}

// Two LowIDs behind one NAT: the first one's failure must not cost the second its place
void tst_UploadQueue::restoredSlot_sameAddressCallbacksDoNotMix()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const uint16 oldUdp = thePrefs.udpPort();
    const auto restoreUdp = qScopeGuard([&] { thePrefs.setUdpPort(oldUdp); });
    thePrefs.setUdpPort(4672);

    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    auto* a = env.makeClient(165, env.veryHigh());
    auto* b = env.makeClient(166, env.veryHigh());
    b->setUserAddress(a->userAddress());
    for (auto* c : {a, b}) {
        makeDirectCallbackPeer(c);
        c->setLastUpRequest(getTickCount());
        QVERIFY(queue.addRestoredSlot(c, 0, 0));
    }
    QCOMPARE(queue.uploadQueueLength(), 2);

    a->disconnected(QStringLiteral("Connection try timeout"));
    QVERIFY(queue.isOnUploadQueue(a));
    QVERIFY2(queue.awaitsCallback(b, getTickCount()), "still inside its own wait");
    b->disconnected(QStringLiteral("Connection try timeout"));
    QVERIFY(queue.isOnUploadQueue(b));
}

void tst_UploadQueue::reachableWaiting_countsWhoCouldTakeASlot()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const uint16 oldUdp = thePrefs.udpPort();
    const auto restoreUdp = qScopeGuard([&] { thePrefs.setUdpPort(oldUdp); });
    thePrefs.setUdpPort(4672);

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    QCOMPARE(queue.reachableWaitingCount(), 0);

    auto* noRoute = env.makeClient(167, env.veryHigh());
    auto* connected = env.makeClient(168, env.veryHigh());
    auto* viaUdp = env.makeClient(169, env.veryHigh());
    QVERIFY(env.connectSocket(connected));
    makeDirectCallbackPeer(viaUdp);
    for (auto* c : {noRoute, connected, viaUdp})
        QVERIFY(queue.addRestoredClient(c));
    QCOMPARE(queue.waitingUserCount(), 3);
    QCOMPARE(queue.reachableWaitingCount(), 2);

    thePrefs.setMaxUpload(1000);
    QVERIFY(queue.wellBelowLimit());    // nothing goes out
    thePrefs.setMaxUpload(0);
    thePrefs.setMaxGraphUploadRate(0);
    QVERIFY(!queue.wellBelowLimit());   // no limit to be below
}

void tst_UploadQueue::restoredSlot_savedWithItsBudget()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    const bool savedPref = thePrefs.rememberUploadQueue();
    const auto restore = qScopeGuard([&] { thePrefs.setRememberUploadQueue(savedPref); });
    thePrefs.setRememberUploadQueue(true);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("uploadqueue.met"));

    UploadQueue queue;
    env.wire(queue);
    auto* holder = env.makeClient(162, env.veryHigh());
    QVERIFY(env.connectSocket(holder) != nullptr);
    QVERIFY(queue.addRestoredSlot(holder, 120'000, 5'000'000));
    auto* waiter = env.makeClient(163, env.veryLow());
    QVERIFY(queue.addClientToQueue(waiter));
    QCOMPARE(queue.waitingUserCount(), 1);

    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, path), 0);   // no file yet: unblocks saving
    QVERIFY(store.saveNow(&queue, path));

    const auto contents = UploadQueueFile::read(path);
    QCOMPARE(contents.records.size(), size_t{2});
    const QueuedClientRecord& slot = contents.records.front();
    QCOMPARE(std::memcmp(slot.userHash.data(), holder->userHash(), 16), 0);
    QVERIFY(slot.hadSlot);
    QVERIFY(slot.slotSeconds >= 120);
    QCOMPARE(slot.slotPayload, uint64{5'000'000});
    QVERIFY(!contents.records.back().hadSlot);
}

void tst_UploadQueue::findBestClient_considersIpv6ReachableLowIdPeer()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);

    // An IPv6-only source carries the kNoIPv4SourceId placeholder, so hasLowID() is true
    // even though tryToConnect() will happily dial it over v6. Slot selection used to test
    // hasLowID() alone and hold exactly those peers back from a slot they could have taken.
    auto* v6 = env.makeClient(150, env.veryHigh());
    v6->setUserAddress(Address::fromString(QStringLiteral("2606:4700::7")));
    v6->restoreWaitStartTime(60'000);
    QVERIFY(v6->hasLowID());
    QVERIFY(v6->connectAddress().isIPv6());
    QVERIFY2(v6->isReachableForSlot(), "a v6-reachable peer is dialable whatever its IPv4 ID");

    auto* v4LowId = env.makeClient(151, env.veryHigh());
    v4LowId->restoreWaitStartTime(120'000);          // waits longer, so it would win on score
    QVERIFY(v4LowId->hasLowID());
    QVERIFY(!v4LowId->isReachableForSlot());

    UploadQueue queue;
    env.wire(queue);
    env.fillSlots(queue);
    QVERIFY(queue.addClientToQueue(v4LowId));
    QVERIFY(queue.addClientToQueue(v6));
    v6->restoreWaitStartTime(60'000);
    v4LowId->restoreWaitStartTime(120'000);

    QSignalSpy started(&queue, &UploadQueue::uploadStarted);
    QTest::qWait(1100);                              // forceNewClient()'s 1 s throttle
    queue.process();

    QCOMPARE(started.count(), 1);
    QCOMPARE(started.at(0).at(0).value<eMule::UpDownClient*>(), v6);
}

// ---------------------------------------------------------------------------
// Block-request lifetime — MFC keeps the lists in UploadingToClient_Struct
// ---------------------------------------------------------------------------

namespace {

Requested_Block_Struct* uploadBlock(const KnownFile* file, uint64 start, uint64 end)
{
    auto* block = new Requested_Block_Struct;
    block->startOffset = start;
    block->endOffset = end;
    md4cpy(block->fileID.data(), file->fileHash());
    return block;
}

} // namespace

// ---------------------------------------------------------------------------
// A shared file goes away under its uploads
// ---------------------------------------------------------------------------

void tst_UploadQueue::sharedFileRemoved_endsItsSlotsAndDropsItsWaiters()
{
    QueueRankEnv env;
    thePrefs.setQueueSize(1000);
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xF1, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* served = env.makeClient(90, file);
    QVERIFY(env.connectSocket(served));
    QVERIFY(queue.addClientToQueue(served));
    QCOMPARE(served->uploadState(), UploadState::Uploading);
    served->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));

    env.fillSlots(queue);
    auto* waiter = env.makeClient(91, file);
    auto* other = env.makeClient(92, env.veryHigh());
    for (auto* c : {waiter, other}) {
        QVERIFY(queue.addClientToQueue(c));
        QCOMPARE(c->uploadState(), UploadState::OnUploadQueue);
    }
    const int slotCount = queue.uploadQueueLength();

    QSignalSpy ended(&queue, &UploadQueue::uploadEnded);
    QVERIFY(theApp.sharedFileList->removeFile(file));

    // the slot is over, with nothing left of it
    QCOMPARE(ended.count(), 1);
    QVERIFY(!queue.isDownloading(served));
    QCOMPARE(served->uploadState(), UploadState::None);
    QVERIFY(served->blockRequests().empty());
    QCOMPARE(queue.uploadQueueLength(), slotCount - 1);

    // nobody waits for a file that is not there; everyone else keeps their place
    QVERIFY(!queue.isOnUploadQueue(waiter));
    QCOMPARE(waiter->uploadState(), UploadState::None);
    QVERIFY(queue.isOnUploadQueue(other));
    QCOMPARE(other->uploadState(), UploadState::OnUploadQueue);
}

void tst_UploadQueue::readError_fileGoneFromDisk_leavesTheShare()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);
    UploadDiskIOThread diskIO;
    queue.setDiskIOThread(&diskIO);
    const auto unwire = qScopeGuard([&] { queue.setDiskIOThread(nullptr); });

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    KnownFile* file = env.addNamedFile(0xF2, QStringLiteral("gone.avi"), 10u * 1024 * 1024);
    file->setPath(dir.path());
    file->setFilePath(dir.filePath(QStringLiteral("gone.avi")));   // never written: deleted

    auto* client = env.makeClient(93, file);
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(client->uploadState(), UploadState::Uploading);

    uint8 hash[16];
    md4cpy(hash, file->fileHash());
    client->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));

    QTRY_VERIFY(!queue.isDownloading(client));
    QCOMPARE(client->uploadState(), UploadState::None);
    // ... and the next peer is not offered it again
    QVERIFY(!theApp.sharedFileList->getFileByID(hash));
    QVERIFY(theApp.sharedFileList->isUnsharedFile(hash));
}

// ---------------------------------------------------------------------------
// Dead upload slots
// ---------------------------------------------------------------------------

void tst_UploadQueue::upSlotActivity_tellsIdleFromStalledFromBusy()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xE1, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* client = env.makeClient(80, file);
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(client->uploadState(), UploadState::Uploading);

    using Activity = UpDownClient::UpSlotActivity;
    // asked for nothing: idle from the first moment
    QCOMPARE(client->upSlotActivity(0), Activity::Idle);
    QCOMPARE(client->upSlotActivity(60'000), Activity::Idle);

    // asked for a block: busy while warming up, stalled when nothing left for it after that
    client->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    QCOMPARE(client->upSlotActivity(1'000), Activity::Busy);
    QCOMPARE(client->upSlotActivity(UpDownClient::kUpSlotWarmupMs), Activity::Busy);
    QCOMPARE(client->upDatarate(), 0u);
    QCOMPARE(client->upSlotActivity(UpDownClient::kUpSlotWarmupMs + 1), Activity::Stalled);
}

// #58: MFC asks for its next block only once the last one is in. A block sitting in our
// send buffer, not yet taken by the peer, is not an idle slot.
void tst_UploadQueue::upSlotActivity_busyWhileThePeerIsStillReceiving()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xE8, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* client = env.makeClient(84, file);
    EMSocket* sock = env.connectSocket(client);
    QVERIFY(sock);
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(client->uploadState(), UploadState::Uploading);

    using Activity = UpDownClient::UpSlotActivity;
    QCOMPARE(client->upSlotActivity(0), Activity::Idle);

    // the sink never reads: past both socket buffers, bytes stay unacked
    const QByteArray chunk(1024 * 1024, 'x');
    for (int i = 0; i < 32 && sock->sendBacklog() == 0; ++i) {
        sock->write(chunk);
        sock->waitForBytesWritten(50);
    }
    QVERIFY2(sock->sendBacklog() != 0, "fixture needs unacked bytes");
    QCOMPARE(client->upSlotActivity(0), Activity::Busy);
    QCOMPARE(client->upSlotActivity(60'000), Activity::Busy);
}

// A USB drive stalling is no fault of the peer's: the slot is not given away for it
void tst_UploadQueue::upSlotActivity_busyWhileOurDiskReadIsOut()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);
    UploadDiskIOThread diskIO;
    QSemaphore entered;
    QSemaphore stall;
    diskIO.setBeforeReadHook([&](const QString&) {
        entered.release();
        (void)stall.tryAcquire(1, 10'000);
    });
    const auto letGo = qScopeGuard([&] { stall.release(10); });
    queue.setDiskIOThread(&diskIO);
    const auto unwire = qScopeGuard([&] { queue.setDiskIOThread(nullptr); });

    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("movie.avi"));
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(EMBLOCKSIZE, 'm'));
    }
    KnownFile* file = env.addNamedFile(0xEA, QStringLiteral("movie.avi"), EMBLOCKSIZE);
    file->setFilePath(path);
    auto* client = env.makeClient(87, file);
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(client->uploadState(), UploadState::Uploading);

    using Activity = UpDownClient::UpSlotActivity;
    client->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    QVERIFY(entered.tryAcquire(1, 3000));   // the read is out, the drive does not answer
    QCOMPARE(client->upDatarate(), 0u);
    QCOMPARE(client->upSlotActivity(UpDownClient::kUpSlotWarmupMs + 1), Activity::Busy);
}

// #58: unacked bytes that never go down are not reaching the peer (PMTU black hole).
void tst_UploadQueue::upSlotActivity_stalledWhenUnackedStopsMoving()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xE9, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* client = env.makeClient(85, file);
    EMSocket* sock = env.connectSocket(client);
    QVERIFY(sock);
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(client->uploadState(), UploadState::Uploading);

    const QByteArray chunk(1024 * 1024, 'x');
    for (int i = 0; i < 32 && sock->sendBacklog() == 0; ++i) {
        sock->write(chunk);
        sock->waitForBytesWritten(50);
    }
    // loopback goes on draining for a moment
    auto last = sock->sendBacklog();
    for (int still = 0, i = 0; still < 10 && i < 200; ++i) {
        QThread::msleep(10);   // not qWait: the peer would read it all
        const auto now = sock->sendBacklog();
        still = now == last ? still + 1 : 0;
        last = now;
    }
    QVERIFY2(sock->sendBacklog() != 0, "fixture needs unacked bytes");

    using Activity = UpDownClient::UpSlotActivity;
    const uint64 t0 = 1'000'000;
    client->noteSendBacklog(t0);
    client->noteSendBacklog(t0 + UpDownClient::kUnackedStuckMs - 1);
    QCOMPARE(client->upSlotActivity(0), Activity::Busy);
    client->noteSendBacklog(t0 + UpDownClient::kUnackedStuckMs);
    QCOMPARE(client->upSlotActivity(0), Activity::Stalled);
    QCOMPARE(client->uploadWait(), UpDownClient::UpSlotWait::Ack);

    // a new slot starts clean
    client->flushSendBlocks();
    QCOMPARE(client->upSlotActivity(0), Activity::Busy);
}

// "Stalled! Waiting for block request." only once nothing was asked for kWaitRequestShowMs,
// not between two blocks of a healthy slot (MFC's GetPayloadInBuffer() == 0 flickers)
void tst_UploadQueue::uploadWait_requestAfterDebounceClearedByRequest()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xEB, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* client = env.makeClient(88, file);
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(client->uploadState(), UploadState::Uploading);

    using Wait = UpDownClient::UpSlotWait;
    const uint64 t0 = 1'000'000;
    client->noteSendBacklog(t0);
    QCOMPARE(client->uploadWait(), Wait::None);
    client->noteSendBacklog(t0 + UpDownClient::kWaitRequestShowMs - 1);
    QCOMPARE(client->uploadWait(), Wait::None);
    client->noteSendBacklog(t0 + UpDownClient::kWaitRequestShowMs);
    QCOMPARE(client->uploadWait(), Wait::Request);
    QCOMPARE(client->uploadWaitToken(), QStringLiteral("Request"));

    // a request ends the wait at the next sample, and the debounce starts over after it
    client->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    client->noteSendBacklog(t0 + 10'000);
    QCOMPARE(client->uploadWait(), Wait::None);

    client->flushSendBlocks();
    client->noteSendBacklog(t0 + 20'000);
    QCOMPARE(client->uploadWait(), Wait::None);
    client->noteSendBacklog(t0 + 20'000 + UpDownClient::kWaitRequestShowMs);
    QCOMPARE(client->uploadWait(), Wait::Request);
}

void tst_UploadQueue::deadSlot_goesToAWaitingClient()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);   // a limit, and nothing going out: not full
    thePrefs.setUploadSlotTargetRate(50);   // ladder: 2 slots, so no room for a third

    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xE2, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* working = env.makeClient(81, file);
    auto* idle = env.makeClient(82, file);
    for (auto* c : {working, idle}) {
        QVERIFY(env.connectSocket(c));
        QVERIFY(queue.addClientToQueue(c));
        QCOMPARE(c->uploadState(), UploadState::Uploading);
    }
    working->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));

    auto* next = env.makeClient(83, file);
    QVERIFY(env.connectSocket(next));
    QVERIFY(queue.addClientToQueue(next));
    QCOMPARE(next->uploadState(), UploadState::OnUploadQueue);

    QSignalSpy ended(&queue, &UploadQueue::uploadEnded);
    const uint64 t0 = getTickCount();
    queue.recycleDeadSlots(t0);
    queue.recycleDeadSlots(t0 + UploadQueue::kDeadSlotMs - 1);
    QCOMPARE(ended.count(), 0);                                   // not dead long enough

    queue.recycleDeadSlots(t0 + UploadQueue::kDeadSlotMs);
    QCOMPARE(ended.count(), 1);
    QCOMPARE(ended.at(0).at(0).value<eMule::UpDownClient*>(), idle);
    QCOMPARE(working->uploadState(), UploadState::Uploading);     // it has requests: kept
    // back in line like after a finished session — told so, not banned
    QCOMPARE(idle->uploadState(), UploadState::OnUploadQueue);
    QVERIFY(!idle->isBanned());
    QCOMPARE(queue.waitingUserCount(), 2);

    QVERIFY(queue.isSlotCoolingDown(idle, t0 + UploadQueue::kDeadSlotMs + 1));
    QVERIFY(!queue.isSlotCoolingDown(next, t0 + UploadQueue::kDeadSlotMs + 1));
    QVERIFY(!queue.isSlotCoolingDown(idle, t0 + UploadQueue::kDeadSlotMs + UploadQueue::kSlotCooldownMs));
}

// Four parts sent ends a session. With the line underfilled and the slot still taking
// data, ending it only swaps a running transfer for one that has to start.
void tst_UploadQueue::sessionLimit_waitsWhileTheSlotIsProductiveAndTheLineHasRoom()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);
    const bool savedChunks = thePrefs.transferFullChunks();
    const auto restore = qScopeGuard([&] { thePrefs.setTransferFullChunks(savedChunks); });
    thePrefs.setTransferFullChunks(true);

    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xE7, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* busy = env.makeClient(91, file);
    auto* idle = env.makeClient(92, file);
    for (auto* c : {busy, idle}) {
        QVERIFY(env.connectSocket(c));
        QVERIFY(queue.addClientToQueue(c));
    }
    env.fillWaitingList(queue, 6, file);
    std::vector<UpDownClient*> holders;
    queue.forEachUploading([&](UpDownClient* c) { holders.push_back(c); });
    for (auto* c : {busy, idle})
        QVERIFY2(std::ranges::find(holders, c) != holders.end(), "the fixture needs both in a slot");

    busy->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    busy->addQueueSessionPayloadUp(SESSIONMAXTRANS + 1);
    idle->addQueueSessionPayloadUp(SESSIONMAXTRANS + 1);

    // The line is full, or was until a moment ago: the limit stands.
    QVERIFY(queue.checkForTimeOver(busy));

    queue.recycleDeadSlots(getTickCount() - UploadQueue::kUnderfillMs - 1);   // underfilled since then
    QVERIFY(queue.keepsProductiveSlot(busy));
    QVERIFY2(!queue.checkForTimeOver(busy), "a slot taking data keeps going while the line has room");
    QVERIFY2(queue.checkForTimeOver(idle), "a slot that asks for nothing is not worth keeping");

    // No known limit: there is no telling whether the line has room.
    thePrefs.setMaxUpload(0);
    thePrefs.setMaxGraphUploadRate(0);
    QVERIFY(queue.checkForTimeOver(busy));
    thePrefs.setMaxUpload(100);
    QVERIFY(!queue.checkForTimeOver(busy));

    busy->addQueueSessionPayloadUp((UploadQueue::kSessionStretch - 1) * uint64{SESSIONMAXTRANS});
    QVERIFY2(queue.checkForTimeOver(busy), "the stretch has an end");
}

// #58: one block, sent into the socket at once, still on its way to the peer. Line has
// room and someone waits — the slot still stays: the peer cannot ask before it is in.
void tst_UploadQueue::deadSlot_keptWhileThePeerIsStillReceiving()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);
    thePrefs.setUploadSlotTargetRate(50);   // ladder: 2 slots, so no room for a third

    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xE9, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* working = env.makeClient(85, file);
    auto* receiving = env.makeClient(86, file);
    EMSocket* sock = nullptr;
    for (auto* c : {working, receiving}) {
        EMSocket* s = env.connectSocket(c);
        QVERIFY(s);
        if (c == receiving)
            sock = s;
        QVERIFY(queue.addClientToQueue(c));
        QCOMPARE(c->uploadState(), UploadState::Uploading);
    }
    working->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));

    auto* next = env.makeClient(87, file);
    QVERIFY(env.connectSocket(next));
    QVERIFY(queue.addClientToQueue(next));
    QCOMPARE(next->uploadState(), UploadState::OnUploadQueue);

    // the sink never reads: past both socket buffers, bytes stay unacked
    const QByteArray chunk(1024 * 1024, 'x');
    for (int i = 0; i < 32 && sock->sendBacklog() == 0; ++i) {
        sock->write(chunk);
        sock->waitForBytesWritten(50);
    }
    QVERIFY2(sock->sendBacklog() != 0, "fixture needs unacked bytes");

    QSignalSpy ended(&queue, &UploadQueue::uploadEnded);
    const uint64 t0 = getTickCount();
    queue.recycleDeadSlots(t0);
    queue.recycleDeadSlots(t0 + UploadQueue::kDeadSlotMs);
    queue.recycleDeadSlots(t0 + 60'000);
    QCOMPARE(ended.count(), 0);
    QCOMPARE(receiving->uploadState(), UploadState::Uploading);
    QVERIFY(!queue.isSlotCoolingDown(receiving, t0 + 60'000));
}

void tst_UploadQueue::deadSlot_staysWithoutSomeoneToTakeIt()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);
    thePrefs.setUploadSlotTargetRate(50);   // ladder: 2 slots, so no room for a third

    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xE3, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* idle = env.makeClient(84, file);
    QVERIFY(env.connectSocket(idle));
    QVERIFY(queue.addClientToQueue(idle));
    auto* working = env.makeClient(83, file);
    QVERIFY(env.connectSocket(working));
    QVERIFY(queue.addClientToQueue(working));
    working->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    QCOMPARE(queue.waitingUserCount(), 0);

    QSignalSpy ended(&queue, &UploadQueue::uploadEnded);
    const uint64 t0 = getTickCount();
    queue.recycleDeadSlots(t0);
    queue.recycleDeadSlots(t0 + 60'000);
    QCOMPARE(ended.count(), 0);   // nobody is waiting

    // someone waiting whom we could not reach anyway is no reason either
    auto* lowId = env.makeClient(85, file);
    queue.addClientToQueue(lowId);
    QCOMPARE(lowId->uploadState(), UploadState::OnUploadQueue);
    QVERIFY(!lowId->isReachableForSlot());
    queue.recycleDeadSlots(t0 + 61'000);
    QCOMPARE(ended.count(), 0);

    // with someone who can take it, the slot is freed
    auto* reachable = env.makeClient(86, file);
    QVERIFY(env.connectSocket(reachable));
    queue.addClientToQueue(reachable);
    queue.recycleDeadSlots(t0 + 62'000);
    QCOMPARE(ended.count(), 1);
}

// A LowID-only queue: the slot picker calls one back, so a dead slot goes to it too
// instead of waiting for the 160 s socket timeout.
void tst_UploadQueue::deadSlot_goesToALowIdWeCanCallBack()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);
    thePrefs.setUploadSlotTargetRate(50);   // ladder: 2 slots, so no room for a third
    const uint16 oldUdp = thePrefs.udpPort();
    const auto restoreUdp = qScopeGuard([&] { thePrefs.setUdpPort(oldUdp); });
    thePrefs.setUdpPort(4672);

    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xEA, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* idle = env.makeClient(88, file);
    QVERIFY(env.connectSocket(idle));
    QVERIFY(queue.addClientToQueue(idle));
    auto* working = env.makeClient(87, file);
    QVERIFY(env.connectSocket(working));
    QVERIFY(queue.addClientToQueue(working));
    working->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));

    auto* lowId = env.makeClient(89, file);
    lowId->setUserIDHybrid(5);
    queue.addClientToQueue(lowId);
    QCOMPARE(lowId->uploadState(), UploadState::OnUploadQueue);
    // the route after it queued: with one already, the free line hands it a slot at once
    lowId->setConnectAddress(lowId->userAddress());
    lowId->setKadPort(4672);
    lowId->setDirectUDPCallbackSupport(true);
    QVERIFY(!lowId->isReachableForSlot());
    QVERIFY(lowId->canCallBackForSlot());

    QSignalSpy ended(&queue, &UploadQueue::uploadEnded);
    const uint64 t0 = getTickCount();
    queue.recycleDeadSlots(t0);
    queue.recycleDeadSlots(t0 + UploadQueue::kDeadSlotMs);
    QCOMPARE(ended.count(), 1);
    QCOMPARE(ended.at(0).at(0).value<eMule::UpDownClient*>(), idle);
}

// Fast line, few slots: the waiter gets a slot of its own, nobody is evicted for it.
// A peer pausing between requests lost its slot for up to 16 min, leaving the line idle.
void tst_UploadQueue::deadSlot_keptWhileTheLineHasRoomForAnotherSlot()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(62500);   // 500 Mbit

    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xEB, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* working = env.makeClient(91, file);
    auto* idle = env.makeClient(92, file);
    for (auto* c : {working, idle}) {
        QVERIFY(env.connectSocket(c));
        QVERIFY(queue.addClientToQueue(c));
        QCOMPARE(c->uploadState(), UploadState::Uploading);
    }
    working->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    auto* next = env.makeClient(93, file);
    QVERIFY(env.connectSocket(next));
    QVERIFY(queue.addClientToQueue(next));
    QVERIFY(queue.slotRoomLeft());

    QSignalSpy ended(&queue, &UploadQueue::uploadEnded);
    const uint64 t0 = getTickCount();
    queue.recycleDeadSlots(t0);
    queue.recycleDeadSlots(t0 + 60'000);
    QCOMPARE(ended.count(), 0);
    QCOMPARE(idle->uploadState(), UploadState::Uploading);
    QVERIFY(!queue.isSlotCoolingDown(idle, t0 + 60'000));

    // same line, ed3k holds every other slot the ladder allows: now it goes
    queue.setForeignSlots(static_cast<int>(queue.ladderSlotCount(0)));
    QVERIFY(!queue.slotRoomLeft());
    queue.recycleDeadSlots(t0 + 61'000);
    QCOMPARE(ended.count(), 1);
    QCOMPARE(ended.at(0).at(0).value<eMule::UpDownClient*>(), idle);
}

// A session that sent a part or more lost its slot to a pause, not to idling: the
// cooldown starts over at kSlotCooldownMs instead of doubling.
void tst_UploadQueue::deadSlot_productiveSessionRestartsTheCooldown()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);   // unlimited, nothing going out: no room for a third slot
    thePrefs.setMaxGraphUploadRate(0);

    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xEC, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* idle = env.makeClient(94, file);
    auto* other = env.makeClient(95, file);
    for (auto* c : {idle, other}) {
        QVERIFY(env.connectSocket(c));
        QVERIFY(queue.addClientToQueue(c));
    }
    other->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    auto* next = env.makeClient(96, file);
    QVERIFY(env.connectSocket(next));
    QVERIFY(queue.addClientToQueue(next));
    QVERIFY(!queue.slotRoomLeft());

    // first strike: base wait
    uint64 t = getTickCount();
    queue.recycleDeadSlots(t);
    t += UploadQueue::kDeadSlotMs;
    queue.recycleDeadSlots(t);
    QCOMPARE(idle->uploadState(), UploadState::OnUploadQueue);
    QVERIFY(!queue.isSlotCoolingDown(idle, t + UploadQueue::kSlotCooldownMs));

    // back in a slot, sends a whole part, pauses: base wait again, not twice
    QVERIFY(queue.removeFromWaitingQueue(idle));
    QVERIFY(queue.addUpNextClient(idle));
    QCOMPARE(idle->uploadState(), UploadState::Uploading);
    idle->addQueueSessionPayloadUp(PARTSIZE);
    t += UploadQueue::kSlotCooldownMs + 1000;
    queue.recycleDeadSlots(t);
    t += UploadQueue::kDeadSlotMs;
    queue.recycleDeadSlots(t);
    QCOMPARE(idle->uploadState(), UploadState::OnUploadQueue);
    QVERIFY(queue.isSlotCoolingDown(idle, t + UploadQueue::kSlotCooldownMs - 1));
    QVERIFY(!queue.isSlotCoolingDown(idle, t + UploadQueue::kSlotCooldownMs));
}

void tst_UploadQueue::deadSlot_cooldownDoublesAndKeepsThePeerOutOfTheNextPick()
{
    SlotGateGuard gates;
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);   // unlimited: a dead slot always costs something
    thePrefs.setMaxGraphUploadRate(0);

    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    // The idler asks for the better file, so by score alone it would be picked again at once.
    KnownFile* file = env.addNamedFile(0xE4, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* idle = env.makeClient(87, env.veryHigh());
    QVERIFY(env.connectSocket(idle));
    QVERIFY(queue.addClientToQueue(idle));
    auto* other = env.makeClient(88, file);
    QVERIFY(env.connectSocket(other));
    QVERIFY(queue.addClientToQueue(other));
    other->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    QCOMPARE(other->blockRequests().size(), size_t{1});
    auto* next = env.makeClient(89, file);
    QVERIFY(env.connectSocket(next));
    QVERIFY(queue.addClientToQueue(next));
    QCOMPARE(next->uploadState(), UploadState::OnUploadQueue);

    uint64 t = getTickCount();
    queue.recycleDeadSlots(t);
    t += UploadQueue::kDeadSlotMs;
    queue.recycleDeadSlots(t);
    QCOMPARE(idle->uploadState(), UploadState::OnUploadQueue);
    QVERIFY(queue.isSlotCoolingDown(idle, t + UploadQueue::kSlotCooldownMs - 1));
    QVERIFY(!queue.isSlotCoolingDown(idle, t + UploadQueue::kSlotCooldownMs));

    // The free slot goes to the one that is not cooling down, whatever the scores say.
    QSignalSpy started(&queue, &UploadQueue::uploadStarted);
    QTest::qWait(1100);                              // forceNewClient()'s 1 s throttle
    queue.process();
    QCOMPARE(started.count(), 1);
    QCOMPARE(started.at(0).at(0).value<eMule::UpDownClient*>(), next);
    next->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    QCOMPARE(next->blockRequests().size(), size_t{1});

    // It gets a slot again later, wastes it again: twice the wait.
    auto* waiting = env.makeClient(90, file);
    QVERIFY(env.connectSocket(waiting));
    QVERIFY(queue.addClientToQueue(waiting));
    QVERIFY(queue.removeFromUploadQueue(other));
    QVERIFY(queue.removeFromWaitingQueue(idle));
    QVERIFY(queue.addUpNextClient(idle));
    QCOMPARE(idle->uploadState(), UploadState::Uploading);
    t += UploadQueue::kSlotCooldownMs + 1000;
    queue.recycleDeadSlots(t);
    t += UploadQueue::kDeadSlotMs;
    queue.recycleDeadSlots(t);
    QCOMPARE(idle->uploadState(), UploadState::OnUploadQueue);
    QVERIFY(queue.isSlotCoolingDown(idle, t + 2 * UploadQueue::kSlotCooldownMs - 1));
    QVERIFY(!queue.isSlotCoolingDown(idle, t + 2 * UploadQueue::kSlotCooldownMs));
}

void tst_UploadQueue::removeFromUploadQueue_flushesBlocks()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* file = env.addNamedFile(0xD1, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    auto* client = env.makeClient(70, file);
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(client->uploadState(), UploadState::Uploading);

    client->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    QCOMPARE(client->blockRequests().size(), size_t{1});

    // Left over, the old slot's lists would dedup the next slot's requests away.
    QVERIFY(queue.removeFromUploadQueue(client));
    QVERIFY(client->blockRequests().empty());
    QVERIFY(client->doneBlocks().empty());
}

void tst_UploadQueue::process_switchesUploadFileToHeadBlock()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);

    KnownFile* fileA = env.addNamedFile(0xD2, QStringLiteral("a.avi"), 10u * 1024 * 1024);
    KnownFile* fileB = env.addNamedFile(0xD3, QStringLiteral("b.avi"), 10u * 1024 * 1024);
    auto* client = env.makeClient(71, fileB);
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));
    QCOMPARE(client->uploadState(), UploadState::Uploading);

    // An A4AF peer named file B, then keeps pulling file A.
    client->addReqBlock(uploadBlock(fileA, 0, EMBLOCKSIZE));
    QCOMPARE(client->blockRequests().size(), size_t{1});
    QCOMPARE(client->uploadFile(), fileB);

    queue.process();

    QCOMPARE(client->uploadFile(), fileA);
    QVERIFY(md4equ(client->reqUpFileId(), fileA->fileHash()));
    QCOMPARE(client->blockRequests().size(), size_t{1});
    QVERIFY(queue.isDownloading(client));

    queue.removeFromUploadQueue(client);
}

void tst_UploadQueue::onBlockPacketsReady_marksDoneAndDropsForEndedSlot()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);
    UploadDiskIOThread diskIO;
    queue.setDiskIOThread(&diskIO);
    // The real thread would answer addReqBlock itself; the test emits on its behalf.
    diskIO.endThread();

    KnownFile* file = env.addNamedFile(0xD4, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    const QByteArray fileId(reinterpret_cast<const char*>(file->fileHash()), 16);
    auto* client = env.makeClient(72, file);
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));
    client->addReqBlock(uploadBlock(file, 0, EMBLOCKSIZE));
    client->addReqBlock(uploadBlock(file, EMBLOCKSIZE, 2 * EMBLOCKSIZE));

    // A read for a pending block moves it queue -> done.
    emit diskIO.blockPacketsReady(client, fileId, 0, EMBLOCKSIZE, {});
    QTRY_COMPARE(client->doneBlocks().size(), size_t{1});
    QCOMPARE(client->blockRequests().size(), size_t{1});

    // A read nobody asked for is ignored.
    emit diskIO.blockPacketsReady(client, fileId, 5 * EMBLOCKSIZE, 6 * EMBLOCKSIZE, {});
    QTest::qWait(50);
    QCOMPARE(client->doneBlocks().size(), size_t{1});

    // A read landing after the slot ended must not be sent, nor touch the client's lists.
    // A matching pending block is planted to prove the slot test, not the lookup, drops it.
    QVERIFY(queue.removeFromUploadQueue(client));
    client->setUploadState(UploadState::Uploading);
    client->addReqBlock(uploadBlock(file, EMBLOCKSIZE, 2 * EMBLOCKSIZE));
    QCOMPARE(client->blockRequests().size(), size_t{1});
    emit diskIO.blockPacketsReady(client, fileId, EMBLOCKSIZE, 2 * EMBLOCKSIZE, {});
    QTest::qWait(50);
    QVERIFY(client->doneBlocks().empty());
    client->setUploadState(UploadState::None);

    queue.setDiskIOThread(nullptr);
}

void tst_UploadQueue::blockReads_stopAtTheBufferLimit()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);
    UploadDiskIOThread diskIO;
    queue.setDiskIOThread(&diskIO);
    diskIO.endThread();     // the test answers the reads itself

    KnownFile* file = env.addNamedFile(0xD7, QStringLiteral("movie.avi"), 10u * 1024 * 1024);
    const QByteArray fileId(reinterpret_cast<const char*>(file->fileHash()), 16);
    auto* client = env.makeClient(75, file);
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));

    const auto reading = [client] {
        return std::ranges::count_if(client->blockRequests(),
                                     [](const Requested_Block_Struct* b) { return b->readQueued; });
    };

    // Ten blocks asked for at once: only what fits the one-block buffer is read.
    for (uint64 i = 0; i < 10; ++i)
        client->addReqBlock(uploadBlock(file, i * EMBLOCKSIZE, (i + 1) * EMBLOCKSIZE));
    QCOMPARE(client->blockRequests().size(), size_t{10});
    QCOMPARE(reading(), 2);

    // One read comes back and (with nothing buffered) the next one starts.
    emit diskIO.blockPacketsReady(client, fileId, 0, EMBLOCKSIZE, {});
    QTRY_COMPARE(client->doneBlocks().size(), size_t{1});
    QCOMPARE(client->blockRequests().size(), size_t{9});
    QCOMPARE(reading(), 2);

    // A peer cannot make us hoard requests either.
    for (uint64 i = 0; i < 2000; ++i)
        client->addReqBlock(uploadBlock(file, 5'000'000 + i, 5'000'001 + i));
    QCOMPARE(client->blockRequests().size(), size_t{1024});
    QCOMPARE(reading(), 2);

    queue.removeFromUploadQueue(client);
    queue.setDiskIOThread(nullptr);
}

void tst_UploadQueue::onBlockPacketsReady_followsTheBlocksFile()
{
    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    GlobalUploadQueue queueGuard(&queue);
    UploadDiskIOThread diskIO;
    queue.setDiskIOThread(&diskIO);
    diskIO.endThread();

    KnownFile* fileA = env.addNamedFile(0xD5, QStringLiteral("a.avi"), 10u * 1024 * 1024);
    KnownFile* fileB = env.addNamedFile(0xD6, QStringLiteral("b.avi"), 10u * 1024 * 1024);
    auto* client = env.makeClient(73, fileB);
    QVERIFY(env.connectSocket(client));
    QVERIFY(queue.addClientToQueue(client));
    client->addReqBlock(uploadBlock(fileA, 0, EMBLOCKSIZE));

    // Reads finish long before the next process() tick, so the switch has to happen as the
    // block's data lands — otherwise the pending list is empty whenever process() looks.
    emit diskIO.blockPacketsReady(client,
                                  QByteArray(reinterpret_cast<const char*>(fileA->fileHash()), 16),
                                  0, EMBLOCKSIZE, {});
    QTRY_COMPARE(client->uploadFile(), fileA);
    QCOMPARE(client->doneBlocks().size(), size_t{1});

    queue.removeFromUploadQueue(client);
    queue.setDiskIOThread(nullptr);
}

// Peers that take too little leave the line below the limit: with the switch on, up to
// twice the ladder's slots, the first after kUnderfillSlotMs below it, more only after
// kUnderfillSlotGapMs, never with USS or no limit.
void tst_UploadQueue::underfillSlots_upToTwiceTheLadderWhileBelowTheLimit()
{
    SlotGateGuard gates;
    const bool savedUnderfill = thePrefs.uploadUnderfillSlots();
    const auto restore = qScopeGuard([&] { thePrefs.setUploadUnderfillSlots(savedUnderfill); });
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);
    thePrefs.setUploadSlotTargetRate(50);   // ladder: 100 / 50 = 2 slots, so 4 at most

    UploadQueue queue;
    QCOMPARE(queue.ladderSlotCount(0), 2u);
    const uint64 t0 = getTickCount();
    queue.recycleDeadSlots(t0);             // nothing goes out: below the limit from t0
    const uint64 later = t0 + UploadQueue::kUnderfillSlotMs;

    const uint64 gap = t0 + UploadQueue::kUnderfillSlotGapMs;

    queue.setForeignSlots(2);
    QVERIFY(!queue.underfillAllowsSlot(later));        // off by default
    thePrefs.setUploadUnderfillSlots(true);
    QVERIFY(!queue.underfillAllowsSlot(later - 1));    // not below long enough
    QVERIFY(queue.underfillAllowsSlot(later));         // first extra
    queue.setForeignSlots(3);
    QVERIFY(!queue.underfillAllowsSlot(later));        // extras open: the longer window
    QVERIFY(!queue.underfillAllowsSlot(gap - 1));
    QVERIFY(queue.underfillAllowsSlot(gap));
    queue.setForeignSlots(4);
    QVERIFY(!queue.underfillAllowsSlot(gap));          // twice the ladder

    queue.setForeignSlots(3);
    thePrefs.setDynUpEnabled(true);
    QVERIFY(!queue.underfillAllowsSlot(gap));          // USS sizes the line itself
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(0);
    thePrefs.setMaxGraphUploadRate(0);
    QVERIFY(!queue.underfillAllowsSlot(gap));          // no limit, nothing to fill
}

// An extra slot restarts the window: the next one waits kUnderfillSlotGapMs after it,
// however long the line was underfilled before.
void tst_UploadQueue::underfillSlots_windowRestartsAfterEachExtra()
{
    SlotGateGuard gates;
    const bool savedUnderfill = thePrefs.uploadUnderfillSlots();
    const auto restore = qScopeGuard([&] { thePrefs.setUploadUnderfillSlots(savedUnderfill); });
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(100);
    thePrefs.setUploadSlotTargetRate(50);   // ladder: 2 slots, so 4 at most
    thePrefs.setUploadUnderfillSlots(true);

    QueueRankEnv env;
    UploadQueue queue;
    env.wire(queue);
    const uint64 t0 = getTickCount() - UploadQueue::kUnderfillSlotGapMs;
    queue.recycleDeadSlots(t0);             // underfilled long before the extra
    queue.setForeignSlots(2);

    auto* client = env.makeClient(58, env.veryHigh());
    QVERIFY(env.connectSocket(client));
    const uint64 opened = getTickCount();
    QVERIFY(queue.addUpNextClient(client));                    // 3 > 2: an extra
    QVERIFY(!queue.underfillAllowsSlot(opened + UploadQueue::kUnderfillSlotMs));
    QVERIFY(queue.underfillAllowsSlot(getTickCount() + UploadQueue::kUnderfillSlotGapMs));
    queue.removeFromUploadQueue(client);
}

void tst_UploadQueue::slotTargetRate_slowPeersDontHoldTheCountAtTheFloor()
{
    SlotGateGuard gates;
    const bool savedUnderfill = thePrefs.uploadUnderfillSlots();
    const auto restore = qScopeGuard([&] { thePrefs.setUploadUnderfillSlots(savedUnderfill); });
    thePrefs.setUploadUnderfillSlots(false);
    thePrefs.setDynUpEnabled(false);
    thePrefs.setMaxUpload(3500);
    thePrefs.setUploadSlotTargetRate(256);   // 13 slots
    constexpr uint32 slow = 113 * 1024;

    UploadQueue queue;
    QVERIFY(!queue.acceptNewClient(4, slow));
    queue.recycleDeadSlots(getTickCount());
    QVERIFY(!queue.acceptNewClient(4, slow));          // not below the limit long enough

    UploadQueue below;
    below.recycleDeadSlots(getTickCount() - UploadQueue::kUnderfillSlotMs);
    QVERIFY(below.acceptNewClient(4, slow));
    QVERIFY(below.acceptNewClient(12, slow));
    QVERIFY(!below.acceptNewClient(13, slow));         // the configured count stays the maximum

    thePrefs.setUploadSlotTargetRate(0);               // automatic: as MFC
    QVERIFY(!below.acceptNewClient(100, slow));
    thePrefs.setUploadSlotTargetRate(256);
    thePrefs.setDynUpEnabled(true);                    // USS sizes the line itself
    QVERIFY(!below.acceptNewClient(4, slow));
}

QTEST_GUILESS_MAIN(tst_UploadQueue)
#include "tst_UploadQueue.moc"

