/// @file tst_KadSearch.cpp
/// @brief Tests for KadSearch.h — Kademlia search state machine.

#include "TestFixtures.h"
#include "TestHelpers.h"

#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/SharedFileList.h"
#include "kademlia/KadClientSearcher.h"
#include "kademlia/KadContact.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadUDPListener.h"
#include "kademlia/KadDefines.h"
#include "kademlia/KadLookupHistory.h"
#include "kademlia/KadNodeCensus.h"
#include "kademlia/KadSearch.h"
#include "kademlia/KadSearchDefs.h"
#include "kademlia/KadSearchManager.h"
#include "kademlia/KadUDPKey.h"
#include "kademlia/KadIO.h"
#include "kademlia/KadUInt128.h"
#include "net/Address.h"
#include "httpcache/HttpCacheOffer.h"
#include "protocol/Tag.h"
#include "app/AppContext.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"

#include <QRandomGenerator>
#include <QScopeGuard>
#include <QTest>

#include <array>
#include <map>
#include <memory>
#include <numeric>

using namespace eMule;
using namespace eMule::kad;

class tst_KadSearch : public QObject {
    Q_OBJECT

private slots:
    void cleanup();
    void publishTags_carryMediaTagsOnlyForAVersionedFile();
    void keywordPublish_splitsToFitOneDatagram();
    void keywordPublish_staysInsideTheFloodBudget();
    void construct_default();
    void setSearchType_basic();
    void addFileID_tracked();
    void getTypeName_allTypes();
    void updateNodeLoad_accumulates();
    void stopping_flag();
    void answers_countNodesNotPackets();

    // Walk and result acceptance
    void walk_goesOnUntilTheKClosestAreAsked();
    void nodeSearch_isOneRequestAndStopsOnTheFirstAnswer();
    void nodeCompleteSearch_stillWalks();
    void results_onlyFromNodesTheSearchAsked();
    void results_ignoredByStoreSearches();
    void results_carryNattOnFirewalledTypes_data();
    void results_carryNattOnFirewalledTypes();
    void responder_isSeenByTheCensus();
    void buddyAndCallbackRequests_carryACryptTarget_data();
    void buddyAndCallbackRequests_carryACryptTarget();
    void buddyAndCallbackRequests_countAsAnswers_data();
    void buddyAndCallbackRequests_countAsAnswers();
    void buddyRequest_carriesInvertedKadIdNotTheWalkTarget();
    void actionPackets_areNotCappedWhileTheSearchRuns();
    void keywordResults_ignoredOnceStoppedPastTheTotal();
    void lookup_skipsAnIpOutOfFloodBudget();
    void actionPacket_heldForAnIpOutOfFloodBudget();

    // Contact ownership (audit item #2)
    void processResponse_freesAllResultContacts();
    void processResponse_keepsResponderKeyForActionPackets();
    void processResponse_doesNotReplaceAKnownKey();
    void processResponse_doesNotKeyARoutingTableContact();
    void processResponse_freesRejectedDuplicates();

    // Source publishing (audit item #4)
    void sourceTags_publishBuddyUdpPort();
    void sourceTags_nattOnFirewalledTypesOnly();
    void sourceTags_buddyHashUsesStockByteOrder();
    void sourceTags_notFirewalledHasNoBuddyTags();
    void sourceTags_firewalledWithoutBuddyCannotPublish();
    void sourceTags_firewalledWithIPv6PublishesType7();
    void sourceTags_bpvNeedsABuddyOrIPv6();
    void pointerTags_type3WithBuddyAndNoSize();
    void pointerRecord_acceptedOnlyFromTheSamePublisher();
    void sourceTags_directCallbackSetsTheCallbackBit();
    void sourceTags_buddyBranchDoesNotClaimDirectCallback();
    void sourceTags_buddyIpTravelsInNetworkOrder();
    void sourceReachability_followsTheAppWideState();

    // HTTP Cache chunk descriptors riding the source record
    void httpCacheTags_absentWithoutChunks();
    void httpCacheTags_roundTripThroughTheKadCodec();
    void httpCacheTags_cappedAndScreened();
    void httpCacheTags_carryTheRealFileSize();

    // NodeSpecial exact-match, cancel, and jumpStart reaping
    void nodeSpecial_exactMatchNotifiesOnceAndStops();
    void nodeSpecial_cancelClearsRequesterSilently();
    void nodeSpecial_jumpStartReapsOnlyAfterFound();

private:
    void cleanupSearchManager();
    /// A started search of @p type over @p count routing-table contacts ranked 1..count
    /// by distance to the target.
    Search* startWalk(SearchType type, uint32 count);
    static uint32 walkIP(uint32 rank) { return (78u << 24) | (rank << 16) | (1u << 8) | 1u; }
    static uint16 walkPort(uint32 rank) { return static_cast<uint16>(5000 + rank); }
    static UInt128 walkTarget();
    static void respond(uint32 rank);
};

void tst_KadSearch::cleanupSearchManager()
{
    SearchManager::stopAllSearches();
}

void tst_KadSearch::cleanup()
{
    cleanupSearchManager();
}

void tst_KadSearch::construct_default()
{
    UInt128 target(uint32{42});
    auto* search = SearchManager::prepareLookup(SearchType::Node, false, target);
    QVERIFY(search != nullptr);
    QVERIFY(search->getSearchID() > 0);
    QCOMPARE(search->getSearchType(), SearchType::Node);
    QCOMPARE(search->getAnswers(), uint32{0});
    QCOMPARE(search->getKadPacketSent(), uint32{0});
    QVERIFY(!search->stopping());
    QVERIFY(search->getLookupHistory() != nullptr);
    delete search;
}

void tst_KadSearch::setSearchType_basic()
{
    UInt128 target(uint32{100});
    auto* search = SearchManager::prepareLookup(SearchType::Node, false, target);
    QVERIFY(search != nullptr);

    search->setSearchType(SearchType::Keyword);
    QCOMPARE(search->getSearchType(), SearchType::Keyword);

    search->setSearchType(SearchType::StoreFile);
    QCOMPARE(search->getSearchType(), SearchType::StoreFile);
    delete search;
}

void tst_KadSearch::addFileID_tracked()
{
    UInt128 target(uint32{200});
    auto* search = SearchManager::prepareLookup(SearchType::File, false, target);
    QVERIFY(search != nullptr);

    UInt128 fileID1(uint32{1});
    UInt128 fileID2(uint32{2});
    search->addFileID(fileID1);
    search->addFileID(fileID2);

    // No public accessor for file IDs count, but we verify it doesn't crash
    delete search;
}

void tst_KadSearch::getTypeName_allTypes()
{
    QCOMPARE(Search::getTypeName(SearchType::Node), QStringLiteral("Node"));
    QCOMPARE(Search::getTypeName(SearchType::NodeComplete), QStringLiteral("NodeComplete"));
    QCOMPARE(Search::getTypeName(SearchType::File), QStringLiteral("File"));
    QCOMPARE(Search::getTypeName(SearchType::Keyword), QStringLiteral("Keyword"));
    QCOMPARE(Search::getTypeName(SearchType::Notes), QStringLiteral("Notes"));
    QCOMPARE(Search::getTypeName(SearchType::StoreFile), QStringLiteral("StoreFile"));
    QCOMPARE(Search::getTypeName(SearchType::StoreKeyword), QStringLiteral("StoreKeyword"));
    QCOMPARE(Search::getTypeName(SearchType::StoreNotes), QStringLiteral("StoreNotes"));
    QCOMPARE(Search::getTypeName(SearchType::FindBuddy), QStringLiteral("FindBuddy"));
    QCOMPARE(Search::getTypeName(SearchType::FindSource), QStringLiteral("FindSource"));
    QCOMPARE(Search::getTypeName(SearchType::NodeSpecial), QStringLiteral("NodeSpecial"));
    QCOMPARE(Search::getTypeName(SearchType::NodeFwCheckUDP), QStringLiteral("NodeFwCheckUDP"));
}

void tst_KadSearch::updateNodeLoad_accumulates()
{
    UInt128 target(uint32{300});
    auto* search = SearchManager::prepareLookup(SearchType::Keyword, false, target);
    QVERIFY(search != nullptr);

    QCOMPARE(search->getNodeLoad(), uint32{0});

    search->updateNodeLoad(50);
    search->updateNodeLoad(70);

    // Average load: (50 + 70) / 2 = 60
    QCOMPARE(search->getNodeLoad(), uint32{60});
    QCOMPARE(search->getNodeLoadResponse(), uint32{2});
    QCOMPARE(search->getNodeLoadTotal(), uint32{120});
    delete search;
}

void tst_KadSearch::stopping_flag()
{
    UInt128 target(uint32{400});
    // Use prepareLookup without start — the search won't call go() or prepareToStop()
    auto* search = SearchManager::prepareLookup(SearchType::Node, false, target);
    QVERIFY(search != nullptr);
    QVERIFY(!search->stopping());

    // Start and then stop through SearchManager
    bool started = SearchManager::startSearch(search);
    QVERIFY(started);

    uint32 searchID = search->getSearchID();
    SearchManager::stopSearch(searchID, false);
    // After stopSearch, the search is deleted — we just verify no crash
}

// A keyword store of 120 files takes three packets per node; counting packets made
// four nodes look like the ten the store is meant to reach. MFC Search.cpp:1441-1447.
void tst_KadSearch::answers_countNodesNotPackets()
{
    UInt128 target(uint32{450});
    auto* search = SearchManager::prepareLookup(SearchType::StoreKeyword, false, target);
    QVERIFY(search != nullptr);
    for (uint32 i = 1; i <= 120; ++i)
        search->addFileID(UInt128(i));
    QVERIFY(SearchManager::startSearch(search));

    for (int i = 0; i < 3; ++i)
        SearchManager::processPublishResult(target, 0, false);
    QCOMPARE(search->getAnswers(), uint32{1});

    // Nine nodes' worth: still running.
    for (int i = 3; i < 27; ++i)
        SearchManager::processPublishResult(target, 0, false);
    QVERIFY(SearchManager::alreadySearchingFor(target));
    QCOMPARE(search->getAnswers(), uint32{9});

    // The tenth node completes the store.
    for (int i = 27; i < 30; ++i)
        SearchManager::processPublishResult(target, 0, false);
    QVERIFY(!SearchManager::alreadySearchingFor(target));
}

// ---------------------------------------------------------------------------
// Walk and result acceptance
// ---------------------------------------------------------------------------

UInt128 tst_KadSearch::walkTarget()
{
    const uint8 bytes[16] = {0x55};
    return UInt128(bytes);
}

Search* tst_KadSearch::startWalk(SearchType type, uint32 count)
{
    auto* search = SearchManager::prepareLookup(type, false, walkTarget());
    if (!search)
        return nullptr;
    search->addFileID(walkTarget());
    // Straight into the candidate map: a routing bin holds ten contacts at most.
    for (uint32 rank = 1; rank <= count; ++rank) {
        uint8 id[16] = {0x55};
        id[15] = static_cast<uint8>(rank);   // distance to the target == rank
        auto* contact = new Contact(UInt128(id), walkIP(rank), walkPort(rank), 4662,
                                    walkTarget(), KADEMLIA_VERSION, KadUDPKey(), true);
        search->m_possible[contact->getDistance()] = contact;
        search->m_deleteList.push_back(contact);
    }
    return SearchManager::startSearch(search) ? search : nullptr;
}

void tst_KadSearch::respond(uint32 rank)
{
    ContactArray none;
    SearchManager::processResponse(walkTarget(), walkIP(rank), walkPort(rank), none);
}

// A firewalled client gets no HELLO answers; the nodes that answer its lookups are
// the only ones it ever sees.
void tst_KadSearch::responder_isSeenByTheCensus()
{
    eMule::testing::KadFixture kadFixture;
    kad::KadNodeCensus census;
    theApp.kadNodeCensus = &census;
    const auto restore = qScopeGuard([] { theApp.kadNodeCensus = nullptr; });
    using Scope = kad::KadNodeCensus::Scope;

    QVERIFY(startWalk(SearchType::Keyword, 16) != nullptr);
    respond(1);
    respond(1);     // the same node again
    respond(2);
    QCOMPARE(census.contacted(Scope::Session), uint64{2});

    // An answer from an address the search never asked names nobody.
    ContactArray none;
    SearchManager::processResponse(walkTarget(), walkIP(99), walkPort(99), none);
    QCOMPARE(census.contacted(Scope::Session), uint64{2});
    QCOMPARE(census.listed(Scope::Session), uint64{0});
}

// Ten nodes answered, but one of the ten closest was never asked. The walk used to stop
// here because nothing untried was closer than the *closest* responder.
void tst_KadSearch::walk_goesOnUntilTheKClosestAreAsked()
{
    eMule::testing::KadFixture kadFixture;

    Search* search = startWalk(SearchType::Keyword, 24);
    QVERIFY(search != nullptr);
    QCOMPARE(search->m_tried.size(), std::size_t{3});      // ranks 1-3
    QCOMPARE(search->m_possible.size(), std::size_t{21});

    // Ranks 8-14 were asked early (they came from the routing table) and answer.
    for (auto it = std::next(search->m_possible.begin(), 4); search->m_tried.size() < 10; ) {
        search->m_tried[it->first] = it->second;
        it = search->m_possible.erase(it);
    }
    for (uint32 rank : {1u, 2u, 3u, 8u, 9u, 10u, 11u, 12u, 13u, 14u})
        respond(rank);
    QCOMPARE(search->m_responded.size(), std::size_t{10});
    // The answers pulled in the three best candidates (4-6); 7 is still waiting.
    QCOMPARE(search->m_tried.size(), std::size_t{13});
    QCOMPARE(search->m_possible.size(), std::size_t{11});  // ranks 7, 15-24
    QVERIFY(!search->stopping());

    search->go(1);
    QVERIFY2(!search->stopping(), "rank 7 is closer than the 10th responder");
    QCOMPARE(search->m_tried.size(), std::size_t{14});
    QCOMPARE(search->m_possible.size(), std::size_t{10});

    // Now the ten closest have all answered: nothing left that could improve on them.
    // The walk still goes on through farther nodes, in case those ten are one cluster.
    for (uint32 rank : {4u, 5u, 6u, 7u})
        respond(rank);
    while (search->m_tried.size() < kSearchMinContacts) {
        const std::size_t before = search->m_tried.size();
        search->go(1);
        QVERIFY2(!search->stopping(), "fewer than kSearchMinContacts asked");
        QCOMPARE(search->m_tried.size(), before + 1);
    }
    search->go(1);
    QVERIFY(search->stopping());
    // 14 were asked before the ten closest had answered.
    QCOMPARE(search->m_tried.size(), std::max(std::size_t{14}, std::size_t{kSearchMinContacts}));

    SearchManager::stopAllSearches();
}

// A bucket refresh is one request and ends on the first answer; it used to walk like
// any other lookup.
void tst_KadSearch::nodeSearch_isOneRequestAndStopsOnTheFirstAnswer()
{
    eMule::testing::KadFixture kadFixture;

    Search* search = startWalk(SearchType::Node, 16);
    QVERIFY(search != nullptr);
    QCOMPARE(search->m_tried.size(), std::size_t{1});
    QCOMPARE(search->m_possible.size(), std::size_t{15});

    respond(1);
    QCOMPARE(search->getAnswers(), uint32{1});
    QVERIFY(search->m_possible.empty());
    QCOMPARE(search->m_tried.size(), std::size_t{1});
    QVERIFY(!search->stopping());

    search->m_lastResponse -= 60;   // past the jump-start cooldown
    search->jumpStart();
    QVERIFY(search->stopping());
    QCOMPARE(search->m_tried.size(), std::size_t{1});

    SearchManager::stopAllSearches();
}

void tst_KadSearch::nodeCompleteSearch_stillWalks()
{
    eMule::testing::KadFixture kadFixture;

    Search* search = startWalk(SearchType::NodeComplete, 16);
    QVERIFY(search != nullptr);
    QCOMPARE(search->m_tried.size(), std::size_t{3});

    respond(1);
    QVERIFY(!search->m_possible.empty());

    SearchManager::stopAllSearches();
}

namespace {

/// KADEMLIA2_SEARCH_RES carrying one plain source for @p target.
QByteArray sourceResult(const UInt128& target, uint32 type = 1, uint32 natt = 0)
{
    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_SEARCH_RES);
    io::writeUInt128(io, UInt128(uint32{0x5E4D}));
    io::writeUInt128(io, target);
    io.writeUInt16(1);
    io::writeUInt128(io, UInt128(uint32{0xC11E47}));
    TagList tags;
    tags.emplace_back(FT_SOURCETYPE, type);
    tags.emplace_back(FT_SOURCEIP, uint32{0x50010203});
    tags.emplace_back(FT_SOURCEPORT, uint32{4662});
    if (type == 6)
        tags.emplace_back(FT_ENCRYPTION, uint32{0x09});
    if (natt != 0)
        tags.emplace_back(QByteArrayLiteral(TAG_NATT), natt);
    io::writeKadTagList(io, tags);
    return io.buffer();
}

void deliverTo(const QByteArray& packet, uint32 ip, uint16 port)
{
    Kademlia::getInstanceUDPListener()->processPacket(
        reinterpret_cast<const uint8*>(packet.constData()), static_cast<uint32>(packet.size()),
        ip, port, false, KadUDPKey(0));
}

} // namespace

// The target of a source search is the file hash, which is public: matching results on
// it alone let any host hand us sources while the search ran.
void tst_KadSearch::results_onlyFromNodesTheSearchAsked()
{
    eMule::testing::KadFixture kadFixture;
    int sources = 0;
    Kademlia::setKadSourceResultCallback([&](const Kademlia::KadSourceResult&) { ++sources; });

    Search* search = startWalk(SearchType::File, 3);
    QVERIFY(search != nullptr);
    respond(1);
    search->m_storeSent[search->m_tried.begin()->first] = true;   // source request sent to rank 1
    QVERIFY(search->sentActionTo(walkIP(1), walkPort(1)));
    QVERIFY(!search->sentActionTo(walkIP(2), walkPort(2)));   // asked for nodes only

    const QByteArray packet = sourceResult(walkTarget());
    deliverTo(packet, 0x51020304, 4672);              // a stranger
    deliverTo(packet, walkIP(2), walkPort(2));        // in the walk, not asked for sources
    deliverTo(packet, walkIP(1), walkPort(1) + 1);    // right address, wrong port
    QCOMPARE(sources, 0);

    deliverTo(packet, walkIP(1), walkPort(1));
    QCOMPARE(sources, 1);

    Kademlia::setKadSourceResultCallback({});
    SearchManager::stopAllSearches();
}

// TAG_NATT reaches the download queue for the firewalled types, never for a HighID record.
void tst_KadSearch::results_carryNattOnFirewalledTypes_data()
{
    QTest::addColumn<uint32>("type");
    QTest::addColumn<uint8>("expected");
    QTest::newRow("type 1") << uint32{1} << uint8{0};
    QTest::newRow("type 3") << uint32{3} << uint8{KADNATT_QUIC};
    QTest::newRow("type 6") << uint32{6} << uint8{KADNATT_QUIC};
}

void tst_KadSearch::results_carryNattOnFirewalledTypes()
{
    QFETCH(uint32, type);
    QFETCH(uint8, expected);
    eMule::testing::KadFixture kadFixture;
    int sources = 0;
    uint8 natt = 0xFF;
    Kademlia::setKadSourceResultCallback([&](const Kademlia::KadSourceResult& r) {
        ++sources;
        natt = r.natt;
    });

    Search* search = startWalk(SearchType::File, 3);
    QVERIFY(search != nullptr);
    respond(1);
    search->m_storeSent[search->m_tried.begin()->first] = true;
    deliverTo(sourceResult(walkTarget(), type, KADNATT_QUIC), walkIP(1), walkPort(1));
    QCOMPARE(sources, 1);
    QCOMPARE(natt, expected);

    Kademlia::setKadSourceResultCallback({});
    SearchManager::stopAllSearches();
}

void tst_KadSearch::results_ignoredByStoreSearches()
{
    eMule::testing::KadFixture kadFixture;
    int sources = 0;
    Kademlia::setKadSourceResultCallback([&](const Kademlia::KadSourceResult&) { ++sources; });

    Search* search = startWalk(SearchType::StoreFile, 3);
    QVERIFY(search != nullptr);
    respond(1);
    search->m_storeSent[search->m_tried.begin()->first] = true;   // as after a store packet
    QVERIFY(search->sentActionTo(walkIP(1), walkPort(1)));

    deliverTo(sourceResult(walkTarget()), walkIP(1), walkPort(1));
    QCOMPARE(sources, 0);

    Kademlia::setKadSourceResultCallback({});
    SearchManager::stopAllSearches();
}

// ---------------------------------------------------------------------------
// Contact ownership (audit item #2)
//
// Contacts handed to a search by the UDP listener are raw pointers the search
// takes ownership of. They used to be leaked: m_deleteList existed but nothing
// ever populated it, so every response leaked one Contact per result.
// ---------------------------------------------------------------------------

namespace {

uint32 testIP(uint32 seed)
{
    // Distinct /24s so the anti-spam subnet limit doesn't reject them.
    return (77u << 24) | ((seed & 0xFF) << 16) | (1u << 8) | 1u;
}

ContactArray makeResults(const UInt128& target, uint32 count, bool sameIP = false)
{
    ContactArray results;
    for (uint32 i = 1; i <= count; ++i) {
        results.push_back(new Contact(UInt128(i * 1013u), testIP(sameIP ? 1 : i),
                                      static_cast<uint16>(4672 + i),
                                      static_cast<uint16>(4662 + i),
                                      target, KADEMLIA_VERSION, KadUDPKey(), false));
    }
    return results;
}

} // namespace

void tst_KadSearch::processResponse_freesAllResultContacts()
{
    const uint64 baseline = Contact::liveInstanceCount();

    UInt128 target(uint32{9001});
    auto* search = SearchManager::prepareLookup(SearchType::Node, false, target);
    QVERIFY(search != nullptr);
    QVERIFY(SearchManager::startSearch(search));
    const uint32 searchID = search->getSearchID();

    ContactArray results = makeResults(target, 3);
    QCOMPARE(Contact::liveInstanceCount(), baseline + 3);

    SearchManager::processResponse(target, testIP(200), 4672, results);

    // The search owns them now and must have recorded all three for deletion.
    QCOMPARE(search->deleteListSize(), std::size_t{3});
    QCOMPARE(Contact::liveInstanceCount(), baseline + 3);

    SearchManager::stopSearch(searchID, false);

    // Destroying the search must free every contact it was handed.
    QCOMPARE(Contact::liveInstanceCount(), baseline);
}

// Audit 9c: RES-learned contacts carry key 0. The responder's own sender key
// goes on our publish so it sees a valid receiver key.
void tst_KadSearch::processResponse_keepsResponderKeyForActionPackets()
{
    eMule::testing::KadFixture kadFixture;
    constexpr uint32 kOurIP = 0x0A0B0C0Du;

    std::vector<uint32> keys;
    const auto conn = QObject::connect(
        Kademlia::getInstanceUDPListener(), &KademliaUDPListener::packetToSend,
        [&](const QByteArray& data, uint32, uint16, const KadUDPKey& key, const UInt128&) {
            if (!data.isEmpty() && static_cast<uint8>(data[0]) == KADEMLIA_FINDBUDDY_REQ)
                keys.push_back(key.getKeyValue(kOurIP));
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(conn); });

    Search* search = startWalk(SearchType::FindBuddy, 3);
    QVERIFY(search != nullptr);
    ContactArray none;
    SearchManager::processResponse(walkTarget(), walkIP(1), walkPort(1), none,
                                   KadUDPKey(0xC0FFEEu, kOurIP));
    search->storePacket(false);

    QCOMPARE(keys.size(), std::size_t{1});
    QCOMPARE(keys.front(), 0xC0FFEEu);
}

void tst_KadSearch::processResponse_doesNotReplaceAKnownKey()
{
    eMule::testing::KadFixture kadFixture;
    constexpr uint32 kOurIP = 0x0A0B0C0Du;

    std::vector<uint32> keys;
    const auto conn = QObject::connect(
        Kademlia::getInstanceUDPListener(), &KademliaUDPListener::packetToSend,
        [&](const QByteArray& data, uint32, uint16, const KadUDPKey& key, const UInt128&) {
            if (!data.isEmpty() && static_cast<uint8>(data[0]) == KADEMLIA_FINDBUDDY_REQ)
                keys.push_back(key.getKeyValue(kOurIP));
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(conn); });

    Search* search = startWalk(SearchType::FindBuddy, 3);
    QVERIFY(search != nullptr);
    ContactArray none;
    SearchManager::processResponse(walkTarget(), walkIP(1), walkPort(1), none,
                                   KadUDPKey(0x1111u, kOurIP));
    SearchManager::processResponse(walkTarget(), walkIP(1), walkPort(1), none,
                                   KadUDPKey(0x2222u, kOurIP));
    search->storePacket(false);

    QCOMPARE(keys.size(), std::size_t{1});
    QCOMPARE(keys.front(), 0x1111u);
}

// A keyed routing-table contact refuses updates without that key, so a spoofed
// RES must not be able to set one on a contact the search only borrowed.
void tst_KadSearch::processResponse_doesNotKeyARoutingTableContact()
{
    eMule::testing::KadFixture kadFixture;
    constexpr uint32 kOurIP = 0x0A0B0C0Du;

    std::vector<uint32> keys;
    const auto conn = QObject::connect(
        Kademlia::getInstanceUDPListener(), &KademliaUDPListener::packetToSend,
        [&](const QByteArray& data, uint32, uint16, const KadUDPKey& key, const UInt128&) {
            if (!data.isEmpty() && static_cast<uint8>(data[0]) == KADEMLIA_FINDBUDDY_REQ)
                keys.push_back(key.getKeyValue(kOurIP));
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(conn); });

    Search* search = startWalk(SearchType::FindBuddy, 3);
    QVERIFY(search != nullptr);
    const uint32 searchID = search->getSearchID();

    // Turn rank 1 into a borrowed contact: the search no longer owns it.
    std::unique_ptr<Contact> borrowed;
    auto& owned = search->m_deleteList;
    for (auto it = owned.begin(); it != owned.end(); ++it) {
        if ((*it)->address().toUint32() == walkIP(1)) {
            borrowed.reset(*it);
            owned.erase(it);
            break;
        }
    }
    QVERIFY(borrowed != nullptr);

    ContactArray none;
    SearchManager::processResponse(walkTarget(), walkIP(1), walkPort(1), none,
                                   KadUDPKey(0xC0FFEEu, kOurIP));
    QCOMPARE(borrowed->getUDPKey().getKeyValue(kOurIP), 0u);
    search->storePacket(false);

    QCOMPARE(keys.size(), std::size_t{1});
    QCOMPARE(keys.front(), 0u);
    SearchManager::stopSearch(searchID, false);   // before the borrowed contact goes
}

void tst_KadSearch::processResponse_freesRejectedDuplicates()
{
    // Contacts rejected by the dedup / anti-spam filters are no longer deleted
    // inline — m_deleteList owns them all. Deleting inline *and* recording them
    // would be a double free; not recording them at all was the original leak.
    const uint64 baseline = Contact::liveInstanceCount();

    UInt128 target(uint32{9002});
    auto* search = SearchManager::prepareLookup(SearchType::Node, false, target);
    QVERIFY(search != nullptr);
    QVERIFY(SearchManager::startSearch(search));
    const uint32 searchID = search->getSearchID();

    // All three share one IP, so two get rejected as duplicates.
    ContactArray results = makeResults(target, 3, /*sameIP*/ true);
    QCOMPARE(Contact::liveInstanceCount(), baseline + 3);

    SearchManager::processResponse(target, testIP(200), 4672, results);
    QCOMPARE(search->deleteListSize(), std::size_t{3});

    SearchManager::stopSearch(searchID, false);
    QCOMPARE(Contact::liveInstanceCount(), baseline);
}

// ---------------------------------------------------------------------------
// Source publish tags (audit item #4)
// ---------------------------------------------------------------------------

namespace {

const Tag* findTag(const std::vector<Tag>& tags, uint8 nameId)
{
    for (const auto& t : tags)
        if (t.nameId() == nameId)
            return &t;
    return nullptr;
}

} // namespace

// FT_BUDDYHASH is text, and stock clients write it from CUInt128's raw memory: each
// 32-bit word low byte first (MFC Search.cpp:669). toHexString() is the other order,
// which only agrees for an ID whose words are byte palindromes.
void tst_KadSearch::sourceTags_buddyHashUsesStockByteOrder()
{
    const uint8 idBytes[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                               0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    const QString stock = QStringLiteral("3322110077665544BBAA9988FFEEDDCC");

    Search::SourcePublishParams p;
    p.firewalled   = true;
    p.hasBuddy     = true;
    p.buddyIP      = testIP(5);
    p.buddyUDPPort = 5555;
    p.tcpPort      = 4662;
    p.buddyHash    = UInt128(idBytes);

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);
    const Tag* buddyHash = findTag(tags, FT_BUDDYHASH);
    QVERIFY(buddyHash != nullptr);
    QVERIFY(buddyHash->isStr());
    QCOMPARE(buddyHash->strValue(), stock);

    // ...and read back it is the ID bytes the buddy compares against.
    uint8 parsed[16]{};
    QVERIFY(Search::buddyHashFromTagString(stock, parsed));
    QVERIFY(std::memcmp(parsed, idBytes, 16) == 0);

    QVERIFY(!Search::buddyHashFromTagString(QStringLiteral("nothex"), parsed));
}

void tst_KadSearch::sourceTags_publishBuddyUdpPort()
{
    // Regression: FT_SERVERPORT carried the buddy's ED2K *TCP* port. The Kad
    // buddy-callback packet is UDP, so downloaders sent it to a port nothing was
    // listening on and every callback to a firewalled source failed.
    Search::SourcePublishParams p;
    p.firewalled   = true;
    p.hasBuddy     = true;
    p.buddyIP      = testIP(5);
    p.buddyUDPPort = 5555;   // deliberately different from any TCP port
    p.tcpPort      = 4662;
    p.largeFile    = false;

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);

    const Tag* serverPort = findTag(tags, FT_SERVERPORT);
    QVERIFY(serverPort != nullptr);
    QCOMPARE(static_cast<uint16>(serverPort->intValue()), uint16{5555});

    const Tag* serverIP = findTag(tags, FT_SERVERIP);
    QVERIFY(serverIP != nullptr);
    QCOMPARE(serverIP->intValue(), p.buddyIP);

    // Source type 3 = firewalled with buddy, file <= 4GB.
    const Tag* sourceType = findTag(tags, FT_SOURCETYPE);
    QVERIFY(sourceType != nullptr);
    QCOMPARE(sourceType->intValue(), uint32{3});

    // Our own TCP port still travels as FT_SOURCEPORT and must not be confused
    // with the buddy's port.
    const Tag* sourcePort = findTag(tags, FT_SOURCEPORT);
    QVERIFY(sourcePort != nullptr);
    QCOMPARE(static_cast<uint16>(sourcePort->intValue()), uint16{4662});
}

// TAG_NATT on the firewalled records (3/5/6), never on 1/4 and never when unset.
void tst_KadSearch::sourceTags_nattOnFirewalledTypesOnly()
{
    auto natt = [](const std::vector<Tag>& tags) -> const Tag* {
        for (const auto& t : tags) {
            if (t.nameId() == 0 && t.name() == QByteArrayLiteral(TAG_NATT))
                return &t;
        }
        return nullptr;
    };
    bool canPublish = false;

    Search::SourcePublishParams direct;
    direct.firewalled = true;
    direct.directUDPCallback = true;
    direct.tcpPort = 4662;
    direct.natt = KADNATT_QUIC;
    auto tags = Search::buildSourcePublishTags(direct, canPublish);
    QVERIFY(canPublish);
    QVERIFY(natt(tags) != nullptr);
    QCOMPARE(natt(tags)->intValue(), uint32{KADNATT_QUIC});

    Search::SourcePublishParams buddy = direct;
    buddy.directUDPCallback = false;
    buddy.hasBuddy = true;
    buddy.buddyIP = testIP(5);
    buddy.buddyUDPPort = 5555;
    tags = Search::buildSourcePublishTags(buddy, canPublish);
    QCOMPARE(findTag(tags, FT_SOURCETYPE)->intValue(), uint32{3});
    QVERIFY(natt(tags) != nullptr);

    Search::SourcePublishParams open = direct;
    open.firewalled = false;
    tags = Search::buildSourcePublishTags(open, canPublish);
    QCOMPARE(findTag(tags, FT_SOURCETYPE)->intValue(), uint32{1});
    QVERIFY(natt(tags) == nullptr);

    direct.natt = 0;
    QVERIFY(natt(Search::buildSourcePublishTags(direct, canPublish)) == nullptr);
}

void tst_KadSearch::sourceReachability_followsTheAppWideState()
{
    // C27: the publish asked Kad alone. An eD2K HighID is reachable whatever Kad
    // says (MFC Search.cpp:646 uses theApp.IsFirewalled()).
    QVERIFY(Kademlia::instance() == nullptr || !Kademlia::instance()->isConnected());

    ServerList list;
    ServerConnect sc{list};
    ServerConnect* const saved = theApp.serverConnect;
    theApp.serverConnect = &sc;
    const auto restore = qScopeGuard([&] { theApp.serverConnect = saved; });

    sc.m_connected = true;
    sc.m_clientID = 0x12345678;   // HighID

    Search::SourcePublishParams high;
    high.tcpPort = 4662;
    Search::fillSourceReachability(high);
    QVERIFY(!high.firewalled);
    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(high, canPublish);
    QVERIFY(canPublish);
    const Tag* sourceType = findTag(tags, FT_SOURCETYPE);
    QVERIFY(sourceType != nullptr);
    QCOMPARE(sourceType->intValue(), uint32{1});

    // LowID, no Kad, no buddy: nothing to publish.
    sc.m_clientID = 100;
    Search::SourcePublishParams low;
    Search::fillSourceReachability(low);
    QVERIFY(low.firewalled);
    QVERIFY(!low.directUDPCallback);
    QVERIFY(!low.hasBuddy);
    canPublish = true;
    QVERIFY(Search::buildSourcePublishTags(low, canPublish).empty());
    QVERIFY(!canPublish);
}

void tst_KadSearch::sourceTags_notFirewalledHasNoBuddyTags()
{
    Search::SourcePublishParams p;
    p.firewalled = false;
    p.tcpPort    = 4662;
    p.largeFile  = true;

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);

    QVERIFY(findTag(tags, FT_SERVERIP) == nullptr);
    QVERIFY(findTag(tags, FT_SERVERPORT) == nullptr);

    // Source type 4 = reachable directly, file > 4GB.
    const Tag* sourceType = findTag(tags, FT_SOURCETYPE);
    QVERIFY(sourceType != nullptr);
    QCOMPARE(sourceType->intValue(), uint32{4});
}

void tst_KadSearch::sourceTags_firewalledWithoutBuddyCannotPublish()
{
    // Publishing a source nobody can reach is worse than publishing none.
    Search::SourcePublishParams p;
    p.firewalled        = true;
    p.directUDPCallback = false;
    p.hasBuddy          = false;

    bool canPublish = true;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(!canPublish);
    QVERIFY(tags.empty());
}

void tst_KadSearch::sourceTags_firewalledWithIPv6PublishesType7()
{
    // No IPv4 route and no buddy, but a public IPv6: type 7, route in ip6 (ipv6-spec §9.1).
    // Was type 3 w/o buddy tags, which sent unfirewalled stock peers looking up buddy 000…0.
    Search::SourcePublishParams p;
    p.firewalled   = true;
    p.tcpPort      = 4662;
    p.hasFileSize  = true;
    p.fileSize     = 12345;
    p.cryptOptions = 0x09;   // a stray callback bit must not survive
    p.natt         = KADNATT_QUIC;
    p.ipv6Hex      = QStringLiteral("20010db8000000000000000000000042");
    p.buddyIPv6Hex = QStringLiteral("20010db8000000000000000000000043");

    bool canPublish = false;
    auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);
    const Tag* sourceType = findTag(tags, FT_SOURCETYPE);
    QVERIFY(sourceType != nullptr);
    QCOMPARE(sourceType->intValue(), uint32{7});
    QVERIFY(findTag(tags, FT_SERVERIP) == nullptr);
    QVERIFY(findTag(tags, FT_SERVERPORT) == nullptr);
    QVERIFY(findTag(tags, FT_BUDDYHASH) == nullptr);
    QVERIFY(findTag(tags, FT_SOURCEPORT) != nullptr);
    QVERIFY(findTag(tags, FT_FILESIZE) != nullptr);
    const Tag* crypt = findTag(tags, FT_ENCRYPTION);
    QVERIFY(crypt != nullptr);
    QCOMPARE(crypt->intValue() & 0x08u, 0u);
    auto named = [&](const char* name) {
        return std::any_of(tags.begin(), tags.end(), [&](const Tag& t) {
            return t.nameId() == 0 && t.name() == QByteArray(name);
        });
    };
    QVERIFY(std::any_of(tags.begin(), tags.end(), [&](const Tag& t) {
        return t.name() == QByteArrayLiteral(TAG_IPV6) && t.strValue() == p.ipv6Hex;
    }));
    QVERIFY(!named(TAG_SERVINGBUDDYIPV6));
    QVERIFY(!named(TAG_NATT));

    // One value for every size
    p.largeFile = true;
    tags = Search::buildSourcePublishTags(p, canPublish);
    QCOMPARE(findTag(tags, FT_SOURCETYPE)->intValue(), uint32{7});

    // FT_FILESIZE is a MUST on 7: no size, no record
    p.hasFileSize = false;
    canPublish = true;
    QVERIFY(Search::buildSourcePublishTags(p, canPublish).empty());
    QVERIFY(!canPublish);

    // With a buddy it stays 3/5 + ip6, so legacy clients keep their route
    p.hasFileSize  = true;
    p.largeFile    = false;
    p.hasBuddy     = true;
    p.buddyIP      = testIP(5);
    p.buddyUDPPort = 5555;
    tags = Search::buildSourcePublishTags(p, canPublish);
    QCOMPARE(findTag(tags, FT_SOURCETYPE)->intValue(), uint32{3});
    QVERIFY(named(TAG_SERVINGBUDDYIPV6));
}

void tst_KadSearch::sourceTags_bpvNeedsABuddyOrIPv6()
{
    // ipv6-spec §5.6.1: no buddy, no IPv6 — nothing; a bpv-only record has no pointer yet
    Search::SourcePublishParams p;
    p.firewalled   = true;
    p.tcpPort      = 4662;
    p.hasFileSize  = true;
    p.fileSize     = 12345;
    p.pointerRoute = true;
    auto hasBpv = [](const std::vector<Tag>& tags) {
        return std::any_of(tags.begin(), tags.end(), [](const Tag& t) {
            return t.nameId() == 0 && t.name() == QByteArrayLiteral(TAG_BUDDYPOINTER)
                && t.isInt() && t.intValue() == KAD_POINTER_VERSION;
        });
    };

    bool canPublish = true;
    QVERIFY(Search::buildSourcePublishTags(p, canPublish).empty());
    QVERIFY(!canPublish);

    // IPv6: type 7 with ip6, bpv along for a pointer an earlier buddy left
    p.ipv6Hex = QStringLiteral("26064700000000000000000000000042");
    auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);
    QCOMPARE(findTag(tags, FT_SOURCETYPE)->intValue(), uint32{7});
    QVERIFY(hasBpv(tags));
    QVERIFY(findTag(tags, FT_BUDDYHASH) == nullptr);
    QVERIFY(findTag(tags, FT_SERVERIP) == nullptr);
    p.ipv6Hex.clear();

    // With a buddy: 3/5 keeps the classic route and carries bpv too
    p.hasBuddy     = true;
    p.buddyIP      = testIP(5);
    p.buddyUDPPort = 5555;
    tags = Search::buildSourcePublishTags(p, canPublish);
    QCOMPARE(findTag(tags, FT_SOURCETYPE)->intValue(), uint32{3});
    QVERIFY(hasBpv(tags));
    // No receiver key at that storer: no bpv
    p.pointerRoute = false;
    QVERIFY(!hasBpv(Search::buildSourcePublishTags(p, canPublish)));
    p.pointerRoute = true;

    // Not on 1/4 or 6: they have a route of their own
    p.directUDPCallback = true;
    QVERIFY(!hasBpv(Search::buildSourcePublishTags(p, canPublish)));
    p.firewalled = false;
    QVERIFY(!hasBpv(Search::buildSourcePublishTags(p, canPublish)));
}

void tst_KadSearch::pointerTags_type3WithBuddyAndNoSize()
{
    Search::SourcePublishParams p;
    p.firewalled   = true;
    p.tcpPort      = 4662;
    p.cryptOptions = 0x0B;   // callback bit must not travel
    QVERIFY(Search::buildPointerPublishTags(p).empty());   // no buddy, no pointer

    p.hasBuddy     = true;
    p.buddyIP      = testIP(9);
    p.buddyUDPPort = 4672;
    p.buddyHash    = UInt128(true);
    const auto tags = Search::buildPointerPublishTags(p);
    QCOMPARE(findTag(tags, FT_SOURCETYPE)->intValue(), uint32{3});
    QCOMPARE(findTag(tags, FT_SERVERIP)->intValue(), testIP(9));
    QCOMPARE(findTag(tags, FT_SERVERPORT)->intValue(), uint32{4672});
    QVERIFY(findTag(tags, FT_BUDDYHASH) != nullptr);
    QVERIFY(findTag(tags, FT_SOURCEPORT) != nullptr);
    QVERIFY(findTag(tags, FT_FILESIZE) == nullptr);
    QCOMPARE(findTag(tags, FT_ENCRYPTION)->intValue() & 0x08u, 0u);

    p.directUDPCallback = true;   // type 6 publisher needs no pointer
    QVERIFY(Search::buildPointerPublishTags(p).empty());

    // Key: bitwise NOT, an involution
    uint8 raw[16];
    for (int i = 0; i < 16; ++i)
        raw[i] = static_cast<uint8>(i * 17);
    const UInt128 id(raw);
    uint8 key[16];
    Search::pointerKey(id).toByteArray(key);
    for (int i = 0; i < 16; ++i)
        QCOMPARE(key[i], static_cast<uint8>(~raw[i]));
    QVERIFY(Search::pointerKey(Search::pointerKey(id)) == id);
}

void tst_KadSearch::pointerRecord_acceptedOnlyFromTheSamePublisher()
{
    // ipv6-spec §5.6.2: FT_SOURCEIP is stamped by the indexing node; a pointer is used
    // only when it matches the file record's — a forged one comes from another IP.
    uint8 raw[16];
    std::memset(raw, 0x5E, sizeof(raw));
    const UInt128 source(raw);
    const uint32 publisherIP = testIP(40);

    Search::SourcePublishParams p;
    p.firewalled   = true;
    p.tcpPort      = 4662;
    p.hasBuddy     = true;
    p.buddyIP      = testIP(9);
    p.buddyUDPPort = 4672;
    p.buddyHash    = UInt128(true);
    auto stamped = [&](uint32 ip) {
        TagList info = Search::buildPointerPublishTags(p);
        info.emplace_back(FT_SOURCEIP, ip);   // what the indexing node adds
        return info;
    };

    auto hit = Search::acceptPointerRecord(source, stamped(publisherIP), source, publisherIP);
    QVERIFY(hit.has_value());
    QCOMPARE(hit->buddyIP, testIP(9));
    QCOMPARE(hit->buddyPort, uint16{4672});
    QVERIFY(std::all_of(hit->buddyHash.begin(), hit->buddyHash.end(), [](uint8 b) { return b == 0xFF; }));

    // Forged: published from another IPv4
    QVERIFY(!Search::acceptPointerRecord(source, stamped(testIP(41)), source, publisherIP));
    // Another source ID at the same key
    uint8 other[16];
    std::memset(other, 0x11, sizeof(other));
    QVERIFY(!Search::acceptPointerRecord(UInt128(other), stamped(publisherIP), source, publisherIP));
    // All-zero buddy hash = no buddy (§5.2)
    p.buddyHash = UInt128(false);
    QVERIFY(!Search::acceptPointerRecord(source, stamped(publisherIP), source, publisherIP));
    p.buddyHash = UInt128(true);
    // Not type 3
    TagList wrongType = stamped(publisherIP);
    for (auto& t : wrongType)
        if (t.nameId() == FT_SOURCETYPE)
            t = Tag(FT_SOURCETYPE, uint32{7});
    QVERIFY(!Search::acceptPointerRecord(source, wrongType, source, publisherIP));
}

void tst_KadSearch::sourceTags_directCallbackSetsTheCallbackBit()
{
    // Regression: the publish path built FT_ENCRYPTION from the three crypt bits and
    // never set bit 3, so every type-6 record we published was dropped on arrival —
    // that bit is the whole of the "reach me by direct UDP callback" claim, and a
    // receiver rejects the source without it. Nothing else on a type-6 record
    // distinguishes it from an unreachable one.
    Search::SourcePublishParams p;
    p.firewalled        = true;
    p.directUDPCallback = true;
    p.tcpPort           = 4662;
    p.cryptOptions      = 0x01;   // crypt-layer supported, callback bit clear

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);

    const Tag* sourceType = findTag(tags, FT_SOURCETYPE);
    QVERIFY(sourceType != nullptr);
    QCOMPARE(sourceType->intValue(), uint32{6});

    const Tag* encryption = findTag(tags, FT_ENCRYPTION);
    QVERIFY(encryption != nullptr);
    QVERIFY((encryption->intValue() & 0x08) != 0);
    // The caller's own bits survive: the branch adds to the byte, it does not replace it.
    QVERIFY((encryption->intValue() & 0x01) != 0);

    // Type 6 carries no buddy at all — it is the alternative to having one.
    QVERIFY(findTag(tags, FT_SERVERIP) == nullptr);
    QVERIFY(findTag(tags, FT_SERVERPORT) == nullptr);
    QVERIFY(findTag(tags, FT_BUDDYHASH) == nullptr);

    // The TCP port still travels, so a downloader knows where to come back to.
    const Tag* sourcePort = findTag(tags, FT_SOURCEPORT);
    QVERIFY(sourcePort != nullptr);
    QCOMPARE(static_cast<uint16>(sourcePort->intValue()), uint16{4662});
}

void tst_KadSearch::sourceTags_buddyBranchDoesNotClaimDirectCallback()
{
    // The forced bit belongs to type 6 only. A buddy-relayed source is reached through
    // the buddy, and claiming a direct callback it cannot answer would cost every
    // downloader a UDP round trip into a hole.
    Search::SourcePublishParams p;
    p.firewalled   = true;
    p.hasBuddy     = true;
    p.buddyIP      = testIP(6);
    p.buddyUDPPort = 5555;
    p.tcpPort      = 4662;
    p.cryptOptions = 0x01;

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);

    const Tag* encryption = findTag(tags, FT_ENCRYPTION);
    QVERIFY(encryption != nullptr);
    QCOMPARE(encryption->intValue(), uint32{0x01});
}

void tst_KadSearch::sourceTags_buddyIpTravelsInNetworkOrder()
{
    // FT_SERVERIP is the one IP tag in this packet that is not host order, matching the
    // reference implementation. Asserting the exact integer rather than a round trip is
    // deliberate: a symmetric address would make a swap invisible in either direction.
    const Address buddy = Address::fromString(QStringLiteral("11.22.33.44"));
    QVERIFY(!buddy.isNull());
    QVERIFY(buddy.toNetworkUint32() != buddy.toUint32());   // asymmetric, so order shows

    Search::SourcePublishParams p;
    p.firewalled   = true;
    p.hasBuddy     = true;
    p.buddyIP      = buddy.toNetworkUint32();
    p.buddyUDPPort = 5555;
    p.tcpPort      = 4662;

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);

    const Tag* serverIP = findTag(tags, FT_SERVERIP);
    QVERIFY(serverIP != nullptr);
    QCOMPARE(serverIP->intValue(), buddy.toNetworkUint32());
    QVERIFY(Address::fromNetworkOrder(serverIP->intValue()) == buddy);
}

// ---------------------------------------------------------------------------
// HTTP Cache chunk descriptors on the source record
//
// These ride the ordinary Kad source record rather than a record of their own,
// because a storing node keys one bucket per publisher IP+port and a brand new Kad
// opcode would be dropped unread by the stock clients that do the storing. That makes
// the exact tag encoding a compatibility surface: it has to survive a round trip
// through the real Kad tag codec, and it must not disturb anything a legacy client
// reads out of the same record.
// ---------------------------------------------------------------------------

namespace {

eMule::HttpCacheOffer makeChunk(uint32 part, const QString& url, uint32 expires)
{
    eMule::HttpCacheOffer offer;
    offer.fileHash.fill(0x11);
    offer.partIndex = part;
    offer.plainLength = eMule::kHttpCachePublishPartSize;
    offer.cipherLength = eMule::kHttpCacheCipherMax;
    offer.url = url;
    offer.key = QByteArray(32, static_cast<char>(0xA0 + part));
    offer.iv = QByteArray(16, static_cast<char>(0xB0 + part));
    offer.cipherSha256 = QByteArray(32, static_cast<char>(0xC0 + part));
    offer.expiresAt = expires;
    return offer;
}

/// Put a tag list through the real Kad wire codec, which is the only way to know the
/// tags survive as the type they were written as — a BSOB in particular.
TagList reserialize(const std::vector<Tag>& tags)
{
    SafeMemFile out;
    io::writeKadTagList(out, tags);
    out.seek(0, 0);
    return io::readKadTagList(out);
}

} // namespace

void tst_KadSearch::httpCacheTags_absentWithoutChunks()
{
    Search::SourcePublishParams p;
    p.firewalled = false;
    p.tcpPort    = 4662;

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);

    // Nothing to advertise, so not a byte is spent — and a record with no chunk tags
    // is exactly what every client that does not publish them emits.
    for (const auto& tag : tags)
        QVERIFY2(!tag.name().startsWith("hc"), "chunk tags emitted with no chunks");

    uint8 fileHash[16];
    std::memset(fileHash, 0x11, sizeof fileHash);
    QVERIFY(Search::parseHttpCacheChunkTags(reserialize(tags), fileHash).empty());
}

void tst_KadSearch::httpCacheTags_roundTripThroughTheKadCodec()
{
    Search::SourcePublishParams p;
    p.firewalled = false;
    p.tcpPort    = 4662;
    p.httpCacheChunks = {
        makeChunk(0, QStringLiteral("https://cache.example.com/v1/chunks/aa11"), 1800000000),
        makeChunk(7, QStringLiteral("http://other.example.org/v1/chunks/bb22"),  1800000900),
    };

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);

    // Through the real codec, not straight back out of the vector: the key and the
    // digest travel as BSOB, which is a distinct wire type, and "it worked in memory"
    // says nothing about what a storing node hands back.
    uint8 fileHash[16];
    std::memset(fileHash, 0x11, sizeof fileHash);
    const auto chunks = Search::parseHttpCacheChunkTags(reserialize(tags), fileHash);

    QCOMPARE(chunks.size(), size_t{2});

    QCOMPARE(chunks[0].partIndex, uint32{0});
    QCOMPARE(chunks[0].url, QStringLiteral("https://cache.example.com/v1/chunks/aa11"));
    QCOMPARE(chunks[0].key, QByteArray(32, static_cast<char>(0xA0)));
    QCOMPARE(chunks[0].iv, QByteArray(16, static_cast<char>(0xB0)));
    QCOMPARE(chunks[0].cipherSha256, QByteArray(32, static_cast<char>(0xC0)));
    QCOMPARE(chunks[0].expiresAt, uint32{1800000000});

    QCOMPARE(chunks[1].partIndex, uint32{7});
    QCOMPARE(chunks[1].url, QStringLiteral("http://other.example.org/v1/chunks/bb22"));

    // The lengths are never sent — only whole parts are published, so the reader
    // derives them and a publisher has nothing to lie about.
    QCOMPARE(chunks[0].plainLength, eMule::kHttpCachePublishPartSize);
    QCOMPARE(chunks[0].cipherLength, eMule::kHttpCacheCipherMax);
    QVERIFY(chunks[0].isWellFormed());

    // The source itself is untouched: a client that knows nothing about these tags
    // still reads the record it came for.
    const Tag* sourceType = findTag(tags, FT_SOURCETYPE);
    QVERIFY(sourceType != nullptr);
    QCOMPARE(sourceType->intValue(), uint32{1});
    const Tag* sourcePort = findTag(tags, FT_SOURCEPORT);
    QVERIFY(sourcePort != nullptr);
    QCOMPARE(static_cast<uint16>(sourcePort->intValue()), uint16{4662});
}

void tst_KadSearch::httpCacheTags_cappedAndScreened()
{
    Search::SourcePublishParams p;
    p.firewalled = false;
    p.tcpPort    = 4662;

    const QString goodUrl = QStringLiteral("https://cache.example.com/v1/chunks/ok");

    // A URL past the Kad cap, a chunk that is not a whole part, and one with no stated
    // expiry are each dropped rather than published — a stored record outlives the
    // chunk, so an unbounded lifetime is the one thing that cannot be guessed.
    auto tooLongUrl = makeChunk(1, QStringLiteral("https://x.example/")
                                       + QString(KADHC_MAX_URL_LEN, QLatin1Char('u')), 1800000000);
    auto shortPart = makeChunk(2, goodUrl, 1800000000);
    shortPart.plainLength = eMule::kHttpCachePublishPartSize - 1;
    auto noExpiry = makeChunk(3, goodUrl, 0);

    p.httpCacheChunks = {tooLongUrl, shortPart, noExpiry,
                         makeChunk(4, goodUrl, 1800000000),
                         makeChunk(5, goodUrl, 1800000001),
                         makeChunk(6, goodUrl, 1800000002),
                         makeChunk(8, goodUrl, 1800000003)};

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);

    uint8 fileHash[16];
    std::memset(fileHash, 0x11, sizeof fileHash);
    const auto chunks = Search::parseHttpCacheChunkTags(reserialize(tags), fileHash);

    // Three screened out, and the remaining four capped at KADHC_MAX_CHUNKS. The cap is
    // not cosmetic: a stock node serialises one record into a 2 KB buffer and throws on
    // overflow, which aborts the serve for every result in that packet, not just ours.
    QCOMPARE(chunks.size(), size_t{KADHC_MAX_CHUNKS});
    QCOMPARE(chunks[0].partIndex, uint32{4});
    QCOMPARE(chunks[1].partIndex, uint32{5});
    QCOMPARE(chunks[2].partIndex, uint32{6});

    // And the whole record stays well under that wall.
    SafeMemFile out;
    io::writeKadTagList(out, tags);
    QVERIFY2(out.length() < 2048,
             qPrintable(QStringLiteral("record is %1 bytes; a stock node refuses at 2048")
                            .arg(out.length())));
}

void tst_KadSearch::httpCacheTags_carryTheRealFileSize()
{
    // A stored record carrying a size is only served by a stock node when the searcher
    // asked for that exact size (srchybrid/kademlia/kademlia/Indexed.cpp:728). We do
    // publish one, and that is safe only because these tags annotate our real source
    // record: the size is the file's own, so the searcher's number matches. Pinned here
    // because the day that stops being true, chunk records silently stop coming back.
    Search::SourcePublishParams p;
    p.firewalled  = false;
    p.tcpPort     = 4662;
    p.hasFileSize = true;
    p.fileSize    = 123456789;
    p.httpCacheChunks = {
        makeChunk(0, QStringLiteral("https://cache.example.com/v1/chunks/aa11"), 1800000000)};

    bool canPublish = false;
    const auto tags = Search::buildSourcePublishTags(p, canPublish);
    QVERIFY(canPublish);

    const Tag* size = findTag(tags, FT_FILESIZE);
    QVERIFY2(size != nullptr, "FT_FILESIZE dropped — chunk records would still be served "
                              "by this port's storer but filtered out by a stock one");
    QCOMPARE(size->int64Value(), p.fileSize);
}

namespace {

/// Serialized publish entries with names and hashes that pack about as badly as real ones.
std::vector<QByteArray> publishEntries(int files)
{
    std::vector<QByteArray> entries;
    QRandomGenerator rng(4711);
    for (int i = 0; i < files; ++i) {
        KnownFile file;
        uint8 hash[16];
        for (uint8& b : hash)
            b = static_cast<uint8>(rng.generate());
        file.setFileHash(hash);
        file.setFileName(QStringLiteral("Some Artist - Track %1 %2.mp3").arg(i).arg(rng.generate64(), 0, 36));
        file.setFileSize(1'000'000 + rng.bounded(90'000'000));
        SafeMemFile entry;
        UInt128 id;
        id.setValueBE(hash);
        io::writeUInt128(entry, id);
        Search::preparePacketForTags(entry, &file, KADEMLIA_VERSION);
        entries.push_back(entry.buffer());
    }
    return entries;
}

} // namespace

// #389: a batch past one datagram is split while the contact's allowance has room, and only
// if that saves it from being fragmented.
void tst_KadSearch::keywordPublish_splitsToFitOneDatagram()
{
    const UInt128 target(uint32{451});
    const auto wireSize = [&](const std::vector<QByteArray>& entries, size_t first, size_t count) {
        const auto packet = KademliaUDPListener::buildWirePacket(
            static_cast<char>(KADEMLIA2_PUBLISH_KEY_REQ)
            + Search::keywordPublishBody(target, entries, first, count));
        return size_t{packet->size} + 2;
    };

    QVERIFY(Search::splitKeywordEntries(target, {}, 3).empty());
    QCOMPARE(Search::splitKeywordEntries(target, publishEntries(1), 3), std::vector<size_t>{1});

    const auto entries = publishEntries(50);
    QVERIFY(wireSize(entries, 0, 50) > Search::kKeyPacketWireBudget);
    const auto split = Search::splitKeywordEntries(target, entries, 3);
    QVERIFY(split.size() > 1 && split.size() <= 3);
    size_t first = 0;
    for (const size_t count : split) {
        QVERIFY(wireSize(entries, first, count) <= Search::kKeyPacketWireBudget);
        first += count;
    }
    QCOMPARE(first, size_t{50});

    // No room for more packets, or too much for three: MFC's 50 a packet
    QCOMPARE(Search::splitKeywordEntries(target, entries, 1), std::vector<size_t>{50});
    QCOMPARE(Search::splitKeywordEntries(target, publishEntries(150), 3),
             (std::vector<size_t>{50, 50, 50}));
}

void tst_KadSearch::keywordPublish_staysInsideTheFloodBudget()
{
    eMule::testing::KadFixture kadFixture;
    KnownFileList known;
    SharedFileList shared(&known);
    theApp.sharedFileList = &shared;
    const auto restore = qScopeGuard([] { theApp.sharedFileList = nullptr; });

    Search* search = startWalk(SearchType::StoreKeyword, 3);
    QVERIFY(search != nullptr);
    QRandomGenerator rng(4712);
    for (int i = 0; i < 50; ++i) {
        auto* file = new KnownFile;
        uint8 hash[16];
        for (uint8& b : hash)
            b = static_cast<uint8>(rng.generate());
        file->setFileHash(hash);
        file->setFileName(QStringLiteral("Some Artist - Track %1 %2.mp3").arg(i).arg(rng.generate64(), 0, 36));
        file->setFileSize(1'000'000 + i);
        QVERIFY(known.safeAddKFile(file));
        QVERIFY(shared.safeAddKFile(file));
        UInt128 id;
        id.setValueBE(hash);
        search->addFileID(id);
    }

    auto* udp = Kademlia::getInstanceUDPListener();
    std::map<uint32, std::vector<int>> filesPerPacket;   // by contact
    const auto conn = QObject::connect(
        udp, &KademliaUDPListener::packetToSend, [&](const QByteArray& data, uint32 ip) {
            if (static_cast<uint8>(data[0]) != KADEMLIA2_PUBLISH_KEY_REQ)
                return;
            SafeMemFile in(reinterpret_cast<const uint8*>(data.constData()) + 1,
                           static_cast<uint32>(data.size() - 1));
            (void)io::readUInt128(in);
            filesPerPacket[ip].push_back(in.readUInt16());
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(conn); });

    // Rank 2 has room for one publish only
    for (int i = 0; i < 3; ++i) {
        SafeMemFile empty;
        udp->sendPacket(empty, KADEMLIA2_PUBLISH_SOURCE_REQ, walkIP(2), walkPort(2), KadUDPKey(0), nullptr);
    }
    const bool roomForOne = udp->outboundAllowed(walkIP(2), KADEMLIA2_PUBLISH_KEY_REQ,
                                                 OutboundGuard::Priority::Background, 1);
    respond(1);
    respond(2);
    search->storePacket(false);
    search->storePacket(false);

    const auto& split = filesPerPacket[walkIP(1)];
    QVERIFY(split.size() > 1 && split.size() <= 3);
    QCOMPARE(std::accumulate(split.begin(), split.end(), 0), 50);
    if (roomForOne)
        QCOMPARE(filesPerPacket[walkIP(2)], std::vector<int>{50});
    else
        QVERIFY(filesPerPacket[walkIP(2)].empty());

    SearchManager::stopAllSearches();
}

// What a keyword publish says about a file: length, bitrate, codec and the three
// texts — but only when the file carries a metadata version.
void tst_KadSearch::publishTags_carryMediaTagsOnlyForAVersionedFile()
{
    KnownFile file;
    uint8 hash[16];
    std::memset(hash, 0x3C, 16);
    file.setFileHash(hash);
    file.setFileName(QStringLiteral("holiday song.mp3"));
    file.setFileSize(5'000'000);
    file.addTagUnique(Tag(FT_MEDIA_ARTIST, QStringLiteral("Band")));
    file.addTagUnique(Tag(FT_MEDIA_ALBUM, QStringLiteral("Record")));
    file.addTagUnique(Tag(FT_MEDIA_TITLE, QStringLiteral("Song")));
    file.addTagUnique(Tag(FT_MEDIA_LENGTH, uint32{215}));
    file.addTagUnique(Tag(FT_MEDIA_BITRATE, uint32{192}));
    file.addTagUnique(Tag(FT_MEDIA_CODEC, QStringLiteral("mp3")));

    const auto published = [&file] {
        SafeMemFile packet;
        Search::preparePacketForTags(packet, &file, KADEMLIA_VERSION);
        SafeMemFile in(packet.takeBuffer());
        return io::readKadTagList(in);
    };
    const auto find = [](const std::vector<Tag>& tags, uint8 id) -> const Tag* {
        for (const Tag& tag : tags)
            if (tag.nameId() == id)
                return &tag;
        return nullptr;
    };

    // No version: the media tags are not vouched for and stay home.
    std::vector<Tag> tags = published();
    QVERIFY(find(tags, FT_FILENAME) != nullptr);
    for (uint8 id : std::initializer_list<uint8>{FT_MEDIA_ARTIST, FT_MEDIA_ALBUM, FT_MEDIA_TITLE, FT_MEDIA_LENGTH,
                     FT_MEDIA_BITRATE, FT_MEDIA_CODEC})
        QVERIFY2(find(tags, id) == nullptr, qPrintable(QString::number(id, 16)));

    file.setMetaDataVer(KnownFile::kMetaDataVer);
    tags = published();
    QCOMPARE(find(tags, FT_MEDIA_ARTIST)->strValue(), QStringLiteral("Band"));
    QCOMPARE(find(tags, FT_MEDIA_ALBUM)->strValue(), QStringLiteral("Record"));
    QCOMPARE(find(tags, FT_MEDIA_TITLE)->strValue(), QStringLiteral("Song"));
    QCOMPARE(find(tags, FT_MEDIA_LENGTH)->intValue(), uint64{215});
    QCOMPARE(find(tags, FT_MEDIA_BITRATE)->intValue(), uint64{192});
    QCOMPARE(find(tags, FT_MEDIA_CODEC)->strValue(), QStringLiteral("mp3"));
    // The extractor's own stamp never leaves known.met.
    QVERIFY(find(tags, FT_UPGRADEVER) == nullptr);
}

void tst_KadSearch::buddyAndCallbackRequests_carryACryptTarget_data()
{
    QTest::addColumn<int>("type");
    QTest::addColumn<int>("opcode");
    QTest::newRow("find buddy") << int(SearchType::FindBuddy) << int(KADEMLIA_FINDBUDDY_REQ);
    QTest::newRow("callback") << int(SearchType::FindSource) << int(KADEMLIA_CALLBACK_REQ);
}

// Without the contact's ID as crypt target the request leaves in clear whenever the
// contact has not given us a UDP key yet.
void tst_KadSearch::buddyAndCallbackRequests_carryACryptTarget()
{
    QFETCH(int, type);
    QFETCH(int, opcode);
    eMule::testing::KadFixture kadFixture;

    std::vector<UInt128> targets;
    const auto conn = QObject::connect(
        Kademlia::getInstanceUDPListener(), &KademliaUDPListener::packetToSend,
        [&](const QByteArray& data, uint32, uint16, const KadUDPKey&, const UInt128& target) {
            if (!data.isEmpty() && static_cast<uint8>(data[0]) == static_cast<uint8>(opcode))
                targets.push_back(target);
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(conn); });

    Search* search = startWalk(static_cast<SearchType>(type), 3);
    QVERIFY(search != nullptr);
    respond(1);
    search->storePacket(false);

    QCOMPARE(targets.size(), std::size_t{1});
    uint8 id[16] = {0x55};
    id[15] = 1;
    QCOMPARE(targets.front(), UInt128(id));
}

void tst_KadSearch::buddyAndCallbackRequests_countAsAnswers_data()
{
    buddyAndCallbackRequests_carryACryptTarget_data();
}

// Report #16: the Kad search list showed 0 answers for Find Buddy. MFC counts each
// sent request, the replies come by TCP.
void tst_KadSearch::buddyAndCallbackRequests_countAsAnswers()
{
    QFETCH(int, type);
    eMule::testing::KadFixture kadFixture;

    Search* search = startWalk(static_cast<SearchType>(type), 3);
    QVERIFY(search != nullptr);
    respond(1);
    QCOMPARE(search->getAnswers(), uint32{0});
    search->storePacket(false);
    QCOMPARE(search->getAnswers(), uint32{1});
}

// A buddy search may walk to a random target; the BuddyID must stay ~kadID or
// our own FINDBUDDY_RES check drops the offer.
void tst_KadSearch::buddyRequest_carriesInvertedKadIdNotTheWalkTarget()
{
    eMule::testing::KadFixture kadFixture;

    QByteArray request;
    const auto conn = QObject::connect(
        Kademlia::getInstanceUDPListener(), &KademliaUDPListener::packetToSend,
        [&](const QByteArray& data) {
            if (!data.isEmpty() && static_cast<uint8>(data[0]) == KADEMLIA_FINDBUDDY_REQ)
                request = data;
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(conn); });

    Search* search = startWalk(SearchType::FindBuddy, 3);
    QVERIFY(search != nullptr);
    respond(1);
    search->storePacket(false);

    QVERIFY(request.size() >= 1 + 16);
    SafeMemFile payload(reinterpret_cast<const uint8*>(request.constData()) + 1,
                        static_cast<uint32>(request.size() - 1));
    UInt128 expected(true);
    expected.xorWith(Kademlia::getInstancePrefs()->kadId());
    const UInt128 buddyID = io::readUInt128(payload);
    QCOMPARE(buddyID, expected);
    QVERIFY(buddyID != walkTarget());
}

// C91: MFC sends an action packet to every responder it walks past; the port
// stopped after ten.
void tst_KadSearch::actionPackets_areNotCappedWhileTheSearchRuns()
{
    eMule::testing::KadFixture kadFixture;

    int requests = 0;
    const auto conn = QObject::connect(
        Kademlia::getInstanceUDPListener(), &KademliaUDPListener::packetToSend,
        [&](const QByteArray& data) {
            if (!data.isEmpty() && static_cast<uint8>(data[0]) == KADEMLIA2_SEARCH_KEY_REQ)
                ++requests;
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(conn); });

    constexpr uint32 kNodes = 14;
    Search* search = startWalk(SearchType::Keyword, kNodes);
    QVERIFY(search != nullptr);
    // every node asked and answered
    for (const auto& [dist, contact] : search->m_possible)
        search->m_tried[dist] = contact;
    for (const auto& [dist, contact] : search->m_tried)
        search->m_responded[dist] = true;
    requests = 0;
    search->m_storeSent.clear();

    for (uint32 i = 0; i < kNodes + 2; ++i)
        search->storePacket(false);   // one per jump-start
    QCOMPARE(requests, int(kNodes));
}

// An IP that used its KADEMLIA2_REQ minute would drop the request: the walk asks the
// next node and keeps the held one for later.
void tst_KadSearch::lookup_skipsAnIpOutOfFloodBudget()
{
    eMule::testing::KadFixture kadFixture;
    auto* udp = Kademlia::getInstanceUDPListener();
    SafeMemFile empty;
    for (int i = 0; i < 9; ++i)   // MFC allows 10/min; the guard keeps a 1 s margin
        udp->sendPacket(empty, KADEMLIA2_REQ, walkIP(1), walkPort(1), KadUDPKey(), nullptr);
    QVERIFY(!udp->outboundAllowed(walkIP(1), KADEMLIA2_REQ, OutboundGuard::Priority::Foreground));

    Search* search = startWalk(SearchType::Keyword, 6);
    QVERIFY(search != nullptr);
    QCOMPARE(search->m_tried.size(), std::size_t{3});   // ranks 2-4
    QCOMPARE(search->m_possible.size(), std::size_t{3});
    QCOMPARE(search->m_possible.begin()->second->address().toUint32(), walkIP(1));
    QCOMPARE(search->m_heldLookups.size(), std::size_t{1});

    search->go(1);   // still held, rank 5 instead
    QCOMPARE(search->m_tried.size(), std::size_t{4});
    QCOMPARE(search->m_heldLookups.size(), std::size_t{1});
    SearchManager::stopAllSearches();
}

void tst_KadSearch::actionPacket_heldForAnIpOutOfFloodBudget()
{
    eMule::testing::KadFixture kadFixture;
    auto* udp = Kademlia::getInstanceUDPListener();
    SafeMemFile empty;
    udp->sendPacket(empty, KADEMLIA2_SEARCH_KEY_REQ, walkIP(1), walkPort(1), KadUDPKey(), nullptr);
    udp->sendPacket(empty, KADEMLIA2_SEARCH_KEY_REQ, walkIP(1), walkPort(1), KadUDPKey(), nullptr);

    QList<uint32> askedIPs;
    const auto conn = QObject::connect(
        udp, &KademliaUDPListener::packetToSend, [&](const QByteArray& data, uint32 ip) {
            if (!data.isEmpty() && static_cast<uint8>(data[0]) == KADEMLIA2_SEARCH_KEY_REQ)
                askedIPs.append(ip);
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(conn); });

    Search* search = startWalk(SearchType::Keyword, 4);
    QVERIFY(search != nullptr);
    for (const auto& [dist, contact] : search->m_possible)
        search->m_tried[dist] = contact;
    for (const auto& [dist, contact] : search->m_tried)
        search->m_responded[dist] = true;

    search->storePacket(false);   // rank 1 is out of SEARCH_KEY budget (3/min): rank 2 goes
    QCOMPARE(askedIPs, QList<uint32>{walkIP(2)});
    QVERIFY(search->m_storeDeferred);
    QCOMPARE(search->m_heldStores.size(), std::size_t{1});

    search->storePacket(true);
    QCOMPARE(askedIPs, (QList<uint32>{walkIP(2), walkIP(3), walkIP(4)}));
    QVERIFY(search->m_storeDeferred);   // retried by jumpStart() while stopping
    QCOMPARE(search->m_heldStores.size(), std::size_t{1});
    SearchManager::stopAllSearches();
}

// A keyword search that reached its total and is stopping takes no more results;
// one stopped early (timeout) still takes the late ones.
void tst_KadSearch::keywordResults_ignoredOnceStoppedPastTheTotal()
{
    auto* search = SearchManager::prepareLookup(SearchType::Keyword, false, UInt128(uint32{0x4B3E2}));
    QVERIFY(search != nullptr);
    const auto result = [&] {
        TagList info{Tag(uint8{FT_FILENAME}, QStringLiteral("a.iso")),
                     Tag(uint8{FT_FILESIZE}, uint32{1000})};
        search->processResult(UInt128(uint32{0xF11E}), info, 0x4E010101, 4672);
    };

    search->m_answers = kSearchKeywordTotal;
    result();   // not stopping yet: jump-start stops it on its next tick
    QCOMPARE(search->getAnswers(), kSearchKeywordTotal + 1);

    search->m_stopping = true;
    result();
    QCOMPARE(search->getAnswers(), kSearchKeywordTotal + 1);

    search->m_answers = 5;
    result();
    QCOMPARE(search->getAnswers(), uint32{6});
    delete search;
}

namespace {

class FakeClientSearcher final : public KadClientSearcher {
public:
    void kadSearchNodeIDByIPResult(KadClientSearchResult, const uchar*) override {}
    void kadSearchIPByNodeIDResult(KadClientSearchResult status, uint32 ip, uint16 port) override
    {
        ++calls;
        lastStatus = status;
        lastIP = ip;
        lastPort = port;
    }

    int calls = 0;
    KadClientSearchResult lastStatus = KadClientSearchResult::Timeout;
    uint32 lastIP = 0;
    uint16 lastPort = 0;
};

} // namespace

void tst_KadSearch::nodeSpecial_exactMatchNotifiesOnceAndStops()
{
    eMule::testing::KadFixture kadFixture;
    const UInt128 zero(uint32{0});

    // (1) Neighbor returns exact match (dist == 0): notify once and stop without auto-querying.
    Search* search = startWalk(SearchType::NodeSpecial, 6);
    QVERIFY(search != nullptr);
    FakeClientSearcher requester;
    search->setNodeSpecialSearchRequester(&requester);

    const uint32 packetsBefore = search->getKadPacketSent();
    const std::size_t triedBefore = search->m_tried.size();

    constexpr uint32 kFoundIP = 0x51020304u;
    constexpr uint16 kFoundTcpPort = 4663;
    ContactArray results;
    results.push_back(new Contact(walkTarget(), kFoundIP, 5500, kFoundTcpPort,
                                  walkTarget(), KADEMLIA_VERSION, KadUDPKey(), false));
    SearchManager::processResponse(walkTarget(), walkIP(1), walkPort(1), results);

    QCOMPARE(requester.calls, 1);
    QCOMPARE(requester.lastStatus, KadClientSearchResult::Succeeded);
    QCOMPARE(requester.lastIP, kFoundIP);
    QCOMPARE(requester.lastPort, kFoundTcpPort);
    QVERIFY(search->stopping());
    QVERIFY(search->getNodeSpecialSearchRequester() == nullptr);
    QCOMPARE(search->getKadPacketSent(), packetsBefore);
    QCOMPARE(search->m_tried.size(), triedBefore);

    SearchManager::stopAllSearches();
    QCOMPARE(requester.calls, 1);

    // (2) Stale unresponded m_tried[zero] entry: neighbor's fresh dist == 0 contact wins.
    Search* search2 = startWalk(SearchType::NodeSpecial, 6);
    QVERIFY(search2 != nullptr);
    FakeClientSearcher requester2;
    search2->setNodeSpecialSearchRequester(&requester2);
    auto* staleContact = new Contact(walkTarget(), 0x50010101u, 5501, 4662,
                                     walkTarget(), KADEMLIA_VERSION, KadUDPKey(), false);
    search2->m_tried[zero] = staleContact;
    search2->m_deleteList.push_back(staleContact);

    const uint32 packetsBefore2 = search2->getKadPacketSent();
    constexpr uint32 kFreshIP = 0x52030405u;
    constexpr uint16 kFreshTcpPort = 4664;
    ContactArray freshResults;
    freshResults.push_back(new Contact(walkTarget(), kFreshIP, 5502, kFreshTcpPort,
                                       walkTarget(), KADEMLIA_VERSION, KadUDPKey(), false));
    SearchManager::processResponse(walkTarget(), walkIP(1), walkPort(1), freshResults);

    QCOMPARE(requester2.calls, 1);
    QCOMPARE(requester2.lastStatus, KadClientSearchResult::Succeeded);
    QCOMPARE(requester2.lastIP, kFreshIP);
    QCOMPARE(requester2.lastPort, kFreshTcpPort);
    QVERIFY(search2->stopping());
    QCOMPARE(search2->getKadPacketSent(), packetsBefore2);
    SearchManager::stopAllSearches();
    QCOMPARE(requester2.calls, 1);

    // (3) Target node itself responding satisfies the lookup immediately.
    Search* search3 = startWalk(SearchType::NodeSpecial, 6);
    QVERIFY(search3 != nullptr);
    FakeClientSearcher requester3;
    search3->setNodeSpecialSearchRequester(&requester3);
    constexpr uint32 kDirectIP = 0x53040506u;
    constexpr uint16 kDirectUdpPort = 5503;
    constexpr uint16 kDirectTcpPort = 4665;
    auto* directContact = new Contact(walkTarget(), kDirectIP, kDirectUdpPort, kDirectTcpPort,
                                      walkTarget(), KADEMLIA_VERSION, KadUDPKey(), false);
    search3->m_tried[zero] = directContact;
    search3->m_deleteList.push_back(directContact);

    const uint32 packetsBefore3 = search3->getKadPacketSent();
    ContactArray empty;
    SearchManager::processResponse(walkTarget(), kDirectIP, kDirectUdpPort, empty);

    QCOMPARE(requester3.calls, 1);
    QCOMPARE(requester3.lastStatus, KadClientSearchResult::Succeeded);
    QCOMPARE(requester3.lastIP, kDirectIP);
    QCOMPARE(requester3.lastPort, kDirectTcpPort);
    QVERIFY(search3->stopping());
    QCOMPARE(search3->getKadPacketSent(), packetsBefore3);
    SearchManager::stopAllSearches();
    QCOMPARE(requester3.calls, 1);
}

void tst_KadSearch::nodeSpecial_cancelClearsRequesterSilently()
{
    eMule::testing::KadFixture kadFixture;

    FakeClientSearcher requester;
    QVERIFY(SearchManager::findNodeSpecial(walkTarget(), &requester));
    QVERIFY(SearchManager::alreadySearchingFor(walkTarget()));

    // Duplicate findNodeSpecial fails without notifying the new requester.
    FakeClientSearcher duplicate;
    QVERIFY(!SearchManager::findNodeSpecial(walkTarget(), &duplicate));
    QCOMPARE(duplicate.calls, 0);

    // Cancelling removes the search silently — no NotFound callback.
    SearchManager::cancelNodeSpecial(&requester);
    QVERIFY(!SearchManager::alreadySearchingFor(walkTarget()));
    QCOMPARE(requester.calls, 0);

    // Even when dist == 0 is already in m_responded, cancel must not fire Succeeded via prepareToStop().
    Search* search = startWalk(SearchType::NodeSpecial, 3);
    QVERIFY(search != nullptr);
    search->setNodeSpecialSearchRequester(&requester);
    const UInt128 zero(uint32{0});
    auto* exact = new Contact(walkTarget(), 0x54050607u, 5504, 4666,
                              walkTarget(), KADEMLIA_VERSION, KadUDPKey(), false);
    search->m_tried[zero] = exact;
    search->m_responded[zero] = false;
    search->m_deleteList.push_back(exact);

    SearchManager::cancelNodeSpecial(&requester);
    QVERIFY(!SearchManager::alreadySearchingFor(walkTarget()));
    QCOMPARE(requester.calls, 0);
}

void tst_KadSearch::nodeSpecial_jumpStartReapsOnlyAfterFound()
{
    eMule::testing::KadFixture kadFixture;

    Search* search = startWalk(SearchType::NodeSpecial, 6);
    QVERIFY(search != nullptr);
    FakeClientSearcher requester;
    search->setNodeSpecialSearchRequester(&requester);

    // Non-matching response: search must stay alive across jumpStart().
    respond(1);
    QCOMPARE(requester.calls, 0);
    QVERIFY(!search->stopping());

    SearchManager::jumpStart();
    QVERIFY(SearchManager::alreadySearchingFor(walkTarget()));
    QCOMPARE(requester.calls, 0);

    // Exact match found: requester notified, search stops, and next jumpStart() reaps it immediately.
    constexpr uint32 kFoundIP = 0x55060708u;
    constexpr uint16 kFoundTcpPort = 4667;
    ContactArray results;
    results.push_back(new Contact(walkTarget(), kFoundIP, 5505, kFoundTcpPort,
                                  walkTarget(), KADEMLIA_VERSION, KadUDPKey(), false));
    SearchManager::processResponse(walkTarget(), walkIP(2), walkPort(2), results);

    QCOMPARE(requester.calls, 1);
    QCOMPARE(requester.lastStatus, KadClientSearchResult::Succeeded);
    QCOMPARE(requester.lastIP, kFoundIP);
    QCOMPARE(requester.lastPort, kFoundTcpPort);
    QVERIFY(search->stopping());
    QVERIFY(SearchManager::alreadySearchingFor(walkTarget()));

    SearchManager::jumpStart();
    QVERIFY(!SearchManager::alreadySearchingFor(walkTarget()));
    QCOMPARE(requester.calls, 1);
}

QTEST_GUILESS_MAIN(tst_KadSearch)
#include "tst_KadSearch.moc"
