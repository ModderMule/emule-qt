/// @file tst_KnownFile.cpp
/// @brief Tests for files/KnownFile — part counts, priority, serialization,
///        purge, upload client tracking, auto-priority, metadata, signals.

#include "FileNameSamples.h"
#include "TestHelpers.h"
#include "TestFixtures.h"
#include "client/ClientList.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadPrefs.h"
#include "crypto/MD4Hash.h"
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/SharedFileUpgrade.h"
#include "media/MediaInfo.h"
#include "prefs/Preferences.h"
#include "protocol/Tag.h"
#include "utils/DiskLoadLimiter.h"

#include <QDateTime>
#include "utils/SafeFile.h"

#include <QBuffer>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTest>

#include <cstring>
#include <ctime>
#include <limits>

using namespace eMule;

// ---------------------------------------------------------------------------
// Helpers for synthetic AVI construction (shared with tst_MediaInfo)
// ---------------------------------------------------------------------------

static void putLE32(QByteArray& buf, uint32 val)
{
    buf.append(static_cast<char>(val & 0xFF));
    buf.append(static_cast<char>((val >> 8) & 0xFF));
    buf.append(static_cast<char>((val >> 16) & 0xFF));
    buf.append(static_cast<char>((val >> 24) & 0xFF));
}

static void putLE16(QByteArray& buf, uint16 val)
{
    buf.append(static_cast<char>(val & 0xFF));
    buf.append(static_cast<char>((val >> 8) & 0xFF));
}

static constexpr uint32 fourCC(char a, char b, char c, char d)
{
    return static_cast<uint32>(static_cast<uint8>(a))
         | (static_cast<uint32>(static_cast<uint8>(b)) << 8)
         | (static_cast<uint32>(static_cast<uint8>(c)) << 16)
         | (static_cast<uint32>(static_cast<uint8>(d)) << 24);
}

static QByteArray buildMinimalAVI()
{
    QByteArray strhData;
    putLE32(strhData, fourCC('v','i','d','s'));
    putLE32(strhData, 0);
    putLE32(strhData, 0);
    putLE16(strhData, 0);
    putLE16(strhData, 0);
    putLE32(strhData, 0);
    putLE32(strhData, 1);       // dwScale
    putLE32(strhData, 25);      // dwRate (25 fps)
    putLE32(strhData, 0);
    putLE32(strhData, 100);     // dwLength (100 frames = 4 sec)
    putLE32(strhData, 0);
    putLE32(strhData, 0);
    putLE32(strhData, 0);
    putLE16(strhData, 0); putLE16(strhData, 0);
    putLE16(strhData, 320); putLE16(strhData, 240);

    QByteArray strhChunk;
    putLE32(strhChunk, fourCC('s','t','r','h'));
    putLE32(strhChunk, static_cast<uint32>(strhData.size()));
    strhChunk.append(strhData);

    QByteArray bmi;
    putLE32(bmi, 40);
    putLE32(bmi, 320);
    putLE32(bmi, 240);
    putLE16(bmi, 1);
    putLE16(bmi, 24);
    putLE32(bmi, fourCC('D','I','V','X'));
    putLE32(bmi, 320*240*3);
    putLE32(bmi, 0); putLE32(bmi, 0);
    putLE32(bmi, 0); putLE32(bmi, 0);

    QByteArray strfChunk;
    putLE32(strfChunk, fourCC('s','t','r','f'));
    putLE32(strfChunk, static_cast<uint32>(bmi.size()));
    strfChunk.append(bmi);

    QByteArray strlPayload;
    strlPayload.append(strhChunk);
    strlPayload.append(strfChunk);

    QByteArray strlList;
    putLE32(strlList, fourCC('L','I','S','T'));
    putLE32(strlList, static_cast<uint32>(4 + strlPayload.size()));
    putLE32(strlList, fourCC('s','t','r','l'));
    strlList.append(strlPayload);

    QByteArray hdrlList;
    putLE32(hdrlList, fourCC('L','I','S','T'));
    putLE32(hdrlList, static_cast<uint32>(4 + strlList.size()));
    putLE32(hdrlList, fourCC('h','d','r','l'));
    hdrlList.append(strlList);

    QByteArray moviList;
    putLE32(moviList, fourCC('L','I','S','T'));
    putLE32(moviList, 4);
    putLE32(moviList, fourCC('m','o','v','i'));

    QByteArray payload;
    putLE32(payload, fourCC('A','V','I',' '));
    payload.append(hdrlList);
    payload.append(moviList);

    QByteArray riff;
    putLE32(riff, fourCC('R','I','F','F'));
    putLE32(riff, static_cast<uint32>(payload.size()));
    riff.append(payload);

    return riff;
}

static QString writeTempFile(const QByteArray& data, const QString& suffix)
{
    auto* tmp = new QTemporaryFile(QDir::tempPath() + QStringLiteral("/tst_knownfile_XXXXXX") + suffix);
    tmp->setAutoRemove(true);
    if (!tmp->open()) {
        delete tmp;
        return {};
    }
    tmp->write(data);
    tmp->flush();
    static QList<QTemporaryFile*> s_files;
    s_files.append(tmp);
    return tmp->fileName();
}

// ---------------------------------------------------------------------------
// Test class
// ---------------------------------------------------------------------------

class tst_KnownFile : public QObject {
    Q_OBJECT

private slots:
    void sharedInKad_followsMfc();
    // --- Existing tests ---
    void construct_default();
    void setFileSize_partCounts();
    void priority_setAndGet();
    void priority_invalid();
    void load_flagsAreTheMetaDataVersion_data();
    void load_flagsAreTheMetaDataVersion();
    void saveLoad_keepsAutoPriorityAndMediaTags();
    void loadWriteRoundTrip();
    void fileNames_areKeptInKnownMet();
    void shouldPartiallyPurgeFile();
    void publishTimes();
    void statisticFile_embedded();
    void setFileName_basic();

    // --- Upload client tracking ---
    void addRemoveUploadingClient();

    // --- Auto-priority ---
    void updateAutoUpPriority_low();
    void updateAutoUpPriority_normal();
    void updateAutoUpPriority_high();
    void updateAutoUpPriority_notAuto();

    // --- Signal emissions ---
    void priorityChanged_signal();
    void publishedED2K_signal();

    // --- Metadata ---
    void removeMetaDataTags();
    void updateMetaDataTags_aviFile();

    // --- Frame grabbing ---
    void requestGrabFrames_signal();
    void requestGrabFrames_nonVideo();

    // --- Comment / rating (the user's own) ---
    void setComment_roundTripsThroughIni();
    void setComment_survivesNonAscii();
    void setComment_marksUploadersDirty();
    void setComment_unchangedIsANoOp();
    void setComment_rearmsTheKadNotesPublish();
    void setComment_truncatesAndClampsLikeTheWire();
    void setComment_leavesTheAggregateAlone();

    // --- Hashing (Phase 3) ---
    void createHash_emptyData();
    void createHash_smallData();
    void createHash_exactPartSize();
    void createHash_shortDataIsAFailure();
    void createFromFile_smallFile();
    void createFromFile_zeroFile();
    void createFromFile_partBoundaryAddsTheEmptyPartHash_data();
    void createFromFile_partBoundaryAddsTheEmptyPartHash();
    void createFromFile_nonExistent();
    void createFromFile_stopsWhenCancelled();
    void createFromFile_allowsDeletionWhileHashing_data();
    void createFromFile_allowsDeletionWhileHashing();
    void createFromFile_aichOnItsOwnThreadMatchesInline_data();
    void createFromFile_aichOnItsOwnThreadMatchesInline();
    void createFromFile_setsDate();
    void createFromFile_refusesAFileThatChangedSinceTheScan();
    void upgradeVersion_isStampedStoredAndComparedOnLoad();
    void upgrade_doesOnlyTheWorkAFileMissed();
    void audioLanguages_areKeptInKnownMet();
    void containerCheck_isKeptInKnownMet();
    void createFromFile_progressCallback();
    void updatePartsInfo_noClients();
    void updatePartsInfo_usesUploaderStatusAndCompleteCounts();
    void publishSrc_timing();
    void publishSrc_firewalledNeedsABuddy();
    void publishSrc_firewalledWithIPv6NeedsNoBuddy();
    void publishSrc_newBuddyRepublishes();
    void publishSrc_newBuddyPortSameIPRepublishes();
    void publishSrc_openNodeNeedsNoBuddy();
    void publishNotes_timing();
    void createHashFromMemory_basic();
    void createHashFromFile_basic();
    void diskLoadLimiter_pausesInProportionToReadTime();
    void diskLoadLimiter_neverPausesTheMainThread();
    void diskLoadLimiter_sharesOneBudgetPerVolume();
};

// ---------------------------------------------------------------------------
// Existing tests (unchanged)
// ---------------------------------------------------------------------------

void tst_KnownFile::construct_default()
{
    KnownFile f;
    QCOMPARE(f.partCount(), uint16{0});
    QCOMPARE(f.ed2kPartCount(), uint16{0});
    // auto starts at High (MFC CKnownFile ctor)
    QCOMPARE(f.upPriority(), kPrHigh);
    QVERIFY(f.isAutoUpPriority());

    thePrefs.setAutoSharedFilesPriority(false);
    KnownFile manual;
    thePrefs.setAutoSharedFilesPriority(true);
    QCOMPARE(manual.upPriority(), kPrNormal);
    QVERIFY(!manual.isAutoUpPriority());

    QVERIFY(!f.publishedED2K());
    QCOMPARE(f.kadFileSearchID(), uint32{0});
    QCOMPARE(f.lastPublishTimeKadSrc(), time_t{0});
    QCOMPARE(f.lastPublishTimeKadNotes(), time_t{0});
    QVERIFY(!f.isAICHRecoverHashSetAvailable());
    QCOMPARE(f.completeSourcesCount(), uint16{1});
    QCOMPARE(f.uploadingClientCount(), 0);
    QVERIFY(!f.hasUploadingClients());
    QVERIFY(f.notifier() != nullptr);
}

void tst_KnownFile::setFileSize_partCounts()
{
    KnownFile f;

    f.setFileSize(0);
    QCOMPARE(f.partCount(), uint16{0});
    QCOMPARE(f.ed2kPartCount(), uint16{0});

    f.setFileSize(1);
    QCOMPARE(f.partCount(), uint16{1});
    QCOMPARE(f.ed2kPartCount(), uint16{1});

    f.setFileSize(PARTSIZE - 1);
    QCOMPARE(f.partCount(), uint16{1});
    QCOMPARE(f.ed2kPartCount(), uint16{1});

    f.setFileSize(PARTSIZE);
    QCOMPARE(f.partCount(), uint16{1});
    QCOMPARE(f.ed2kPartCount(), uint16{2});

    f.setFileSize(PARTSIZE + 1);
    QCOMPARE(f.partCount(), uint16{2});
    QCOMPARE(f.ed2kPartCount(), uint16{2});

    f.setFileSize(PARTSIZE * 2);
    QCOMPARE(f.partCount(), uint16{2});
    QCOMPARE(f.ed2kPartCount(), uint16{3});

    f.setFileSize(PARTSIZE * 3 + 1);
    QCOMPARE(f.partCount(), uint16{4});
    QCOMPARE(f.ed2kPartCount(), uint16{4});
}

void tst_KnownFile::priority_setAndGet()
{
    KnownFile f;

    f.setUpPriority(kPrVeryLow);
    QCOMPARE(f.upPriority(), kPrVeryLow);

    f.setUpPriority(kPrLow);
    QCOMPARE(f.upPriority(), kPrLow);

    f.setUpPriority(kPrNormal);
    QCOMPARE(f.upPriority(), kPrNormal);

    f.setUpPriority(kPrHigh);
    QCOMPARE(f.upPriority(), kPrHigh);

    f.setUpPriority(kPrVeryHigh);
    QCOMPARE(f.upPriority(), kPrVeryHigh);

    f.setAutoUpPriority(true);
    QVERIFY(f.isAutoUpPriority());
    f.setAutoUpPriority(false);
    QVERIFY(!f.isAutoUpPriority());
}

void tst_KnownFile::priority_invalid()
{
    KnownFile f;
    f.setUpPriority(255);
    QCOMPARE(f.upPriority(), kPrNormal);

    f.setUpPriority(99);
    QCOMPARE(f.upPriority(), kPrNormal);
}

// One known.met record of a small file: date, hash, no part hashes, the given tags.
static QByteArray knownRecord(const std::vector<Tag>& tags)
{
    SafeMemFile mem;
    mem.writeUInt32(1700000000);
    uint8 hash[16];
    std::memset(hash, 0x5A, 16);
    mem.write(hash, 16);
    mem.writeUInt16(0);
    mem.writeUInt32(static_cast<uint32>(tags.size() + 2));
    Tag(FT_FILENAME, QStringLiteral("song.mp3")).writeNewEd2kTag(mem, UTF8Mode::OptBOM);
    Tag(FT_FILESIZE, uint32{5000}).writeNewEd2kTag(mem);
    for (const Tag& tag : tags)
        tag.writeNewEd2kTag(mem, UTF8Mode::OptBOM);
    return mem.takeBuffer();
}

// FT_FLAGS is the metadata version, as in the reference client; auto priority lives
// in FT_ULPRIORITY alone.
void tst_KnownFile::load_flagsAreTheMetaDataVersion_data()
{
    QTest::addColumn<int>("flags");        // -1 = no tag
    QTest::addColumn<bool>("tagsKept");
    QTest::newRow("reference, current version") << 2 << true;
    QTest::newRow("older build, auto priority") << 0 << true;
    QTest::newRow("older build, fixed priority") << 1 << true;
    QTest::newRow("no version: tags untrusted") << -1 << false;
}

void tst_KnownFile::load_flagsAreTheMetaDataVersion()
{
    QFETCH(int, flags);
    QFETCH(bool, tagsKept);

    std::vector<Tag> tags;
    tags.emplace_back(FT_ULPRIORITY, uint32{kPrHigh});
    if (flags >= 0)
        tags.emplace_back(FT_FLAGS, static_cast<uint32>(flags));
    tags.emplace_back(FT_MEDIA_LENGTH, uint32{215});
    tags.emplace_back(FT_MEDIA_CODEC, QStringLiteral("mp3"));

    SafeMemFile in(knownRecord(tags));
    KnownFile loaded;
    QVERIFY(loaded.loadFromFile(in));

    // The priority is never touched by the flags, whatever their value.
    QCOMPARE(loaded.upPriority(), kPrHigh);
    QVERIFY(!loaded.isAutoUpPriority());

    QCOMPARE(loaded.getTag(FT_MEDIA_LENGTH) != nullptr, tagsKept);
    QCOMPARE(loaded.metaDataVer(), tagsKept ? KnownFile::kMetaDataVer : uint32{0});
}

void tst_KnownFile::saveLoad_keepsAutoPriorityAndMediaTags()
{
    KnownFile original;
    uint8 hash[16];
    std::memset(hash, 0x3C, 16);
    original.setFileHash(hash);
    original.setFileSize(5000);
    original.setFileName(QStringLiteral("song.mp3"));
    original.setAutoUpPriority(true);
    original.addTagUnique(Tag(FT_MEDIA_LENGTH, uint32{215}));
    original.setMetaDataVer(KnownFile::kMetaDataVer);

    SafeMemFile mem;
    QVERIFY(original.writeToFile(mem));
    mem.seek(0, 0);
    KnownFile loaded;
    QVERIFY(loaded.loadFromFile(mem));
    QVERIFY(loaded.isAutoUpPriority());
    QCOMPARE(loaded.metaDataVer(), KnownFile::kMetaDataVer);
    QCOMPARE(loaded.getTag(FT_MEDIA_LENGTH)->intValue(), uint32{215});

    // Without media tags no version tag is written at all.
    KnownFile bare;
    bare.setFileHash(hash);
    bare.setFileSize(5000);
    bare.setFileName(QStringLiteral("notes.txt"));
    bare.setAutoUpPriority(false);
    bare.setUpPriority(kPrLow);
    SafeMemFile mem2;
    QVERIFY(bare.writeToFile(mem2));
    mem2.seek(0, 0);
    KnownFile bareLoaded;
    QVERIFY(bareLoaded.loadFromFile(mem2));
    QCOMPARE(bareLoaded.getTag(FT_FLAGS), nullptr);
    QCOMPARE(bareLoaded.metaDataVer(), uint32{0});
    QCOMPARE(bareLoaded.upPriority(), kPrLow);
    QVERIFY(!bareLoaded.isAutoUpPriority());
}

// A changed letter and the file no longer matches the disk: hashed again at every start
void tst_KnownFile::fileNames_areKeptInKnownMet()
{
    for (const QString& name : eMule::testing::westernFileNames() + eMule::testing::unicodeFileNames()) {
        KnownFile original;
        uint8 hash[16];
        std::memset(hash, 0xAB, 16);
        original.setFileHash(hash);
        original.setFileSize(500);
        original.setFileName(name);
        const QString before = original.fileName();

        SafeMemFile mem;
        QVERIFY(original.writeToFile(mem));
        mem.seek(0, 0);
        KnownFile loaded;
        QVERIFY(loaded.loadFromFile(mem));
        QCOMPARE(loaded.fileName(), before);
        QCOMPARE(loaded.fileName(), name);
    }
}

void tst_KnownFile::loadWriteRoundTrip()
{
    KnownFile original;

    uint8 hash[16];
    std::memset(hash, 0xAB, 16);
    original.setFileHash(hash);
    original.setFileSize(PARTSIZE * 2 + 500);
    original.setFileName(QStringLiteral("test_video.mkv"));
    original.setUtcFileDate(1700000000);
    original.setLastSeen(1700100000);
    original.setUpPriority(kPrHigh);
    original.setAutoUpPriority(false);
    original.setPublishedED2K(true);
    original.setLastPublishTimeKadSrc(1700050000);
    original.setLastPublishTimeKadNotes(1700060000);

    original.statistic.setAllTimeRequests(42);
    original.statistic.setAllTimeAccepts(10);
    original.statistic.setAllTimeTransferred(999888777);

    SafeMemFile memFile;
    QVERIFY(original.writeToFile(memFile));

    memFile.seek(0, 0);
    KnownFile loaded;
    QVERIFY(loaded.loadFromFile(memFile));

    QCOMPARE(loaded.fileName(), QStringLiteral("test_video.mkv"));
    QCOMPARE(loaded.fileSize(), original.fileSize());
    QVERIFY(md4equ(loaded.fileHash(), hash));
    QCOMPARE(loaded.utcFileDate(), time_t{1700000000});
    QCOMPARE(loaded.partCount(), original.partCount());
    QCOMPARE(loaded.ed2kPartCount(), original.ed2kPartCount());

    QCOMPARE(loaded.upPriority(), kPrHigh);
    QVERIFY(!loaded.isAutoUpPriority());

    QCOMPARE(loaded.lastSeen(), time_t{1700100000});
    QCOMPARE(loaded.lastPublishTimeKadSrc(), time_t{1700050000});
    QCOMPARE(loaded.lastPublishTimeKadNotes(), time_t{1700060000});

    QCOMPARE(loaded.statistic.allTimeRequests(), uint32{42});
    QCOMPARE(loaded.statistic.allTimeAccepts(), uint32{10});
    QCOMPARE(loaded.statistic.allTimeTransferred(), uint64{999888777});
}

void tst_KnownFile::shouldPartiallyPurgeFile()
{
    KnownFile f;

    f.setLastSeen(std::time(nullptr));
    QVERIFY(!f.shouldPartiallyPurgeFile());

    f.setLastSeen(std::time(nullptr) - DAY2S(32));
    QVERIFY(f.shouldPartiallyPurgeFile());

    f.setLastSeen(std::time(nullptr) - DAY2S(31));
    QVERIFY(!f.shouldPartiallyPurgeFile());
}

void tst_KnownFile::publishTimes()
{
    KnownFile f;
    QCOMPARE(f.lastPublishTimeKadSrc(), time_t{0});
    QCOMPARE(f.lastPublishTimeKadNotes(), time_t{0});

    f.setLastPublishTimeKadSrc(1234567890);
    QCOMPARE(f.lastPublishTimeKadSrc(), time_t{1234567890});

    f.setLastPublishTimeKadNotes(9876543210);
    QCOMPARE(f.lastPublishTimeKadNotes(), time_t{9876543210});
}

void tst_KnownFile::statisticFile_embedded()
{
    KnownFile f;
    f.statistic.addRequest();
    f.statistic.addRequest();
    f.statistic.addAccepted();
    f.statistic.addTransferred(5000);

    QCOMPARE(f.statistic.requests(), uint32{2});
    QCOMPARE(f.statistic.accepts(), uint32{1});
    QCOMPARE(f.statistic.transferred(), uint64{5000});
    QCOMPARE(f.statistic.allTimeRequests(), uint32{2});
    QCOMPARE(f.statistic.allTimeAccepts(), uint32{1});
    QCOMPARE(f.statistic.allTimeTransferred(), uint64{5000});
}

void tst_KnownFile::setFileName_basic()
{
    KnownFile f;
    f.setFileName(QStringLiteral("movie.avi"));
    QCOMPARE(f.fileName(), QStringLiteral("movie.avi"));
    QCOMPARE(f.fileType(), QStringLiteral(ED2KFTSTR_VIDEO));
}

// ---------------------------------------------------------------------------
// Upload client tracking
// ---------------------------------------------------------------------------

void tst_KnownFile::addRemoveUploadingClient()
{
    KnownFile f;
    f.setAutoUpPriority(false); // prevent auto-priority from changing things

    QSignalSpy updatedSpy(f.notifier(), &FileNotifier::fileUpdated);

    // Use dummy non-null pointers (we only store pointers, no dereferencing)
    auto* client1 = reinterpret_cast<UpDownClient*>(0x1000);
    auto* client2 = reinterpret_cast<UpDownClient*>(0x2000);

    // Add first client
    f.addUploadingClient(client1);
    QCOMPARE(f.uploadingClientCount(), 1);
    QVERIFY(f.hasUploadingClients());
    QCOMPARE(updatedSpy.count(), 1);

    // Duplicate add — ignored
    f.addUploadingClient(client1);
    QCOMPARE(f.uploadingClientCount(), 1);
    QCOMPARE(updatedSpy.count(), 1); // no extra signal

    // Add second client
    f.addUploadingClient(client2);
    QCOMPARE(f.uploadingClientCount(), 2);
    QCOMPARE(updatedSpy.count(), 2);

    // Null pointer — ignored
    f.addUploadingClient(nullptr);
    QCOMPARE(f.uploadingClientCount(), 2);
    QCOMPARE(updatedSpy.count(), 2);

    // Remove first client
    f.removeUploadingClient(client1);
    QCOMPARE(f.uploadingClientCount(), 1);
    QCOMPARE(updatedSpy.count(), 3);
    QCOMPARE(f.uploadingClients()[0], client2);

    // Remove non-existent — no signal
    f.removeUploadingClient(client1);
    QCOMPARE(f.uploadingClientCount(), 1);
    QCOMPARE(updatedSpy.count(), 3);

    // Remove last
    f.removeUploadingClient(client2);
    QCOMPARE(f.uploadingClientCount(), 0);
    QVERIFY(!f.hasUploadingClients());
}

// ---------------------------------------------------------------------------
// Auto-priority tests
// ---------------------------------------------------------------------------

// Fake client pointers must leave before the file dies: ~KnownFile detaches its uploaders
static void dropFakeUploaders(KnownFile& f)
{
    while (f.hasUploadingClients())
        f.removeUploadingClient(f.uploadingClients().back());
}

void tst_KnownFile::updateAutoUpPriority_low()
{
    KnownFile f;
    f.setAutoUpPriority(true);

    // Add 21 clients → should become Low priority
    for (int i = 1; i <= 21; ++i)
        f.addUploadingClient(reinterpret_cast<UpDownClient*>(static_cast<uintptr_t>(i)));

    QCOMPARE(f.upPriority(), kPrLow);
    dropFakeUploaders(f);
}

void tst_KnownFile::updateAutoUpPriority_normal()
{
    KnownFile f;
    f.setAutoUpPriority(true);

    // Add 5 clients → should be Normal
    for (int i = 1; i <= 5; ++i)
        f.addUploadingClient(reinterpret_cast<UpDownClient*>(static_cast<uintptr_t>(i)));

    QCOMPARE(f.upPriority(), kPrNormal);
    dropFakeUploaders(f);
}

void tst_KnownFile::updateAutoUpPriority_high()
{
    KnownFile f;
    f.setAutoUpPriority(true);

    // 0 clients → High (default for auto-priority)
    f.updateAutoUpPriority();
    QCOMPARE(f.upPriority(), kPrHigh);

    // 1 client → still High (count > 1 needed for Normal)
    f.addUploadingClient(reinterpret_cast<UpDownClient*>(uintptr_t{1}));
    QCOMPARE(f.upPriority(), kPrHigh);
    dropFakeUploaders(f);
}

void tst_KnownFile::updateAutoUpPriority_notAuto()
{
    KnownFile f;
    f.setAutoUpPriority(false);
    f.setUpPriority(kPrVeryHigh);

    QSignalSpy prioritySpy(f.notifier(), &FileNotifier::priorityChanged);
    prioritySpy.clear(); // clear the signal from setUpPriority

    // Manually call updateAutoUpPriority — should not change anything
    f.updateAutoUpPriority();
    QCOMPARE(f.upPriority(), kPrVeryHigh);
    QCOMPARE(prioritySpy.count(), 0);
}

// ---------------------------------------------------------------------------
// Signal emission tests
// ---------------------------------------------------------------------------

void tst_KnownFile::priorityChanged_signal()
{
    KnownFile f;
    QSignalSpy spy(f.notifier(), &FileNotifier::priorityChanged);

    f.setUpPriority(kPrHigh);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<uint8>(), kPrHigh);

    f.setUpPriority(kPrLow);
    QCOMPARE(spy.count(), 2);
    QCOMPARE(spy.at(1).at(0).value<uint8>(), kPrLow);
}

void tst_KnownFile::publishedED2K_signal()
{
    KnownFile f;
    QSignalSpy spy(f.notifier(), &FileNotifier::fileUpdated);

    f.setPublishedED2K(true);
    QVERIFY(f.publishedED2K());
    QCOMPARE(spy.count(), 1);

    f.setPublishedED2K(false);
    QVERIFY(!f.publishedED2K());
    QCOMPARE(spy.count(), 2);
}

// ---------------------------------------------------------------------------
// Metadata tests
// ---------------------------------------------------------------------------

void tst_KnownFile::removeMetaDataTags()
{
    KnownFile f;

    // Add some media tags manually
    f.addTagUnique(Tag(FT_MEDIA_LENGTH, uint32{120}));
    f.addTagUnique(Tag(FT_MEDIA_CODEC, QStringLiteral("DIVX")));
    f.addTagUnique(Tag(FT_MEDIA_ARTIST, QStringLiteral("Test Artist")));

    QVERIFY(f.getTag(FT_MEDIA_LENGTH) != nullptr);
    QVERIFY(f.getTag(FT_MEDIA_CODEC) != nullptr);
    QVERIFY(f.getTag(FT_MEDIA_ARTIST) != nullptr);

    f.removeMetaDataTags();

    QVERIFY(f.getTag(FT_MEDIA_LENGTH) == nullptr);
    QVERIFY(f.getTag(FT_MEDIA_CODEC) == nullptr);
    QVERIFY(f.getTag(FT_MEDIA_ARTIST) == nullptr);
    QCOMPARE(f.metaDataVer(), uint32{0});
}

void tst_KnownFile::updateMetaDataTags_aviFile()
{
    // Build a synthetic AVI and write it to a temp file
    QByteArray avi = buildMinimalAVI();
    QString path = writeTempFile(avi, QStringLiteral(".avi"));
    QVERIFY(!path.isEmpty());

    KnownFile f;
    f.setFileName(QStringLiteral("test.avi"));
    f.setFilePath(path);

    QSignalSpy spy(f.notifier(), &FileNotifier::metadataUpdated);

    f.updateMetaDataTags();

    // Should have emitted metadataUpdated
    QCOMPARE(spy.count(), 1);

    // Should have set metaDataVer
    QCOMPARE(f.metaDataVer(), KnownFile::kMetaDataVer);

    // Should have created FT_MEDIA_CODEC tag (DIVX video)
    const Tag* codecTag = f.getTag(FT_MEDIA_CODEC);
    QVERIFY(codecTag != nullptr);
    QVERIFY(codecTag->isStr());
    QCOMPARE(codecTag->strValue(), QStringLiteral("divx"));   // the searchable id, not a label
}

// ---------------------------------------------------------------------------
// Frame grabbing tests
// ---------------------------------------------------------------------------

void tst_KnownFile::requestGrabFrames_signal()
{
    KnownFile f;
    f.setFileName(QStringLiteral("movie.avi")); // video type
    f.setFilePath(QStringLiteral("/tmp/movie.avi"));

    QSignalSpy spy(f.notifier(), &FileNotifier::grabFramesRequested);

    f.requestGrabFrames(5, 1.5, true, 640);

    QCOMPARE(spy.count(), 1);
    auto args = spy.at(0);
    QCOMPARE(args.at(0).toString(), QStringLiteral("/tmp/movie.avi"));
    QCOMPARE(args.at(1).value<uint8>(), uint8{5});
    QCOMPARE(args.at(2).toDouble(), 1.5);
    QCOMPARE(args.at(3).toBool(), true);
    QCOMPARE(args.at(4).value<uint16>(), uint16{640});
}

void tst_KnownFile::requestGrabFrames_nonVideo()
{
    KnownFile f;
    f.setFileName(QStringLiteral("document.pdf")); // not video
    f.setFilePath(QStringLiteral("/tmp/document.pdf"));

    QSignalSpy spy(f.notifier(), &FileNotifier::grabFramesRequested);

    f.requestGrabFrames(5, 1.5, true, 640);

    // No signal emitted for non-video files
    QCOMPARE(spy.count(), 0);
}

// ---------------------------------------------------------------------------
// Hashing tests (Phase 3)
// ---------------------------------------------------------------------------

void tst_KnownFile::createHash_emptyData()
{
    // Hash of empty input via QIODevice
    QByteArray empty;
    QBuffer buf(&empty);
    buf.open(QIODevice::ReadOnly);

    uint8 hash[16]{};
    KnownFile::createHash(buf, 0, hash, nullptr);

    // Verify it matches MD4 of empty data
    MD4Hasher hasher;
    hasher.add(static_cast<const void*>(nullptr), 0);
    hasher.finish();
    QVERIFY(md4equ(hash, hasher.getHash()));
}

void tst_KnownFile::createHash_smallData()
{
    // Create small test data (1KB)
    QByteArray testData(1024, 'A');
    QBuffer buf(&testData);
    buf.open(QIODevice::ReadOnly);

    uint8 hash[16]{};
    KnownFile::createHash(buf, static_cast<uint64>(testData.size()), hash, nullptr);

    // Verify via direct MD4
    MD4Hasher hasher;
    hasher.add(testData.constData(), static_cast<std::size_t>(testData.size()));
    hasher.finish();
    QVERIFY(md4equ(hash, hasher.getHash()));
}

void tst_KnownFile::createHash_shortDataIsAFailure()
{
    // The file ended (or a read failed) before the promised length: the hash of what
    // arrived is not the hash of the file, and used to be returned as if it were.
    QByteArray testData(200 * 1024, 'T');
    QBuffer buf(&testData);
    buf.open(QIODevice::ReadOnly);

    uint8 hash[16]{};
    QVERIFY(!KnownFile::createHash(buf, static_cast<uint64>(testData.size()) + 1, hash, nullptr));

    // all of it, in reads larger than the old 8 KB: same hash as in one piece
    buf.seek(0);
    QVERIFY(KnownFile::createHash(buf, static_cast<uint64>(testData.size()), hash, nullptr));
    MD4Hasher hasher;
    hasher.add(testData.constData(), static_cast<std::size_t>(testData.size()));
    hasher.finish();
    QVERIFY(md4equ(hash, hasher.getHash()));
}

void tst_KnownFile::createHash_exactPartSize()
{
    // Create exactly PARTSIZE bytes
    QByteArray testData(static_cast<int>(PARTSIZE), '\x42');
    QBuffer buf(&testData);
    buf.open(QIODevice::ReadOnly);

    uint8 hash[16]{};
    KnownFile::createHash(buf, PARTSIZE, hash, nullptr);

    // Should produce valid non-null hash
    QVERIFY(!isnulmd4(hash));
}

void tst_KnownFile::createFromFile_smallFile()
{
    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("testfile.bin");
    const QString filePath = tmpDir.filePath(filename);

    // Write 5000 bytes of test data
    QFile f(filePath);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QByteArray data(5000, 'X');
    f.write(data);
    f.close();

    KnownFile kf;
    bool ok = kf.createFromFile(tmpDir.path(), filename);
    QVERIFY(ok);

    // Should have 1 part
    QCOMPARE(kf.partCount(), uint16{1});
    QCOMPARE(static_cast<uint64>(kf.fileSize()), uint64{5000});

    // Hash should be set and non-null
    QVERIFY(!kf.hasNullHash());

    // Filename set
    QCOMPARE(kf.fileName(), filename);
}

void tst_KnownFile::createFromFile_zeroFile()
{
    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("empty.bin");
    const QString filePath = tmpDir.filePath(filename);

    QFile f(filePath);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.close();

    KnownFile kf;
    bool ok = kf.createFromFile(tmpDir.path(), filename);
    QVERIFY(ok);
    QCOMPARE(kf.partCount(), uint16{0});
    QCOMPARE(static_cast<uint64>(kf.fileSize()), uint64{0});
}

void tst_KnownFile::createFromFile_partBoundaryAddsTheEmptyPartHash_data()
{
    QTest::addColumn<int>("parts");
    QTest::newRow("one part") << 1;
    QTest::newRow("two parts") << 2;
}

void tst_KnownFile::createFromFile_partBoundaryAddsTheEmptyPartHash()
{
    // eD2K: a file ending exactly on a part boundary has one more part hash, the MD4 of
    // nothing, and its file hash covers it. Without it the hash matches no other client's.
    QFETCH(int, parts);

    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("boundary.bin");
    const QByteArray part(static_cast<qsizetype>(PARTSIZE), 'X');
    {
        QFile f(tmpDir.filePath(filename));
        QVERIFY(f.open(QIODevice::WriteOnly));
        for (int i = 0; i < parts; ++i)
            QCOMPARE(f.write(part), part.size());
    }

    KnownFile kf;
    QVERIFY(kf.createFromFile(tmpDir.path(), filename));
    QCOMPARE(kf.partCount(), static_cast<uint16>(parts));

    const auto& id = kf.fileIdentifier();
    QCOMPARE(id.getAvailableMD4PartHashCount(), static_cast<uint16>(parts + 1));
    QVERIFY(id.hasExpectedMD4HashCount());

    const auto md4 = [](const QByteArray& in) {
        MD4Hasher hasher;
        hasher.add(reinterpret_cast<const uint8*>(in.constData()),
                   static_cast<std::size_t>(in.size()));
        hasher.finish();
        return QByteArray(reinterpret_cast<const char*>(hasher.getHash()), 16);
    };
    QByteArray hashes;
    for (int i = 0; i < parts; ++i)
        hashes += md4(part);
    hashes += md4(QByteArray());
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(kf.fileHash()), 16), md4(hashes));
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(id.getMD4PartHash(
                            static_cast<uint32>(parts))), 16),
             md4(QByteArray()));
}

void tst_KnownFile::createFromFile_aichOnItsOwnThreadMatchesInline_data()
{
    QTest::addColumn<quint64>("size");
    QTest::newRow("parts + odd tail") << quint64(2) * PARTSIZE + 12345;
    QTest::newRow("part boundary") << quint64(2) * PARTSIZE;
    QTest::newRow("block boundary") << quint64(PARTSIZE) + 3 * EMBLOCKSIZE;
}

void tst_KnownFile::createFromFile_aichOnItsOwnThreadMatchesInline()
{
    // a big file hashes AICH in a SideHashPipe: same block split, same hashes
    QFETCH(quint64, size);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString name = QStringLiteral("aich.bin");
    {
        QByteArray data(qsizetype(size), Qt::Uninitialized);
        quint32 x = 12345;
        for (char& c : data)
            c = char((x = x * 1103515245u + 12345u) >> 24);
        QFile f(dir.filePath(name));
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(data), data.size());
    }
    const auto was = KnownFile::aichPipeFrom.load();
    const auto restore = qScopeGuard([was] { KnownFile::aichPipeFrom = was; });

    KnownFile::aichPipeFrom = std::numeric_limits<uint64>::max();
    KnownFile inl;
    QVERIFY(inl.createFromFile(dir.path(), name));
    KnownFile::aichPipeFrom = 0;
    KnownFile piped;
    QVERIFY(piped.createFromFile(dir.path(), name));

    QVERIFY(inl.fileIdentifier().hasAICHHash());
    QCOMPARE(piped.fileIdentifier().getAICHHash().getString(), inl.fileIdentifier().getAICHHash().getString());
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(piped.fileHash()), 16),
             QByteArray(reinterpret_cast<const char*>(inl.fileHash()), 16));
}

void tst_KnownFile::createFromFile_stopsWhenCancelled()
{
    // Shutdown used to wait for the file being hashed to be read to its end.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString name = QStringLiteral("big.bin");
    {
        QFile file(dir.filePath(name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.resize(4 * 1024 * 1024));
    }

    // Set before the call: nothing is read
    std::atomic<bool> cancel{true};
    KnownFile before;
    QVERIFY(!before.createFromFile(dir.path(), name, {}, nullptr, nullptr, &cancel));

    // Set by another thread's stop request, here from the read itself
    struct CancellingFile : QFile {
        using QFile::QFile;
        std::atomic<bool>* flag = nullptr;
        qint64 reads = 0;
        qint64 readData(char* data, qint64 len) override
        {
            if (++reads == 2)
                flag->store(true);
            return QFile::readData(data, len);
        }
    };
    cancel = false;
    CancellingFile file(dir.filePath(name));
    file.flag = &cancel;
    QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Unbuffered));
    uint8 hash[16]{};
    QVERIFY(!KnownFile::createHash(file, static_cast<uint64>(file.size()), hash, nullptr, &cancel));
    QVERIFY(file.pos() < file.size());   // stopped early, not at the end

    // Left alone, the same file hashes
    cancel = false;
    KnownFile after;
    QVERIFY(after.createFromFile(dir.path(), name, {}, nullptr, nullptr, &cancel));
}

void tst_KnownFile::createFromFile_allowsDeletionWhileHashing_data()
{
    QTest::addColumn<QString>("root");
    QTest::newRow("local") << QDir::tempPath();
#ifdef Q_OS_WIN
    // Optional real SMB test on the runner; never a user's download folder.
    const QString unc = qEnvironmentVariable("EMULE_TEST_UNC_ROOT");
    if (!unc.isEmpty())
        QTest::newRow("unc") << unc;
#endif
}

void tst_KnownFile::createFromFile_allowsDeletionWhileHashing()
{
    QFETCH(QString, root);
    QTemporaryDir dir(QDir(root).filePath(QStringLiteral("emule-hash-delete-XXXXXX")));
    QVERIFY(dir.isValid());
    const QString name = QStringLiteral("payload.bin");
    const QString path = dir.filePath(name);
    {
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(QByteArray(10000, 'P')), qint64{10000});
    }
    const QString unrelatedPath = dir.filePath(QStringLiteral("unrelated.bin"));
    {
        QFile file(unrelatedPath);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("keep"), qint64{4});
    }
    bool attempted = false;
    bool removed = false;
    KnownFile kf;
    const bool hashed = kf.createFromFile(dir.path(), name, [&](uint64) {
        if (!attempted) {
            attempted = true;
            removed = QFile::remove(path);   // the actual hash reader is still open
        }
    });
    QVERIFY(attempted);
    QVERIFY2(removed, "hashing must not prevent an explicit deletion");
    QVERIFY(!hashed);   // a deleted file must not be added as a new known file
    QVERIFY(!QFileInfo::exists(path));
    QFile unrelated(unrelatedPath);
    QVERIFY(unrelated.open(QIODevice::ReadOnly));
    QCOMPARE(unrelated.readAll(), QByteArray("keep"));
}

void tst_KnownFile::createFromFile_nonExistent()
{
    KnownFile kf;
    bool ok = kf.createFromFile(QStringLiteral("/nonexistent/dir"),
                                QStringLiteral("nofile.bin"));
    QVERIFY(!ok);
}

void tst_KnownFile::createFromFile_setsDate()
{
    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("dated.bin");
    const QString filePath = tmpDir.filePath(filename);

    QFile f(filePath);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("hello", 5);
    f.close();

    KnownFile kf;
    QVERIFY(kf.createFromFile(tmpDir.path(), filename));

    // File date should be set to something recent
    time_t now = std::time(nullptr);
    QVERIFY(kf.utcFileDate() > now - 60);
    QVERIFY(kf.utcFileDate() <= now + 1);
}

// A scan may be minutes old by the time the worker gets to the file.
void tst_KnownFile::createFromFile_refusesAFileThatChangedSinceTheScan()
{
    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("grown.bin");
    QFile f(tmpDir.filePath(filename));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(900, 'x'));
    f.close();
    const QFileInfo fi(f.fileName());
    const auto mtime = static_cast<time_t>(fi.lastModified().toSecsSinceEpoch());

    bool changed = false;
    KnownFile stale;
    const KnownFile::FileStamp smaller{800, mtime};
    QVERIFY(!stale.createFromFile(tmpDir.path(), filename, {}, &smaller, &changed));
    QVERIFY(changed);

    KnownFile older;
    const KnownFile::FileStamp earlier{900, mtime - 30};
    QVERIFY(!older.createFromFile(tmpDir.path(), filename, {}, &earlier, &changed));
    QVERIFY(changed);

    KnownFile same;
    const KnownFile::FileStamp asScanned{900, mtime};
    QVERIFY(same.createFromFile(tmpDir.path(), filename, {}, &asScanned, &changed));
    QVERIFY(!changed);
    QCOMPARE(same.utcFileDate(), mtime);

    // An unreadable file is a failure, not a change.
    KnownFile missing;
    QVERIFY(!missing.createFromFile(tmpDir.path(), QStringLiteral("nope.bin"), {}, &asScanned,
                                    &changed));
    QVERIFY(!changed);
}

// The stamp is what lets a better extractor have another go at an old library,
// without reading files with nothing in them again on every start.
void tst_KnownFile::upgradeVersion_isStampedStoredAndComparedOnLoad()
{
    QVERIFY(thePrefs.extractMetaData() != 0);

    // A record from before the stamp existed: its turn is still to come.
    {
        SafeMemFile in(knownRecord({}));
        KnownFile old;
        QVERIFY(old.loadFromFile(in));
        QCOMPARE(old.upgradeVersion(), uint32{0});
        QVERIFY(old.needsUpgrade());
    }
    {
        SafeMemFile in(knownRecord({Tag(FT_UPGRADEVER, uint32{kSharedFileVersion})}));
        KnownFile current;
        QVERIFY(current.loadFromFile(in));
        QVERIFY(!current.needsUpgrade());
        QVERIFY2(current.getTag(FT_UPGRADEVER) == nullptr, "not kept as a stray tag");
    }

    // A file with nothing in it for the extractor is stamped all the same, and the
    // stamp survives known.met.
    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("notes.txt");
    QFile f(tmpDir.filePath(filename));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(300, 'n'));
    f.close();

    KnownFile plain;
    QVERIFY(plain.createFromFile(tmpDir.path(), filename));
    QVERIFY(!plain.hasMetaDataTags());
    QCOMPARE(plain.upgradeVersion(), uint32{kSharedFileVersion});
    QVERIFY(!plain.needsUpgrade());

    SafeMemFile out;
    QVERIFY(plain.writeToFile(out));
    SafeMemFile in(out.takeBuffer());
    KnownFile reloaded;
    QVERIFY(reloaded.loadFromFile(in));
    QCOMPARE(reloaded.upgradeVersion(), uint32{kSharedFileVersion});
    QVERIFY(!reloaded.needsUpgrade());
}

// Every older stamp gets the work of the steps it missed, and only a file they concern
void tst_KnownFile::upgrade_doesOnlyTheWorkAFileMissed()
{
    using U = SharedFileUpgrade;
    KnownFile f;
    f.setFileName(QStringLiteral("manual.pdf"));
    QCOMPARE(f.upgradeVersion(), uint32{0});
    QCOMPARE(U::workFor(f), uint32{U::MediaInfo});   // never read
    f.setUpgradeVersion(3);
    QVERIFY(f.needsUpgrade());
    QCOMPARE(U::workFor(f), uint32{U::None});
    f.setFileName(QStringLiteral("film.mkv"));
    QCOMPARE(U::workFor(f), uint32{U::MediaInfo});   // audio languages
    // no media name, but media was found in it
    f.setFileName(QStringLiteral("film.bin"));
    QCOMPARE(U::workFor(f), uint32{U::None});
    f.addTagUnique(Tag(FT_MEDIA_LENGTH, uint32{60}));
    QCOMPARE(U::workFor(f), uint32{U::MediaInfo});
    f.setUpgradeVersion(kSharedFileVersion);
    QCOMPARE(U::workFor(f), uint32{U::None});
    QVERIFY(!f.needsUpgrade());

    const int load = thePrefs.hashingDiskLoad();
    thePrefs.setHashingDiskLoad(80);
    QCOMPARE(U::diskLoad(), 40);
    thePrefs.setHashingDiskLoad(100);
    QCOMPARE(U::diskLoad(), 50);
    thePrefs.setHashingDiskLoad(load);
}

// #360: audio and subtitle tracks apart, each language once; back from known.met without opening the file
void tst_KnownFile::audioLanguages_areKeptInKnownMet()
{
    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("film.bin");
    QFile f(tmpDir.filePath(filename));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(300, 'n'));
    f.close();
    KnownFile file;
    QVERIFY(file.createFromFile(tmpDir.path(), filename));

    auto info = std::make_shared<MediaInfo>();
    info->lengthSec = 60;
    using Kind = MediaTrack::Kind;
    for (const auto& [kind, lang] : {std::pair{Kind::Audio, "fre"}, {Kind::Subtitle, "ger"}, {Kind::Audio, "eng"}, {Kind::Audio, "fra"}}) {
        MediaTrack t;
        t.kind = kind;
        t.language = QString::fromLatin1(lang);
        info->addTrack(t);
    }
    file.applyMetaData({.readable = true, .info = info});
    QCOMPARE(file.getStrTagValue(FT_AUDIOLANGUAGES), QStringLiteral("fr,en"));
    QCOMPARE(file.getStrTagValue(FT_SUBTITLELANGUAGES), QStringLiteral("de"));

    SafeMemFile out;
    QVERIFY(file.writeToFile(out));
    SafeMemFile in(out.takeBuffer());
    KnownFile reloaded;
    QVERIFY(reloaded.loadFromFile(in));
    QCOMPARE(reloaded.getStrTagValue(FT_AUDIOLANGUAGES), QStringLiteral("fr,en"));
    QCOMPARE(reloaded.getStrTagValue(FT_SUBTITLELANGUAGES), QStringLiteral("de"));
    reloaded.removeMetaDataTags();
    QVERIFY(!reloaded.getTag(FT_AUDIOLANGUAGES));
    QVERIFY(!reloaded.getTag(FT_SUBTITLELANGUAGES));
}

// The fake-file verdict comes back from known.met without opening the file (big shares)
void tst_KnownFile::containerCheck_isKeptInKnownMet()
{
    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("fake.wmv");
    QFile f(tmpDir.filePath(filename));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QByteArray(400, '\x5A'));   // no ASF signature
    f.close();

    KnownFile judged;
    QVERIFY(judged.createFromFile(tmpDir.path(), filename));
    QCOMPARE(judged.containerCheck().verdict, ContainerVerdict::NoKnownContainer);

    SafeMemFile out;
    QVERIFY(judged.writeToFile(out));
    QVERIFY(QFile::remove(tmpDir.filePath(filename)));   // a re-read would now say Unchecked

    SafeMemFile in(out.takeBuffer());
    KnownFile reloaded;
    QVERIFY(reloaded.loadFromFile(in));
    QVERIFY(reloaded.containerCheckResolved());
    QCOMPARE(reloaded.containerCheckIfResolved().verdict, ContainerVerdict::NoKnownContainer);
    QCOMPARE(reloaded.containerCheckIfResolved().mark(), ContainerMark::Fake);
    QVERIFY2(reloaded.getTag(FT_CONTAINERCHECK) == nullptr, "not kept as a stray tag");

    // Written again on the next save
    SafeMemFile out2;
    QVERIFY(reloaded.writeToFile(out2));
    SafeMemFile in2(out2.takeBuffer());
    KnownFile again;
    QVERIFY(again.loadFromFile(in2));
    QCOMPARE(again.containerCheckIfResolved().verdict, ContainerVerdict::NoKnownContainer);

    // Unchecked (no promise for .txt) costs no read, so it is not stored
    KnownFile plain;
    plain.setFileName(QStringLiteral("notes.txt"));
    (void)plain.containerCheck();
    QVERIFY(plain.containerCheckResolved());
    SafeMemFile out3;
    QVERIFY(plain.writeToFile(out3));
    SafeMemFile in3(out3.takeBuffer());
    KnownFile plainBack;
    QVERIFY(plainBack.loadFromFile(in3));
    QVERIFY(!plainBack.containerCheckResolved());
}

void tst_KnownFile::createFromFile_progressCallback()
{
    eMule::testing::TempDir tmpDir;
    const QString filename = QStringLiteral("progress.bin");
    const QString filePath = tmpDir.filePath(filename);

    QFile f(filePath);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QByteArray data(10000, 'P');
    f.write(data);
    f.close();

    uint64 lastProgress = 0;
    int callCount = 0;

    KnownFile kf;
    QVERIFY(kf.createFromFile(tmpDir.path(), filename,
                              [&](uint64 bytes) {
                                  QVERIFY(bytes >= lastProgress);
                                  lastProgress = bytes;
                                  ++callCount;
                              }));

    QVERIFY(callCount >= 1);
    QCOMPARE(lastProgress, uint64{10000});
}

void tst_KnownFile::updatePartsInfo_noClients()
{
    KnownFile kf;
    kf.setFileSize(PARTSIZE * 2 + 100);
    kf.updatePartsInfo();

    QCOMPARE(kf.availPartFrequency().size(), static_cast<size_t>(3));
    for (auto freq : kf.availPartFrequency())
        QCOMPARE(freq, uint16{0});
}

void tst_KnownFile::updatePartsInfo_usesUploaderStatusAndCompleteCounts()
{
    // Availability comes from what the peers downloading this file report about *it* —
    // their upload-side part status — not from the download-side status they hold for
    // whatever they are fetching elsewhere, which is what used to be counted here.
    // MFC KnownFile.cpp:218-241.
    KnownFile kf;
    kf.setFileSize(PARTSIZE * 2 + 100);   // 3 parts
    QCOMPARE(kf.partCount(), uint16{3});

    auto feed = [&kf](UpDownClient& client, uint8 bitmap, uint16 completeSources) {
        // Extended-requests v1 reports the part status only, so nothing recomputes the
        // estimate before the explicit call below.
        client.setExtendedRequestsVer(1);
        SafeMemFile data;
        data.writeUInt16(kf.ed2kPartCount());
        data.writeUInt8(bitmap);
        data.seek(0, SEEK_SET);
        QVERIFY(client.processExtendedInfo(data, &kf));
        client.setUpCompleteSourcesCount(completeSources);
        kf.addUploadingClient(&client);
    };

    UpDownClient first;
    UpDownClient second;
    feed(first, 0x03, 12);    // parts 0 and 1
    feed(second, 0x07, 8);    // all three

    kf.updatePartsInfo();

    QCOMPARE(kf.availPartFrequency().at(0), uint16{2});
    QCOMPARE(kf.availPartFrequency().at(1), uint16{2});
    QCOMPARE(kf.availPartFrequency().at(2), uint16{1});

    // One peer holds every part, and we hold the file ourselves, so the sample is
    // {2, 8, 12}: the estimate is the middle of it and the high guess the upper quartile.
    // The count used to be left at its initial 1 for every file, for ever.
    QCOMPARE(kf.completeSourcesCount(), uint16{8});
    QCOMPARE(kf.completeSourcesCountLo(), uint16{8});
    QCOMPARE(kf.completeSourcesCountHi(), uint16{12});
}

void tst_KnownFile::publishSrc_timing()
{
    KnownFile kf;

    // First call should succeed (lastPublishTimeKadSrc starts at 0, which is < now)
    QVERIFY(kf.publishSrc());

    // Immediate second call should fail (just set the time into the future)
    QVERIFY(!kf.publishSrc());

    // Simulate time passing beyond the republish interval
    kf.setLastPublishTimeKadSrc(std::time(nullptr) - 1);
    QVERIFY(kf.publishSrc());

    // sent 2 h ago: due only when our address changed since
    const time_t now = std::time(nullptr);
    kf.setLastPublishTimeKadSrc(now - 7200 + KADEMLIAREPUBLISHTIMES);
    QVERIFY(!kf.publishSrc(now - 8000));
    QVERIFY(kf.publishSrc(now - 3600));
    QVERIFY(!kf.publishSrc(now - 3600));
    // a time no publish can have set: the clock was ahead
    kf.setLastPublishTimeKadSrc(now + 10 * KADEMLIAREPUBLISHTIMES);
    QVERIFY(kf.publishSrc());
}

// Firewalled and UDP state unproven: a record without a buddy leads nowhere. The file
// must not be stamped either, or it rests 5 h with nothing published.
void tst_KnownFile::publishSrc_firewalledNeedsABuddy()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Firewalled);
    kadFixture.kadPrefs().setLastContact();
    ClientList list;
    kad::Kademlia::setClientList(&list);
    const auto restore = qScopeGuard([] { kad::Kademlia::setClientList(nullptr); });

    KnownFile kf;
    QVERIFY(!kf.publishSrc());
    QCOMPARE(kf.lastPublishTimeKadSrc(), time_t{0});

    auto* buddy = new UpDownClient();
    buddy->setUserAddress(Address::fromString(QStringLiteral("78.4.5.6")));
    list.setBuddy(buddy, BuddyStatus::Connected);
    QVERIFY(kf.publishSrc());
    QCOMPARE(kf.lastBuddyIP(), buddy->userAddress().toNetworkUint32());
    QVERIFY(!kf.publishSrc());

    list.setBuddy(nullptr, BuddyStatus::None);
    delete buddy;
}

// No buddy, but a public IPv6: the record goes out naming no buddy.
void tst_KnownFile::publishSrc_firewalledWithIPv6NeedsNoBuddy()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Firewalled);
    kadFixture.kadPrefs().setLastContact();
    ClientList list;
    kad::Kademlia::setClientList(&list);
    eMule::testing::IPv6AdvertiseGuard v6;   // public IPv6, proven reachable
    const auto restore = qScopeGuard([] { kad::Kademlia::setClientList(nullptr); });
    QVERIFY(theApp.shouldAdvertisePublicIPv6());

    KnownFile kf;
    QVERIFY(kf.publishSrc());
    QCOMPARE(kf.lastBuddyIP(), uint32{0});
    QVERIFY(!kf.publishSrc());
    QVERIFY(kf.isSharedInKad());
}

// Published before the buddy existed: the record on the network does not name it.
void tst_KnownFile::publishSrc_newBuddyRepublishes()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Firewalled);
    kadFixture.kadPrefs().setLastContact();
    ClientList list;
    kad::Kademlia::setClientList(&list);
    const auto restore = qScopeGuard([] { kad::Kademlia::setClientList(nullptr); });

    KnownFile kf;
    kf.setLastPublishTimeKadSrc(std::time(nullptr) + 1000, 0);

    auto* buddy = new UpDownClient();
    buddy->setUserAddress(Address::fromString(QStringLiteral("78.4.5.6")));
    list.setBuddy(buddy, BuddyStatus::Connected);
    QVERIFY(kf.publishSrc());
    QVERIFY(kf.lastBuddyIP() != 0);

    list.setBuddy(nullptr, BuddyStatus::None);
    delete buddy;
}

// Not MFC: a new buddy behind the same (CGNAT) IP has another UDP port; the published
// FT_SERVERPORT would point nowhere for up to 5 h.
void tst_KnownFile::publishSrc_newBuddyPortSameIPRepublishes()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Firewalled);
    kadFixture.kadPrefs().setLastContact();
    ClientList list;
    kad::Kademlia::setClientList(&list);
    const auto restore = qScopeGuard([] { kad::Kademlia::setClientList(nullptr); });

    auto* first = new UpDownClient();
    first->setUserAddress(Address::fromString(QStringLiteral("78.4.5.6")));
    first->setUDPPort(4672);
    list.setBuddy(first, BuddyStatus::Connected);
    KnownFile kf;
    QVERIFY(kf.publishSrc());
    QCOMPARE(kf.lastBuddyPort(), uint16{4672});
    QVERIFY(!kf.publishSrc());

    list.setBuddy(nullptr, BuddyStatus::None);
    delete first;
    auto* second = new UpDownClient();
    second->setUserAddress(Address::fromString(QStringLiteral("78.4.5.6")));
    second->setUDPPort(4673);
    list.setBuddy(second, BuddyStatus::Connected);
    QVERIFY2(!kf.isSharedInKad(), "the record names the old port");
    QVERIFY(kf.publishSrc());
    QCOMPARE(kf.lastBuddyPort(), uint16{4673});
    QVERIFY(!kf.publishSrc());

    list.setBuddy(nullptr, BuddyStatus::None);
    delete second;
}

void tst_KnownFile::publishSrc_openNodeNeedsNoBuddy()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();

    KnownFile kf;
    QVERIFY(kf.publishSrc());
    QCOMPARE(kf.lastBuddyIP(), uint32{0});
}

void tst_KnownFile::publishNotes_timing()
{
    KnownFile kf;

    // No comment and no rating — should always return false
    QVERIFY(!kf.publishNotes());

    // Set a rating — now it should be publishable
    kf.addTagUnique(Tag(FT_FILERATING, uint32{3}));
    QVERIFY(kf.publishNotes());

    // Immediate second call should fail (time set into the future)
    QVERIFY(!kf.publishNotes());

    // Simulate time passage
    kf.setLastPublishTimeKadNotes(std::time(nullptr) - 1);
    QVERIFY(kf.publishNotes());
}

void tst_KnownFile::createHashFromMemory_basic()
{
    const uint8 data[] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8 hash[16]{};
    QVERIFY(KnownFile::createHashFromMemory(data, 8, hash, nullptr));
    QVERIFY(!isnulmd4(hash));

    // Verify consistency
    uint8 hash2[16]{};
    QVERIFY(KnownFile::createHashFromMemory(data, 8, hash2, nullptr));
    QVERIFY(md4equ(hash, hash2));
}

void tst_KnownFile::createHashFromFile_basic()
{
    eMule::testing::TempDir tmpDir;
    const QString filePath = tmpDir.filePath(QStringLiteral("hashtest.bin"));

    QFile f(filePath);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QByteArray data(256, '\xAA');
    f.write(data);
    f.close();

    uint8 hash[16]{};
    QVERIFY(KnownFile::createHashFromFile(filePath, 256, hash, nullptr));
    QVERIFY(!isnulmd4(hash));
}


// ---------------------------------------------------------------------------
// Comment / rating — the user's own
// ---------------------------------------------------------------------------
//
// Distinct from hasComment()/userRating(), which aggregate what other people said.
// These are what setFileComment/setFileRating write, what fileinfo.ini stores, and
// what the Kad notes publish and OP_FILEDESC carry.

namespace {

/// A config dir of its own for one test, so fileinfo.ini writes never touch the
/// user's real one. Puts thePrefs back on the way out.
class ScopedConfigDir {
public:
    ScopedConfigDir() : m_saved(thePrefs.configDir())
    {
        thePrefs.setConfigDir(m_dir.path());
    }
    ~ScopedConfigDir() { thePrefs.setConfigDir(m_saved); }

    [[nodiscard]] bool isValid() const { return m_dir.isValid(); }

private:
    QTemporaryDir m_dir;
    QString       m_saved;
};

/// A file with a distinctive, asymmetric hash — the INI section is named after it.
void seedHash(KnownFile& file, uint8 first)
{
    uint8 hash[16];
    for (int i = 0; i < 16; ++i)
        hash[i] = static_cast<uint8>(first + i * 7);
    file.setFileHash(hash);
}

} // namespace

void tst_KnownFile::setComment_roundTripsThroughIni()
{
    ScopedConfigDir cfg;
    QVERIFY(cfg.isValid());

    KnownFile writer;
    seedHash(writer, 0x11);
    writer.setFileComment(QStringLiteral("german audio, full length"));
    writer.setFileRating(4);

    QCOMPARE(writer.getFileComment(), QStringLiteral("german audio, full length"));
    QCOMPARE(writer.getFileRating(), uint32{4});

    // A second instance of the same file must find it on disk — that is the whole
    // point, since the file objects are rebuilt from known.met on every start.
    KnownFile reader;
    seedHash(reader, 0x11);
    QCOMPARE(reader.getFileComment(), QStringLiteral("german audio, full length"));
    QCOMPARE(reader.getFileRating(), uint32{4});

    // Pin the layout itself, so switching format cannot pass silently: MFC's
    // fileinfo.ini, section = MD4 hex, keys Comment and Rate.
    QSettings ini(thePrefs.fileCommentsFilePath(), QSettings::IniFormat);
    const QString section = encodeBase16({writer.fileHash(), 16});
    QCOMPARE(ini.value(section + QStringLiteral("/Comment")).toString(),
             QStringLiteral("german audio, full length"));
    QCOMPARE(ini.value(section + QStringLiteral("/Rate")).toInt(), 4);
}

void tst_KnownFile::setComment_survivesNonAscii()
{
    ScopedConfigDir cfg;
    QVERIFY(cfg.isValid());

    // MFC writes the comment as UTF-8 (CIni::WriteStringUTF8); Qt 6 writes INI as
    // UTF-8 too. A comment is free text in whatever language the user speaks, so a
    // round trip that mangles it is a real loss.
    const QString comment = QStringLiteral("Größe stimmt — 日本語字幕, ✔");

    KnownFile writer;
    seedHash(writer, 0x23);
    writer.setFileComment(comment);

    KnownFile reader;
    seedHash(reader, 0x23);
    QCOMPARE(reader.getFileComment(), comment);
}

void tst_KnownFile::setComment_marksUploadersDirty()
{
    ScopedConfigDir cfg;
    QVERIFY(cfg.isValid());

    KnownFile file;
    seedHash(file, 0x31);

    UpDownClient a;
    UpDownClient b;
    file.addUploadingClient(&a);
    file.addUploadingClient(&b);
    a.setCommentDirty(false);
    b.setCommentDirty(false);

    // This is the only thing that puts a new comment on the wire: sendCommentInfo()
    // returns early unless the flag is set.
    file.setFileComment(QStringLiteral("first"));
    QVERIFY(a.commentDirty());
    QVERIFY(b.commentDirty());

    a.setCommentDirty(false);
    b.setCommentDirty(false);
    file.setFileRating(5);
    QVERIFY(a.commentDirty());
    QVERIFY(b.commentDirty());

    file.removeUploadingClient(&a);
    file.removeUploadingClient(&b);
}

void tst_KnownFile::setComment_unchangedIsANoOp()
{
    ScopedConfigDir cfg;
    QVERIFY(cfg.isValid());

    KnownFile file;
    seedHash(file, 0x41);
    file.setFileComment(QStringLiteral("same"));
    file.setFileRating(3);

    UpDownClient peer;
    file.addUploadingClient(&peer);
    peer.setCommentDirty(false);

    const time_t republishAt = std::time(nullptr) + 3600;
    file.setLastPublishTimeKadNotes(republishAt);

    // MFC compares before doing anything (KnownFile.cpp:1163, 1176). Re-posting the
    // same text must not re-publish to Kad or re-push to every peer.
    file.setFileComment(QStringLiteral("same"));
    file.setFileRating(3);

    QVERIFY(!peer.commentDirty());
    QCOMPARE(file.lastPublishTimeKadNotes(), republishAt);

    file.removeUploadingClient(&peer);
}

void tst_KnownFile::setComment_rearmsTheKadNotesPublish()
{
    ScopedConfigDir cfg;
    QVERIFY(cfg.isValid());

    KnownFile file;
    seedHash(file, 0x51);
    file.setLastPublishTimeKadNotes(std::time(nullptr) + 10000);
    QVERIFY(!file.publishNotes());          // nothing to say, and not due anyway

    file.setFileComment(QStringLiteral("worth publishing"));
    QCOMPARE(file.lastPublishTimeKadNotes(), time_t{0});
    QVERIFY(file.publishNotes());           // due now, and it has something to say

    // Same for a rating on its own — a bare "this is fake" is worth publishing too.
    KnownFile rated;
    seedHash(rated, 0x52);
    rated.setLastPublishTimeKadNotes(std::time(nullptr) + 10000);
    rated.setFileRating(1);
    QCOMPARE(rated.lastPublishTimeKadNotes(), time_t{0});
    QVERIFY(rated.publishNotes());
}

void tst_KnownFile::setComment_truncatesAndClampsLikeTheWire()
{
    ScopedConfigDir cfg;
    QVERIFY(cfg.isValid());

    KnownFile file;
    seedHash(file, 0x61);

    // Neither OP_FILEDESC nor a Kad note will carry more than MAXFILECOMMENTLEN, so
    // storing more would only mislead the user about what other people will see.
    file.setFileComment(QString(300, QLatin1Char('x')));
    QCOMPARE(file.getFileComment().length(), int{MAXFILECOMMENTLEN});

    // Ratings are 0-5; anything else is not a rating and is ignored rather than
    // clamped, so a bad value cannot silently become "excellent".
    file.setFileRating(4);
    file.setFileRating(9);
    QCOMPARE(file.getFileRating(), uint32{4});
}

void tst_KnownFile::setComment_leavesTheAggregateAlone()
{
    ScopedConfigDir cfg;
    QVERIFY(cfg.isValid());

    KnownFile file;
    seedHash(file, 0x71);

    // Somebody else rated it 2 and said something.
    file.addKadNote(QByteArray(16, 'p'), QStringLiteral("movie.avi"),
                    QStringLiteral("blurry"), 2, std::time(nullptr));
    QCOMPARE(file.userRating(), uint32{2});
    QVERIFY(file.hasComment());

    // Our own opinion is a separate value and must not overwrite theirs — the marks
    // in the file lists read the aggregate, and a self-rating that fed it would let
    // anyone paint their own file five stars.
    file.setFileComment(QStringLiteral("mine"));
    file.setFileRating(5);

    QCOMPARE(file.userRating(), uint32{2});
    QVERIFY(file.hasComment());
    QCOMPARE(file.getFileRating(), uint32{5});
    QCOMPARE(file.getFileComment(), QStringLiteral("mine"));
}

// MFC CSharedFilesCtrl::IsSharedInKad (srchybrid/SharedFilesCtrl.cpp:1479-1487)
void tst_KnownFile::sharedInKad_followsMfc()
{
    const time_t now = 1000;
    // (now, lastPublish, connected, firewalled, buddyMatches, udpOpenVerified)
    QVERIFY(KnownFile::sharedInKad(now, now + 1, true, false, false, false));
    QVERIFY(!KnownFile::sharedInKad(now, now + 1, false, false, false, false));  // Kad down
    QVERIFY(!KnownFile::sharedInKad(now, now, true, false, false, false));       // expired
    QVERIFY(!KnownFile::sharedInKad(now, 0, true, false, false, false));         // never
    // firewalled: only through the buddy it was published with, or open UDP
    QVERIFY(!KnownFile::sharedInKad(now, now + 1, true, true, false, false));
    QVERIFY(KnownFile::sharedInKad(now, now + 1, true, true, true, false));
    QVERIFY(KnownFile::sharedInKad(now, now + 1, true, true, false, true));
    // not MFC: or over a public IPv6
    QVERIFY(KnownFile::sharedInKad(now, now + 1, true, true, false, false, true));
    QVERIFY(!KnownFile::sharedInKad(now, now, true, true, false, false, true));
}

QTEST_MAIN(tst_KnownFile)
// Issue #9: hashing kept an HDD at 100 %. Read time is measured, and the pause that
// follows makes it the configured share of the total.
void tst_KnownFile::diskLoadLimiter_pausesInProportionToReadTime()
{
    QCOMPARE(DiskLoadLimiter::pauseNs(80'000'000, 80), qint64{20'000'000});
    QCOMPARE(DiskLoadLimiter::pauseNs(50'000'000, 50), qint64{50'000'000});
    QCOMPARE(DiskLoadLimiter::pauseNs(80'000'000, 100), qint64{0});
    QCOMPARE(DiskLoadLimiter::pauseNs(0, 80), qint64{0});
    QCOMPARE(DiskLoadLimiter::pauseNs(qint64{3600} * 1'000'000'000, 10), DiskLoadLimiter::kMaxPauseNs);

    qint64 now = 0;
    qint64 slept = 0;
    int percent = 80;
    DiskLoadLimiter::Hooks hooks;
    hooks.nowNs = [&now] { return now; };
    hooks.sleepMs = [&slept](qint64 ms) { slept += ms; };
    hooks.percent = [&percent] { return percent; };
    hooks.allowMainThread = true;
    DiskLoadLimiter limiter(hooks);

    const auto read = [&](qint64 ms) {
        const DiskLoadLimiter::Read timed(limiter);
        now += ms * 1'000'000;
    };

    // Short reads add up before anything happens: no sleep per 64 KB block.
    read(8);
    read(8);
    QCOMPARE(slept, qint64{0});
    read(8);                       // 24 ms busy -> 6 ms idle makes it 80 %
    QCOMPARE(slept, qint64{6});

    // A cached file reads in no time and is never slowed down.
    for (int i = 0; i < 1000; ++i)
        read(0);
    QCOMPARE(slept, qint64{6});

    // The setting is read at each pause, so a change applies to a running hash.
    percent = 50;
    read(40);
    QCOMPARE(slept, qint64{46});
    percent = 100;
    read(400);
    QCOMPARE(slept, qint64{46});
}

void tst_KnownFile::diskLoadLimiter_neverPausesTheMainThread()
{
    qint64 now = 0;
    int sleeps = 0;
    DiskLoadLimiter::Hooks hooks;
    hooks.nowNs = [&now] { return now; };
    hooks.sleepMs = [&sleeps](qint64) { ++sleeps; };
    hooks.percent = [] { return 10; };
    DiskLoadLimiter limiter(hooks);
    {
        const DiskLoadLimiter::Read timed(limiter);
        now += 500'000'000;
    }
    QCOMPARE(sleeps, 0);
}

// Report 23: eD2K and ed3k hashing on one disk, each thread at 80 % of it. Limiters of
// one volume reserve their share of one timeline.
void tst_KnownFile::diskLoadLimiter_sharesOneBudgetPerVolume()
{
    qint64 now = 0;
    DiskLoadLimiter::Hooks hooks;
    hooks.nowNs = [&now] { return now; };
    hooks.percent = [] { return 80; };
    hooks.allowMainThread = true;
    qint64 sleptA = 0;
    qint64 sleptB = 0;
    qint64 sleptC = 0;
    auto hooksA = hooks;
    hooksA.sleepMs = [&sleptA](qint64 ms) { sleptA += ms; };
    auto hooksB = hooks;
    hooksB.sleepMs = [&sleptB](qint64 ms) { sleptB += ms; };
    auto hooksC = hooks;
    hooksC.sleepMs = [&sleptC](qint64 ms) { sleptC += ms; };
    DiskLoadLimiter a(hooksA);
    DiskLoadLimiter b(hooksB);
    DiskLoadLimiter c(hooksC);
    const QString volume = QStringLiteral("test:%1").arg(QDateTime::currentMSecsSinceEpoch());
    a.setVolume(volume);
    b.setVolume(volume);
    c.setVolume(volume + QStringLiteral("-other"));

    // both read 20 ms at once: 40 ms of reading takes 50 ms with the idle time
    a.beginRead();
    b.beginRead();
    c.beginRead();
    now += 20'000'000;
    a.endRead();
    b.endRead();
    c.endRead();
    QCOMPARE(sleptA, qint64{5});
    QCOMPARE(sleptB, qint64{30});
    // another volume has its own budget
    QCOMPARE(sleptC, qint64{5});

    // a long pause is cut at kMaxPauseNs, and the timeline with it
    now += 30'000'000;
    a.beginRead();
    now += 10'000'000'000;
    a.endRead();
    QCOMPARE(sleptA, qint64{5} + DiskLoadLimiter::kMaxPauseNs / 1'000'000);
}

#include "tst_KnownFile.moc"
