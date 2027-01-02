/// @file tst_SearchList.cpp
/// @brief Tests for search/SearchList — session management, dedup, spam, persistence, signals.

#include "TestHelpers.h"
#include "CborSerializers.h"
#include "app/AppContext.h"
#include "client/UpDownClient.h"
#include "crypto/AICHData.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/SharedFileList.h"
#include "search/SearchList.h"
#include "search/SearchFile.h"
#include "search/SearchParams.h"
#include "search/SearchQueue.h"
#include "utils/Opcodes.h"
#include "search/SearchStarter.h"
#include "search/SeenFileIndex.h"
#include "protocol/Tag.h"
#include "utils/OtherFunctions.h"
#include "utils/SafeFile.h"

#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTest>
#include <cstring>

using namespace eMule;

/// Helper: build a search result packet containing `count` files
static QByteArray buildTCPSearchPacket(int count, const uint8* baseHash = nullptr,
                                       const QString& baseName = QStringLiteral("file"),
                                       uint32 baseSize = 1000,
                                       uint32 sources = 5)
{
    SafeMemFile mem;
    mem.writeUInt32(static_cast<uint32>(count));

    uint8 hash[16];
    if (baseHash)
        std::memcpy(hash, baseHash, 16);
    else
        std::memset(hash, 0, 16);

    for (int i = 0; i < count; ++i) {
        // Vary hash per file by setting first byte
        hash[0] = static_cast<uint8>(i + 1);

        mem.write(hash, 16);
        mem.writeUInt32(0x0A000001u + static_cast<uint32>(i)); // clientID
        mem.writeUInt16(4662);           // clientPort

        uint32 tagCount = 3;
        mem.writeUInt32(tagCount);

        QString name = baseName + QStringLiteral("_%1.mp3").arg(i);
        Tag(FT_FILENAME, name).writeNewEd2kTag(mem, UTF8Mode::Raw);
        Tag(FT_FILESIZE, baseSize + static_cast<uint32>(i) * 100).writeNewEd2kTag(mem);
        Tag(FT_SOURCES, sources).writeNewEd2kTag(mem);
    }

    return mem.takeBuffer();
}

/// Helper: build a single search result packet (for UDP)
static QByteArray buildSingleResultPacket(const uint8* hash,
                                          const QString& name,
                                          uint32 size, uint32 sources = 3)
{
    SafeMemFile mem;
    mem.write(hash, 16);
    mem.writeUInt32(0x0A000001); // clientID
    mem.writeUInt16(4662);
    mem.writeUInt32(3); // tags
    Tag(FT_FILENAME, name).writeNewEd2kTag(mem, UTF8Mode::Raw);
    Tag(FT_FILESIZE, size).writeNewEd2kTag(mem);
    Tag(FT_SOURCES, sources).writeNewEd2kTag(mem);
    return mem.takeBuffer();
}

class tst_SearchList : public QObject {
    Q_OBJECT

private slots:
    void construct();
    void newSearch_withoutARequestLeavesTheRunningOneItsAnswers();
    void newSearch_initializesCounters();
    void addToList_newParent();
    void addToList_duplicate_merges();
    void changeSeq_stampsOnlyTheRowsThatChanged();
    void addToList_parentCountIsSumOfChildren();
    void addToList_duplicate_sameName_merges();
    void addToList_aichRoots_data();
    void addToList_aichRoots();
    void addToList_newNameChildCountsItsSources();
    void resultRow_carriesTheNamesAFileGoesBy();
    void addToList_ownFilesDontCountTowardsTheLimit();
    void addToList_kadOrigin_anyKadAnswerWins_data();
    void addToList_kadOrigin_anyKadAnswerWins();
    void addToList_kadOrigin_keptWhenAllAnswersAreKad();
    void addToList_relayedCountsAreNotSummed_data();
    void addToList_relayedCountsAreNotSummed();
    void addToList_fileTypeFilter();
    void addToList_sourceLimits();
    void addToList_audioLanguages();
    void addToList_videoQuality();
    void addToList_capsDistinctFilesPerSearch();
    void removeResults_clearsSearch();
    void processSearchAnswer_tcp();
    void lateServerAnswer_afterTheSearchEndedIsDropped();
    void startSearch_offlineIsQueuedNotDropped();

    // SearchQueue, against a network of our own
    void queue_waitsForTheServerThenSends();
    void queue_oneServerSearchAtATimeNextGoesAtOnce();
    void queue_kadSearchesDoNotHoldEachOtherUp();
    void queue_capAndDuplicates();
    void queue_givesUpAfterTheMaxWait();
    void queue_retriesASendThatFailedThenFails();
    void queue_aLostSessionAsksAgainOnTheNext();
    void queue_answerTimeoutAndSweepEndFinishASearch();
    void queue_internalSweepMakesWayForAUsersSearch();
    void queue_refusalsLeaveNothingBehind();
    void queue_automaticIsResolvedWhenSent();
    void queue_stopAndRemove();
    void queue_metaSearchHoldsNoLaneAndEndsWhenToldTo();
    void queue_metaSearchWaitsForServerInfoAndIsCancelled();
    void queue_metaSearchFetchesTheNextPageOnlyWhenAsked();
    void queue_serverSearchOffersMoreUntilTheNextSearch();
    void queue_serverCapWithoutFlagTriesMore();
    void startSearch_metaWithoutAServerIsRefused();
    void addMetaSearchResult_skipsTheTypeFilterAndAClosedTab();
    void ed3kRow_takesTheEd2kHashOfALaterRecord();

    // SeenFileIndex
    void seenIndex_remembersAcrossAReopen();
    void seenIndex_countsAHandedOverBatchOnce();
    void seenIndex_keepsTheMostSeenNames();
    void seenIndex_dropsWhatIsOldAndWhatIsOverTheCap();
    void seenIndex_switchedOffRecordsNothing();
    void seenIndex_leavesANewerFileAlone();
    void seenIndex_repairsMojibakeNamesFromDisk();
    void seenMarker_isSetForAFileMetBeforeThisSearch();
    void processUDPSearchAnswer_ipv6OnlyFromAskedServer();
    void processUDPSearchAnswer_countsCatalogueServers();
    void spamRating_hashHit();
    void spamRating_nameHit();
    void spamRating_belowThreshold();
    void markFileAsSpam_addsToFilter();
    void markFileAsNotSpam_removesFromFilter();
    void saveAndLoadSpamFilter_roundTrip();
    void processSearchAnswer_truncatedKeepsWhatWasRead();
    void lateServerAnswer_ofAStoppedSearchSkipsTheNextOne();
    void signal_resultAdded();
    void signal_resultUpdated();
    void clientSharedFiles_opensOwnTab();
    void clientSharedFiles_countAtLeastOneSource();
    void spamRating_offWhenTheFilterIsDisabled();
    void clientSharedFiles_marksWhatThePeerCanPreview();
    void clientSharedFiles_reusesTabThenReopensAfterClose();
    void clientSharedFiles_emptyListStillOpensTab();
    void clientSharedFiles_isNotCapped();
    void resultsSince_pagesThroughEveryRow();
    void kadKeywordResult_setsKadFlagAndMaxesSources();
    void kadKeywordResult_keepsTheBestPublishTrust();
    void fakeVerdict_followsTheNamesOfAHash();
    void fakeVerdict_followsSpamMarkAndNotes();
    void fakeVerdict_spamMarkLowersPublisherFiles();
    void fakeVerdict_usesNamesOnRecord();
    void recalculateSpamRatings_signalsAChange();
    void spamRating_smallArchiveWithOneSourceIsClean();
    void spamRating_udpHeuristicAsInMfc();
    void fakeVerdict_searchKeywordDoesNotJoinNames();
    void fakeVerdict_coversCatalogueRows();
    void kadKeywordResult_adoptsTheOneAgreedAICHHash();
    void kadKeywordResult_ignoresRareOrCompetingAICHHashes();
    void restoredFile_takesNotesAndSpamMarkWithoutASearch();
    void rowCarriesItsDownloadSeed();
    void addToList_repairsAndMergesMojibakeFileName();
    void addToList_prefersCleanNameOverCorruptedOrLossyChild();
    void clientSharedFiles_decodesUtf8EvenWithoutUnicodeFlag();
};

void tst_SearchList::construct()
{
    SearchList list;
    QCOMPARE(list.currentSearchID(), uint32{0});
}

void tst_SearchList::newSearch_initializesCounters()
{
    SearchList list;
    SearchParams params;

    uint32 id = list.newSearch(QStringLiteral("Audio"), params);
    QVERIFY(id > 0);
    QCOMPARE(list.currentSearchID(), id);
    QCOMPARE(list.foundFiles(id), uint32{0});
    QCOMPARE(list.foundSources(id), uint32{0});
    QCOMPARE(list.resultCount(id), uint32{0});
}

void tst_SearchList::addToList_newParent()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xAA, 16);

    QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("test.mp3"), 5000, 3);
    SafeMemFile data(packet);

    auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
    file->setSearchID(id);

    QSignalSpy addedSpy(&list, &SearchList::resultAdded);
    list.addToList(file);

    QCOMPARE(addedSpy.count(), 1);
    QCOMPARE(list.foundFiles(id), uint32{1});
    QCOMPARE(list.resultCount(id), uint32{1});
}

void tst_SearchList::addToList_duplicate_merges()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xBB, 16);

    // Add first file
    {
        QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("file_v1.avi"), 10000, 5);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
        file->setSearchID(id);
        list.addToList(file);
    }

    // Add duplicate hash with different name
    QSignalSpy updatedSpy(&list, &SearchList::resultUpdated);
    {
        QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("file_v2.avi"), 10000, 3);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80002, 4662);
        file->setSearchID(id);
        list.addToList(file);
    }

    QCOMPARE(updatedSpy.count(), 1);
    QCOMPARE(list.resultCount(id), uint32{1}); // still 1 parent

    // The parent should now have children
    SearchFile* parent = list.searchFileByHash(hash, id);
    QVERIFY(parent != nullptr);
    QCOMPARE(parent->listChildCount(), uint32{2}); // original + new name
}

void tst_SearchList::changeSeq_stampsOnlyTheRowsThatChanged()
{
    // GetSearchResults sends the rows stamped after the client's last fetch. A row
    // that keeps its stamp is not sent again; one that gets no stamp is never sent.
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    const auto add = [&](uint8 fill, const QString& name, uint32 ip) {
        uint8 hash[16];
        std::memset(hash, fill, 16);
        QByteArray packet = buildSingleResultPacket(hash, name, 10000, 3);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, ip, 4661);
        file->setSearchID(id);
        list.addToList(file);
    };
    const auto stampOf = [&](uint8 fill) {
        uint8 hash[16];
        std::memset(hash, fill, 16);
        return list.searchFileByHash(hash, id)->changeSeq();
    };

    QCOMPARE(list.changeSeq(), uint64{0});
    add(0xA1, QStringLiteral("first.avi"), 0xC0A80001);
    add(0xA2, QStringLiteral("second.avi"), 0xC0A80001);
    const uint64 fetched = list.changeSeq();
    QVERIFY(stampOf(0xA1) > 0);
    QVERIFY(stampOf(0xA2) > stampOf(0xA1));
    QCOMPARE(stampOf(0xA2), fetched);

    // Another name for the first file: the stamp lands on its top-level row
    const uint64 untouched = stampOf(0xA2);
    add(0xA1, QStringLiteral("first.other.name.avi"), 0xC0A80002);
    QVERIFY(stampOf(0xA1) > fetched);
    QCOMPARE(stampOf(0xA2), untouched);
    QCOMPARE(list.changeSeq(), stampOf(0xA1));
}

using ResultRows = QList<QPair<int, int>>;

void tst_SearchList::addToList_aichRoots_data()
{
    // One row per result: name index and AICH root (0 = none), then what the parent ends with.
    QTest::addColumn<ResultRows>("results");
    QTest::addColumn<int>("parentRoot");

    using R = ResultRows;
    QTest::newRow("one root") << R{{0, 1}} << 1;
    QTest::newRow("same name, same root") << R{{0, 1}, {0, 1}} << 1;
    QTest::newRow("same name, late root is adopted") << R{{0, 0}, {0, 1}} << 1;
    QTest::newRow("same name, different roots") << R{{0, 1}, {0, 2}} << 0;
    QTest::newRow("a third answer cannot bring one back") << R{{0, 1}, {0, 2}, {0, 1}} << 0;
    QTest::newRow("new name brings the first root") << R{{0, 0}, {1, 1}} << 1;
    QTest::newRow("different names, same root") << R{{0, 1}, {1, 1}} << 1;
    QTest::newRow("different names, different roots") << R{{0, 1}, {1, 2}} << 0;
    QTest::newRow("conflict in one name beats a root in another") << R{{0, 1}, {0, 2}, {1, 1}} << 0;
}

// The parent's root is seeded as Verified by a download, and every source reporting
// another root is then dropped. So one bogus answer arriving first must not win
// (MFC SearchList.cpp:489-503, 548-600).
void tst_SearchList::addToList_aichRoots()
{
    QFETCH(ResultRows, results);
    QFETCH(int, parentRoot);

    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xA7, 16);

    const auto root = [](int n) {
        uint8 raw[kAICHHashSize];
        std::memset(raw, 0x40 + n, sizeof(raw));
        return AICHHash(raw);
    };

    for (const auto& [nameIndex, rootIndex] : results) {
        const QByteArray packet = buildSingleResultPacket(
            hash, QStringLiteral("name%1.avi").arg(nameIndex), 10000, 1);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
        file->setSearchID(id);
        if (rootIndex != 0)
            file->fileIdentifier().setAICHHash(root(rootIndex));
        list.addToList(file);
    }

    const SearchFile* parent = list.searchFileByHash(hash, id);
    QVERIFY(parent != nullptr);
    QCOMPARE(parent->fileIdentifier().hasAICHHash(), parentRoot != 0);
    if (parentRoot != 0)
        QCOMPARE(parent->fileIdentifier().getAICHHash(), root(parentRoot));
}

void tst_SearchList::addToList_ownFilesDontCountTowardsTheLimit()
{
    // MFC AddResultCount: a file we share or download is not counted.
    KnownFileList knownFiles;
    SharedFileList shared(&knownFiles);
    SharedFileList* const savedShared = theApp.sharedFileList;
    theApp.sharedFileList = &shared;

    uint8 hash[16];
    std::memset(hash, 0xA9, 16);
    auto* own = new KnownFile();
    own->setFileHash(hash);
    own->setFileName(QStringLiteral("own.avi"));
    own->setFileSize(10000);
    knownFiles.safeAddKFile(own);
    QVERIFY(shared.safeAddKFile(own));

    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);
    for (const uint8 b : {uint8{0xA9}, uint8{0xAB}}) {
        std::memset(hash, b, 16);
        const QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("x.avi"), 10000, 7);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
        file->setSearchID(id);
        list.addToList(file);
    }
    theApp.sharedFileList = savedShared;

    QCOMPARE(list.foundFiles(id), uint32{2});
    QCOMPARE(list.foundSources(id), uint32{7});
}

void tst_SearchList::addToList_newNameChildCountsItsSources()
{
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xA8, 16);

    for (const auto& [name, sources] : { std::pair{QStringLiteral("a.avi"), 5u},
                                         std::pair{QStringLiteral("b.avi"), 3u} }) {
        const QByteArray packet = buildSingleResultPacket(hash, name, 10000, sources);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
        file->setSearchID(id);
        list.addToList(file);
    }

    QCOMPARE(list.foundSources(id), uint32{8});
}

void tst_SearchList::resultRow_carriesTheNamesAFileGoesBy()
{
    // MFC shows each name as a child row (SearchListCtrl.cpp:1151-1210). The row sent to
    // the GUI had the best name only.
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xAB, 16);
    uint8 single[16];
    std::memset(single, 0xAC, 16);

    const auto add = [&](const uint8* h, const QString& name, uint32 sources) {
        const QByteArray packet = buildSingleResultPacket(h, name, 10000, sources);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
        file->setSearchID(id);
        list.addToList(file);
    };
    add(hash, QStringLiteral("a.avi"), 5);
    add(hash, QStringLiteral("b.avi"), 3);
    add(single, QStringLiteral("only.avi"), 2);

    QHash<QString, QCborMap> rows;
    list.forEachResult(id, [&rows](const SearchFile* sf) {
        const QCborMap m = Ipc::toCbor(*sf);
        rows.insert(m.value(QStringLiteral("fileName")).toString(), m);
    });
    QCOMPARE(rows.size(), 2);   // files, not names

    const QCborArray names = rows.value(QStringLiteral("a.avi")).value(QStringLiteral("children")).toArray();
    QCOMPARE(names.size(), 2);
    QCOMPARE(names.at(0).toMap().value(QStringLiteral("fileName")).toString(), QStringLiteral("a.avi"));
    QCOMPARE(names.at(0).toMap().value(QStringLiteral("sourceCount")).toInteger(), qint64{5});
    QCOMPARE(names.at(1).toMap().value(QStringLiteral("fileName")).toString(), QStringLiteral("b.avi"));
    QCOMPARE(names.at(1).toMap().value(QStringLiteral("sourceCount")).toInteger(), qint64{3});

    // One name: nothing to expand
    QVERIFY(!rows.value(QStringLiteral("only.avi")).contains(QStringLiteral("children")));
    QVERIFY(rows.value(QStringLiteral("only.avi")).contains(QStringLiteral("clientCount")));
}

// The parent is recomputed from its children on every merge: eD2K sums them. Adding
// to the parent's running count instead counted earlier answers again each time
// (5, 3, 4 gave 21). MFC SearchList.cpp:541-592.
void tst_SearchList::addToList_parentCountIsSumOfChildren()
{
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xA9, 16);

    const auto answer = [&](const QString& name, uint32 sources, uint32 serverIP) {
        const QByteArray packet = buildSingleResultPacket(hash, name, 10000, sources);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, serverIP, 4661);
        file->setSearchID(id);
        list.addToList(file);
    };

    answer(QStringLiteral("a.avi"), 5, 0xC0A80001);
    SearchFile* parent = list.searchFileByHash(hash, id);
    QVERIFY(parent != nullptr);
    QCOMPARE(parent->sourceCount(), uint32{5});

    // Same name from a second server, differing only in case: one child, 5 + 3.
    answer(QStringLiteral("A.avi"), 3, 0xC0A80002);
    QCOMPARE(parent->listChildCount(), uint32{1});
    QCOMPARE(parent->sourceCount(), uint32{8});

    // A second name: 8 + 4, and the parent keeps the better-known name.
    answer(QStringLiteral("b.avi"), 4, 0xC0A80003);
    QCOMPARE(parent->listChildCount(), uint32{2});
    QCOMPARE(parent->sourceCount(), uint32{12});
    QCOMPARE(parent->fileName(), QStringLiteral("a.avi"));

    // Once the other name is the more available one, the parent takes it.
    answer(QStringLiteral("b.avi"), 9, 0xC0A80004);
    QCOMPARE(parent->sourceCount(), uint32{21});
    QCOMPARE(parent->fileName(), QStringLiteral("b.avi"));
    QCOMPARE(list.foundSources(id), uint32{21});
}

void tst_SearchList::addToList_duplicate_sameName_merges()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xCC, 16);

    // Add first file
    {
        QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("same.mp3"), 8000, 5);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
        file->setSearchID(id);
        list.addToList(file);
    }

    // Add duplicate with SAME name — should merge sources into existing child
    {
        QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("same.mp3"), 8000, 3);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80002, 4662);
        file->setSearchID(id);
        list.addToList(file);
    }

    SearchFile* parent = list.searchFileByHash(hash, id);
    QVERIFY(parent != nullptr);
    // Should have 1 child (first copy), and that child has merged sources
    QCOMPARE(parent->listChildCount(), uint32{1});
}

// One search answer for @p hash; with @p kad the server found the file on Kad and
// says so with FT_META_NETWORK.
static SearchFile* makeAnswer(const uint8* hash, const QString& name, uint32 sources, bool kad,
                              uint32 serverIP, uint32 searchID)
{
    SafeMemFile mem;
    mem.write(hash, 16);
    mem.writeUInt32(0);
    mem.writeUInt16(0);
    mem.writeUInt32(kad ? 4 : 3);
    Tag(FT_FILENAME, name).writeNewEd2kTag(mem, UTF8Mode::Raw);
    Tag(FT_FILESIZE, uint32{8000}).writeNewEd2kTag(mem);
    Tag(FT_SOURCES, sources).writeNewEd2kTag(mem);
    if (kad)
        Tag(FT_META_NETWORK, uint32{FT_META_NETWORK_KAD}).writeNewEd2kTag(mem);
    QByteArray packet = mem.takeBuffer();
    SafeMemFile data(packet);
    auto* file = new SearchFile(data, true, serverIP, 4661);
    file->setSearchID(searchID);
    return file;
}

static bool hasNetworkTag(const SearchFile* file)
{
    return std::ranges::any_of(file->tags(),
                               [](const Tag& t) { return t.nameId() == FT_META_NETWORK; });
}

void tst_SearchList::addToList_kadOrigin_anyKadAnswerWins_data()
{
    QTest::addColumn<bool>("kadFirst");
    QTest::addColumn<QString>("kadName");

    // The Kad answer's name once its "[kad …] " prefix is gone: the same as the
    // server's, or another one, which makes it a second name variant
    QTest::newRow("server then kad, same name") << false << QStringLiteral("[kad emule-qt.org] same.avi");
    QTest::newRow("kad then server, same name") << true << QStringLiteral("[kad emule-qt.org] same.avi");
    QTest::newRow("server then kad, other name") << false << QStringLiteral("[kad] other.avi");
    QTest::newRow("kad then server, other name") << true << QStringLiteral("[kad] other.avi");
}

void tst_SearchList::addToList_kadOrigin_anyKadAnswerWins()
{
    QFETCH(bool, kadFirst);
    QFETCH(QString, kadName);

    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xCD, 16);

    // One server has the file itself, another only found it on Kad
    auto* own = makeAnswer(hash, QStringLiteral("same.avi"), 5, false, 0xC0A80001, id);
    auto* kad = makeAnswer(hash, kadName, 3, true, 0xC0A80002, id);
    QVERIFY(kad->isKadOrigin());
    QVERIFY(!own->isKadOrigin());
    qInfo() << "input: kadFirst =" << kadFirst << "kad name =" << kadName;

    list.addToList(kadFirst ? kad : own);
    SearchFile* parent = list.searchFileByHash(hash, id);
    QVERIFY(parent != nullptr);
    QCOMPARE(parent->isKadOrigin(), kadFirst);
    list.addToList(kadFirst ? own : kad);

    // A legacy client re-shared the Kad find to its server: the badge stays / comes back
    qInfo() << "output: parent" << parent->fileName() << "kadOrigin =" << parent->isKadOrigin()
            << "children =" << parent->listChildCount();
    QVERIFY(parent->isKadOrigin());
    QVERIFY(!parent->isWebOrigin());
    QVERIFY(hasNetworkTag(parent));
    QVERIFY(!parent->fileName().startsWith(QLatin1Char('[')));
    QVERIFY(parent->listChildCount() >= 1);
    for (const auto* child : parent->listChildren()) {
        qInfo() << "output: child" << child->fileName() << "kadOrigin =" << child->isKadOrigin();
        QVERIFY(child->isKadOrigin());
        QVERIFY(hasNetworkTag(child));
    }

}

void tst_SearchList::addToList_kadOrigin_keptWhenAllAnswersAreKad()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xCE, 16);

    // Two servers, both found the file on Kad only
    list.addToList(makeAnswer(hash, QStringLiteral("[kad] same.avi"), 3, true, 0xC0A80001, id));
    list.addToList(makeAnswer(hash, QStringLiteral("[kad emule-qt.org] same.avi"), 4, true, 0xC0A80002, id));

    SearchFile* parent = list.searchFileByHash(hash, id);
    QVERIFY(parent != nullptr);
    qInfo() << "output: parent" << parent->fileName() << "kadOrigin =" << parent->isKadOrigin()
            << "children =" << parent->listChildCount();
    QVERIFY(parent->isKadOrigin());
    QVERIFY(hasNetworkTag(parent));
    QCOMPARE(parent->listChildCount(), uint32{1});
    QVERIFY(parent->listChildren().front()->isKadOrigin());
}

// A torrent row as @p serverIP 's catalogue hands it out, @p seeders as FT_SOURCES.
static SearchFile* makeTorrentAnswer(const QString& name, uint32 seeders, uint32 serverIP, uint32 searchID)
{
    const uint8 hash[16] = {0xED, 0x2B, 0x01, 0x10, 0xFF, 0xFF, 0x1E, 0x1B, 0x36, 0x20, 0xAD, 0xE2, 0xAF, 0x9D, 0x6E, 0x77};
    SafeMemFile mem;
    mem.write(hash, 16);
    mem.writeUInt32(0);
    mem.writeUInt16(0);
    mem.writeUInt32(6);
    Tag(FT_FILENAME, name).writeNewEd2kTag(mem, UTF8Mode::Raw);
    Tag(FT_FILESIZE, uint32{700000000}).writeNewEd2kTag(mem);
    Tag(FT_SOURCES, seeders).writeNewEd2kTag(mem);
    Tag(FT_META_KIND, uint32{1}).writeNewEd2kTag(mem);
    Tag(FT_META_VERSION, uint32{1}).writeNewEd2kTag(mem);
    Tag(FT_META_FILEINDEX, uint32{0xFFFFFFFF}).writeNewEd2kTag(mem);
    QByteArray packet = mem.takeBuffer();
    SafeMemFile data(packet);
    auto* file = new SearchFile(data, true, serverIP, 4661);
    file->setSearchID(searchID);
    return file;
}

void tst_SearchList::addToList_relayedCountsAreNotSummed_data()
{
    QTest::addColumn<bool>("torrent");
    QTest::addColumn<QString>("secondName");

    // Same name once the prefix is gone, or a prefix that stays: a second name variant
    QTest::newRow("torrent, same name") << true << QStringLiteral("[torrent other.org] release.mkv");
    QTest::newRow("torrent, other name") << true << QStringLiteral("[other.org] release.mkv");
    QTest::newRow("kad, same name") << false << QStringLiteral("[kad other.org] release.mkv");
    QTest::newRow("kad, other name") << false << QStringLiteral("[other.org] release.mkv");
}

void tst_SearchList::addToList_relayedCountsAreNotSummed()
{
    QFETCH(bool, torrent);
    QFETCH(QString, secondName);

    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 kadHash[16];
    std::memset(kadHash, 0xCF, 16);

    // Two servers relay the one swarm / the one Kad count
    SearchFile* first = torrent
        ? makeTorrentAnswer(QStringLiteral("[torrent emule-qt.org] release.mkv"), 40, 0xC0A80001, id)
        : makeAnswer(kadHash, QStringLiteral("[kad emule-qt.org] release.mkv"), 40, true, 0xC0A80001, id);
    SearchFile* second = torrent
        ? makeTorrentAnswer(secondName, 55, 0xC0A80002, id)
        : makeAnswer(kadHash, secondName, 55, true, 0xC0A80002, id);
    uint8 hash[16];
    md4cpy(hash, first->fileHash());

    list.addToList(first);
    list.addToList(second);

    SearchFile* parent = list.searchFileByHash(hash, id);
    QVERIFY(parent != nullptr);
    qInfo() << "output: parent" << parent->fileName() << "sources =" << parent->sourceCount()
            << "children =" << parent->listChildCount() << "search total =" << list.foundSources(id);
    QCOMPARE(parent->sourceCount(), uint32{55});
    QCOMPARE(list.foundSources(id), uint32{55});
    QCOMPARE(parent->servers().size(), size_t{2});
}

void tst_SearchList::addToList_capsDistinctFilesPerSearch()
{
    // Flood guard: past the cap new hashes are dropped, known ones still merge
    QCOMPARE(SearchList::kMaxResultsPerSearch, uint32{5000});

    SearchList list;
    list.setMaxResultsPerSearchForTest(3);
    SearchParams params;
    const uint32 id = list.newSearch({}, params);
    const uint32 other = list.newSearch({}, params);

    const auto answer = [&](uint32 searchID, uint8 hashByte, uint32 sources) {
        uint8 hash[16];
        std::memset(hash, hashByte, 16);
        const QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("f.avi"), 10000, sources);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
        file->setSearchID(searchID);
        list.addToList(file);
    };

    QSignalSpy addedSpy(&list, &SearchList::resultAdded);
    for (uint8 i = 1; i <= 5; ++i)
        answer(id, i, 2);
    QCOMPARE(list.resultCount(id), uint32{3});
    QCOMPARE(addedSpy.count(), 3);
    uint8 dropped[16];
    std::memset(dropped, 4, 16);
    QVERIFY(list.searchFileByHash(dropped, id) == nullptr);

    // Known file merges sources despite the cap
    answer(id, 1, 5);
    uint8 first[16];
    std::memset(first, 1, 16);
    SearchFile* parent = list.searchFileByHash(first, id);
    QVERIFY(parent != nullptr);
    QCOMPARE(parent->sourceCount(), uint32{7});
    QCOMPARE(list.resultCount(id), uint32{3});

    // The cap is per search
    answer(other, 4, 1);
    QCOMPARE(list.resultCount(other), uint32{1});
}

void tst_SearchList::addToList_audioLanguages()
{
    SearchList list;
    SearchParams params;
    params.type = SearchType::Ed3k;
    params.audioLanguages = {QStringLiteral("de"), QStringLiteral("pt")};
    const uint32 id = list.newSearch({}, params);
    const auto add = [&](int n, const QStringList& languages) {
        auto* f = new SearchFile;
        uint8 hash[16]{};
        hash[0] = static_cast<uint8>(n);
        f->setFileHash(hash);
        f->setFileName(QStringLiteral("f%1.mkv").arg(n));
        f->setFileSize(EMFileSize(1000));
        f->setSourceCount(1);
        f->addAudioLanguages(languages);
        f->setSearchID(id);
        list.addToList(f);
        return list.foundFiles(id);
    };
    QCOMPARE(add(1, {QStringLiteral("en")}), 0u);
    QCOMPARE(add(2, {}), 0u);   // states none
    QCOMPARE(add(3, {QStringLiteral("en"), QStringLiteral("de")}), 1u);
    QCOMPARE(add(4, {QStringLiteral("pt-BR")}), 2u);
    QCOMPARE(add(3, {}), 2u);   // a listed file takes every answer
    const uint8 hash[16]{3};
    QCOMPARE(list.searchFileByHash(hash, id)->sourceCount(), 2u);
}

void tst_SearchList::addToList_videoQuality()
{
    SearchList list;
    SearchParams params;
    params.type = SearchType::Ed2kServer;
    params.videoQuality = {QStringLiteral("1080p")};
    const uint32 id = list.newSearch({}, params);
    const auto add = [&](int n, const QString& name, const QString& resolution = {}, const QStringList& subtitles = {}) {
        auto* f = new SearchFile;
        uint8 hash[16]{};
        hash[0] = static_cast<uint8>(n);
        f->setFileHash(hash);
        f->setFileName(name);
        f->setFileSize(EMFileSize(1000));
        f->setSourceCount(1);
        f->setStatedResolution(resolution);
        f->addSubtitleLanguages(subtitles);
        f->setSearchID(id);
        list.addToList(f);
        return list.foundFiles(id);
    };
    QCOMPARE(add(1, QStringLiteral("a.720p.mkv")), 0u);
    QCOMPARE(add(2, QStringLiteral("a.mkv")), 0u);   // says nothing
    QCOMPARE(add(3, QStringLiteral("a.1080p.mkv")), 1u);
    QCOMPARE(add(4, QStringLiteral("a.mkv"), QStringLiteral("1080p")), 2u);
    // a later answer adds what the first lacked
    QCOMPARE(add(3, QStringLiteral("a.1080p.mkv"), {}, {QStringLiteral("German")}), 2u);
    const uint8 hash[16]{3};
    QCOMPARE(list.searchFileByHash(hash, id)->subtitleLanguages(), QStringList{QStringLiteral("de")});
}

void tst_SearchList::addToList_sourceLimits()
{
    SearchList list;
    SearchParams params;
    params.type = SearchType::Ed2kServer;
    params.availability = 5;
    params.completeSources = 1;
    const uint32 id = list.newSearch({}, params);
    const auto add = [&](int n, uint32 sources, uint32 complete) {
        auto* f = new SearchFile;
        uint8 hash[16]{};
        hash[0] = static_cast<uint8>(n);
        f->setFileHash(hash);
        f->setFileName(QStringLiteral("f%1.bin").arg(n));
        f->setFileSize(EMFileSize(1000));
        f->setSourceCount(sources);
        f->setCompleteSourceCount(complete);
        f->setSearchID(id);
        list.addToList(f);
        return list.foundFiles(id);
    };
    QCOMPARE(add(1, 4, 4), 0u);   // too few sources
    QCOMPARE(add(2, 9, 0), 0u);   // nobody has it whole
    QCOMPARE(add(3, 5, 1), 1u);
    QCOMPARE(add(3, 2, 0), 1u);   // a listed file takes every answer
    uint8 hash[16]{3};
    QCOMPARE(list.searchFileByHash(hash, id)->sourceCount(), 7u);

    // Kad counts are the complete ones; a web page's file states none
    SearchFile kad;
    kad.setKadResult(true);
    kad.setSourceCount(1);
    QVERIFY(SearchList::meetsSourceLimits(kad, 0, 1));
    QVERIFY(!SearchList::meetsSourceLimits(kad, 0, 2));
    SearchFile byServer;
    byServer.setKadOrigin(true);
    QVERIFY(!SearchList::meetsSourceLimits(byServer, 0, 1));
    SafeMemFile rec;
    rec.write(hash, 16);
    rec.writeUInt32(0);
    rec.writeUInt16(0);
    rec.writeUInt32(3);
    Tag(FT_FILENAME, QStringLiteral("page.bin")).writeNewEd2kTag(rec, UTF8Mode::Raw);
    Tag(FT_FILESIZE, uint32{1000}).writeNewEd2kTag(rec);
    Tag(FT_META_NETWORK, uint32{FT_META_NETWORK_WEB}).writeNewEd2kTag(rec);
    rec.seek(0, SEEK_SET);
    const SearchFile web(rec, true, 0, 0);
    QVERIFY(web.isWebOrigin());
    QVERIFY(SearchList::meetsSourceLimits(web, 5, 1));
    // ed3k: one row a publisher, each with the counts of all of them
    const uint32 ed3kId = list.newSearch({}, SearchParams{});
    for (int publisher = 0; publisher < 3; ++publisher) {
        auto* f = new SearchFile;
        f->setFileHash(hash);
        f->setFileName(publisher == 2 ? QStringLiteral("other.bin") : QStringLiteral("one.bin"));
        f->setFileSize(EMFileSize(1000));
        f->setEd3k(QByteArray(32, 'x'), {});
        f->setSourceCount(3);
        f->setCompleteSourceCount(3);
        f->setSearchID(ed3kId);
        list.addToList(f);
    }
    QCOMPARE(list.searchFileByHash(hash, ed3kId)->sourceCount(), 3u);
    QCOMPARE(list.searchFileByHash(hash, ed3kId)->completeSourceCount(), 3u);

    SearchFile meta;
    meta.setEd3k(QByteArray(32, 'x'), {});   // ed3k: plain counts
    meta.setSourceCount(6);
    meta.setCompleteSourceCount(2);
    QVERIFY(SearchList::meetsSourceLimits(meta, 6, 2));
    QVERIFY(!SearchList::meetsSourceLimits(meta, 6, 3));
}

void tst_SearchList::addToList_fileTypeFilter()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch(QStringLiteral("Audio"), params);

    uint8 hash[16];
    std::memset(hash, 0xDD, 16);

    // Build a file with Video type — should be filtered out
    SafeMemFile mem;
    mem.write(hash, 16);
    mem.writeUInt32(0x0A000001);
    mem.writeUInt16(4662);
    mem.writeUInt32(3);
    Tag(FT_FILENAME, QStringLiteral("movie.avi")).writeNewEd2kTag(mem, UTF8Mode::Raw);
    Tag(FT_FILESIZE, uint32{50000}).writeNewEd2kTag(mem);
    Tag(FT_FILETYPE, QStringLiteral("Video")).writeNewEd2kTag(mem, UTF8Mode::Raw);

    QByteArray buf = mem.takeBuffer();
    SafeMemFile data(buf);

    auto* file = new SearchFile(data, true);
    file->setSearchID(id);

    QSignalSpy addedSpy(&list, &SearchList::resultAdded);
    list.addToList(file);

    QCOMPARE(addedSpy.count(), 0); // filtered out
    QCOMPARE(list.resultCount(id), uint32{0});
}

void tst_SearchList::removeResults_clearsSearch()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16] = {};
    hash[0] = 1;
    QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("f.txt"), 100);
    SafeMemFile data(packet);
    auto* file = new SearchFile(data, true);
    file->setSearchID(id);
    list.addToList(file);

    QCOMPARE(list.resultCount(id), uint32{1});

    list.removeResults(id);
    QCOMPARE(list.resultCount(id), uint32{0});
    QCOMPARE(list.foundFiles(id), uint32{0});
}

void tst_SearchList::processUDPSearchAnswer_ipv6OnlyFromAskedServer()
{
    // The sent-request set was uint32-keyed: every IPv6 server collapsed to 0, so
    // asking one let any IPv6 sender in.
    SearchList list;
    const uint32 id = list.newSearch({}, SearchParams{});
    const Address asked = Address::fromString(QStringLiteral("2001:678:6d4:9202::278"));
    const Address stranger = Address::fromString(QStringLiteral("2a01:4f8::1"));

    uint8 hash[16] = {0x42};
    const QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("v6.iso"), 1000);
    const auto* data = reinterpret_cast<const uint8*>(packet.constData());
    const auto size = static_cast<uint32>(packet.size());

    QSignalSpy added(&list, &SearchList::resultAdded);
    list.addSentUDPRequestIP(id, asked);
    list.processUDPSearchAnswer(data, size, true, Endpoint(stranger, 5555));
    QCOMPARE(added.count(), 0);
    list.processUDPSearchAnswer(data, size, true, Endpoint(asked, 5555));
    QCOMPARE(added.count(), 1);
}

// A global sweep declines catalogue rows once enough servers sent some: the count is
// of distinct servers whose answer held a Kad/web or meta row, plain eD2K files aside.
void tst_SearchList::processUDPSearchAnswer_countsCatalogueServers()
{
    SearchList list;
    const uint32 id = list.newSearch({}, SearchParams{});
    const Address a = Address::fromString(QStringLiteral("10.0.0.1"));
    const Address b = Address::fromString(QStringLiteral("10.0.0.2"));
    const Address c = Address::fromString(QStringLiteral("2001:db8::3"));
    for (const Address& srv : {a, b, c})
        list.addSentUDPRequestIP(id, srv);

    // One UDP record; with kad the server found the file on Kad (FT_META_NETWORK).
    const auto record = [](uint8 first, bool kad) {
        uint8 hash[16] = {first};
        SafeMemFile mem;
        mem.write(hash, 16);
        mem.writeUInt32(0);
        mem.writeUInt16(0);
        mem.writeUInt32(kad ? 3 : 2);
        Tag(FT_FILENAME, QStringLiteral("file-%1.iso").arg(first)).writeNewEd2kTag(mem, UTF8Mode::Raw);
        Tag(FT_FILESIZE, uint32{8000}).writeNewEd2kTag(mem);
        if (kad)
            Tag(FT_META_NETWORK, uint32{FT_META_NETWORK_KAD}).writeNewEd2kTag(mem);
        return mem.takeBuffer();
    };
    const auto answer = [&](const Address& srv, uint8 first, bool kad) {
        const QByteArray packet = record(first, kad);
        list.processUDPSearchAnswer(reinterpret_cast<const uint8*>(packet.constData()),
                                    static_cast<uint32>(packet.size()), true, Endpoint(srv, 4665));
        qInfo() << "input: answer from" << srv.toString() << "kad =" << kad
                << "; output: catalogueServers =" << list.catalogueServerCount(id);
    };

    QCOMPARE(list.catalogueServerCount(id), uint32{0});
    answer(b, 0x10, false);   // a plain eD2K file is no catalogue row
    QCOMPARE(list.catalogueServerCount(id), uint32{0});
    answer(a, 0x20, true);
    QCOMPARE(list.catalogueServerCount(id), uint32{1});
    answer(a, 0x21, true);    // the same server again
    QCOMPARE(list.catalogueServerCount(id), uint32{1});
    answer(c, 0x20, true);    // another server, the same file: still a second sender
    QCOMPARE(list.catalogueServerCount(id), uint32{2});
    QCOMPARE(list.catalogueServerCount(id + 1), uint32{0});
}

// A short record used to throw through the server socket and drop the connection.
void tst_SearchList::processSearchAnswer_truncatedKeepsWhatWasRead()
{
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    QByteArray packet = buildTCPSearchPacket(3);
    packet.chop(9);   // into the third record

    QSignalSpy addedSpy(&list, &SearchList::resultAdded);
    bool more = true;
    try {
        more = list.processSearchAnswer(reinterpret_cast<const uint8*>(packet.constData()),
                                        static_cast<uint32>(packet.size()), true,
                                        Endpoint::fromHostOrder(0x0A000001, 4661)).moreResults;
    } catch (...) {
        QFAIL("a malformed answer must not throw");
    }
    QVERIFY(!more);
    QCOMPARE(addedSpy.count(), 2);
    QCOMPARE(list.resultCount(id), uint32{2});
}

// Report: a search stopped (or timed out) before the server answered, a new one sent;
// the old answer came first and filled the new tab.
void tst_SearchList::lateServerAnswer_ofAStoppedSearchSkipsTheNextOne()
{
    SearchList list;
    const Endpoint server(Address::fromString(QStringLiteral("192.168.0.1")), 4661);
    const auto answer = [&](int results, const QString& name) {
        const QByteArray packet = buildTCPSearchPacket(results, nullptr, name);
        return list.processSearchAnswer(reinterpret_cast<const uint8*>(packet.constData()),
                                        static_cast<uint32>(packet.size()), true, server);
    };
    const auto send = [&](const QString& expression) {
        const uint32 id = list.reserveSearch();
        list.beginSearch(id, {}, /*ed2k*/ true, expression);
        list.noteTcpSearchSent(id);
        return id;
    };

    const uint32 first = send(QStringLiteral("emuleqt"));
    list.releaseEd2kRouting(first);   // stopped, no answer yet
    const uint32 second = send(QStringLiteral("plant garden"));

    QVERIFY(answer(3, QStringLiteral("eMuleQt-setup")).stale);   // the first search's
    QCOMPARE(list.resultCount(second), uint32{0});
    QCOMPARE(list.resultCount(first), uint32{0});
    QVERIFY(!answer(2, QStringLiteral("Plant in the Garden")).stale);   // its own
    QCOMPARE(list.resultCount(second), uint32{2});

    // A request the server never answered (flood limit): the next answer that reads
    // as the running search's is its own, and the skipped one is forgotten.
    const uint32 third = send(QStringLiteral("skipped"));
    list.releaseEd2kRouting(third);
    const uint32 fourth = send(QStringLiteral("holiday"));
    QVERIFY(!answer(1, QStringLiteral("holiday_video")).stale);
    QCOMPARE(list.resultCount(fourth), uint32{1});

    // No words to tell by (empty answer): order decides.
    const uint32 fifth = send(QStringLiteral("alpha"));
    list.releaseEd2kRouting(fifth);
    const uint32 sixth = send(QStringLiteral("beta"));
    QVERIFY(answer(0, {}).stale);
    QVERIFY(!answer(1, QStringLiteral("beta")).stale);
    QCOMPARE(list.resultCount(sixth), uint32{1});

    // A new session forgets requests sent on the old one.
    list.noteTcpSearchSent(sixth);
    list.resetTcpAnswerTracking();
    const uint32 seventh = send(QStringLiteral("gamma"));
    QVERIFY(!answer(1, QStringLiteral("other")).stale);
    QCOMPARE(list.resultCount(seventh), uint32{1});
}

void tst_SearchList::processSearchAnswer_tcp()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    QByteArray packet = buildTCPSearchPacket(2);

    QSignalSpy addedSpy(&list, &SearchList::resultAdded);
    QSignalSpy headerSpy(&list, &SearchList::tabHeaderUpdated);

    bool moreResults = list.processSearchAnswer(
        reinterpret_cast<const uint8*>(packet.constData()),
        static_cast<uint32>(packet.size()),
        true, Endpoint(Address::fromString(QStringLiteral("192.168.0.1")), 4661)).moreResults;

    QVERIFY(!moreResults); // no trailing byte
    QCOMPARE(addedSpy.count(), 2);
    QVERIFY(headerSpy.count() > 0);
    QCOMPARE(list.resultCount(id), uint32{2});
}

// The answer of a finished or closed server search used to land in whichever search
// was started next.
void tst_SearchList::lateServerAnswer_afterTheSearchEndedIsDropped()
{
    SearchList list;
    const Endpoint server(Address::fromString(QStringLiteral("192.168.0.1")), 4661);
    const QByteArray packet = buildTCPSearchPacket(2);
    const auto answer = [&] {
        list.processSearchAnswer(reinterpret_cast<const uint8*>(packet.constData()),
                                 static_cast<uint32>(packet.size()), true, server);
    };

    const uint32 first = list.reserveSearch();
    list.beginSearch(first, {}, /*ed2k*/ true);
    QCOMPARE(list.ed2kSearchInFlight(), first);
    answer();
    QCOMPARE(list.resultCount(first), uint32{2});

    // Over: the next search exists but has not been sent yet.
    list.releaseEd2kRouting(first);
    const uint32 second = list.reserveSearch();
    QCOMPARE(list.ed2kSearchInFlight(), uint32{0});
    answer();
    QCOMPARE(list.resultCount(first), uint32{2});
    QCOMPARE(list.resultCount(second), uint32{0});

    // Releasing a search that is not the one in flight changes nothing.
    list.beginSearch(second, {}, true);
    list.releaseEd2kRouting(first);
    QCOMPARE(list.ed2kSearchInFlight(), second);
    answer();
    QCOMPARE(list.resultCount(second), uint32{2});
}

// With no network at all a search used to come back as "started: false" and stay an
// empty tab for good.
void tst_SearchList::startSearch_offlineIsQueuedNotDropped()
{
    SearchList list;
    SearchParams params;
    params.expression = QStringLiteral("holiday");
    params.type = SearchType::Ed2kServer;

    const SearchStartResult server = startSearch(list, params);
    QVERIFY(server.ok);
    QVERIFY(!server.started);
    QCOMPARE(server.state, SearchRunState::Queued);
    QCOMPARE(server.reason, QString::fromLatin1(SearchWait::ServerConnection));
    QVERIFY(list.hasSearch(server.searchID));

    params.type = SearchType::Kademlia;
    const SearchStartResult kad = startSearch(list, params);
    QVERIFY(kad.ok);
    QCOMPARE(kad.reason, QString::fromLatin1(SearchWait::Kad));
    QVERIFY(kad.searchID != server.searchID);

    params.type = SearchType::Automatic;
    const SearchStartResult automatic = startSearch(list, params);
    QVERIFY(automatic.ok);
    QCOMPARE(automatic.reason, QString::fromLatin1(SearchWait::Connection));

    // What can never be sent is still refused on the spot.
    params.type = SearchType::Kademlia;
    params.expression = QStringLiteral("ab");
    QVERIFY(!startSearch(list, params).ok);
    params.type = SearchType::UsenetIndexer;
    QVERIFY(!startSearch(list, params).ok);

    QVERIFY(removeSearch(list, server.searchID));
    QVERIFY(!list.hasSearch(server.searchID));
    QVERIFY(!list.queue().status(server.searchID));
    clearAllSearches(list);
    QCOMPARE(list.queue().queuedCount(), 0);
}

namespace {

/// The world as the queue sees it, under the test's control.
struct FakeNet {
    bool server = false;
    bool kad = false;
    qint64 now = 1000;
    uint32 nextId = 1;
    SearchDispatch::Outcome outcome = SearchDispatch::Outcome::Sent;
    bool sweep = false;
    QString refusal = QStringLiteral("no");
    std::vector<uint32> sent;
    std::vector<uint32> ended;
    std::vector<uint32> discarded;
    std::vector<uint32> metaCancelled;
    std::vector<uint32> metaContinued;
    std::vector<uint32> serverContinued;
    bool metaServerKnown = true;
    QSet<uint32> kadAlive;

    [[nodiscard]] SearchQueueBackend backend()
    {
        SearchQueueBackend b;
        b.validate = [](const SearchParams& p) {
            return p.expression.isEmpty() ? QStringLiteral("empty") : QString();
        };
        b.resolve = [this](const SearchParams& p) -> std::optional<SearchType> {
            if (p.type != SearchType::Automatic)
                return p.type;
            if (server)
                return SearchType::Ed2kServer;
            if (kad)
                return SearchType::Kademlia;
            return std::nullopt;
        };
        b.waitReason = [this](SearchType type) {
            if (type == SearchType::Kademlia)
                return kad ? QString() : QString::fromLatin1(SearchWait::Kad);
            if (isMetaSearchType(type))
                return metaServerKnown ? QString() : QString::fromLatin1(SearchWait::ServerInfo);
            return server ? QString() : QString::fromLatin1(SearchWait::ServerConnection);
        };
        b.create = [this](const SearchParams&) { return nextId++; };
        b.discard = [this](uint32 id) { discarded.push_back(id); };
        b.dispatch = [this](uint32 id, SearchType type, const SearchParams&) {
            SearchDispatch out;
            out.outcome = outcome;
            out.error = refusal;
            out.awaitsSweep = sweep;
            out.awaitsMeta = isMetaSearchType(type);
            if (outcome == SearchDispatch::Outcome::Sent) {
                sent.push_back(id);
                if (type == SearchType::Kademlia)
                    kadAlive.insert(id);
            }
            return out;
        };
        b.endServerSearch = [this](uint32 id) { ended.push_back(id); };
        b.kadSearchAlive = [this](uint32 id) { return kadAlive.contains(id); };
        b.cancelMetaSearch = [this](uint32 id) { metaCancelled.push_back(id); };
        b.continueMetaSearch = [this](uint32 id) { metaContinued.push_back(id); };
        b.continueServerSearch = [this](uint32 id, const SearchParams&) {
            if (server)
                serverContinued.push_back(id);
            return server;
        };
        b.nowMs = [this] { return now; };
        return b;
    }
};

SearchParams query(const QString& words, SearchType type = SearchType::Ed2kServer)
{
    SearchParams params;
    params.expression = words;
    params.type = type;
    return params;
}

SearchRunState stateOf(const SearchQueue& queue, uint32 id)
{
    const auto status = queue.status(id);
    return status ? status->state : SearchRunState::Failed;
}

QString reasonOf(const SearchQueue& queue, uint32 id)
{
    const auto status = queue.status(id);
    return status ? status->reason : QString();
}

} // namespace

void tst_SearchList::queue_waitsForTheServerThenSends()
{
    FakeNet net;
    SearchQueue queue(net.backend());
    QSignalSpy states(&queue, &SearchQueue::stateChanged);

    const auto queued = queue.enqueue(query(QStringLiteral("holiday")));
    QVERIFY(queued.ok);
    const uint32 id = queued.status.searchID;
    QCOMPARE(queued.status.state, SearchRunState::Queued);
    QCOMPARE(queued.status.reason, QString::fromLatin1(SearchWait::ServerConnection));
    QVERIFY(net.sent.empty());
    QCOMPARE(states.count(), 1);

    // Still nothing: no change, no second report.
    queue.tick();
    QCOMPARE(states.count(), 1);

    net.server = true;
    queue.onServerConnected();
    QCOMPARE(net.sent, std::vector<uint32>{id});
    QCOMPARE(stateOf(queue, id), SearchRunState::Running);
    QCOMPARE(queue.serverSearchInFlight(), id);
    QCOMPARE(states.count(), 2);
    QCOMPARE(states.last().first().value<SearchStatus>().state, SearchRunState::Running);
}

void tst_SearchList::queue_oneServerSearchAtATimeNextGoesAtOnce()
{
    FakeNet net;
    net.server = true;
    SearchQueue queue(net.backend());

    const uint32 a = queue.enqueue(query(QStringLiteral("a one"))).status.searchID;
    const uint32 b = queue.enqueue(query(QStringLiteral("b two"))).status.searchID;
    const uint32 c = queue.enqueue(query(QStringLiteral("c three"))).status.searchID;
    QCOMPARE(net.sent, std::vector<uint32>{a});
    QCOMPARE(reasonOf(queue, b), QString::fromLatin1(SearchWait::PreviousSearch));
    QCOMPARE(reasonOf(queue, c), QString::fromLatin1(SearchWait::PreviousSearch));

    // The answer ends a, frees the lane, and b leaves in the same breath — the clock
    // has not moved and nobody ticked.
    queue.onServerAnswer();
    QCOMPARE(stateOf(queue, a), SearchRunState::Finished);
    QCOMPARE(net.ended, std::vector<uint32>{a});
    QCOMPARE(net.sent, (std::vector<uint32>{a, b}));
    QCOMPARE(stateOf(queue, c), SearchRunState::Queued);

    queue.onServerAnswer();
    QCOMPARE(net.sent, (std::vector<uint32>{a, b, c}));
    queue.onServerAnswer();
    QCOMPARE(queue.serverSearchInFlight(), uint32{0});
    QCOMPARE(net.ended, (std::vector<uint32>{a, b, c}));

    // An answer nobody waits for changes nothing.
    queue.onServerAnswer();
    QCOMPARE(net.ended.size(), size_t{3});
}

void tst_SearchList::queue_kadSearchesDoNotHoldEachOtherUp()
{
    FakeNet net;
    net.kad = true;
    SearchQueue queue(net.backend());

    const uint32 waiting = queue.enqueue(query(QStringLiteral("server"))).status.searchID;
    const uint32 k1 = queue.enqueue(query(QStringLiteral("first"), SearchType::Kademlia)).status.searchID;
    const uint32 k2 = queue.enqueue(query(QStringLiteral("second"), SearchType::Kademlia)).status.searchID;
    QCOMPARE(net.sent, (std::vector<uint32>{k1, k2}));
    QCOMPARE(stateOf(queue, waiting), SearchRunState::Queued);
    QCOMPARE(queue.serverSearchInFlight(), uint32{0});

    // A keyword still being searched: waits, then goes when it is free.
    net.outcome = SearchDispatch::Outcome::Busy;
    const uint32 k3 = queue.enqueue(query(QStringLiteral("third"), SearchType::Kademlia)).status.searchID;
    QCOMPARE(reasonOf(queue, k3), QString::fromLatin1(SearchWait::PreviousSearch));
    net.outcome = SearchDispatch::Outcome::Sent;
    queue.tick();
    QCOMPARE(stateOf(queue, k3), SearchRunState::Running);

    // A Kad search that has run its course is finished.
    net.kadAlive.remove(k1);
    queue.tick();
    QCOMPARE(stateOf(queue, k1), SearchRunState::Finished);
    QCOMPARE(stateOf(queue, k2), SearchRunState::Running);
}

void tst_SearchList::queue_capAndDuplicates()
{
    FakeNet net;
    SearchQueue queue(net.backend());

    std::vector<uint32> ids;
    for (int i = 0; i < SearchQueue::kMaxQueued; ++i) {
        const auto r = queue.enqueue(query(QStringLiteral("word%1").arg(i)));
        QVERIFY(r.ok);
        ids.push_back(r.status.searchID);
    }
    QCOMPARE(queue.queuedCount(), 20);

    // Full.
    const auto over = queue.enqueue(query(QStringLiteral("one too many")));
    QVERIFY(!over.ok);
    QVERIFY(!over.error.isEmpty());
    QCOMPARE(queue.queuedCount(), 20);

    // The same question again is the search that already waits — full or not.
    const auto again = queue.enqueue(query(QStringLiteral("  WORD3 ")));
    QVERIFY(again.ok);
    QVERIFY(again.duplicate);
    QCOMPARE(again.status.searchID, ids[3]);
    QCOMPARE(queue.queuedCount(), 20);

    // Another network, or another filter, is another question.
    queue.remove(ids[0]);
    SearchParams filtered = query(QStringLiteral("word3"));
    filtered.fileType = QStringLiteral("Audio");
    const auto different = queue.enqueue(filtered);
    QVERIFY(different.ok);
    QVERIFY(!different.duplicate);
    QVERIFY(different.status.searchID != ids[3]);

    // Once a search is finished the same words start a new one.
    queue.stop(ids[5]);
    queue.remove(ids[6]);
    const auto fresh = queue.enqueue(query(QStringLiteral("word5")));
    QVERIFY(fresh.ok);
    QVERIFY(!fresh.duplicate);
}

void tst_SearchList::queue_givesUpAfterTheMaxWait()
{
    FakeNet net;
    SearchQueue queue(net.backend());
    const uint32 id = queue.enqueue(query(QStringLiteral("holiday"))).status.searchID;

    net.now += SearchQueue::kMaxWaitMs - 1;
    queue.tick();
    QCOMPARE(stateOf(queue, id), SearchRunState::Queued);

    net.now += 1;
    queue.tick();
    QCOMPARE(stateOf(queue, id), SearchRunState::Failed);
    QVERIFY(!queue.status(id)->error.isEmpty());

    // Too late now.
    net.server = true;
    queue.onServerConnected();
    QVERIFY(net.sent.empty());
}

void tst_SearchList::queue_retriesASendThatFailedThenFails()
{
    FakeNet net;
    net.server = true;
    net.outcome = SearchDispatch::Outcome::SendFailed;
    SearchQueue queue(net.backend());

    const auto first = queue.enqueue(query(QStringLiteral("holiday")));
    QVERIFY(first.ok);
    const uint32 id = first.status.searchID;
    QCOMPARE(first.status.reason, QString::fromLatin1(SearchWait::ServerConnection));

    for (int i = 1; i < SearchQueue::kMaxSendRetries; ++i) {
        queue.pump();
        QCOMPARE(stateOf(queue, id), SearchRunState::Queued);
    }
    queue.pump();   // the try after the last retry
    QCOMPARE(stateOf(queue, id), SearchRunState::Failed);
    QCOMPARE(queue.serverSearchInFlight(), uint32{0});

    // One that gets through on a retry is just a search.
    net.outcome = SearchDispatch::Outcome::SendFailed;
    const uint32 lucky = queue.enqueue(query(QStringLiteral("other"))).status.searchID;
    net.outcome = SearchDispatch::Outcome::Sent;
    queue.pump();
    QCOMPARE(stateOf(queue, lucky), SearchRunState::Running);
}

void tst_SearchList::queue_aLostSessionAsksAgainOnTheNext()
{
    FakeNet net;
    net.server = true;
    SearchQueue queue(net.backend());
    const uint32 id = queue.enqueue(query(QStringLiteral("holiday"))).status.searchID;
    QCOMPARE(stateOf(queue, id), SearchRunState::Running);

    // The server went before it answered.
    net.server = false;
    queue.onServerDisconnected();
    QCOMPARE(stateOf(queue, id), SearchRunState::Queued);
    QCOMPARE(reasonOf(queue, id), QString::fromLatin1(SearchWait::ServerConnection));
    QCOMPARE(net.ended, std::vector<uint32>{id});
    QCOMPARE(queue.serverSearchInFlight(), uint32{0});

    net.server = true;
    queue.onServerConnected();
    QCOMPARE(net.sent, (std::vector<uint32>{id, id}));
    QCOMPARE(stateOf(queue, id), SearchRunState::Running);

    // A global search walks the other servers over UDP and is left alone.
    queue.onServerAnswer();
    net.sweep = true;
    const uint32 global = queue.enqueue(query(QStringLiteral("wide"), SearchType::Ed2kGlobal)).status.searchID;
    queue.onServerDisconnected();
    QCOMPARE(stateOf(queue, global), SearchRunState::Running);
}

void tst_SearchList::queue_answerTimeoutAndSweepEndFinishASearch()
{
    FakeNet net;
    net.server = true;
    SearchQueue queue(net.backend());

    // A server that says nothing.
    const uint32 silent = queue.enqueue(query(QStringLiteral("silent"))).status.searchID;
    net.now += SearchQueue::kAnswerTimeoutMs - 1;
    queue.tick();
    QCOMPARE(stateOf(queue, silent), SearchRunState::Running);
    net.now += 1;
    queue.tick();
    QCOMPARE(stateOf(queue, silent), SearchRunState::Finished);
    QCOMPARE(net.ended, std::vector<uint32>{silent});

    // A global search: the TCP answer is only its first part.
    net.sweep = true;
    const uint32 global = queue.enqueue(query(QStringLiteral("wide"), SearchType::Ed2kGlobal)).status.searchID;
    const uint32 behind = queue.enqueue(query(QStringLiteral("behind"))).status.searchID;
    queue.onServerAnswer();
    QCOMPARE(stateOf(queue, global), SearchRunState::Running);
    net.now += SearchQueue::kAnswerTimeoutMs + 1;
    queue.tick();
    QCOMPARE(stateOf(queue, global), SearchRunState::Running);
    QCOMPARE(stateOf(queue, behind), SearchRunState::Queued);

    queue.onSweepFinished(silent);          // somebody else's sweep
    QCOMPARE(stateOf(queue, global), SearchRunState::Running);
    queue.onSweepFinished(global);
    QCOMPARE(stateOf(queue, global), SearchRunState::Finished);
    QCOMPARE(stateOf(queue, behind), SearchRunState::Running);
}

void tst_SearchList::queue_internalSweepMakesWayForAUsersSearch()
{
    FakeNet net;
    net.server = true;
    net.sweep = true;
    SearchQueue queue(net.backend());

    // the core's own sweep (candidate files) holds the lane
    SearchParams own = query(QStringLiteral("own sweep"), SearchType::Ed2kGlobal);
    own.internal = true;
    const uint32 sweep = queue.enqueue(own).status.searchID;
    QCOMPARE(queue.serverSearchInFlight(), sweep);

    // a second internal one waits as before
    SearchParams other = query(QStringLiteral("other own"));
    other.internal = true;
    const uint32 waits = queue.enqueue(other).status.searchID;
    QCOMPARE(reasonOf(queue, waits), QString::fromLatin1(SearchWait::PreviousSearch));
    QCOMPARE(stateOf(queue, sweep), SearchRunState::Running);

    // a user's goes at once, the sweep ends
    net.sweep = false;
    const uint32 user = queue.enqueue(query(QStringLiteral("user words"))).status.searchID;
    QCOMPARE(stateOf(queue, sweep), SearchRunState::Finished);
    QCOMPARE(net.ended, std::vector<uint32>{sweep});
    QCOMPARE(stateOf(queue, user), SearchRunState::Running);
    QCOMPARE(queue.serverSearchInFlight(), user);
    // the internal one queued before it still waits (now for the user's)
    QCOMPARE(stateOf(queue, waits), SearchRunState::Queued);

    // a user's never makes way for another user's
    const uint32 next = queue.enqueue(query(QStringLiteral("next words"))).status.searchID;
    QCOMPARE(stateOf(queue, user), SearchRunState::Running);
    QCOMPARE(reasonOf(queue, next), QString::fromLatin1(SearchWait::PreviousSearch));
}

void tst_SearchList::queue_refusalsLeaveNothingBehind()
{
    FakeNet net;
    net.server = true;
    SearchQueue queue(net.backend());

    // Not acceptable at all: nothing is created.
    const auto invalid = queue.enqueue(query(QString()));
    QVERIFY(!invalid.ok);
    QCOMPARE(invalid.error, QStringLiteral("empty"));
    QCOMPARE(net.nextId, uint32{1});

    // Refused when sent on the spot: created, then taken back.
    net.outcome = SearchDispatch::Outcome::Refused;
    net.refusal = QStringLiteral("nothing to search for");
    const auto refused = queue.enqueue(query(QStringLiteral("holiday")));
    QVERIFY(!refused.ok);
    QCOMPARE(refused.error, QStringLiteral("nothing to search for"));
    QCOMPARE(net.discarded, std::vector<uint32>{1});
    QVERIFY(!queue.status(1));
    QCOMPARE(queue.serverSearchInFlight(), uint32{0});

    // Refused later, after waiting: the caller has the id, so it stays and says why.
    net.server = false;
    const uint32 waited = queue.enqueue(query(QStringLiteral("later"))).status.searchID;
    net.server = true;
    queue.onServerConnected();
    QCOMPARE(stateOf(queue, waited), SearchRunState::Failed);
    QCOMPARE(queue.status(waited)->error, QStringLiteral("nothing to search for"));
    QCOMPARE(net.discarded.size(), size_t{1});
}

void tst_SearchList::queue_automaticIsResolvedWhenSent()
{
    FakeNet net;
    SearchQueue queue(net.backend());

    const auto queued = queue.enqueue(query(QStringLiteral("holiday"), SearchType::Automatic));
    QVERIFY(queued.ok);
    const uint32 id = queued.status.searchID;
    QCOMPARE(queued.status.reason, QString::fromLatin1(SearchWait::Connection));
    QCOMPARE(queued.status.type, SearchType::Automatic);

    // Kad is what comes up, so Kad it is.
    net.kad = true;
    queue.onKadConnected();
    QCOMPARE(stateOf(queue, id), SearchRunState::Running);
    QCOMPARE(queue.status(id)->type, SearchType::Kademlia);
    QCOMPARE(queue.serverSearchInFlight(), uint32{0});
}

void tst_SearchList::queue_stopAndRemove()
{
    FakeNet net;
    net.server = true;
    SearchQueue queue(net.backend());

    const uint32 a = queue.enqueue(query(QStringLiteral("a one"))).status.searchID;
    const uint32 b = queue.enqueue(query(QStringLiteral("b two"))).status.searchID;
    const uint32 c = queue.enqueue(query(QStringLiteral("c three"))).status.searchID;

    // Cancelled while waiting: never sent.
    queue.stop(b);
    QCOMPARE(stateOf(queue, b), SearchRunState::Finished);

    // Closing the one in flight frees the lane for the next that still wants it.
    queue.remove(a);
    QVERIFY(!queue.status(a));
    QCOMPARE(net.ended, std::vector<uint32>{a});
    QCOMPARE(net.sent, (std::vector<uint32>{a, c}));

    // Stopping the one in flight ends it.
    queue.stop(c);
    QCOMPARE(stateOf(queue, c), SearchRunState::Finished);
    QCOMPARE(queue.serverSearchInFlight(), uint32{0});

    queue.clear();
    QVERIFY(!queue.status(b));
}

// A Usenet / torrent search is an HTTP call to a server's Meta API: it neither waits
// for the server lane nor takes it, needs no server connection, and ends when its
// runner says so — not with a TCP answer and not on Kad's clock.
void tst_SearchList::queue_metaSearchHoldsNoLaneAndEndsWhenToldTo()
{
    FakeNet net;   // no server, no Kad
    SearchQueue queue(net.backend());

    const uint32 usenet = queue.enqueue(query(QStringLiteral("a one"), SearchType::MetaUsenet)).status.searchID;
    QCOMPARE(stateOf(queue, usenet), SearchRunState::Running);
    QCOMPARE(queue.status(usenet)->type, SearchType::MetaUsenet);
    QCOMPARE(queue.serverSearchInFlight(), uint32{0});

    net.server = true;
    const uint32 server = queue.enqueue(query(QStringLiteral("b two"))).status.searchID;
    const uint32 torrent = queue.enqueue(query(QStringLiteral("a one"), SearchType::MetaTorrent)).status.searchID;
    QCOMPARE(stateOf(queue, server), SearchRunState::Running);
    QCOMPARE(stateOf(queue, torrent), SearchRunState::Running);   // another network: another search
    QVERIFY(torrent != usenet);

    // neither the server's answer nor a dead Kad lookup ends it
    queue.onServerAnswer();
    queue.onServerDisconnected();
    net.now += 60 * 1000;
    queue.tick();
    QCOMPARE(stateOf(queue, usenet), SearchRunState::Running);

    queue.onMetaSearchFinished(usenet);
    QCOMPARE(stateOf(queue, usenet), SearchRunState::Finished);
    queue.onMetaSearchFinished(torrent, QStringLiteral("srv needs an account"));
    QCOMPARE(stateOf(queue, torrent), SearchRunState::Failed);
    QCOMPARE(queue.status(torrent)->error, QStringLiteral("srv needs an account"));
    QVERIFY(net.metaCancelled.empty());

    // a runner that never reports is not waited for for ever
    const uint32 stuck = queue.enqueue(query(QStringLiteral("c three"), SearchType::MetaUsenet)).status.searchID;
    net.now += SearchQueue::kMetaTimeoutMs;
    queue.tick();
    QCOMPARE(stateOf(queue, stuck), SearchRunState::Finished);
    QCOMPARE(net.metaCancelled, std::vector<uint32>{stuck});
    queue.onMetaSearchFinished(stuck, QStringLiteral("late"));   // ignored
    QCOMPARE(stateOf(queue, stuck), SearchRunState::Finished);
}

void tst_SearchList::queue_metaSearchWaitsForServerInfoAndIsCancelled()
{
    FakeNet net;
    net.metaServerKnown = false;   // logging in; the ident is not here yet
    SearchQueue queue(net.backend());

    const uint32 waiting = queue.enqueue(query(QStringLiteral("a one"), SearchType::MetaUsenet)).status.searchID;
    QCOMPARE(stateOf(queue, waiting), SearchRunState::Queued);
    QCOMPARE(reasonOf(queue, waiting), QString::fromLatin1(SearchWait::ServerInfo));
    // it does not hold up a server search behind it
    net.server = true;
    const uint32 server = queue.enqueue(query(QStringLiteral("b two"))).status.searchID;
    QCOMPARE(stateOf(queue, server), SearchRunState::Running);

    net.metaServerKnown = true;
    queue.tick();
    QCOMPARE(stateOf(queue, waiting), SearchRunState::Running);

    // stopping or closing a running one tells the runner, once
    queue.stop(waiting);
    QCOMPARE(stateOf(queue, waiting), SearchRunState::Finished);
    QCOMPARE(net.metaCancelled, std::vector<uint32>{waiting});
    queue.remove(waiting);
    QCOMPARE(net.metaCancelled, std::vector<uint32>{waiting});

    const uint32 closed = queue.enqueue(query(QStringLiteral("c three"), SearchType::MetaTorrent)).status.searchID;
    queue.remove(closed);
    QCOMPARE(net.metaCancelled, (std::vector<uint32>{waiting, closed}));

    // no server offers it: refused on the spot, nothing left behind
    net.outcome = SearchDispatch::Outcome::Refused;
    const SearchQueue::Result refused = queue.enqueue(query(QStringLiteral("d four"), SearchType::MetaUsenet));
    QVERIFY(!refused.ok);
    QCOMPARE(refused.error, QStringLiteral("no"));
}

// The real backend, with nothing registered to run the search and no server list:
// an answer the user can read, never an eD2K search sent in its place.
// One page a request: the search finishes with the next page on offer, and only
// more() fetches it.
void tst_SearchList::queue_metaSearchFetchesTheNextPageOnlyWhenAsked()
{
    FakeNet net;
    SearchQueue queue(net.backend());

    const uint32 id = queue.enqueue(query(QStringLiteral("a one"), SearchType::MetaUsenet)).status.searchID;
    QVERIFY(!queue.more(id));   // running: nothing to fetch yet
    queue.onMetaSearchFinished(id, {}, true);
    QCOMPARE(queue.status(id)->state, SearchRunState::Finished);
    QVERIFY(queue.status(id)->hasMore);
    QVERIFY(net.metaContinued.empty());

    QVERIFY(queue.more(id));
    QCOMPARE(queue.status(id)->state, SearchRunState::Running);
    QVERIFY(!queue.status(id)->hasMore);
    QCOMPARE(net.metaContinued, std::vector<uint32>{id});
    QVERIFY(!queue.more(id));   // one page at a time

    // the last page: nothing more to ask for
    queue.onMetaSearchFinished(id);
    QCOMPARE(queue.status(id)->state, SearchRunState::Finished);
    QVERIFY(!queue.status(id)->hasMore);
    QVERIFY(!queue.more(id));
    queue.remove(id);
    QVERIFY(net.metaCancelled.empty());

    // a page that fails leaves no further one
    const uint32 failing = queue.enqueue(query(QStringLiteral("b two"), SearchType::MetaTorrent)).status.searchID;
    queue.onMetaSearchFinished(failing, QStringLiteral("gone"), true);
    QVERIFY(!queue.status(failing)->hasMore);

    // stopping keeps the page on offer; closing the tab drops it at the runner
    const uint32 parked = queue.enqueue(query(QStringLiteral("c three"), SearchType::MetaUsenet)).status.searchID;
    queue.onMetaSearchFinished(parked, {}, true);
    queue.stop(parked);
    QVERIFY(queue.status(parked)->hasMore);
    QVERIFY(net.metaCancelled.empty());
    queue.remove(parked);
    QCOMPARE(net.metaCancelled, std::vector<uint32>{parked});

    // an eD2K search has one only when its server says so
    net.server = true;
    const uint32 ed2k = queue.enqueue(query(QStringLiteral("d four"))).status.searchID;
    queue.onServerAnswer();
    QVERIFY(!queue.more(ed2k));
}

// MFC's More button: OP_QUERY_MORE_RESULT, at most MAX_MORE_SEARCH_REQ times, for
// the last server search of the session only (srchybrid/SearchResultsWnd.cpp:470,
// :1240-1245, :1273-1289).
void tst_SearchList::queue_serverSearchOffersMoreUntilTheNextSearch()
{
    FakeNet net;
    net.server = true;
    SearchQueue queue(net.backend());

    const uint32 id = queue.enqueue(query(QStringLiteral("a one"))).status.searchID;
    QVERIFY(!queue.more(id));   // running
    queue.onServerAnswer(true);
    QCOMPARE(stateOf(queue, id), SearchRunState::Finished);
    QVERIFY(queue.status(id)->hasMore);
    QVERIFY(net.serverContinued.empty());

    // every page holds the lane like the search did; the cap is MFC's
    for (int i = 1; i <= MAX_MORE_SEARCH_REQ; ++i) {
        QVERIFY(queue.more(id));
        QCOMPARE(stateOf(queue, id), SearchRunState::Running);
        QCOMPARE(queue.serverSearchInFlight(), id);
        QVERIFY(!queue.status(id)->hasMore);
        QVERIFY(!queue.more(id));
        queue.onServerAnswer(true);
        QCOMPARE(stateOf(queue, id), SearchRunState::Finished);
        QCOMPARE(queue.status(id)->hasMore, i < MAX_MORE_SEARCH_REQ);
    }
    QCOMPARE(static_cast<int>(net.serverContinued.size()), MAX_MORE_SEARCH_REQ);
    QVERIFY(!queue.more(id));
    queue.remove(id);
    QVERIFY(net.metaCancelled.empty());   // not the Meta runner's page

    // a page that never comes ends the search without a further one
    const uint32 silent = queue.enqueue(query(QStringLiteral("b two"))).status.searchID;
    queue.onServerAnswer(true);
    QVERIFY(queue.more(silent));
    net.now += SearchQueue::kAnswerTimeoutMs + 1;
    queue.tick();
    QCOMPARE(stateOf(queue, silent), SearchRunState::Finished);
    QVERIFY(!queue.status(silent)->hasMore);

    // the server keeps the rest of its last answer only
    const uint32 first = queue.enqueue(query(QStringLiteral("c three"))).status.searchID;
    queue.onServerAnswer(true);
    QVERIFY(queue.status(first)->hasMore);
    const uint32 second = queue.enqueue(query(QStringLiteral("d four"))).status.searchID;
    QVERIFY(!queue.status(first)->hasMore);
    QVERIFY(!queue.more(first));
    queue.onServerAnswer(true);
    QVERIFY(queue.status(second)->hasMore);

    // a Kad search asks no server: the page stays on offer
    net.kad = true;
    (void)queue.enqueue(query(QStringLiteral("e five"), SearchType::Kademlia));
    QVERIFY(queue.status(second)->hasMore);

    // ... and a lost session takes it along
    queue.onServerDisconnected();
    QVERIFY(!queue.status(second)->hasMore);
    QVERIFY(!queue.more(second));

    // a global search offers it once its sweep is over, also when stopped
    net.sweep = true;
    const uint32 global = queue.enqueue(query(QStringLiteral("f six"), SearchType::Ed2kGlobal)).status.searchID;
    queue.onServerAnswer(true);
    QCOMPARE(stateOf(queue, global), SearchRunState::Running);
    QVERIFY(!queue.status(global)->hasMore);
    queue.stop(global);
    QCOMPARE(stateOf(queue, global), SearchRunState::Finished);
    QVERIFY(queue.status(global)->hasMore);
    QVERIFY(queue.more(global));
    queue.onServerAnswer(false);   // the page ends with the TCP answer, no sweep
    QCOMPARE(stateOf(queue, global), SearchRunState::Finished);
    QVERIFY(!queue.status(global)->hasMore);
}

// Port change (#92): a server that stops at its cap without the flag gets one page,
// then further ones only while a page brings a full cap of new files.
void tst_SearchList::queue_serverCapWithoutFlagTriesMore()
{
    FakeNet net;
    net.server = true;
    SearchQueue queue(net.backend());
    constexpr uint32 cap = SearchQueue::kServerResultCap;

    // below the cap: nothing held back
    const uint32 small = queue.enqueue(query(QStringLiteral("a one"))).status.searchID;
    queue.onServerAnswer(false, cap - 1, cap - 1);
    QVERIFY(!queue.status(small)->hasMore);

    // exactly the cap: one page is tried
    const uint32 id = queue.enqueue(query(QStringLiteral("b two"))).status.searchID;
    queue.onServerAnswer(false, cap, cap);
    QVERIFY(queue.status(id)->hasMore);

    // a page of all new files: another one
    QVERIFY(queue.more(id));
    queue.onServerAnswer(false, cap, cap);
    QVERIFY(queue.status(id)->hasMore);

    // the same files again (or some): over
    QVERIFY(queue.more(id));
    queue.onServerAnswer(false, cap, cap - 1);
    QVERIFY(!queue.status(id)->hasMore);

    // a short page after the first try: over
    const uint32 shortPage = queue.enqueue(query(QStringLiteral("c three"))).status.searchID;
    queue.onServerAnswer(false, cap, cap);
    QVERIFY(queue.more(shortPage));
    queue.onServerAnswer(false, 12, 12);
    QVERIFY(!queue.status(shortPage)->hasMore);

    // the server's own flag still wins
    const uint32 flagged = queue.enqueue(query(QStringLiteral("d four"))).status.searchID;
    queue.onServerAnswer(true, cap, cap);
    QVERIFY(queue.more(flagged));
    queue.onServerAnswer(true, cap, 0);
    QVERIFY(queue.status(flagged)->hasMore);
}

void tst_SearchList::startSearch_metaWithoutAServerIsRefused()
{
    SearchList list;
    SearchParams params;
    params.expression = QStringLiteral("holiday");
    for (const SearchType type : {SearchType::MetaUsenet, SearchType::MetaTorrent}) {
        params.type = type;
        const SearchStartResult result = startSearch(list, params);
        QVERIFY(!result.ok);
        QVERIFY(!result.error.isEmpty());
    }
    params.expression = QStringLiteral("a OR b");
    const SearchStartResult result = startSearch(list, params);
    QVERIFY(!result.ok);
    QVERIFY(result.error.contains(QStringLiteral("OR")));
    QCOMPARE(list.queue().queuedCount(), 0);
}

void tst_SearchList::addMetaSearchResult_skipsTheTypeFilterAndAClosedTab()
{
    SearchList list;
    const uint32 metaSearch = list.reserveSearch();
    // a later eD2K search set the list's type filter; it is not this search's
    const uint32 audioSearch = list.reserveSearch();
    list.beginSearch(audioSearch, QStringLiteral("Audio"), true);

    auto row = [](uint8 n) {
        auto* file = new SearchFile;
        uint8 hash[16]{};
        hash[0] = n;
        file->setFileHash(hash);
        file->setFileName(QStringLiteral("release %1").arg(n), true);
        file->setFileType(QStringLiteral("Video"));
        file->setFileSize(1000);
        return file;
    };
    list.addMetaSearchResult(metaSearch, row(1));
    list.addMetaSearchResult(metaSearch, row(2));
    QCOMPARE(list.resultCount(metaSearch), uint32{2});
    QCOMPARE(list.resultCount(audioSearch), uint32{0});

    // the tab was closed while the page was on its way: dropped, not resurrected
    list.removeResults(metaSearch);
    list.addMetaSearchResult(metaSearch, row(3));
    QVERIFY(!list.hasSearch(metaSearch));
}

void tst_SearchList::ed3kRow_takesTheEd2kHashOfALaterRecord()
{
    SearchList list;
    const uint32 id = list.reserveSearch();
    const QByteArray root(32, char(0x5a));
    const QByteArray md4(16, char(0x0f));
    auto record = [&](const QByteArray& ed2k) {
        auto* file = new SearchFile;
        file->setFileHash(reinterpret_cast<const uint8*>(root.constData()));
        file->setFileName(QStringLiteral("eMuleQt-v0.8.5-win64-setup.exe"), true);
        file->setFileSize(66064394);
        file->setEd3k(root, ed2k);
        return file;
    };
    // the first node's record has no eD2K hash, the second's has
    list.addMetaSearchResult(id, record({}));
    QVERIFY(list.ed3kEd2kOf(reinterpret_cast<const uint8*>(root.constData())).isEmpty());
    list.addMetaSearchResult(id, record(md4));
    QCOMPARE(list.resultCount(id), uint32{1});
    QCOMPARE(list.ed3kEd2kOf(reinterpret_cast<const uint8*>(root.constData())), md4);
    const SearchFile* row = list.searchFileByHash(reinterpret_cast<const uint8*>(root.constData()), id);
    QVERIFY(row);
    QCOMPARE(row->ed3kEd2k(), md4);
    // one without it after: kept
    list.addMetaSearchResult(id, record({}));
    QCOMPARE(row->ed3kEd2k(), md4);
}

namespace {

std::array<uint8, 16> seenHash(uint8 n)
{
    std::array<uint8, 16> hash{};
    hash[0] = n;
    hash[15] = static_cast<uint8>(n ^ 0x5A);
    return hash;
}

} // namespace

void tst_SearchList::seenIndex_remembersAcrossAReopen()
{
    eMule::testing::TempDir tmp;
    const QString path = tmp.filePath(QStringLiteral("seenfiles.db"));
    const auto film = seenHash(1);
    const auto other = seenHash(2);
    // Recent: opening the store drops what has not been seen for half a year.
    const qint64 t0 = QDateTime::currentSecsSinceEpoch() - 5000;

    {
        SeenFileIndex index;
        QVERIFY(index.open(path));
        QVERIFY(!index.lookup(film.data()).known);

        // Known at once, from memory, before anything is written.
        index.note(film.data(), QStringLiteral("Film.2020.mkv"), 700, t0);
        SeenFileIndex::Info info = index.lookup(film.data());
        QVERIFY(info.known);
        QCOMPARE(info.firstSeen, t0);
        QCOMPARE(info.names, 1);
        QVERIFY(!info.seenBefore(t0));         // this very sighting does not count
        QVERIFY(info.seenBefore(t0 + 1));

        index.flush();
        QCOMPARE(index.pendingCount(), 0);
        info = index.lookup(film.data());
        QVERIFY(info.known);
        QCOMPARE(info.firstSeen, t0);

        // Again under another name, and once more under the first: written and
        // waiting sightings add up.
        index.note(film.data(), QStringLiteral("film (2020) HD.mkv"), 700, t0 + 50);
        index.note(film.data(), QStringLiteral("Film.2020.mkv"), 700, t0 + 60);
        info = index.lookup(film.data());
        QCOMPARE(info.firstSeen, t0);
        QCOMPARE(info.lastSeen, t0 + 60);
        QCOMPARE(info.names, 2);
        QCOMPARE(info.seenCount, uint32{3});
        QVERIFY(!index.lookup(other.data()).known);
    }   // written on the way out

    SeenFileIndex index;
    QVERIFY(index.open(path));
    const SeenFileIndex::Info info = index.lookup(film.data());
    QVERIFY(info.known);
    QCOMPARE(info.firstSeen, t0);
    QCOMPARE(info.lastSeen, t0 + 60);
    QCOMPARE(info.names, 2);
    QCOMPARE(info.seenCount, uint32{3});
    QVERIFY(!index.lookup(other.data()).known);
}

// flush() hands the batch over without waiting (a start joining thousands of shared
// files waited on SQLite): counted once while on its way, and once when written.
void tst_SearchList::seenIndex_countsAHandedOverBatchOnce()
{
    eMule::testing::TempDir tmp;
    SeenFileIndex index;
    QVERIFY(index.open(tmp.filePath(QStringLiteral("seenfiles.db"))));
    const qint64 t0 = QDateTime::currentSecsSinceEpoch() - 5000;
    for (int n = 0; n < 200; ++n)
        index.note(seenHash(n).data(), QStringLiteral("file%1").arg(n), 10, t0 + n);
    index.flush();
    QCOMPARE(index.pendingCount(), 0);
    // asked while the writer may be busy with it
    for (int n = 0; n < 200; ++n) {
        const SeenFileIndex::Info info = index.lookup(seenHash(n).data());
        QVERIFY(info.known);
        QCOMPARE(info.seenCount, uint32{1});
        QCOMPARE(info.names, 1);
    }
    index.prune(t0 + 10);
    index.waitForWrites();   // prune() does not wait
    const SeenFileIndex::Info info = index.lookup(seenHash(7).data());
    QVERIFY(info.known);
    QCOMPARE(info.seenCount, uint32{1});
    QCOMPARE(info.firstSeen, t0 + 7);
}

void tst_SearchList::seenIndex_keepsTheMostSeenNames()
{
    eMule::testing::TempDir tmp;
    SeenFileIndex index;
    SeenFileIndex::Limits limits;
    limits.maxNamesPerFile = 3;
    index.setLimits(limits);
    QVERIFY(index.open(tmp.filePath(QStringLiteral("seenfiles.db"))));

    // Six names; "name4" and "name5" are seen most, then "name3".
    const auto file = seenHash(7);
    for (int n = 0; n < 6; ++n)
        for (int times = 0; times <= n; ++times)
            index.note(file.data(), QStringLiteral("name%1").arg(n), 10, 1000 + n);
    index.flush();
    QCOMPARE(index.lookup(file.data()).names, 3);

    // A seventh, seen once, does not push a well-known name out.
    index.note(file.data(), QStringLiteral("newcomer"), 10, 2000);
    index.flush();
    QCOMPARE(index.lookup(file.data()).names, 3);
    index.waitForWrites();   // flush() does not wait; the file is read below

    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("check"));
    db.setDatabaseName(tmp.filePath(QStringLiteral("seenfiles.db")));
    QVERIFY(db.open());
    QStringList kept;
    {
        QSqlQuery query(db);
        QVERIFY(query.exec(QStringLiteral("SELECT name FROM names ORDER BY name")));
        while (query.next())
            kept << query.value(0).toString();
    }
    db.close();
    db = QSqlDatabase();
    QSqlDatabase::removeDatabase(QStringLiteral("check"));
    QCOMPARE(kept, (QStringList{QStringLiteral("name3"), QStringLiteral("name4"),
                                QStringLiteral("name5")}));
}

void tst_SearchList::seenIndex_dropsWhatIsOldAndWhatIsOverTheCap()
{
    eMule::testing::TempDir tmp;
    SeenFileIndex index;
    SeenFileIndex::Limits limits;
    limits.maxFiles = 5;
    limits.maxAgeSecs = 1000;
    index.setLimits(limits);
    QVERIFY(index.open(tmp.filePath(QStringLiteral("seenfiles.db"))));

    // Recent: opening the store drops what has not been seen for half a year.
    const qint64 t0 = QDateTime::currentSecsSinceEpoch() - 5000;
    for (uint8 n = 0; n < 8; ++n)
        index.note(seenHash(n).data(), QStringLiteral("file%1").arg(n), 10, t0 + n);
    index.flush();

    // Over the cap: the three not seen for longest go.
    index.prune(t0 + 10);
    index.waitForWrites();   // prune() does not wait
    for (uint8 n = 0; n < 8; ++n)
        QCOMPARE(index.lookup(seenHash(n).data()).known, n >= 3);

    // Seen again: young once more.
    index.note(seenHash(3).data(), QStringLiteral("file3"), 10, t0 + 900);
    index.flush();
    index.prune(t0 + 1005);          // 4 (t0+4) is now older than the limit, 5 is not
    index.waitForWrites();   // prune() does not wait
    QVERIFY(index.lookup(seenHash(3).data()).known);
    QVERIFY(!index.lookup(seenHash(4).data()).known);
    QVERIFY(index.lookup(seenHash(5).data()).known);
    QCOMPARE(index.lookup(seenHash(4).data()).names, 0);   // its names went with it
}

void tst_SearchList::seenIndex_switchedOffRecordsNothing()
{
    eMule::testing::TempDir tmp;
    SeenFileIndex index;
    QVERIFY(index.open(tmp.filePath(QStringLiteral("seenfiles.db"))));
    const auto file = seenHash(9);
    index.note(file.data(), QStringLiteral("kept.bin"), 10, 1000);
    index.flush();

    index.setEnabled(false);
    QVERIFY(!index.isActive());
    index.note(seenHash(10).data(), QStringLiteral("ignored.bin"), 10, 2000);
    QCOMPARE(index.pendingCount(), 0);
    QVERIFY(!index.lookup(file.data()).known);          // not looked up either

    // What was there stays, for when it is switched on again.
    index.setEnabled(true);
    QVERIFY(index.lookup(file.data()).known);
    QVERIFY(!index.lookup(seenHash(10).data()).known);

    // Never opened: inert, whatever is asked of it.
    SeenFileIndex closed;
    closed.note(file.data(), QStringLiteral("x"), 1, 1);
    QVERIFY(!closed.lookup(file.data()).known);
    closed.flush();
}

void tst_SearchList::seenIndex_leavesANewerFileAlone()
{
    eMule::testing::TempDir tmp;
    const QString path = tmp.filePath(QStringLiteral("seenfiles.db"));
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("future"));
        db.setDatabaseName(path);
        QVERIFY(db.open());
        QSqlQuery query(db);
        QVERIFY(query.exec(QStringLiteral("CREATE TABLE tomorrow (x INTEGER)")));
        QVERIFY(query.exec(QStringLiteral("PRAGMA user_version=99")));
        query.finish();
        db.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("future"));

    SeenFileIndex index;
    QVERIFY(!index.open(path));
    QVERIFY(!index.isActive());
    index.note(seenHash(1).data(), QStringLiteral("x"), 1, 1);
    QVERIFY(!index.lookup(seenHash(1).data()).known);

    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("future"));
    db.setDatabaseName(path);
    QVERIFY(db.open());
    {
        QSqlQuery query(db);
        QVERIFY(query.exec(QStringLiteral("SELECT count(*) FROM sqlite_master WHERE name = 'files'")));
        QVERIFY(query.next());
        QCOMPARE(query.value(0).toInt(), 0);
    }
    db.close();
    db = QSqlDatabase();
    QSqlDatabase::removeDatabase(QStringLiteral("future"));
}

void tst_SearchList::seenIndex_repairsMojibakeNamesFromDisk()
{
    eMule::testing::TempDir tmp;
    const QString path = tmp.filePath(QStringLiteral("seenfiles.db"));
    const auto fileHash = seenHash(9);
    const qint64 now = QDateTime::currentSecsSinceEpoch() - 100;
    const QString cleanJp = QStringLiteral("sample_\u30C6\u30B9\u30C8\u7D20\u6750 (\u65E5\u672C\u8A9E3).zip");
    const QString mojibakeJp = QString::fromLatin1(cleanJp.toUtf8());

    {
        SeenFileIndex index;
        QVERIFY(index.open(path));
        index.note(fileHash.data(), cleanJp, 1000, now);
        index.flush();
        index.waitForWrites();
    }

    // Simulate an older version's raw mojibake row in seenfiles.db
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("mojibake-seed"));
        db.setDatabaseName(path);
        QVERIFY(db.open());
        QSqlQuery q(db);
        q.prepare(QStringLiteral("INSERT INTO names (hash, name, last_seen, count) VALUES (?, ?, ?, ?)"));
        q.addBindValue(QByteArray(reinterpret_cast<const char*>(fileHash.data()), 16));
        q.addBindValue(mojibakeJp);
        q.addBindValue(now);
        q.addBindValue(1);
        QVERIFY(q.exec());
        q.finish();
        db.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("mojibake-seed"));

    SeenFileIndex reopened;
    QVERIFY(reopened.open(path));
    const SeenFileIndex::Info info = reopened.lookup(fileHash.data());
    QVERIFY(info.known);
    QCOMPARE(info.names, 1);
    QCOMPARE(info.nameList, QStringList{cleanJp});
}

void tst_SearchList::seenMarker_isSetForAFileMetBeforeThisSearch()
{
    eMule::testing::TempDir tmp;
    SeenFileIndex index;
    QVERIFY(index.open(tmp.filePath(QStringLiteral("seenfiles.db"))));
    theApp.seenFileIndex = &index;
    const auto restore = qScopeGuard([] { theApp.seenFileIndex = nullptr; });

    uint8 base[16];
    std::memset(base, 0x40, 16);
    const QByteArray packet = buildTCPSearchPacket(2, base);
    const Endpoint server(Address::fromString(QStringLiteral("192.168.0.1")), 4661);
    const auto answer = [&](SearchList& list) {
        list.processSearchAnswer(reinterpret_cast<const uint8*>(packet.constData()),
                                 static_cast<uint32>(packet.size()), true, server);
    };
    const auto rows = [](SearchList& list, uint32 id) {
        std::vector<const SearchFile*> out;
        list.forEachResult(id, [&](const SearchFile* f) { out.push_back(f); });
        return out;
    };

    // First time these two files turn up: nothing to say about them, and getting
    // the same answer twice within one search does not change that.
    SearchList first;
    const uint32 one = first.reserveSearch();
    first.beginSearch(one, {}, true);
    answer(first);
    answer(first);
    const auto fresh = rows(first, one);
    QVERIFY(fresh.size() >= 2);
    QByteArray knownHash;
    for (const SearchFile* f : fresh) {
        QVERIFY(!f->seenBefore());
        if (f->listParent() == nullptr && knownHash.isEmpty())
            knownHash = QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16);
    }
    QCOMPARE(index.pendingCount(), 2);

    // As if that had been a while ago, and under another name as well.
    index.flush();
    index.waitForWrites();   // the file is changed below
    const auto* hash = reinterpret_cast<const uint8*>(knownHash.constData());
    const qint64 then = QDateTime::currentSecsSinceEpoch() - 3600;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("age"));
        db.setDatabaseName(tmp.filePath(QStringLiteral("seenfiles.db")));
        QVERIFY(db.open());
        QSqlQuery query(db);
        query.prepare(QStringLiteral("UPDATE files SET first_seen = ?"));
        query.addBindValue(then);
        QVERIFY(query.exec());
        query.finish();
        db.close();
    }
    QSqlDatabase::removeDatabase(QStringLiteral("age"));
    index.note(hash, QStringLiteral("the same thing renamed.avi"), 1, then + 10);

    SearchList second;
    const uint32 two = second.reserveSearch();
    second.beginSearch(two, {}, true);
    answer(second);
    int marked = 0;
    for (const SearchFile* f : rows(second, two)) {
        QVERIFY(f->seenBefore());
        QCOMPARE(f->firstSeen(), then);
        if (QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16) == knownHash)
            QCOMPARE(f->seenNames(), 2);
        else
            QCOMPARE(f->seenNames(), 1);
        ++marked;
    }
    QCOMPARE(marked, 2);

    // Switched off: no marker, and nothing more recorded.
    index.flush();
    index.setEnabled(false);
    SearchList third;
    const uint32 three = third.reserveSearch();
    third.beginSearch(three, {}, true);
    answer(third);
    for (const SearchFile* f : rows(third, three))
        QVERIFY(!f->seenBefore());
    QCOMPARE(index.pendingCount(), 0);
}

void tst_SearchList::spamRating_hashHit()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xEE, 16);

    // Pre-mark hash as spam
    list.markFileAsSpam(nullptr, false); // no-op for null

    // Create and add a file
    QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("spam.exe"), 500000);
    SafeMemFile data(packet);
    auto* file = new SearchFile(data, true);
    file->setSearchID(id);
    list.addToList(file);

    // Now mark it as spam
    SearchFile* found = list.searchFileByHash(hash, id);
    QVERIFY(found != nullptr);
    list.markFileAsSpam(found);

    // Create a new file with same hash — it should get a high spam rating
    QByteArray packet2 = buildSingleResultPacket(hash, QStringLiteral("spam2.exe"), 500001);
    SafeMemFile data2(packet2);
    auto* file2 = new SearchFile(data2, true);
    file2->setSearchID(id);

    list.doSpamRating(file2, false);
    QVERIFY(file2->spamRating() >= 100); // hash hit = 100 pts

    delete file2; // not added to list, we own it
}

void tst_SearchList::spamRating_nameHit()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash1[16], hash2[16];
    std::memset(hash1, 0x11, 16);
    std::memset(hash2, 0x22, 16);

    // Create and mark a file as spam
    QByteArray packet1 = buildSingleResultPacket(hash1, QStringLiteral("badfile.exe"), 1000);
    SafeMemFile data1(packet1);
    auto* file1 = new SearchFile(data1, true);
    file1->setSearchID(id);
    list.addToList(file1);
    SearchFile* found1 = list.searchFileByHash(hash1, id);
    list.markFileAsSpam(found1);

    // Create a new file with exact same name but different hash
    QByteArray packet2 = buildSingleResultPacket(hash2, QStringLiteral("badfile.exe"), 1001);
    SafeMemFile data2(packet2);
    auto* file2 = new SearchFile(data2, true);
    file2->setSearchID(id);

    list.doSpamRating(file2, false);
    QVERIFY(file2->spamRating() >= 80); // exact name hit = 80 pts

    delete file2;
}

void tst_SearchList::spamRating_belowThreshold()
{
    SearchList list;
    SearchParams params;
    list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0x33, 16);

    QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("clean_file.mp3"), 5000);
    SafeMemFile data(packet);
    auto* file = new SearchFile(data, true);

    list.doSpamRating(file, false);
    QVERIFY(file->spamRating() < SEARCH_SPAM_THRESHOLD);
    QVERIFY(!file->isConsideredSpam());

    delete file;
}

void tst_SearchList::markFileAsSpam_addsToFilter()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0x44, 16);

    QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("spam.zip"), 50000);
    SafeMemFile data(packet);
    auto* file = new SearchFile(data, true);
    file->setSearchID(id);
    list.addToList(file);

    SearchFile* found = list.searchFileByHash(hash, id);
    QVERIFY(found != nullptr);

    QSignalSpy spamSpy(&list, &SearchList::spamStatusChanged);
    list.markFileAsSpam(found);

    QVERIFY(found->isConsideredSpam());
    QCOMPARE(spamSpy.count(), 1);
}

void tst_SearchList::markFileAsNotSpam_removesFromFilter()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0x55, 16);

    QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("notspam.doc"), 30000);
    SafeMemFile data(packet);
    auto* file = new SearchFile(data, true);
    file->setSearchID(id);
    list.addToList(file);

    SearchFile* found = list.searchFileByHash(hash, id);
    list.markFileAsSpam(found);
    QVERIFY(found->isConsideredSpam());

    list.markFileAsNotSpam(found);
    QVERIFY(!found->isConsideredSpam());
    QCOMPARE(found->spamRating(), uint32{0});
}

void tst_SearchList::saveAndLoadSpamFilter_roundTrip()
{
    eMule::testing::TempDir tempDir;

    // Create list and add some spam entries
    SearchList original;
    original.loadSpamFilter(tempDir.path());   // nothing there yet; arms the save
    SearchParams params;
    uint32 id = original.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0x66, 16);

    const QString spamName = QString::fromUtf8("sp\xc3\xa4mmy file.exe");
    QByteArray packet = buildSingleResultPacket(hash, spamName, 100000);
    SafeMemFile data(packet);
    auto* file = new SearchFile(data, true);
    file->setSearchID(id);
    file->addClient({0x0A0B0C0D, 4662, 0, 0});
    file->addServer({0x01020304, 4665, 1, true});
    original.addToList(file);

    SearchFile* found = original.searchFileByHash(hash, id);
    original.markFileAsSpam(found);
    original.m_udpServerRecords[0x01020304] = {7, 3};

    // Save
    original.saveSpamFilter(tempDir.path());

    // The layout is MFC's: header byte, record count, tags — no version byte.
    QFile raw(tempDir.filePath(QStringLiteral("SearchSpam.met")));
    QVERIFY(raw.open(QIODevice::ReadOnly));
    const QByteArray head = raw.read(5);
    raw.close();
    QCOMPARE(static_cast<uint8>(head[0]), static_cast<uint8>(MET_HEADER_I64TAGS));
    const uint32 records = static_cast<uint32>(original.m_knownSpamNames.size()
        + original.m_knownSimilarSpamNames.size() + 1 /*size*/ + 1 /*hash*/
        + 1 /*server*/ + static_cast<qsizetype>(original.m_knownSpamSourcesIPs.size()) + 1 /*ratio*/);
    QCOMPARE(peekUInt32(reinterpret_cast<const uint8*>(head.constData()) + 1), records);

    // Load into new list — twice: a reload replaces, it does not append.
    SearchList loaded;
    loaded.loadSpamFilter(tempDir.path());
    loaded.loadSpamFilter(tempDir.path());

    QCOMPARE(loaded.m_knownSpamNames, original.m_knownSpamNames);
    QVERIFY(loaded.m_knownSpamNames.contains(spamName));
    QCOMPARE(loaded.m_knownSimilarSpamNames, original.m_knownSimilarSpamNames);
    QCOMPARE(loaded.m_knownSpamSizes, std::vector<uint64>{100000});
    QVERIFY(loaded.m_knownSpamSourcesIPs.contains(0x0A0B0C0D));
    QVERIFY(loaded.m_knownSpamServerIPs.contains(0x01020304));
    QCOMPARE(loaded.m_udpServerRecords.at(0x01020304).totalResults, 7u);
    QCOMPARE(loaded.m_udpServerRecords.at(0x01020304).spamResults, 3u);

    // Verify the loaded list recognizes the spam hash
    QByteArray packet2 = buildSingleResultPacket(hash, QStringLiteral("test.exe"), 100001);
    SafeMemFile data2(packet2);
    auto* file2 = new SearchFile(data2, true);

    loaded.doSpamRating(file2, false);
    QVERIFY(file2->spamRating() >= 100); // hash hit

    delete file2;

    // A list that never read the file must not replace it with an empty one.
    SearchList untouched;
    untouched.saveSpamFilter(tempDir.path());
    SearchList again;
    again.loadSpamFilter(tempDir.path());
    QVERIFY(again.m_knownSpamServerIPs.contains(0x01020304));
}

void tst_SearchList::signal_resultAdded()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    QSignalSpy spy(&list, &SearchList::resultAdded);

    uint8 hash[16];
    std::memset(hash, 0x88, 16);

    QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("signal_test.txt"), 500);
    SafeMemFile data(packet);
    auto* file = new SearchFile(data, true);
    file->setSearchID(id);
    list.addToList(file);

    QCOMPARE(spy.count(), 1);
    auto* emitted = spy.at(0).at(0).value<SearchFile*>();
    QVERIFY(emitted != nullptr);
    QCOMPARE(emitted->fileName(), QStringLiteral("signal_test.txt"));
}

void tst_SearchList::signal_resultUpdated()
{
    SearchList list;
    SearchParams params;
    uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0x99, 16);

    // Add first file
    {
        QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("dup.avi"), 10000, 5);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
        file->setSearchID(id);
        list.addToList(file);
    }

    QSignalSpy spy(&list, &SearchList::resultUpdated);

    // Add duplicate — should emit resultUpdated
    {
        QByteArray packet = buildSingleResultPacket(hash, QStringLiteral("dup_renamed.avi"), 10000, 3);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80002, 4662);
        file->setSearchID(id);
        list.addToList(file);
    }

    QCOMPARE(spy.count(), 1);
}

void tst_SearchList::clientSharedFiles_opensOwnTab()
{
    // A peer's list used to land in whatever ED2K search was current (and was
    // filtered by its file type). MFC gives it its own tab: SearchList.cpp:182-220.
    SearchList list;
    SearchParams params;
    params.type = SearchType::Ed2kGlobal;
    const uint32 ed2kID = list.newSearch(QStringLiteral("Video"), params);

    UpDownClient alice;
    alice.setUserName(QStringLiteral("Alice"));
    QSignalSpy headerSpy(&list, &SearchList::tabHeaderUpdated);

    const QByteArray packet = buildTCPSearchPacket(2);
    const uint32 id = list.processClientSharedFiles(
        alice, reinterpret_cast<const uint8*>(packet.constData()),
        static_cast<uint32>(packet.size()), QStringLiteral("Music"));

    QVERIFY(id != 0);
    QVERIFY(id != ed2kID);
    QCOMPARE(alice.searchID(), id);
    QCOMPARE(list.currentSearchID(), ed2kID);   // the running search keeps its routing
    QCOMPARE(list.resultCount(ed2kID), uint32{0});
    QCOMPARE(list.resultCount(id), uint32{2});  // .mp3 despite the "Video" filter

    const auto* entry = list.searchEntry(id);
    QVERIFY(entry != nullptr);
    QVERIFY(entry->clientSharedFiles);
    QCOMPARE(entry->title, QStringLiteral("Alice"));

    list.forEachResult(id, [](const SearchFile* f) {
        QCOMPARE(f->directory(), QStringLiteral("Music"));
    });
    QCOMPARE(headerSpy.count(), 1);
    QCOMPARE(headerSpy.at(0).at(0).toUInt(), id);
}

// MFC SearchList.cpp:457 — a peer's own list entry is available at least once.
void tst_SearchList::clientSharedFiles_countAtLeastOneSource()
{
    SearchList list;
    UpDownClient alice;
    alice.setUserName(QStringLiteral("Alice"));

    const QByteArray packet = buildTCPSearchPacket(2, nullptr, QStringLiteral("file"), 1000, 0);
    const uint32 id = list.processClientSharedFiles(
        alice, reinterpret_cast<const uint8*>(packet.constData()),
        static_cast<uint32>(packet.size()), QStringLiteral("Music"));
    QVERIFY(id != 0);

    int rows = 0;
    list.forEachResult(id, [&rows](const SearchFile* f) {
        ++rows;
        QCOMPARE(f->sourceCount(), uint32{1});
    });
    QCOMPARE(rows, 2);
    QCOMPARE(list.foundSources(id), uint32{2});
}

// MFC SearchList.cpp:869, :702 — with the filter off nothing is rated or capped.
void tst_SearchList::spamRating_offWhenTheFilterIsDisabled()
{
    const bool saved = thePrefs.enableSearchResultFilter();
    const auto restore = qScopeGuard([saved] { thePrefs.setEnableSearchResultFilter(saved); });
    thePrefs.setEnableSearchResultFilter(true);

    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0xE7, 16);
    const auto add = [&](const QString& name, uint32 sources) {
        const QByteArray packet = buildSingleResultPacket(hash, name, 500000, sources);
        SafeMemFile data(packet);
        auto* file = new SearchFile(data, true, 0xC0A80001, 4661);
        file->setSearchID(id);
        list.addToList(file);
    };
    add(QStringLiteral("spam.exe"), 3);
    SearchFile* found = list.searchFileByHash(hash, id);
    QVERIFY(found != nullptr);
    list.markFileAsSpam(found);
    QVERIFY(found->isConsideredSpam());

    thePrefs.setEnableSearchResultFilter(false);
    list.recalculateSpamRatings(id);
    QVERIFY(!found->isConsideredSpam());
    QCOMPARE(found->spamRating(), uint32{0});

    // a new answer for the marked hash stays unrated and counts in full
    const uint32 before = list.foundSources(id);
    add(QStringLiteral("spam again.exe"), 40);
    QVERIFY(!found->isConsideredSpam());
    QCOMPARE(list.foundSources(id) - before, uint32{40});
}

// MFC SearchList.cpp:218 — only a browsed file of a peer that advertises preview.
void tst_SearchList::clientSharedFiles_marksWhatThePeerCanPreview()
{
    SearchList list;

    const auto listOf = [](std::initializer_list<QString> names) {
        SafeMemFile mem;
        mem.writeUInt32(static_cast<uint32>(names.size()));
        uint8 hash[16] = {0x70};
        for (const QString& name : names) {
            ++hash[1];
            const QByteArray one = buildSingleResultPacket(hash, name, 5000);
            mem.write(one.constData(), static_cast<uint32>(one.size()));
        }
        return mem.takeBuffer();
    };
    const QByteArray packet = listOf({QStringLiteral("clip.avi"), QStringLiteral("shot.png"),
                                      QStringLiteral("song.mp3")});
    const auto previewable = [&](UpDownClient& peer) {
        const uint32 id = list.processClientSharedFiles(
            peer, reinterpret_cast<const uint8*>(packet.constData()),
            static_cast<uint32>(packet.size()));
        QStringList names;
        list.forEachResult(id, [&](const SearchFile* f) {
            if (f->isPreviewPossible())
                names << f->fileName();
        });
        names.sort();
        return names;
    };

    UpDownClient capable;
    capable.setSupportsPreview(true);
    QCOMPARE(previewable(capable), QStringList({QStringLiteral("clip.avi"), QStringLiteral("shot.png")}));

    UpDownClient plain;
    QCOMPARE(previewable(plain), QStringList());
}

void tst_SearchList::clientSharedFiles_reusesTabThenReopensAfterClose()
{
    SearchList list;
    UpDownClient bob;
    bob.setUserName(QStringLiteral("Bob"));

    uint8 otherBase[16];
    std::memset(otherBase, 0x55, 16);
    const QByteArray first = buildTCPSearchPacket(1);
    const QByteArray second = buildTCPSearchPacket(1, otherBase);

    const uint32 id = list.processClientSharedFiles(
        bob, reinterpret_cast<const uint8*>(first.constData()), static_cast<uint32>(first.size()));
    // A second directory answer goes into the same tab
    QCOMPARE(list.processClientSharedFiles(
                 bob, reinterpret_cast<const uint8*>(second.constData()),
                 static_cast<uint32>(second.size())),
             id);
    QCOMPARE(list.resultCount(id), uint32{2});

    // The user closed the tab (RemoveSearch): the next answer opens a fresh one
    list.removeResults(id);
    const uint32 reopened = list.processClientSharedFiles(
        bob, reinterpret_cast<const uint8*>(first.constData()), static_cast<uint32>(first.size()));
    QVERIFY(reopened != id);
    QCOMPARE(bob.searchID(), reopened);
    QVERIFY(list.searchEntry(reopened) != nullptr);
    QCOMPARE(list.resultCount(reopened), uint32{1});
}

// #328: a browsed list stopped at the cap meant for searches
void tst_SearchList::clientSharedFiles_isNotCapped()
{
    SearchList list;
    list.setMaxResultsPerSearchForTest(3);
    UpDownClient dave;
    dave.setUserName(QStringLiteral("Dave"));

    const QByteArray packet = buildTCPSearchPacket(8);
    const auto browse = [&] {
        return list.processClientSharedFiles(dave, reinterpret_cast<const uint8*>(packet.constData()),
                                             static_cast<uint32>(packet.size()));
    };
    const uint32 id = browse();
    QCOMPARE(list.resultCount(id), uint32{8});

    // Asked again: the same files, no second row each
    QCOMPARE(browse(), id);
    QCOMPARE(list.resultCount(id), uint32{8});

    // A removed row is gone from the lookup too, and can come back
    const SearchFile* first = list.resultsSince(id, 0, 0).rows.front();
    const MD4Key hash(first->fileHash());
    list.removeResult(list.searchFileByHash(hash.data.data(), id));
    QVERIFY(list.searchFileByHash(hash.data.data(), id) == nullptr);
    QCOMPARE(list.resultCount(id), uint32{7});
    browse();
    QVERIFY(list.searchFileByHash(hash.data.data(), id) != nullptr);
    QCOMPARE(list.resultCount(id), uint32{8});
}

void tst_SearchList::resultsSince_pagesThroughEveryRow()
{
    SearchList list;
    UpDownClient erin;
    const QByteArray packet = buildTCPSearchPacket(8);
    const auto browse = [&] {
        return list.processClientSharedFiles(erin, reinterpret_cast<const uint8*>(packet.constData()),
                                             static_cast<uint32>(packet.size()));
    };
    const uint32 id = browse();

    QSet<const SearchFile*> seen;
    uint64 since = 0;
    QList<size_t> sizes;
    for (bool more = true; more;) {
        const auto page = list.resultsSince(id, since, 3);
        QCOMPARE(page.total, qint64{8});
        sizes << page.rows.size();
        for (const SearchFile* f : page.rows)
            seen.insert(f);
        since = page.stamp;
        more = page.more;
        QVERIFY(sizes.size() <= 3);
    }
    QCOMPARE(sizes, (QList<size_t>{3, 3, 2}));
    QCOMPARE(seen.size(), 8);
    QCOMPARE(since, list.changeSeq());
    QVERIFY(list.resultsSince(id, since, 3).rows.empty());
}

void tst_SearchList::clientSharedFiles_emptyListStillOpensTab()
{
    SearchList list;
    UpDownClient carol;
    carol.setUserName(QStringLiteral("Carol"));

    const QByteArray empty = buildTCPSearchPacket(0);
    const uint32 id = list.processClientSharedFiles(
        carol, reinterpret_cast<const uint8*>(empty.constData()), static_cast<uint32>(empty.size()));
    QVERIFY(id != 0);
    QVERIFY(list.searchEntry(id) != nullptr);
    QCOMPARE(list.resultCount(id), uint32{0});
}

// ---------------------------------------------------------------------------
// Kad keyword results
// ---------------------------------------------------------------------------

namespace {

/// TAG_KADAICHHASHRESULT blob: count, then (popularity, hash[20]) per entry.
/// Each hash is 20 bytes of its fill value.
Tag kadAICHVotes(const std::vector<std::pair<uint8, uint8>>& popularityAndFill)
{
    QByteArray blob(1, static_cast<char>(popularityAndFill.size()));
    for (const auto& [popularity, fill] : popularityAndFill) {
        blob.append(static_cast<char>(popularity));
        blob.append(QByteArray(20, static_cast<char>(fill)));
    }
    return Tag::makeBsob(QByteArrayLiteral(TAG_KADAICHHASHRESULT), std::move(blob));
}

Tag kadPublishInfo(uint8 publishers)
{
    return Tag(QByteArrayLiteral(TAG_PUBLISHINFO),
               (uint32{1} << 24) | (uint32{publishers} << 16) | uint32{100});
}

} // namespace

// Our own Kad search: the result knows it, so counts take the max (every node reports
// the total) and completeness is unknown. The flag used to stay false.
void tst_SearchList::kadKeywordResult_setsKadFlagAndMaxesSources()
{
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0x5A, 16);

    list.addKadKeywordResult(id, hash, QStringLiteral("kad.mp3"), 4242, QStringLiteral("Audio"), 5, 2);
    list.addKadKeywordResult(id, hash, QStringLiteral("kad.mp3"), 4242, QStringLiteral("Audio"), 3, 1);

    SearchFile* found = list.searchFileByHash(hash, id);
    QVERIFY(found != nullptr);
    QVERIFY(found->isKadResult());
    QCOMPARE(found->sourceCount(), uint32{5});
    QCOMPARE(found->isComplete(), -1);
    for (const SearchFile* child : found->listChildren()) {
        QVERIFY(child->isKadResult());
        QCOMPARE(child->sourceCount(), uint32{5});
    }
}

void tst_SearchList::kadKeywordResult_keepsTheBestPublishTrust()
{
    SearchList list;
    const uint32 id = list.newSearch({}, SearchParams{});
    uint8 hash[16];
    std::memset(hash, 0x5B, 16);
    // names << 24 | publishers << 16 | trust x100
    const auto info = [](uint32 trust) {
        return std::vector<Tag>{Tag(QByteArrayLiteral(TAG_PUBLISHINFO), (1u << 24) | (5u << 16) | trust)};
    };

    list.addKadKeywordResult(id, hash, QStringLiteral("Some Film 2024.mkv"), 4242,
                             QStringLiteral("Video"), 5, 2, info(80));
    SearchFile* found = list.searchFileByHash(hash, id);
    QVERIFY(found != nullptr);
    QCOMPARE(found->fakeVerdict().band, Confidence::LooksGood);

    // A later node knows it better; an earlier low figure must not stick
    list.addKadKeywordResult(id, hash, QStringLiteral("Some Film 2024.mkv"), 4242,
                             QStringLiteral("Video"), 5, 2, info(450));
    list.addKadKeywordResult(id, hash, QStringLiteral("Some Film 2024.mkv"), 4242,
                             QStringLiteral("Video"), 5, 2, info(120));
    QCOMPARE(found->kadPublishInfo() & 0xFFFF, uint32{450});
    // One name: many publishers alone do not make it genuine
    QCOMPARE(found->fakeVerdict().band, Confidence::LooksGood);

    list.addKadKeywordResult(id, hash, QStringLiteral("Some.Film.(2024).BluRay.x264.mkv"), 4242,
                             QStringLiteral("Video"), 5, 2, info(100));
    QCOMPARE(found->kadPublishInfo() & 0xFFFF, uint32{450});
    QCOMPARE(found->fakeVerdict().band, Confidence::Genuine);
}

void tst_SearchList::fakeVerdict_followsTheNamesOfAHash()
{
    SearchList list;
    const uint32 id = list.newSearch({}, SearchParams{});
    uint8 hash[16];
    std::memset(hash, 0x5C, 16);
    const auto add = [&](const QString& name) {
        const QByteArray data = buildSingleResultPacket(hash, name, 700u << 20);
        SafeMemFile mem(data);
        auto* file = new SearchFile(mem, true);
        file->setSearchID(id);
        list.addToList(file);
    };

    add(QStringLiteral("Il Diavolo Veste Prada (2006 - David Frankel).avi"));
    SearchFile* row = list.searchFileByHash(hash, id);
    QVERIFY(row != nullptr);
    QVERIFY(row->hasFakeVerdict());
    QCOMPARE(row->fakeVerdict().score, 0);

    // The same film under another name changes nothing
    add(QStringLiteral("Il.Diavolo.Veste.Prada.2006.iTA.DVDRip.XviD.avi"));
    QCOMPARE(row->fakeVerdict().score, 0);

    // Unrelated names, and of another kind of file: the mark of a fake
    add(QStringLiteral("Microsoft Office 2010 Pro.zip"));
    add(QStringLiteral("Iron Maiden Discography.rar"));
    const FakeFileVerdict& verdict = row->fakeVerdict();
    QVERIFY(verdict.has(FakeReason::MultipleNames));
    QVERIFY(verdict.has(FakeReason::NamesSpanKinds));
    QCOMPARE(verdict.band, Confidence::Suspect);

    // Children carry no verdict of their own
    for (const SearchFile* child : row->listChildren())
        QVERIFY(!child->hasFakeVerdict());
}

void tst_SearchList::fakeVerdict_followsSpamMarkAndNotes()
{
    SearchList list;
    const uint32 id = list.newSearch({}, SearchParams{});
    uint8 hash[16];
    std::memset(hash, 0x5D, 16);
    const QByteArray data = buildSingleResultPacket(hash, QStringLiteral("Some Film 2024.mkv"), 700u << 20);
    SafeMemFile mem(data);
    auto* file = new SearchFile(mem, true);
    file->setSearchID(id);
    list.addToList(file);
    SearchFile* row = list.searchFileByHash(hash, id);
    QVERIFY(row != nullptr);
    QCOMPARE(row->fakeVerdict().band, Confidence::LooksGood);

    list.markFileAsSpam(row, true);
    QCOMPARE(row->fakeVerdict().band, Confidence::Spam);
    list.markFileAsNotSpam(row, true);
    QCOMPARE(row->fakeVerdict().band, Confidence::LooksGood);

    // A Kad note calling it a fake, with a telling comment
    QVERIFY(list.addNotes(hash, QByteArray(16, 'p'), 1, QStringLiteral("FAKE - wrong file")));
    const FakeFileVerdict& verdict = row->fakeVerdict();
    QVERIFY(verdict.has(FakeReason::BadSignalComment));
    QVERIFY(verdict.has(FakeReason::BadRating));
    QVERIFY(verdict.score >= 35);
}

// ed3k: marking a row as spam costs every row of that publisher confidence, in every tab
void tst_SearchList::fakeVerdict_spamMarkLowersPublisherFiles()
{
    eMule::testing::TempDir tempDir;
    SearchList list;
    list.loadSpamFilter(tempDir.path());
    const uint32 tabA = list.newSearch({}, SearchParams{});
    const uint32 tabB = list.newSearch({}, SearchParams{});
    const QByteArray spammer(16, 's');
    const QByteArray honest(16, 'h');
    const auto addRow = [&list](uint32 id, char fill, const QString& name, const QByteArray& publisher) {
        uint8 hash[16];
        std::memset(hash, fill, 16);
        const QByteArray data = buildSingleResultPacket(hash, name, 700u << 20);
        SafeMemFile mem(data);
        auto* file = new SearchFile(mem, true);
        file->setSearchID(id);
        file->setEd3k(QByteArray(32, fill), {});
        file->setEd3kPublisher(publisher);
        list.addToList(file);
        return list.searchFileByHash(hash, id);
    };
    SearchFile* marked = addRow(tabA, 0x31, QStringLiteral("Some Film 2024.mkv"), spammer);
    SearchFile* sibling = addRow(tabB, 0x32, QStringLiteral("Other Film 2023.mkv"), spammer);
    SearchFile* clean = addRow(tabB, 0x33, QStringLiteral("Third Film 2022.mkv"), honest);
    QVERIFY(marked && sibling && clean);
    QCOMPARE(sibling->fakeVerdict().band, Confidence::LooksGood);

    QSignalSpy updated(&list, &SearchList::resultUpdated);
    list.markFileAsSpam(marked, true);
    QVERIFY(sibling->fakeVerdict().reasons.contains({FakeReason::SpamPublisher, 40}));
    QCOMPARE(sibling->fakeVerdict().band, Confidence::Caution);
    QVERIFY(!sibling->isConsideredSpam());   // lowered, not marked
    QVERIFY(!clean->fakeVerdict().has(FakeReason::SpamPublisher));
    QVERIFY(std::any_of(updated.cbegin(), updated.cend(),
                        [sibling](const QList<QVariant>& a) { return a.at(0).value<SearchFile*>() == sibling; }));

    // kept in SearchSpam.met
    list.saveSpamFilter(tempDir.path());
    SearchList loaded;
    loaded.loadSpamFilter(tempDir.path());
    QVERIFY(loaded.m_knownSpamPublishers.contains(spammer));

    list.markFileAsNotSpam(marked, true);
    QVERIFY(!sibling->fakeVerdict().has(FakeReason::SpamPublisher));
    QCOMPARE(sibling->fakeVerdict().band, Confidence::LooksGood);
}

// A row of a tab the GUI restored from disk: no search holds it (searchID 0)
void tst_SearchList::restoredFile_takesNotesAndSpamMarkWithoutASearch()
{
    SearchList list;
    uint8 hash[16];
    std::memset(hash, 0x6E, 16);
    QVERIFY(list.restoredFile(hash) == nullptr);
    QVERIFY(list.searchFileByHash(hash, 0) == nullptr);
    // nothing holds the hash: the note is nobody's
    QVERIFY(!list.addNotes(hash, QByteArray(16, 'p'), 4, QStringLiteral("fine")));

    auto stub = std::make_unique<SearchFile>();
    stub->setFileHash(hash);
    stub->setFileName(QStringLiteral("Some Film 2024.mkv"), true);
    stub->setFileSize(700u << 20);
    SearchFile* row = list.adoptRestoredFile(std::move(stub));
    QVERIFY(row != nullptr);
    QCOMPARE(list.restoredFile(hash), row);
    QCOMPARE(row->searchID(), 0u);
    QVERIFY(!row->nameWithoutKeywords().isEmpty());

    // a second adoption of the hash keeps the first, and its notes
    auto again = std::make_unique<SearchFile>();
    again->setFileHash(hash);
    again->setFileName(QStringLiteral("other.mkv"), true);
    QCOMPARE(list.adoptRestoredFile(std::move(again)), row);

    QSignalSpy updated(&list, &SearchList::resultUpdated);
    list.setNotesSearchStatus(hash, true);
    QVERIFY(row->isKadCommentSearchRunning());
    QVERIFY(list.addNotes(hash, QByteArray(16, 'p'), 4, QStringLiteral("fine")));
    list.setNotesSearchStatus(hash, false);
    QVERIFY(!row->isKadCommentSearchRunning());
    QCOMPARE(row->kadNotesCache().size(), size_t{1});
    QCOMPARE(updated.count(), 0);   // in no list: never pushed

    list.markFileAsSpam(row, true);
    QVERIFY(row->isConsideredSpam());
    QCOMPARE(row->fakeVerdict().band, Confidence::Spam);
    list.markFileAsNotSpam(row, true);
    QVERIFY(!row->isConsideredSpam());

    list.clear();
    QVERIFY(list.restoredFile(hash) == nullptr);
}

void tst_SearchList::rowCarriesItsDownloadSeed()
{
    const uint8 rawA[20] = {0xA1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    const uint8 rawB[20] = {0xB2, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    uint8 hash[16];
    std::memset(hash, 0x7D, 16);

    // nothing to seed from: no keys at all
    SearchFile bare;
    bare.setFileHash(hash);
    QCborMap m = Ipc::toCbor(bare);
    QVERIFY(!m.contains(QStringLiteral("clients")));
    QVERIFY(!m.contains(QStringLiteral("aichSeed")));

    // a server row: its clients (no duplicates), its root a fact
    SearchFile parent;
    parent.setFileHash(hash);
    parent.fileIdentifier().setAICHHash(AICHHash(rawA));
    parent.addClient({0x0A0B0C0D, 4662, 0x01020304, 4661});
    SearchFile child;
    child.setFileHash(hash);
    child.fileIdentifier().setAICHHash(AICHHash(rawA));
    child.addClient({0x0A0B0C0D, 4662, 0x01020304, 4661});
    child.addClient({0x0E0F1011, 4672, 0, 0});
    parent.addListChild(&child);
    m = Ipc::toCbor(parent);
    const QCborArray clients = m.value(QStringLiteral("clients")).toArray();
    QCOMPARE(clients.size(), 2);
    QCOMPARE(clients.at(0).toArray().at(0).toInteger(), qint64{0x0A0B0C0D});
    QCOMPARE(clients.at(1).toArray().at(1).toInteger(), qint64{4672});
    QCOMPARE(m.value(QStringLiteral("aichSeed")).toString(), AICHHash(rawA).getString());
    QVERIFY(m.value(QStringLiteral("aichVouched")).toBool());
    QVERIFY(!m.contains(QStringLiteral("aichVoters")));

    // two names, two roots: none is handed on
    child.fileIdentifier().setAICHHash(AICHHash(rawB));
    m = Ipc::toCbor(parent);
    QVERIFY(!m.contains(QStringLiteral("aichSeed")));
    QCOMPARE(m.value(QStringLiteral("clients")).toArray().size(), 2);

    // known from Kad nodes alone: a claim, with who made it (capped)
    SearchFile kad;
    kad.setKadResult(true);
    kad.setFileHash(hash);
    kad.fileIdentifier().setAICHHash(AICHHash(rawA));
    for (int i = 1; i <= 40; ++i)
        kad.addAICHVoter(Address::fromString(QStringLiteral("88.1.0.%1").arg(i)));
    m = Ipc::toCbor(kad);
    QCOMPARE(m.value(QStringLiteral("aichSeed")).toString(), AICHHash(rawA).getString());
    QVERIFY(!m.value(QStringLiteral("aichVouched")).toBool());
    QCOMPARE(m.value(QStringLiteral("aichVoters")).toArray().size(), 16);
    QCOMPARE(m.value(QStringLiteral("aichVoters")).toArray().at(0).toString(),
             QStringLiteral("88.1.0.1"));
}

void tst_SearchList::fakeVerdict_usesNamesOnRecord()
{
    eMule::testing::TempDir tmp;
    SeenFileIndex index;
    QVERIFY(index.open(tmp.filePath(QStringLiteral("seenfiles.db"))));
    theApp.seenFileIndex = &index;
    const auto restore = qScopeGuard([] { theApp.seenFileIndex = nullptr; });

    uint8 hash[16];
    std::memset(hash, 0x5E, 16);
    // Earlier searches met the hash under these
    index.note(hash, QStringLiteral("Microsoft Office 2010 Pro.zip"), 700u << 20, 1000);
    index.note(hash, QStringLiteral("Iron Maiden Discography.rar"), 700u << 20, 1001);
    index.flush();
    const SeenFileIndex::Info info = index.lookup(hash);
    QCOMPARE(info.names, 2);
    QCOMPARE(info.nameList, (QStringList{QStringLiteral("Iron Maiden Discography.rar"),
                                         QStringLiteral("Microsoft Office 2010 Pro.zip")}));

    SearchList list;
    const uint32 id = list.newSearch({}, SearchParams{});
    const QByteArray data = buildSingleResultPacket(
        hash, QStringLiteral("Il Diavolo Veste Prada (2006).avi"), 700u << 20);
    SafeMemFile mem(data);
    auto* file = new SearchFile(mem, true);
    file->setSearchID(id);
    list.addToList(file);

    // One name in this search, but the record says otherwise
    const SearchFile* row = list.searchFileByHash(hash, id);
    QVERIFY(row != nullptr);
    QVERIFY(row->fakeVerdict().has(FakeReason::MultipleNames));
    QVERIFY(row->fakeVerdict().has(FakeReason::NamesSpanKinds));
}

void tst_SearchList::recalculateSpamRatings_signalsAChange()
{
    SearchList list;
    const uint32 id = list.newSearch({}, SearchParams{});
    uint8 hashA[16];
    uint8 hashB[16];
    std::memset(hashA, 0x61, 16);
    std::memset(hashB, 0x62, 16);
    for (const uint8* hash : {hashA, hashB}) {
        // Same name: marking one teaches the filter the other
        const QByteArray data = buildSingleResultPacket(hash, QStringLiteral("Same Spam Name.avi"), 1000);
        SafeMemFile mem(data);
        auto* file = new SearchFile(mem, true);
        file->setSearchID(id);
        list.addToList(file);
    }
    SearchFile* a = list.searchFileByHash(hashA, id);
    SearchFile* b = list.searchFileByHash(hashB, id);
    QVERIFY(a && b);
    list.markFileAsSpam(a, true);
    QVERIFY(!b->isConsideredSpam());

    QSignalSpy changed(&list, &SearchList::spamStatusChanged);
    list.recalculateSpamRatings(id);
    QVERIFY(b->isConsideredSpam());
    QCOMPARE(b->fakeVerdict().band, Confidence::Spam);
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.first().first().value<SearchFile*>(), b);
}

// The port rated every 100 KB - 10 MB archive with one named source at 45.
void tst_SearchList::spamRating_smallArchiveWithOneSourceIsClean()
{
    SearchList list;
    const uint32 id = list.newSearch({}, SearchParams{});
    uint8 hash[16];
    std::memset(hash, 0x71, 16);
    const QByteArray data = buildSingleResultPacket(hash, QStringLiteral("Some Book.zip"), 500000, 1);
    SafeMemFile mem(data);
    auto* file = new SearchFile(mem, true);
    file->setSearchID(id);
    list.addToList(file);

    const SearchFile* found = list.searchFileByHash(hash, id);
    QVERIFY(found);
    QCOMPARE(found->spamRating(), uint32{0});
    QVERIFY(!found->fakeVerdict().has(FakeReason::SpamScore));
}

// srchybrid/SearchList.cpp:998-1040: many sources, known to the answering UDP server only.
void tst_SearchList::spamRating_udpHeuristicAsInMfc()
{
    SearchList list;
    const uint32 id = list.newSearch({}, SearchParams{});
    const Address server = Address::fromString(QStringLiteral("88.191.81.111"));
    const auto answer = [&](uint8 fill, const QString& name, uint32 size, uint32 sources) {
        uint8 hash[16];
        std::memset(hash, fill, 16);
        const QByteArray packet = buildSingleResultPacket(hash, name, size, sources);
        list.processUDPSearchAnswer(reinterpret_cast<const uint8*>(packet.constData()),
                                    static_cast<uint32>(packet.size()), true, Endpoint(server, 4665));
        const SearchFile* file = list.searchFileByHash(hash, id);
        return file ? static_cast<int>(file->spamRating()) : -1;
    };

    // One server asked: too little to judge by
    list.addSentUDPRequestIP(id, server);
    QCOMPARE(answer(0x81, QStringLiteral("Popular Film.avi"), 700000000, 150), 0);

    for (const char* other : {"88.191.81.112", "91.200.42.46", "91.200.42.47", "176.103.48.36"})
        list.addSentUDPRequestIP(id, Address::fromString(QString::fromLatin1(other)));
    QCOMPARE(answer(0x82, QStringLiteral("Another Film.avi"), 700000000, 150), 39);
    QCOMPARE(answer(0x83, QStringLiteral("Some Tool.zip"), 500000, 150), 60);
    QCOMPARE(answer(0x84, QStringLiteral("Rare Tool.zip"), 500000, 3), 0);

    const SearchFile* file = list.searchFileByHash(std::array<uint8, 16>{
        0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83, 0x83}.data(), id);
    QVERIFY(file && file->isConsideredSpam());
    QCOMPARE(file->servers().size(), size_t{1});
    QVERIFY(file->servers().front().udpAnswer);
    QCOMPARE(int(file->origins()), int(SearchFile::OriginGlobal));   // Networks column

    // the connected server has it too
    const QByteArray packet = buildSingleResultPacket(file->fileHash(), file->fileName(), 500000, 2);
    const QByteArray tcp = QByteArray("\x01\x00\x00\x00", 4) + packet;
    list.processSearchAnswer(reinterpret_cast<const uint8*>(tcp.constData()), static_cast<uint32>(tcp.size()),
                             true, Endpoint(server, 4661));
    QCOMPARE(int(file->origins()), int(SearchFile::OriginGlobal | SearchFile::OriginServer));
    QCOMPARE(Ipc::toCbor(*file).value(QStringLiteral("origins")).toInteger(), qint64{3});
}

// Every name a search for "teen" returns holds "teen": that is no sign of one content.
void tst_SearchList::fakeVerdict_searchKeywordDoesNotJoinNames()
{
    SearchList list;
    SearchParams params;
    params.expression = QStringLiteral("Holiday");
    const uint32 id = list.newSearch({}, params);
    uint8 hash[16];
    std::memset(hash, 0x91, 16);
    for (const QString& name : {QStringLiteral("Holiday in Rome.avi"),
                                QStringLiteral("Holiday Cooking.avi")}) {
        const QByteArray data = buildSingleResultPacket(hash, name, 700000000);
        SafeMemFile mem(data);
        auto* file = new SearchFile(mem, true);
        file->setSearchID(id);
        list.addToList(file);
    }
    const SearchFile* found = list.searchFileByHash(hash, id);
    QVERIFY(found);
    QVERIFY(found->fakeVerdict().reasons.contains({FakeReason::MultipleNames, 10}));

    // The same two names under another search word are one short title each: joined
    QCOMPARE(countNameGroups({QStringLiteral("Holiday in Rome.avi"), QStringLiteral("Holiday Cooking.avi")}), 1);
}

void tst_SearchList::kadKeywordResult_adoptsTheOneAgreedAICHHash()
{
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0x5B, 16);

    // 6 publishers, 2 of them reported the hash: 6 / 2 <= 3
    list.addKadKeywordResult(id, hash, QStringLiteral("aich.bin"), 4242, {}, 5, 0,
                             {kadPublishInfo(6), kadAICHVotes({{2, 0xA1}})});

    SearchFile* found = list.searchFileByHash(hash, id);
    QVERIFY(found != nullptr);
    QCOMPARE(found->kadPublishInfo() >> 16 & 0xFF, uint32{6});
    QVERIFY(found->fileIdentifier().hasAICHHash());
    const QByteArray expected(20, static_cast<char>(0xA1));
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(found->fileIdentifier().getAICHHash().getRawHash()), 20),
             expected);
    // Result properties, never tags: a tag would travel into the download
    for (const Tag& tag : found->tags())
        QVERIFY(tag.name() != QByteArrayLiteral(TAG_PUBLISHINFO)
                && tag.name() != QByteArrayLiteral(TAG_KADAICHHASHRESULT));

    // The nodes that said so are remembered with the root: each is one voice, whatever
    // popularity it claims. A repeat from the same node adds nobody.
    QVERIFY(found->aichVoters().empty());          // no sender given above
    list.addKadKeywordResult(id, hash, QStringLiteral("aich.bin"), 4242, {}, 5, 0,
                             {kadPublishInfo(6), kadAICHVotes({{2, 0xA1}})}, 0x58010001u);
    list.addKadKeywordResult(id, hash, QStringLiteral("aich.bin"), 4242, {}, 5, 0,
                             {kadPublishInfo(6), kadAICHVotes({{2, 0xA1}})}, 0x59010001u);
    list.addKadKeywordResult(id, hash, QStringLiteral("aich.bin"), 4242, {}, 5, 0,
                             {kadPublishInfo(6), kadAICHVotes({{2, 0xA1}})}, 0x59010001u);
    std::vector<Address> voters;
    for (const SearchFile* row : found->listChildren())
        voters.insert(voters.end(), row->aichVoters().begin(), row->aichVoters().end());
    QCOMPARE(voters.size(), size_t{2});
    for (const SearchFile* row : found->listChildren())
        QVERIFY(!row->isAICHVouchedDirectly());
}

void tst_SearchList::kadKeywordResult_ignoresRareOrCompetingAICHHashes()
{
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 rare[16], competing[16], truncated[16], noInfo[16];
    std::memset(rare, 0x5C, 16);
    std::memset(competing, 0x5D, 16);
    std::memset(truncated, 0x5E, 16);
    std::memset(noInfo, 0x5F, 16);

    // 8 publishers, 2 reported it: 8 / 2 > 3
    list.addKadKeywordResult(id, rare, QStringLiteral("rare.bin"), 4242, {}, 5, 0,
                             {kadPublishInfo(8), kadAICHVotes({{2, 0xA1}})});
    // Two different hashes
    list.addKadKeywordResult(id, competing, QStringLiteral("competing.bin"), 4242, {}, 5, 0,
                             {kadPublishInfo(4), kadAICHVotes({{2, 0xA1}, {2, 0xB2}})});
    // A count byte promising more than the blob holds
    Tag shortBlob = Tag::makeBsob(QByteArrayLiteral(TAG_KADAICHHASHRESULT),
                                  QByteArray("\x02\x02", 2) + QByteArray(20, '\xA1'));
    list.addKadKeywordResult(id, truncated, QStringLiteral("truncated.bin"), 4242, {}, 5, 0,
                             {kadPublishInfo(2), shortBlob});
    // No publish info to weigh the vote against
    list.addKadKeywordResult(id, noInfo, QStringLiteral("noinfo.bin"), 4242, {}, 5, 0,
                             {kadAICHVotes({{2, 0xA1}})});

    for (const uint8* hash : {rare, competing, truncated, noInfo}) {
        SearchFile* found = list.searchFileByHash(hash, id);
        QVERIFY(found != nullptr);
        QVERIFY(!found->fileIdentifier().hasAICHHash());
    }
}

// A search that could send nothing (REST or web while offline) must not take the
// server answers away from the one still collecting them.
void tst_SearchList::newSearch_withoutARequestLeavesTheRunningOneItsAnswers()
{
    SearchList list;
    SearchParams params;
    params.type = SearchType::Ed2kServer;
    const uint32 running = list.newSearch({}, params);
    const uint32 idle = list.newSearch(QStringLiteral("Audio"), params, 0, /*takeEd2kRouting*/ false);
    QVERIFY(idle != running);
    QVERIFY(list.hasSearch(idle));

    const QByteArray packet = buildTCPSearchPacket(2);
    list.processSearchAnswer(reinterpret_cast<const uint8*>(packet.constData()),
                             static_cast<uint32>(packet.size()), true,
                             Endpoint::fromHostOrder(0x0A000001, 4661));
    QCOMPARE(list.resultCount(running), uint32{2});
    QCOMPARE(list.resultCount(idle), uint32{0});
}

QTEST_MAIN(tst_SearchList)
void tst_SearchList::fakeVerdict_coversCatalogueRows()
{
    // A whole-release torrent row, as a server's catalogue hands it out
    const auto metaRow = [](uint8 n, const QString& name, uint32 flags) {
        uint8 hash[16] = {0xED, 0x2B, 0x01, 0x10, 0xFF, 0xFF, 0x1E, 0x1B, 0x36, 0x20, 0xAD, 0xE2, 0xAF, 0x9D, 0x6E, n};
        SafeMemFile mem;
        mem.write(hash, 16);
        mem.writeUInt32(0);
        mem.writeUInt16(0);
        mem.writeUInt32(6);
        Tag(FT_FILENAME, name).writeNewEd2kTag(mem, UTF8Mode::Raw);
        Tag(FT_FILESIZE, uint32{700000000}).writeNewEd2kTag(mem);
        Tag(FT_META_KIND, uint32{1}).writeNewEd2kTag(mem);
        Tag(FT_META_VERSION, uint32{1}).writeNewEd2kTag(mem);
        Tag(FT_META_FILEINDEX, uint32{0xFFFFFFFF}).writeNewEd2kTag(mem);
        Tag(FT_META_FLAGS, flags).writeNewEd2kTag(mem);
        const QByteArray data = mem.takeBuffer();
        SafeMemFile in(data);
        return new SearchFile(in, true);
    };

    SearchList list;
    const uint32 id = list.reserveSearch();
    list.setSearchExpression(id, QStringLiteral("holiday"));

    SearchFile* clean = metaRow(1, QStringLiteral("Holiday in Rome 2024"), 0);
    SearchFile* locked = metaRow(2, QStringLiteral("Holiday Cooking"), META_FLAG_PASSWORD_PROTECTED);
    SearchFile* abuse = metaRow(3, QStringLiteral("holiday pthc"), 0);
    for (SearchFile* file : {clean, locked, abuse}) {
        QVERIFY(file->isMetaResult() && !file->isInvalidMetaResult());
        list.addMetaSearchResult(id, file);
    }
    QCOMPARE(list.resultCount(id), uint32{3});

    QVERIFY(clean->hasFakeVerdict());
    QCOMPARE(clean->fakeVerdict().band, Confidence::LooksGood);
    QCOMPARE(clean->fakeVerdict().score, 0);

    QVERIFY(locked->fakeVerdict().reasons.contains({FakeReason::PasswordProtected, 25}));
    QCOMPARE(locked->fakeVerdict().band, Confidence::Caution);

    QVERIFY(abuse->fakeVerdict().has(FakeReason::AbuseContentName));
    QCOMPARE(abuse->fakeVerdict().band, Confidence::Suspect);

    // The row goes out with the verdict, like an eD2K one
    const QCborMap row = Ipc::toCbor(*locked);
    QCOMPARE(row.value(QStringLiteral("confidence")).toString(), QStringLiteral("caution"));
    QCOMPARE(row.value(QStringLiteral("fakeReasons")).toArray().first().toString(),
             QStringLiteral("password_protected"));
}

void tst_SearchList::addToList_repairsAndMergesMojibakeFileName()
{
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    uint8 hash[16];
    std::memset(hash, 0x71, 16);

    const QString cleanJp = QStringLiteral("sample_\u30C6\u30B9\u30C8\u7D20\u6750 (\u65E5\u672C\u8A9E3).zip");
    const QString mojibake = QString::fromLatin1(cleanJp.toUtf8());

    // Double-encoded UTF-8 row (sources=1) and clean row (sources=0) merge to clean name
    list.addKadKeywordResult(id, hash, mojibake, 10000, {}, 1, 0);
    list.addKadKeywordResult(id, hash, cleanJp, 10000, {}, 0, 0);

    SearchFile* parent = list.searchFileByHash(hash, id);
    QVERIFY(parent != nullptr);
    QCOMPARE(parent->fileName(), cleanJp);
    QCOMPARE(parent->sourceCount(), uint32{1});
    // Both answers normalize to cleanJp and merge into the same child entry
    QCOMPARE(parent->listChildCount(), uint32{1});
    for (const SearchFile* child : parent->listChildren())
        QCOMPARE(child->fileName(), cleanJp);
}

void tst_SearchList::addToList_prefersCleanNameOverCorruptedOrLossyChild()
{
    SearchList list;
    SearchParams params;
    const uint32 id = list.newSearch({}, params);

    const QString cleanJp = QStringLiteral("sample_\u30C6\u30B9\u30C8\u7D20\u6750 (\u65E5\u672C\u8A9E3).zip");

    // 1. Replacement-char / C1-control name with higher count must lose to clean name with 0
    {
        uint8 hash[16];
        std::memset(hash, 0x72, 16);
        const QString corrupt = QStringLiteral("sample_\uFFFD\uFFFD\uFFFD\uFFFD\uFFFD (\uFFFD\uFFFD\uFFFD3).zip");
        list.addKadKeywordResult(id, hash, corrupt, 10000, {}, 5, 0);
        list.addKadKeywordResult(id, hash, cleanJp, 10000, {}, 0, 0);

        SearchFile* parent = list.searchFileByHash(hash, id);
        QVERIFY(parent != nullptr);
        QCOMPARE(parent->fileName(), cleanJp);
        QCOMPARE(parent->sourceCount(), uint32{5});
    }

    // 2. Lossy ASCII degradation with higher count must lose to full Unicode name
    {
        uint8 hash[16];
        std::memset(hash, 0x73, 16);
        const QString lossy = QStringLiteral("sample_----- (---3).zip");
        list.addKadKeywordResult(id, hash, lossy, 10000, {}, 5, 0);
        list.addKadKeywordResult(id, hash, cleanJp, 10000, {}, 1, 0);

        SearchFile* parent = list.searchFileByHash(hash, id);
        QVERIFY(parent != nullptr);
        QCOMPARE(parent->fileName(), cleanJp);
        QCOMPARE(parent->sourceCount(), uint32{5});
    }
}

void tst_SearchList::clientSharedFiles_decodesUtf8EvenWithoutUnicodeFlag()
{
    SearchList list;
    UpDownClient sender;
    sender.setUnicodeSupport(false);
    sender.setUserName(QStringLiteral("peer"));

    uint8 hash[16];
    std::memset(hash, 0x74, 16);
    const QString cleanJp = QStringLiteral("sample_\u30C6\u30B9\u30C8\u7D20\u6750 (\u65E5\u672C\u8A9E3).zip");

    SafeMemFile mem;
    mem.writeUInt32(1);
    mem.write(hash, 16);
    mem.writeUInt32(0x0A000001);
    mem.writeUInt16(4662);
    mem.writeUInt32(2);
    Tag(FT_FILENAME, cleanJp).writeNewEd2kTag(mem, UTF8Mode::Raw);
    Tag(FT_FILESIZE, uint32{1000}).writeNewEd2kTag(mem);

    const QByteArray raw = mem.takeBuffer();
    const uint32 sid = list.processClientSharedFiles(sender,
                                                     reinterpret_cast<const uint8*>(raw.constData()),
                                                     static_cast<uint32>(raw.size()));
    const SearchFile* file = list.searchFileByHash(hash, sid);
    QVERIFY(file != nullptr);
    QCOMPARE(file->fileName(), cleanJp);
}

#include "tst_SearchList.moc"
