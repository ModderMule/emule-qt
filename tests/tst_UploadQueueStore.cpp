/// @file tst_UploadQueueStore.cpp
/// @brief Tests for transfer/UploadQueueStore — Upload Queue Storage (UQS).

#include "TestFixtures.h"
#include "TestHelpers.h"

#include "app/AppContext.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/SharedFileList.h"
#include "ipfilter/IPFilter.h"
#include "net/Address.h"
#include "prefs/Preferences.h"
#include "transfer/UploadQueue.h"
#include "transfer/UploadQueueStore.h"
#include "utils/Opcodes.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <array>
#include <cstring>
#include <memory>
#include <vector>

using namespace eMule;
using namespace eMule::testing;

class tst_UploadQueueStore : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();

    // -- codec ---------------------------------------------------------------
    void codec_roundTripsEveryField();
    void codec_missingFileReadsEmpty();
    void codec_truncatedFileYieldsNothing();
    void codec_garbageVersionRejected();
    void codec_emptyRecordListRoundTrips();
    void codec_slotFieldsRoundTrip();
    void codec_versionOneStillReads();

    // -- record eligibility --------------------------------------------------
    void record_needsHashFileAndPort();
    void record_lowIdNeedsServerOrKadRoute();

    // -- expiry --------------------------------------------------------------
    void expiry_wholeFileDroppedPastOneHour();
    void expiry_perRecordUsesOfflineGap();
    void expiry_clockGoingBackwardsDoesNotRevive();

    // -- save policy ---------------------------------------------------------
    void save_refusedBeforeLoad();
    void save_cappedAtOneHundredBestScores();
    void save_skipsClientsWithoutAHash();

    // -- load / injection ----------------------------------------------------
    void load_injectsOntoWaitingListWithoutDialling();
    void load_preservesRelativeQueueOrder();
    void load_skipsUnsharedFile();
    void load_skipsFilteredAddress();
    void load_skipsClientAlreadyKnown();
    void load_marksLoadedEvenWhenFileMissing();
    void load_longWaitSurvivesTheNextReask();
    void load_offlineGapCountsAsSilence();
    void save_waitRunsAgainAfterASlot();
    void save_longSlotIsNotSilent();
    void load_expiredSlotHolderWaitsFromZero();

    // -- obfuscation ---------------------------------------------------------
    void obfuscation_cryptFlagsAndKadVersionSurvive();

    // -- Software version ------------------------------------------------------
    void version_survivesRestartCycles_data();
    void version_survivesRestartCycles();

    // -- connectivity gate ---------------------------------------------------
    void process_doesNotLoadOrSaveWhileOffline();

private:
    QString storePath() const { return QDir(m_dir.path()).filePath(QStringLiteral("uploadqueue.met")); }

    QTemporaryDir m_dir;

    // Live scaffolding — score() and the purge both reach through theApp.
    std::unique_ptr<KnownFileList>     m_knownFiles;
    std::unique_ptr<SharedFileList>    m_sharedFiles;
    std::unique_ptr<ClientList>        m_clientList;
    std::unique_ptr<ClientCreditsList> m_credits;
    KnownFile* m_file = nullptr;
    std::array<uint8, 16> m_fileHash{};

    SharedFileList* m_savedShared  = nullptr;
    ClientList*        m_savedClients = nullptr;
    IPFilter*          m_savedFilter  = nullptr;
    ClientCreditsList* m_savedCredits = nullptr;
    bool               m_savedPref    = true;
    bool               m_savedSecIdent = true;
};

namespace {

/// A record that passes isRestorable(), so a test only has to override what it cares about.
QueuedClientRecord makeRecord(uint8 seed, const std::array<uint8, 16>& fileHash)
{
    QueuedClientRecord rec;
    std::memset(rec.userHash.data(), seed, rec.userHash.size());
    rec.reqUpFileId  = fileHash;
    rec.userIPv4     = Address::fromString(QStringLiteral("77.13.%1.9").arg(seed));
    rec.userPort     = static_cast<uint16>(4662 + seed);
    rec.userIDHybrid = 0x4D0D0009u + seed;
    rec.serverIP     = 0x0100007Fu;
    rec.serverPort   = 4661;
    rec.kadPort      = static_cast<uint16>(4672 + seed);
    rec.udpPort      = static_cast<uint16>(4672 + seed);
    rec.userName     = QStringLiteral("peer-%1").arg(seed);
    return rec;
}

} // namespace

void tst_UploadQueueStore::initTestCase()
{
    QVERIFY(m_dir.isValid());
    qRegisterMetaType<eMule::UpDownClient*>("eMule::UpDownClient*");
}

void tst_UploadQueueStore::init()
{
    m_savedShared   = theApp.sharedFileList;
    m_savedClients  = theApp.clientList;
    m_savedFilter   = theApp.ipFilter;
    m_savedCredits  = theApp.clientCredits;
    m_savedPref     = thePrefs.rememberUploadQueue();
    m_savedSecIdent = thePrefs.useSecureIdent();
    thePrefs.setRememberUploadQueue(true);
    // Keeps ClientCreditsList's ctor off the RSA path: it would generate a cryptkey.dat in
    // the user's real config dir. Nothing here needs secure ident, and with keySize 0
    // secureWaitStartTime() returns the unsecure value restoreWaitStartTime() writes.
    thePrefs.setUseSecureIdent(false);

    m_knownFiles  = std::make_unique<KnownFileList>();
    m_sharedFiles = std::make_unique<SharedFileList>(m_knownFiles.get());
    m_clientList  = std::make_unique<ClientList>();
    // Without a credits list the restored clients get no ClientCredits, their wait start
    // stays 0 and every score() is 0 — i.e. exactly the "queued but never promoted" state
    // this feature exists to avoid. Production always has one by the time we load.
    m_credits     = std::make_unique<ClientCreditsList>();

    std::memset(m_fileHash.data(), 0x5A, m_fileHash.size());
    m_file = new KnownFile();
    m_file->setFileHash(m_fileHash.data());
    m_file->setFileName(QStringLiteral("queued.bin"));
    QVERIFY(m_sharedFiles->safeAddKFile(m_file));

    theApp.sharedFileList = m_sharedFiles.get();
    theApp.clientList     = m_clientList.get();
    theApp.clientCredits  = m_credits.get();
    theApp.ipFilter       = nullptr;

    QFile::remove(storePath());
}

void tst_UploadQueueStore::cleanup()
{
    theApp.sharedFileList = m_savedShared;
    theApp.clientList     = m_savedClients;
    theApp.clientCredits  = m_savedCredits;
    theApp.ipFilter       = m_savedFilter;
    thePrefs.setRememberUploadQueue(m_savedPref);
    thePrefs.setUseSecureIdent(m_savedSecIdent);

    m_credits.reset();
    m_clientList.reset();
    m_sharedFiles.reset();
    m_knownFiles.reset();
    m_file = nullptr;
}

// ===========================================================================
// Codec
// ===========================================================================

void tst_UploadQueueStore::codec_roundTripsEveryField()
{
    QueuedClientRecord rec = makeRecord(3, m_fileHash);
    rec.userIPv6                = Address::fromString(QStringLiteral("2606:4700::1234"));
    rec.connectOptions          = 0x0F;
    rec.kadVersion              = KADEMLIA_VERSION8_49b;
    rec.udpVer                  = 4;
    rec.waitedSeconds           = 3412;
    rec.sinceLastRequestSeconds = 91;
    rec.askedCount              = 7;
    rec.clientVersion           = 0x3C;
    rec.emuleVersion            = 0x44;
    rec.compatibleClient        = 0;

    QVERIFY(UploadQueueFile::write(storePath(), {rec}, 1'700'000'000u));

    const auto contents = UploadQueueFile::read(storePath());
    QCOMPARE(contents.savedAtUnix, 1'700'000'000u);
    QCOMPARE(contents.records.size(), size_t{1});

    const QueuedClientRecord& got = contents.records.front();
    QCOMPARE(std::memcmp(got.userHash.data(), rec.userHash.data(), 16), 0);
    QCOMPARE(std::memcmp(got.reqUpFileId.data(), rec.reqUpFileId.data(), 16), 0);
    QCOMPARE(got.userIDHybrid, rec.userIDHybrid);
    QCOMPARE(got.userIPv4, rec.userIPv4);
    QCOMPARE(got.userIPv6, rec.userIPv6);
    QCOMPARE(got.userPort, rec.userPort);
    QCOMPARE(got.serverIP, rec.serverIP);
    QCOMPARE(got.serverPort, rec.serverPort);
    QCOMPARE(got.kadPort, rec.kadPort);
    QCOMPARE(got.udpPort, rec.udpPort);
    QCOMPARE(got.connectOptions, rec.connectOptions);
    QCOMPARE(got.kadVersion, rec.kadVersion);
    QCOMPARE(got.udpVer, rec.udpVer);
    QCOMPARE(got.waitedSeconds, rec.waitedSeconds);
    QCOMPARE(got.sinceLastRequestSeconds, rec.sinceLastRequestSeconds);
    QCOMPARE(got.askedCount, rec.askedCount);
    QCOMPARE(got.userName, rec.userName);
    QCOMPARE(got.clientVersion, rec.clientVersion);
    QCOMPARE(got.emuleVersion, rec.emuleVersion);
    QCOMPARE(got.compatibleClient, rec.compatibleClient);
}

void tst_UploadQueueStore::codec_missingFileReadsEmpty()
{
    const auto contents = UploadQueueFile::read(
        QDir(m_dir.path()).filePath(QStringLiteral("nope.met")));
    QVERIFY(contents.records.empty());
    QCOMPARE(contents.savedAtUnix, 0u);
}

// A half-written file must yield nothing at all rather than the records that happened to
// land before the cut — a partially decoded queue is worse than no queue.
void tst_UploadQueueStore::codec_truncatedFileYieldsNothing()
{
    std::vector<QueuedClientRecord> records;
    for (uint8 i = 0; i < 5; ++i)
        records.push_back(makeRecord(static_cast<uint8>(i + 1), m_fileHash));
    QVERIFY(UploadQueueFile::write(storePath(), records, 1'700'000'000u));

    QFile f(storePath());
    QVERIFY(f.open(QIODevice::ReadWrite));
    const qint64 full = f.size();
    QVERIFY(full > 40);
    QVERIFY(f.resize(full / 2));      // cut mid-record
    f.close();

    QVERIFY(UploadQueueFile::read(storePath()).records.empty());
}

void tst_UploadQueueStore::codec_garbageVersionRejected()
{
    QVERIFY(UploadQueueFile::write(storePath(), {makeRecord(1, m_fileHash)}, 1'700'000'000u));

    QFile f(storePath());
    QVERIFY(f.open(QIODevice::ReadWrite));
    QVERIFY(f.seek(0));
    const char bogus = 0x7F;
    QCOMPARE(f.write(&bogus, 1), qint64(1));
    f.close();

    QVERIFY(UploadQueueFile::read(storePath()).records.empty());
}

void tst_UploadQueueStore::codec_emptyRecordListRoundTrips()
{
    QVERIFY(UploadQueueFile::write(storePath(), {}, 1'700'000'000u));
    const auto contents = UploadQueueFile::read(storePath());
    QVERIFY(contents.records.empty());
    QCOMPARE(contents.savedAtUnix, 1'700'000'000u);
}

void tst_UploadQueueStore::codec_slotFieldsRoundTrip()
{
    QueuedClientRecord rec = makeRecord(4, m_fileHash);
    rec.hadSlot     = true;
    rec.slotSeconds = 1234;
    rec.slotPayload = 0x1'2345'6789ull;
    QVERIFY(UploadQueueFile::write(storePath(), {rec, makeRecord(5, m_fileHash)}, 1'700'000'000u));

    const auto contents = UploadQueueFile::read(storePath());
    QCOMPARE(contents.records.size(), size_t{2});
    QVERIFY(contents.records[0].hadSlot);
    QCOMPARE(contents.records[0].slotSeconds, 1234u);
    QCOMPARE(contents.records[0].slotPayload, 0x1'2345'6789ull);
    QVERIFY(!contents.records[1].hadSlot);
}

// A file of the last release (version 1: no slot fields) is still restored.
void tst_UploadQueueStore::codec_versionOneStillReads()
{
    QVERIFY(UploadQueueFile::write(storePath(), {makeRecord(6, m_fileHash)}, 1'700'000'000u));

    QFile f(storePath());
    QVERIFY(f.open(QIODevice::ReadWrite));
    const char v1 = 1;
    QCOMPARE(f.write(&v1, 1), qint64(1));
    QVERIFY(f.resize(f.size() - 13));   // hadSlot u8 + slotSeconds u32 + slotPayload u64
    f.close();

    const auto contents = UploadQueueFile::read(storePath());
    QCOMPARE(contents.records.size(), size_t{1});
    QCOMPARE(contents.records.front().userName, QStringLiteral("peer-6"));
    QVERIFY(!contents.records.front().hadSlot);
}

// ===========================================================================
// Record eligibility
// ===========================================================================

void tst_UploadQueueStore::record_needsHashFileAndPort()
{
    QVERIFY(makeRecord(1, m_fileHash).isRestorable());

    QueuedClientRecord noHash = makeRecord(1, m_fileHash);
    noHash.userHash = {};
    QVERIFY2(!noHash.isRestorable(),
             "without a hash there is no credits key, no dedup key and no obfuscation key");

    QueuedClientRecord noFile = makeRecord(1, m_fileHash);
    noFile.reqUpFileId = {};
    QVERIFY(!noFile.isRestorable());

    QueuedClientRecord noPort = makeRecord(1, m_fileHash);
    noPort.userPort = 0;
    QVERIFY(!noPort.isRestorable());
}

void tst_UploadQueueStore::record_lowIdNeedsServerOrKadRoute()
{
    QueuedClientRecord lowId = makeRecord(1, m_fileHash);
    lowId.userIPv4     = Address();
    lowId.userIPv6     = Address();
    lowId.userIDHybrid = 0x00FFFFFEu;      // LowID

    lowId.serverIP = 0; lowId.serverPort = 0; lowId.kadPort = 0;
    QVERIFY2(!lowId.isRestorable(), "a LowID with no callback route is unreachable");

    lowId.kadPort = 4672;
    QVERIFY(lowId.isRestorable());

    lowId.kadPort = 0; lowId.serverIP = 0x0100007Fu; lowId.serverPort = 4661;
    QVERIFY(lowId.isRestorable());
}

// ===========================================================================
// Expiry
// ===========================================================================

void tst_UploadQueueStore::expiry_wholeFileDroppedPastOneHour()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QVERIFY(UploadQueueFile::write(storePath(), {makeRecord(1, m_fileHash)},
                                   now - (MAX_PURGEQUEUETIME / 1000) - 60));

    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 0);
    QCOMPARE(queue.waitingUserCount(), 0);
}

// The offline gap counts towards "time since we last heard from them": a record that was
// already 50 minutes stale and then sat on disk for 20 more is past the 1 h purge line.
void tst_UploadQueueStore::expiry_perRecordUsesOfflineGap()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());

    QueuedClientRecord fresh = makeRecord(1, m_fileHash);
    fresh.sinceLastRequestSeconds = 60;
    QueuedClientRecord stale = makeRecord(2, m_fileHash);
    stale.sinceLastRequestSeconds = 50 * 60;

    QVERIFY(UploadQueueFile::write(storePath(), {fresh, stale}, now - 20 * 60));

    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 1);
    QCOMPARE(queue.waitingUserCount(), 1);
}

void tst_UploadQueueStore::expiry_clockGoingBackwardsDoesNotRevive()
{
    // Stamped in the future — the offline gap must clamp to 0, not wrap to something huge.
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QVERIFY(UploadQueueFile::write(storePath(), {makeRecord(1, m_fileHash)}, now + 3600));

    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 1);
}

// ===========================================================================
// Save policy
// ===========================================================================

// The trap this pins: saving before the one-shot load would write our still-empty queue
// over the stored one, destroying exactly the data we were about to restore.
void tst_UploadQueueStore::save_refusedBeforeLoad()
{
    QVERIFY(UploadQueueFile::write(storePath(), {makeRecord(1, m_fileHash)}, 
                                   static_cast<uint32>(QDateTime::currentSecsSinceEpoch())));
    const qint64 sizeBefore = QFileInfo(storePath()).size();

    UploadQueue queue;
    UploadQueueStore store;
    QVERIFY(!store.hasLoaded());
    QVERIFY2(!store.saveNow(&queue, storePath()), "saveNow must refuse before the load");
    QCOMPARE(QFileInfo(storePath()).size(), sizeBefore);
    QCOMPARE(UploadQueueFile::read(storePath()).records.size(), size_t{1});

    // After the load it is allowed, even though the queue is empty.
    QCOMPARE(store.loadAndInject(&queue, storePath()), 1);
    QVERIFY(store.hasLoaded());
    QVERIFY(store.saveNow(&queue, storePath()));
}

void tst_UploadQueueStore::save_cappedAtOneHundredBestScores()
{
    UploadQueue queue;
    UploadQueueStore store;

    // 150 waiters with strictly increasing wait times, so score order is known.
    std::vector<std::unique_ptr<UpDownClient>>  clients;
    std::vector<std::unique_ptr<ClientCredits>> credits;
    for (int i = 0; i < 150; ++i) {
        auto c = std::make_unique<UpDownClient>();
        std::array<uint8, 16> hash{};
        hash[0] = static_cast<uint8>(i & 0xFF);
        hash[1] = static_cast<uint8>(i >> 8);
        hash[2] = 0xAB;
        c->setUserHash(hash.data());
        c->setUserAddress(Address::fromNetworkOrder(0x0A000001u + static_cast<uint32>(i)));
        c->setUserPort(static_cast<uint16>(4662 + i));
        c->setUserIDHybrid(0x0A141E28u + static_cast<uint32>(i));

        auto cr = std::make_unique<ClientCredits>(hash.data());
        c->setCredits(cr.get());
        c->setUploadFileID(m_file);
        c->setReqUpFileId(m_fileHash.data());
        // Higher i => waited longer => higher score.
        c->restoreWaitStartTime(static_cast<uint32>(1000 * (i + 1)));

        QVERIFY(queue.addRestoredClient(c.get()));
        credits.push_back(std::move(cr));
        clients.push_back(std::move(c));
    }
    QCOMPARE(queue.waitingUserCount(), 150);

    QCOMPARE(store.loadAndInject(&queue, storePath()), 0);   // unblocks saving
    QVERIFY(store.saveNow(&queue, storePath()));

    const auto contents = UploadQueueFile::read(storePath());
    QCOMPARE(contents.records.size(), static_cast<size_t>(kMaxSavedQueueClients));

    // Best first, and the 100 kept are the 100 longest waits (i = 50..149).
    for (size_t i = 1; i < contents.records.size(); ++i) {
        QVERIFY2(contents.records[i - 1].waitedSeconds >= contents.records[i].waitedSeconds,
                 "records must be written best-score first");
    }
    QVERIFY(contents.records.front().waitedSeconds >= 149);
}

void tst_UploadQueueStore::save_skipsClientsWithoutAHash()
{
    UploadQueue queue;
    UploadQueueStore store;

    UpDownClient hashless;
    hashless.setUserAddress(Address::fromString(QStringLiteral("77.13.1.9")));
    hashless.setUserPort(4662);
    hashless.setUploadFileID(m_file);
    hashless.setReqUpFileId(m_fileHash.data());
    QVERIFY(queue.addRestoredClient(&hashless));
    QCOMPARE(queue.waitingUserCount(), 1);

    QCOMPARE(store.loadAndInject(&queue, storePath()), 0);
    QVERIFY(store.saveNow(&queue, storePath()));
    QVERIFY2(UploadQueueFile::read(storePath()).records.empty(),
             "a hashless waiter cannot be restored, so it must not be stored");
}

// ===========================================================================
// Load / injection
// ===========================================================================

// The core requirement: restored peers wait their turn, they are not dialled on startup.
void tst_UploadQueueStore::load_injectsOntoWaitingListWithoutDialling()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    std::vector<QueuedClientRecord> records;
    for (uint8 i = 1; i <= 5; ++i) {
        QueuedClientRecord rec = makeRecord(i, m_fileHash);
        rec.waitedSeconds = 100u * i;
        records.push_back(rec);
    }
    QVERIFY(UploadQueueFile::write(storePath(), records, now));

    UploadQueue queue;
    QSignalSpy addedSpy(&queue, &UploadQueue::clientAddedToQueue);
    QSignalSpy startedSpy(&queue, &UploadQueue::uploadStarted);

    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 5);

    QCOMPARE(queue.waitingUserCount(), 5);
    QCOMPARE(queue.uploadQueueLength(), 0);
    QCOMPARE(addedSpy.count(), 5);
    QVERIFY2(startedSpy.count() == 0,
             "restoring must not promote anyone to an upload slot");

    // And they are registered with ClientList, or the 1 s reaper would delete them.
    QCOMPARE(m_clientList->clientCount(), 5);
}

void tst_UploadQueueStore::load_preservesRelativeQueueOrder()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    std::vector<QueuedClientRecord> records;
    for (uint8 i = 1; i <= 4; ++i) {
        QueuedClientRecord rec = makeRecord(i, m_fileHash);
        rec.waitedSeconds = 4000u - 500u * i;    // written best-first
        records.push_back(rec);
    }
    QVERIFY(UploadQueueFile::write(storePath(), records, now));

    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 4);

    std::vector<uint64> scores;
    queue.forEachWaiting([&](UpDownClient* c) { scores.push_back(c->score(false)); });
    QCOMPARE(scores.size(), size_t{4});
    for (size_t i = 1; i < scores.size(); ++i) {
        QVERIFY2(scores[i - 1] > scores[i],
                 "the peer that had waited longest must still outrank the others");
    }
}

void tst_UploadQueueStore::load_skipsUnsharedFile()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QueuedClientRecord rec = makeRecord(1, m_fileHash);
    std::memset(rec.reqUpFileId.data(), 0x11, rec.reqUpFileId.size());   // not shared
    QVERIFY(UploadQueueFile::write(storePath(), {rec}, now));

    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 0);
    QCOMPARE(queue.waitingUserCount(), 0);
}

void tst_UploadQueueStore::load_skipsFilteredAddress()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QueuedClientRecord rec = makeRecord(1, m_fileHash);
    rec.userIDHybrid = rec.userIPv4.toUint32();      // HighID: no callback route
    QVERIFY(UploadQueueFile::write(storePath(), {rec}, now));

    IPFilter filter;
    const uint32 host = rec.userIPv4.toUint32();   // addIPRange takes host byte order
    filter.addIPRange(host, host, 0, "uqs-test");
    theApp.ipFilter = &filter;
    QVERIFY2(filter.isFiltered(rec.userIPv4), "fixture check: the address must be filtered");

    UploadQueue queue;
    UploadQueueStore store;
    QVERIFY2(store.loadAndInject(&queue, storePath()) == 0,
             "the stored file is untrusted input and must be re-vetted on load");

    theApp.ipFilter = nullptr;
}

void tst_UploadQueueStore::load_skipsClientAlreadyKnown()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QueuedClientRecord rec = makeRecord(1, m_fileHash);
    QVERIFY(UploadQueueFile::write(storePath(), {rec}, now));

    // The same peer is already live this session.
    UpDownClient existing;
    existing.setUserHash(rec.userHash.data());
    existing.setUserAddress(rec.userIPv4);
    existing.setUserPort(rec.userPort);
    m_clientList->addClient(&existing);

    UploadQueue queue;
    UploadQueueStore store;
    QVERIFY2(store.loadAndInject(&queue, storePath()) == 0,
             "ClientList::addClient only checks pointer identity, so the dedup must be explicit");
    QCOMPARE(queue.waitingUserCount(), 0);

    m_clientList->removeClient(&existing);
}

// Past kSlotResumeSeconds a slot is not dialled back: the peer waits from zero, as anyone
// whose slot ended.
void tst_UploadQueueStore::load_expiredSlotHolderWaitsFromZero()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QueuedClientRecord rec = makeRecord(7, m_fileHash);
    rec.hadSlot       = true;
    rec.slotSeconds   = 300;
    rec.waitedSeconds = 3000;
    QVERIFY(UploadQueueFile::write(storePath(), {rec}, now - kSlotResumeSeconds - 5));

    UploadQueue queue;
    QSignalSpy startedSpy(&queue, &UploadQueue::uploadStarted);
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 1);
    QCOMPARE(queue.uploadQueueLength(), 0);
    QCOMPARE(startedSpy.count(), 0);
    QCOMPARE(queue.waitingUserCount(), 1);
    queue.forEachWaiting([](UpDownClient* c) { QVERIFY(c->getWaitTimeDelay() < 5000); });
}

// The 1 h limit is about silence, not about the wait: 3 h earned before the restart stay.
void tst_UploadQueueStore::load_longWaitSurvivesTheNextReask()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QueuedClientRecord rec = makeRecord(7, m_fileHash);
    rec.waitedSeconds           = 3 * 3600;
    rec.sinceLastRequestSeconds = 600;
    QVERIFY(UploadQueueFile::write(storePath(), {rec}, now - 600));

    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 1);
    UpDownClient* client = nullptr;
    queue.forEachWaiting([&](UpDownClient* c) { client = c; });
    QVERIFY(client);

    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(client->getWaitTimeDelay() >= 3 * 3600 * 1000);
}

// Asked 50 min before the save, 5 min offline, 6 more min silent: over the hour together.
void tst_UploadQueueStore::load_offlineGapCountsAsSilence()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QueuedClientRecord rec = makeRecord(7, m_fileHash);
    rec.waitedSeconds           = 3 * 3600;
    rec.sinceLastRequestSeconds = 50 * 60;
    QVERIFY(UploadQueueFile::write(storePath(), {rec}, now - 300));

    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 1);
    UpDownClient* client = nullptr;
    queue.forEachWaiting([&](UpDownClient* c) { client = c; });
    QVERIFY(client);

    const uint64 silent = getTickCount() - client->lastUpRequest();
    QVERIFY(silent >= 55 * 60 * 1000 && silent < 56 * 60 * 1000);
    client->setLastUpRequest(client->lastUpRequest() - 6 * 60 * 1000);
    QVERIFY(queue.addClientToQueue(client));
    QVERIFY(client->getWaitTimeDelay() < 5000);
}

// Back on the waiting list after a slot: the file gets the running wait, not the one
// frozen at the grant.
void tst_UploadQueueStore::save_waitRunsAgainAfterASlot()
{
    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 0);   // unblocks saving

    auto client = std::make_unique<UpDownClient>();
    std::array<uint8, 16> hash{};
    hash.fill(0x31);
    ClientCredits credits(hash.data());
    client->setUserHash(hash.data());
    client->setUserAddress(Address::fromString(QStringLiteral("77.13.31.9")));
    client->setUserPort(4662);
    client->setCredits(&credits);
    client->setUploadFileID(m_file);
    client->setReqUpFileId(m_fileHash.data());
    client->restoreWaitStartTime(60'000);
    client->setUploadState(UploadState::Uploading);
    client->setUploadState(UploadState::None);
    QTest::qWait(1100);
    QVERIFY(queue.addRestoredClient(client.get()));

    QVERIFY(store.saveNow(&queue, storePath()));
    const auto contents = UploadQueueFile::read(storePath());
    QCOMPARE(contents.records.size(), size_t{1});
    QVERIFY(contents.records.front().waitedSeconds >= 61);
    queue.removeFromWaitingQueue(client.get());
}

// A slot held for hours: its last request is older than the expiry, the peer is not.
void tst_UploadQueueStore::save_longSlotIsNotSilent()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QueuedClientRecord rec = makeRecord(7, m_fileHash);
    rec.hadSlot = true;
    QVERIFY(UploadQueueFile::write(storePath(), {rec}, now));

    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 1);
    UpDownClient* client = nullptr;
    queue.forEachUploading([&](UpDownClient* c) { client = c; });
    if (!client)
        QSKIP("slot could not be dialled here");
    client->setUploadState(UploadState::Uploading);
    client->setLastUpRequest(getTickCount() - 2 * MAX_PURGEQUEUETIME);

    QVERIFY(store.saveNow(&queue, storePath()));
    const auto contents = UploadQueueFile::read(storePath());
    QCOMPARE(contents.records.size(), size_t{1});
    QVERIFY(contents.records.front().hadSlot);
    QCOMPARE(contents.records.front().sinceLastRequestSeconds, uint32{0});
}

void tst_UploadQueueStore::load_marksLoadedEvenWhenFileMissing()
{
    UploadQueue queue;
    UploadQueueStore store;
    QVERIFY(!store.hasLoaded());
    QCOMPARE(store.loadAndInject(&queue, storePath()), 0);   // no file at all
    QVERIFY2(store.hasLoaded(), "a fresh install still counts as loaded, which unblocks saving");
}

// ===========================================================================
// Obfuscation
// ===========================================================================

// Regression pin for the two traps that would silently disable obfuscation for restored
// peers: setConnectOptions() ANDs each bit with its bool arguments, and kadVersion is what
// shouldReceiveCryptUDPPackets() tests before obfuscating outgoing UDP.
void tst_UploadQueueStore::obfuscation_cryptFlagsAndKadVersionSurvive()
{
    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QueuedClientRecord rec = makeRecord(1, m_fileHash);
    rec.connectOptions = 0x01 | 0x02 | 0x04 | 0x08;   // supports+requests+requires+callback
    rec.kadVersion     = KADEMLIA_VERSION8_49b;
    rec.udpVer         = 4;
    QVERIFY(UploadQueueFile::write(storePath(), {rec}, now));

    UploadQueue queue;
    UploadQueueStore store;
    QCOMPARE(store.loadAndInject(&queue, storePath()), 1);

    UpDownClient* restored = nullptr;
    queue.forEachWaiting([&](UpDownClient* c) { restored = c; });
    QVERIFY(restored);

    QVERIFY2(restored->supportsCryptLayer(), "crypt bits must survive setConnectOptions");
    QVERIFY(restored->requestsCryptLayer());
    QVERIFY(restored->requiresCryptLayer());
    QVERIFY2(restored->supportsDirectUDPCallback(),
             "callback=true must be passed, or firewalled peers become unreachable");
    QCOMPARE(restored->kadVersion(), uint8(KADEMLIA_VERSION8_49b));
    QCOMPARE(restored->udpVer(), uint8(4));

    // Obfuscated UDP now follows MFC's rule: our own settings, a public IP and the peer's
    // hash, with the Kad version out of it entirely (an ed2k-only peer asking for
    // obfuscation used to be answered in the clear and drop the answer).
    const bool savedSupported = thePrefs.cryptLayerSupported();
    const bool savedRequested = thePrefs.cryptLayerRequested();
    const uint32 savedPublicIP = theApp.publicIP();
    thePrefs.setCryptLayerSupported(true);
    thePrefs.setCryptLayerRequested(true);
    theApp.setPublicIP(0x0A141E28);          // asymmetric, so a byte swap would show
    const bool obfuscated = restored->shouldReceiveCryptUDPPackets();
    const bool noPublicIP = (theApp.setPublicIP(0), restored->shouldReceiveCryptUDPPackets());
    thePrefs.setCryptLayerSupported(savedSupported);
    thePrefs.setCryptLayerRequested(savedRequested);
    theApp.setPublicIP(savedPublicIP);

    QVERIFY2(obfuscated, "restored crypt flags must still produce obfuscated UDP");
    QVERIFY2(!noPublicIP, "without a public IP MFC sends plaintext");
    QVERIFY2(restored->hasValidHash(),
             "the user hash is the RC4 key seed for an obfuscated outgoing connect");
}

// ===========================================================================
// Software version
// ===========================================================================

void tst_UploadQueueStore::version_survivesRestartCycles_data()
{
    QTest::addColumn<uint32>("clientVersion");
    QTest::addColumn<uint8>("emuleVersion");
    QTest::addColumn<uint8>("compatibleClient");
    QTest::addColumn<bool>("emuleHash");
    QTest::addColumn<QString>("expected");

    // Double decode showed 0.50a as 0.48g, 0.70b as 0.68d, aMule 2.3.3 as 1.70.4
    QTest::newRow("eMule 0.50a") << makeClientVersion(0, 50, 0) << uint8(0x99) << uint8(0) << true
                                 << QStringLiteral("eMule v0.50a");
    QTest::newRow("eMule 0.70b") << makeClientVersion(0, 70, 1) << uint8(0x99) << uint8(0) << true
                                 << QStringLiteral("eMule v0.70b");
    QTest::newRow("aMule 2.3.3") << makeClientVersion(2, 3, 3) << uint8(0x99) << uint8(3) << true
                                 << QStringLiteral("aMule v2.3.3");
    // 0x99 without the eMule hash marker must not fall into the eDonkey branch
    QTest::newRow("eMule 0.60d unmarked hash") << makeClientVersion(0, 60, 3) << uint8(0x99) << uint8(0)
                                               << false << QStringLiteral("eMule v0.60d");
    // Old mule info: version comes from emuleVersion alone
    QTest::newRow("eMule 0.44 mule info") << makeClientVersion(0, 44, 0) << uint8(0x44) << uint8(0)
                                          << true << QStringLiteral("eMule v0.44");
    QTest::newRow("eDonkey 0.60") << makeClientVersion(0, 60, 0) << uint8(0) << uint8(0) << false
                                  << QStringLiteral("eDonkey v0.60");
}

void tst_UploadQueueStore::version_survivesRestartCycles()
{
    QFETCH(uint32, clientVersion);
    QFETCH(uint8, emuleVersion);
    QFETCH(uint8, compatibleClient);
    QFETCH(bool, emuleHash);
    QFETCH(QString, expected);

    QueuedClientRecord rec = makeRecord(1, m_fileHash);
    if (emuleHash) {
        rec.userHash[5]  = 14;
        rec.userHash[14] = 111;
    }
    rec.clientVersion    = clientVersion;
    rec.emuleVersion     = emuleVersion;
    rec.compatibleClient = compatibleClient;
    QVERIFY(UploadQueueFile::write(storePath(), {rec},
                                   static_cast<uint32>(QDateTime::currentSecsSinceEpoch())));

    // Each round = one core restart: restore, then save what was restored
    for (int round = 1; round <= 3; ++round) {
        {
            UploadQueue queue;
            UploadQueueStore store;
            QCOMPARE(store.loadAndInject(&queue, storePath()), 1);

            UpDownClient* restored = nullptr;
            queue.forEachWaiting([&](UpDownClient* c) { restored = c; });
            QVERIFY(restored);
            QCOMPARE(restored->clientSoftwareStr(), expected);
            QCOMPARE(restored->clientVersion(), clientVersion);
            QVERIFY2(!restored->extProtocolAvailable(), "restore must not fake a received hello");

            QVERIFY(store.saveNow(&queue, storePath()));
        }
        // Next restart starts with an empty client list
        m_clientList = std::make_unique<ClientList>();
        theApp.clientList = m_clientList.get();

        const auto contents = UploadQueueFile::read(storePath());
        QCOMPARE(contents.records.size(), size_t{1});
        QCOMPARE(contents.records.front().clientVersion, clientVersion);
        QCOMPARE(contents.records.front().emuleVersion, emuleVersion);
    }
}

// ===========================================================================
// Connectivity gate
// ===========================================================================

// theApp.isConnected() is false here (no ServerConnect, no Kad), which is the whole point:
// while offline we must neither restore nor overwrite the stored queue.
void tst_UploadQueueStore::process_doesNotLoadOrSaveWhileOffline()
{
    QVERIFY(!theApp.isConnected());

    const uint32 now = static_cast<uint32>(QDateTime::currentSecsSinceEpoch());
    QVERIFY(UploadQueueFile::write(storePath(), {makeRecord(1, m_fileHash)}, now));
    const qint64 sizeBefore = QFileInfo(storePath()).size();

    UploadQueue queue;
    UploadQueueStore store;
    for (int i = 0; i < 5; ++i)
        store.process(&queue, storePath());

    QVERIFY(!store.hasLoaded());
    QCOMPARE(queue.waitingUserCount(), 0);
    QCOMPARE(QFileInfo(storePath()).size(), sizeBefore);
    QCOMPARE(UploadQueueFile::read(storePath()).records.size(), size_t{1});
}

QTEST_MAIN(tst_UploadQueueStore)
#include "tst_UploadQueueStore.moc"
