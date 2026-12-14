/// @file tst_KadSearchManager.cpp
/// @brief Tests for KadSearchManager.h — search lifecycle management.

#include "TestFixtures.h"
#include "TestHelpers.h"

#include "app/AppContext.h"
#include "files/PartFile.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadIndexed.h"
#include "kademlia/KadMiscUtils.h"
#include "kademlia/KadSearch.h"
#include "kademlia/KadSearchDefs.h"
#include "kademlia/KadSearchManager.h"
#include "kademlia/KadUInt128.h"
#include "transfer/DownloadQueue.h"

#include <QTest>

using namespace eMule;
using namespace eMule::kad;

class tst_KadSearchManager : public QObject {
    Q_OBJECT

private slots:
    void cleanup();
    void prepareLookup_createsSearch();
    void startSearch_addsToMap();
    void isSearching_afterStart();
    void stopSearch_removesFromMap();
    void alreadySearchingFor_duplicate();
    void prepareFindKeywords_splits();
    void selectKeyword_picksLongestFreeWord();
    void selectKeyword_prefersExplicitTarget();
    void selectKeyword_allActive();
    void selectKeyword_tooShort();
    void prepareFindKeywords_fallbackTarget();
    void findNodeFWCheckUDP_onlyOneSearch();
    void cancelNodeFWCheckUDPSearch_removesAll();
    void destroyedFileSearch_releasesPartFile();
    void destroyedFileSearch_allowsNextSearch();
    void overloadedKeyword_isNotStoredAgain();
    void lightlyLoadedKeyword_isStoredAgain();

private:
    /// Start a keyword search for @p expression, asserting it starts.
    static void startKeywordSearch(const QString& expression);
    /// Number of NodeFwCheckUDP searches currently registered.
    static int countFWCheckSearches();
};

void tst_KadSearchManager::cleanup()
{
    SearchManager::stopAllSearches();
}

void tst_KadSearchManager::prepareLookup_createsSearch()
{
    UInt128 target(uint32{100});
    auto* search = SearchManager::prepareLookup(SearchType::Node, false, target);
    QVERIFY(search != nullptr);
    QCOMPARE(search->getSearchType(), SearchType::Node);
    QCOMPARE(search->getTarget(), target);
    delete search;
}

void tst_KadSearchManager::startSearch_addsToMap()
{
    UInt128 target(uint32{200});
    auto* search = SearchManager::prepareLookup(SearchType::Keyword, false, target);
    QVERIFY(search != nullptr);

    bool started = SearchManager::startSearch(search);
    QVERIFY(started);

    // Verify it's in the search map
    QVERIFY(SearchManager::alreadySearchingFor(target));
}

void tst_KadSearchManager::isSearching_afterStart()
{
    UInt128 target(uint32{300});
    auto* search = SearchManager::prepareLookup(SearchType::File, true, target);
    QVERIFY(search != nullptr);

    QVERIFY(SearchManager::isSearching(search->getSearchID()));
}

void tst_KadSearchManager::stopSearch_removesFromMap()
{
    UInt128 target(uint32{400});
    auto* search = SearchManager::prepareLookup(SearchType::Node, true, target);
    QVERIFY(search != nullptr);

    uint32 searchID = search->getSearchID();
    QVERIFY(SearchManager::isSearching(searchID));

    SearchManager::stopSearch(searchID, false);
    QVERIFY(!SearchManager::isSearching(searchID));
    QVERIFY(!SearchManager::alreadySearchingFor(target));
}

void tst_KadSearchManager::alreadySearchingFor_duplicate()
{
    UInt128 target(uint32{500});
    auto* search1 = SearchManager::prepareLookup(SearchType::Node, true, target);
    QVERIFY(search1 != nullptr);

    // Trying to create another search for same target should fail
    auto* search2 = SearchManager::prepareLookup(SearchType::Node, true, target);
    QVERIFY(search2 == nullptr);
}

void tst_KadSearchManager::prepareFindKeywords_splits()
{
    auto* search = SearchManager::prepareFindKeywords(
        QStringLiteral("hello world"), 0, nullptr);
    QVERIFY(search != nullptr);
    QCOMPARE(search->getSearchType(), SearchType::Keyword);
    QCOMPARE(search->getGUIName(), QStringLiteral("hello world"));

    // The target should be the MD4 hash of "hello world" (lowercased keyword)
    QVERIFY(search->getTarget() != UInt128());
    delete search;
}

void tst_KadSearchManager::selectKeyword_picksLongestFreeWord()
{
    // longest word is the target, first of equals
    auto sel = SearchManager::selectKeyword(QStringLiteral("the ubuntu desktop"));
    QCOMPARE(sel.keyword, QStringLiteral("desktop"));
    QVERIFY(!sel.isFallback);
    sel = SearchManager::selectKeyword(QStringLiteral("ubuntu server"));
    QCOMPARE(sel.keyword, QStringLiteral("ubuntu"));

    startKeywordSearch(QStringLiteral("ubuntu desktop"));   // target "desktop"
    startKeywordSearch(QStringLiteral("ubuntu"));

    // "desktop" is taken, so the next longest free word becomes the target
    sel = SearchManager::selectKeyword(QStringLiteral("live desktop server"));
    QCOMPARE(sel.status, KeywordStatus::Ok);
    QCOMPARE(sel.keyword, QStringLiteral("server"));
    QCOMPARE(sel.primaryKeyword, QStringLiteral("desktop"));
    QVERIFY(sel.isFallback);
}

void tst_KadSearchManager::selectKeyword_prefersExplicitTarget()
{
    // Shorter explicit keyword overrides longest-word default (incoming Store Keyword target)
    auto sel = SearchManager::selectKeyword(
        QStringLiteral("batman imposter urban comics"), QStringLiteral("urban"));
    QCOMPARE(sel.status, KeywordStatus::Ok);
    QCOMPARE(sel.keyword, QStringLiteral("urban"));
    QCOMPARE(sel.primaryKeyword, QStringLiteral("urban"));
    QVERIFY(!sel.isFallback);

    // If the explicit target is already active, fall back to the longest free word
    startKeywordSearch(QStringLiteral("urban"));
    sel = SearchManager::selectKeyword(
        QStringLiteral("batman imposter urban comics"), QStringLiteral("urban"));
    QCOMPARE(sel.status, KeywordStatus::Ok);
    QCOMPARE(sel.keyword, QStringLiteral("imposter"));
    QCOMPARE(sel.primaryKeyword, QStringLiteral("urban"));
    QVERIFY(sel.isFallback);
}

void tst_KadSearchManager::selectKeyword_allActive()
{
    startKeywordSearch(QStringLiteral("ubuntu desktop"));   // target "desktop"
    startKeywordSearch(QStringLiteral("server release"));   // target "release"

    const auto sel = SearchManager::selectKeyword(QStringLiteral("desktop release"));
    QCOMPARE(sel.status, KeywordStatus::AllActive);
    QCOMPARE(sel.primaryKeyword, QStringLiteral("desktop"));
    QVERIFY(sel.keyword.isEmpty());
}

void tst_KadSearchManager::selectKeyword_tooShort()
{
    const auto sel = SearchManager::selectKeyword(QStringLiteral("ab cd"));
    QCOMPARE(sel.status, KeywordStatus::TooShort);
    QVERIFY(sel.keyword.isEmpty());
    QVERIFY(sel.primaryKeyword.isEmpty());
}

void tst_KadSearchManager::prepareFindKeywords_fallbackTarget()
{
    startKeywordSearch(QStringLiteral("ubuntu"));

    // Without a keyword hint prepareFindKeywords selects one itself
    auto* search = SearchManager::prepareFindKeywords(
        QStringLiteral("ubuntu server"), 0, nullptr);
    QVERIFY(search != nullptr);

    UInt128 expected;
    getKeywordHash(QStringLiteral("server"), expected);
    QCOMPARE(search->getTarget(), expected);
    QVERIFY(SearchManager::startSearch(search));
}

void tst_KadSearchManager::findNodeFWCheckUDP_onlyOneSearch()
{
    // The FW-check target is random, so alreadySearchingFor() cannot dedupe it;
    // repeated calls (the "Recheck Firewall" button) must not stack up lookups.
    QVERIFY(!SearchManager::isNodeFWCheckUDPSearchActive());

    for (int i = 0; i < 3; ++i)
        QVERIFY(SearchManager::findNodeFWCheckUDP());

    QCOMPARE(countFWCheckSearches(), 1);
    QVERIFY(SearchManager::isNodeFWCheckUDPSearchActive());
}

void tst_KadSearchManager::cancelNodeFWCheckUDPSearch_removesAll()
{
    // Plant two FW-check searches directly, bypassing the cancel-first in
    // findNodeFWCheckUDP(), plus an unrelated search that must survive.
    UInt128 fwTarget1(uint32{600});
    UInt128 fwTarget2(uint32{601});
    UInt128 nodeTarget(uint32{602});
    QVERIFY(SearchManager::prepareLookup(SearchType::NodeFwCheckUDP, true, fwTarget1));
    QVERIFY(SearchManager::prepareLookup(SearchType::NodeFwCheckUDP, true, fwTarget2));
    QVERIFY(SearchManager::prepareLookup(SearchType::Node, true, nodeTarget));
    QCOMPARE(countFWCheckSearches(), 2);

    SearchManager::cancelNodeFWCheckUDPSearch();

    QCOMPARE(countFWCheckSearches(), 0);
    QVERIFY(!SearchManager::isNodeFWCheckUDPSearchActive());
    QVERIFY(SearchManager::alreadySearchingFor(nodeTarget));
}

// MFC CSearch::~CSearch (Search.cpp:130-134) hands the part file back when a source
// search dies. Without it the file keeps a search ID that refers to nothing and
// PartFile::process()'s `if (!kadFileSearchID())` guard blocks every later search.
void tst_KadSearchManager::destroyedFileSearch_releasesPartFile()
{
    DownloadQueue dq;
    theApp.downloadQueue = &dq;

    uint8 hash[16] = {0x11, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x11};
    auto* pf = new PartFile;
    pf->setFileName(QStringLiteral("kadsearch.bin"));
    pf->setFileHash(hash);
    dq.addDownload(pf);

    auto* search = SearchManager::prepareLookup(SearchType::File, true, UInt128(hash));
    QVERIFY(search != nullptr);
    pf->setKadFileSearchID(search->getSearchID());   // what PartFile::process() does
    QVERIFY(pf->kadFileSearchID() != 0);

    SearchManager::stopSearch(pf->kadFileSearchID(), true);

    QCOMPARE(pf->kadFileSearchID(), 0U);

    dq.deleteAll();
    theApp.downloadQueue = nullptr;
}

void tst_KadSearchManager::destroyedFileSearch_allowsNextSearch()
{
    DownloadQueue dq;
    theApp.downloadQueue = &dq;

    uint8 hash[16] = {0x22, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x22};
    auto* pf = new PartFile;
    pf->setFileName(QStringLiteral("kadsearch2.bin"));
    pf->setFileHash(hash);
    dq.addDownload(pf);

    auto* first = SearchManager::prepareLookup(SearchType::File, true, UInt128(hash));
    QVERIFY(first != nullptr);
    const uint32 firstID = first->getSearchID();
    pf->setKadFileSearchID(firstID);

    // stopAllSearches() is the shutdown path; jumpStart()'s lifetime prune ends up in
    // the same destructor, so covering one covers the release for both.
    SearchManager::stopAllSearches();   // `first` is destroyed here
    QCOMPARE(pf->kadFileSearchID(), 0U);

    // The file must be able to search again — this is the regression: previously the
    // stale ID made every later re-ask a no-op for the rest of the session.
    QVERIFY(!SearchManager::alreadySearchingFor(UInt128(hash)));
    auto* second = SearchManager::prepareLookup(SearchType::File, true, UInt128(hash));
    QVERIFY(second != nullptr);
    QVERIFY(second->getSearchID() != firstID);

    SearchManager::stopAllSearches();

    dq.deleteAll();
    theApp.downloadQueue = nullptr;
}

// MFC Search.cpp:158-159 + SearchManager.cpp:181-187: nodes that report a keyword as
// overloaded are not asked to store it again until the mark runs out.
void tst_KadSearchManager::overloadedKeyword_isNotStoredAgain()
{
    eMule::testing::KadFixture kadFixture;
    QTRY_VERIFY(Kademlia::getInstanceIndexed()->isLoaded());

    const UInt128 target(uint32{0x5101});
    auto* search = SearchManager::prepareLookup(SearchType::StoreKeyword, true, target);
    QVERIFY(search != nullptr);
    SearchManager::processPublishResult(target, 60, true);
    SearchManager::stopSearch(search->getSearchID(), false);

    QVERIFY(SearchManager::prepareLookup(SearchType::StoreKeyword, false, target) == nullptr);
    // Only keyword stores are held back.
    auto* other = SearchManager::prepareLookup(SearchType::Keyword, false, target);
    QVERIFY(other != nullptr);
    delete other;

    SearchManager::stopAllSearches();
}

void tst_KadSearchManager::lightlyLoadedKeyword_isStoredAgain()
{
    eMule::testing::KadFixture kadFixture;
    QTRY_VERIFY(Kademlia::getInstanceIndexed()->isLoaded());

    const UInt128 target(uint32{0x5102});
    auto* search = SearchManager::prepareLookup(SearchType::StoreKeyword, true, target);
    QVERIFY(search != nullptr);
    SearchManager::processPublishResult(target, 20, true);
    SearchManager::stopSearch(search->getSearchID(), false);

    auto* again = SearchManager::prepareLookup(SearchType::StoreKeyword, false, target);
    QVERIFY(again != nullptr);
    delete again;

    SearchManager::stopAllSearches();
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

void tst_KadSearchManager::startKeywordSearch(const QString& expression)
{
    auto* search = SearchManager::prepareFindKeywords(expression, 0, nullptr);
    QVERIFY(search != nullptr);
    QVERIFY(SearchManager::startSearch(search));
}

int tst_KadSearchManager::countFWCheckSearches()
{
    int count = 0;
    for (const auto& [target, search] : SearchManager::getSearches()) {
        if (search->getSearchType() == SearchType::NodeFwCheckUDP)
            ++count;
    }
    return count;
}

QTEST_GUILESS_MAIN(tst_KadSearchManager)
#include "tst_KadSearchManager.moc"
