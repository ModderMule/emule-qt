/// @file tst_ClientList.cpp
/// @brief Tests for client/ClientList — client management, find operations, banning.

#include "TestFixtures.h"
#include "TestHelpers.h"
#include "app/AppContext.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/PartFile.h"
#include "kademlia/KadCallbackCrypt.h"
#include "kademlia/KadIncomingLog.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadIO.h"
#include "kademlia/KadPrefs.h"
#include "net/natt/KadBuddyNatPath.h"
#include "net/natt/NatRendezvous.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "utils/SafeFile.h"
#include "net/Address.h"
#include "net/ClientReqSocket.h"
#include "server/Server.h"
#include "server/ServerList.h"
#include "utils/Opcodes.h"
#include "kademlia/KadFirewallTester.h"
#include "utils/ByteOrder.h"
#include "utils/OtherFunctions.h"
#include "utils/TimeUtils.h"

#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QtEndian>

#include <cstring>
#include <vector>

Q_DECLARE_METATYPE(eMule::UpDownClient*)

using namespace eMule;

class tst_ClientList : public QObject {
    Q_OBJECT

private slots:
    void initTestCase()
    {
        qRegisterMetaType<eMule::UpDownClient*>("UpDownClient*");
    }
    void handshakeFailures_banAtTheThreshold();
    void fruitlessLedger_secondSessionInTheWindowPauses();
    void fruitlessLedger_secondPauseQuarantines();
    void fruitlessLedger_tenEventsQuarantine();
    void fruitlessLedger_productiveSessionStartsOver();
    void fruitlessLedger_isBounded();
    void handshakeFailures_neverBanAListedServer();
    void addClient_basic();
    void addClient_duplicate();
    void addClient_skipDupTest();
    void removeClient_basic();
    void removeClient_notInList();
    void isValidClient_true();
    void isValidClient_false();
    void deleteAll();
    void findByIP_single();
    void findByIP_withPort();
    void findByConnIP();
    void findByUserHash_exact();
    void findByUserHash_fallback();
    void findByIP_UDP();
    void findByServerID();
    void findByServerID_otherServerPort();
    void deadSource_lowIdPerServerPort();
    void findByUserID_KadPort();
    void findByIP_KadPort();
    void findByIP_notFound();
    void addBannedClient();
    void isBannedClient_true();
    void uploadOnlyBan_keepsDownloadSource();
    void requestBuddy_refusesFirewallCheckAndBannedNodes();
    void kadFirewallAck_oncePerAskedAddress();
    void requestTCP_reusesTheClientAndRefusesRepeats();
    void processKadList_releasesAStaleIncomingBuddy();
    void requestBuddy_dialsEveryOfferAtOnce();
    void processKadList_releasesASecondConnectedCandidate();
    void incomingBuddy_oneServedBuddyPerIP();
    void refreshServedBuddy_keepsTheSeenUdpPort();
    void requestBuddy_skipsAFailedCandidateForAnHour();
    void requestBuddy_requireCryptSearchesWithNatTOnly();
    void setBuddy_lossRearmsTheSearchWhileUdpIsUnverified();
    void infoPackets_neverReplaceAConnectedBuddy();
    void buddyPing_firstDueAfterOneInterval();
    void buddyPing_incomingLimitIndependentOfOwnSchedule();
    void incomingBuddy_pendingClaimsAreBounded();
    void callbackPacket_onlyFromBuddyToAVettedTarget();
    void callbackPacket_cryptFieldsDialWithTheHash();
    void relayBudget_callbackBucketPerRelayIP();
    void relayBudget_bytesPerBuddyInAnyMinute();
    void relayBudget_staysInsideTheRelaysWindow();
    void allowBuddyRelay_countsBytes();
    void ban_coversTheIPv6Prefix();
    void removeBannedClient();
    void bannedCount();
    void signal_clientAdded();
    void signal_clientRemoved();
    void globalDeadSourceList_initialized();

    // attachToAlreadyKnown — MFC CClientList::AttachToAlreadyKnown
    void attach_matchesByUserHash();
    void attach_matchesByAddressWithoutHash();
    void attach_noMatchReturnsNull();
    void attach_skipsTheNewClientItself();
    void attach_leavesNewClientInList();
    void attach_rehomesSocketToKnownClient();
    void attach_refusesAndBansIdentifiedImpostor();
    void attach_refusesUnidentifiedCollisionWithoutBanning();

    // Kad state machine — MFC srchybrid/ClientList.cpp:470-620
    void processKadList_clearsEveryStateWhenKadIsNotRunning();
    void processKadList_adoptsConnectedBuddyAndDropsOthers();
    void helloID_followsKadWithoutAServer();
    void process_reapsABannedClientOnceTheBanIsOver();
    void processKadList_dropsAnOpenBuddy();
    void processKadList_firewalledKeepsItsOpenBuddy();
    void processKadList_dropsTheBuddyWhenKadLosesContact();
    void processKadList_detectsBuddyLoss();
    void servedBuddies_claimsUpToTheLimit();
    void servedBuddies_neverBecomeOurBuddy();
    void servedBuddies_loweredLimitDropsTheNewest();
    void servedBuddies_droppedWhenWeNeedABuddy();
    void servedBuddies_droppedWhenKadLosesContact();
    void servedBuddies_refusedWhileWeUseABuddy();
    // OP_BUDDYCLAIM: buddy offer from ExtSX claimed over the open link
    void tcpBuddyClaim_servedOverTheOpenLink();
    void tcpBuddyClaim_answerEndsTheClaim();
    void tcpBuddyClaim_takeGatesAndTimeout();
    void relayBudget_callbackOncePerMinutePerRelayAndBuddy();
    void callbackRelay_perSenderAndBuddy();
    void servedRelay_combinedBudget();
    void silentServedBuddy_coolOff();
    void claimedBuddyLoss_isClaimedAgain();

    // The reaper and the chat state — MFC CClientList::Process()
    void process_reapsAChatterOnceTheSessionEnds();
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void fillHash(uint8* hash, uint8 pattern)
{
    std::memset(hash, pattern, 16);
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

void tst_ClientList::addClient_basic()
{
    ClientList list;
    UpDownClient client;
    list.addClient(&client);
    QCOMPARE(list.clientCount(), 1);
}

void tst_ClientList::addClient_duplicate()
{
    ClientList list;
    UpDownClient client;
    list.addClient(&client);
    list.addClient(&client);  // same pointer, should not add twice
    QCOMPARE(list.clientCount(), 1);
}

void tst_ClientList::addClient_skipDupTest()
{
    ClientList list;
    UpDownClient client;
    list.addClient(&client);
    list.addClient(&client, true);  // skipDupTest=true
    QCOMPARE(list.clientCount(), 2);
}

void tst_ClientList::removeClient_basic()
{
    ClientList list;
    UpDownClient client;
    list.addClient(&client);
    QCOMPARE(list.clientCount(), 1);
    list.removeClient(&client);
    QCOMPARE(list.clientCount(), 0);
}

void tst_ClientList::removeClient_notInList()
{
    ClientList list;
    UpDownClient client;
    list.removeClient(&client);  // should be no-op
    QCOMPARE(list.clientCount(), 0);
}

void tst_ClientList::isValidClient_true()
{
    ClientList list;
    UpDownClient client;
    list.addClient(&client);
    QVERIFY(list.isValidClient(&client));
}

void tst_ClientList::isValidClient_false()
{
    ClientList list;
    UpDownClient client;
    QVERIFY(!list.isValidClient(&client));
}

void tst_ClientList::deleteAll()
{
    ClientList list;
    UpDownClient a, b, c;
    list.addClient(&a);
    list.addClient(&b);
    list.addClient(&c);
    QCOMPARE(list.clientCount(), 3);
    list.deleteAll();
    QCOMPARE(list.clientCount(), 0);
}

void tst_ClientList::findByIP_single()
{
    ClientList list;
    UpDownClient client;
    client.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    list.addClient(&client);
    QCOMPARE(list.findByIP(0xC0A80001u), &client);
}

void tst_ClientList::findByIP_withPort()
{
    ClientList list;
    UpDownClient a, b;
    a.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    a.setUserPort(4662);
    b.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    b.setUserPort(4663);
    list.addClient(&a);
    list.addClient(&b);

    QCOMPARE(list.findByIP(0xC0A80001u, 4663), &b);
    QCOMPARE(list.findByIP(0xC0A80001u, 9999), nullptr);
}

void tst_ClientList::findByConnIP()
{
    ClientList list;
    UpDownClient client;
    client.setConnectAddress(Address::fromNetworkOrder(0xC0A80002));
    client.setUserPort(4662);
    list.addClient(&client);
    QCOMPARE(list.findByConnIP(0xC0A80002u, 4662), &client);
}

void tst_ClientList::findByUserHash_exact()
{
    ClientList list;
    UpDownClient a, b;
    uint8 hash[16];
    fillHash(hash, 0xAA);
    a.setUserHash(hash);
    a.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    a.setUserPort(4662);
    b.setUserHash(hash);
    b.setUserAddress(Address::fromNetworkOrder(0xC0A80002));
    b.setUserPort(4663);
    list.addClient(&a);
    list.addClient(&b);

    // Should find exact IP+port match
    QCOMPARE(list.findByUserHash(hash, 0xC0A80002, 4663), &b);
}

void tst_ClientList::findByUserHash_fallback()
{
    ClientList list;
    UpDownClient a;
    uint8 hash[16];
    fillHash(hash, 0xBB);
    a.setUserHash(hash);
    a.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    a.setUserPort(4662);
    list.addClient(&a);

    // No IP+port match → should fall back to hash-only
    QCOMPARE(list.findByUserHash(hash, 0xDEADBEEF, 9999), &a);
}

void tst_ClientList::findByIP_UDP()
{
    ClientList list;
    UpDownClient v4;
    const Address addr = Address::fromString(QStringLiteral("10.20.30.40"));
    v4.setUserAddress(addr);
    v4.setUDPPort(4672);
    list.addClient(&v4);

    // Deliberately non-palindromic: the old uint32 API compared network order while
    // every caller passed the host-order value out of an Endpoint, so this never matched.
    QCOMPARE(list.findByEndpoint_UDP(addr, 4672), &v4);
    QCOMPARE(list.findByEndpoint_UDP(addr, 4673), nullptr);

    // An IPv6 peer is findable at all — the uint32 form could not represent one.
    UpDownClient v6;
    const Address addr6 = Address::fromString(QStringLiteral("2001:db8::1"));
    v6.setUserAddress(addr6);
    v6.setUDPPort(4672);
    list.addClient(&v6);
    QCOMPARE(list.findByEndpoint_UDP(addr6, 4672), &v6);
    // Same port, different family — must not cross-match.
    QCOMPARE(list.findByEndpoint_UDP(addr, 4672), &v4);
}

void tst_ClientList::findByServerID()
{
    ClientList list;
    UpDownClient client;
    // Server ID search converts ED2K user ID to hybrid with ntohl
    const uint32 ed2kId = 0x0D0C0B0A;
    client.setServerAddress(Address::fromNetworkOrder(0x01020304));
    client.setUserIDHybrid(ntohl(ed2kId));
    list.addClient(&client);
    QCOMPARE(list.findByServerID(0x01020304u, ed2kId), &client);
}

void tst_ClientList::findByServerID_otherServerPort()
{
    // Two servers on one IP issue IDs independently: the port tells them apart.
    ClientList list;
    UpDownClient client;
    const uint32 ed2kId = 1234;   // a LowID: wire and hybrid form agree
    client.setServerAddress(Address::fromNetworkOrder(0x01020304u));
    client.setServerPort(4661);
    client.setUserIDHybrid(ntohl(ed2kId));
    list.addClient(&client);
    qDebug() << "input: LowID 1234 on 1.2.3.4:4661, lookup port 4661 / 4662 / any";
    QCOMPARE(list.findByServerID(0x01020304u, ed2kId, 4661), &client);
    QCOMPARE(list.findByServerID(0x01020304u, ed2kId, 4662), nullptr);
    QCOMPARE(list.findByServerID(0x01020304u, ed2kId), &client);
    list.removeClient(&client);
}

void tst_ClientList::deadSource_lowIdPerServerPort()
{
    ClientList list;
    DeadSourceKey dead;
    dead.userID = 1234;
    dead.port = 4662;
    dead.serverAddress = Address::fromHostOrder(0x0A000001);
    dead.serverPort = 4661;
    list.globalDeadSourceList.addDeadSource(dead, true);

    DeadSourceKey otherServer = dead;
    otherServer.serverPort = 4662;   // same LowID and IP, another server process
    DeadSourceKey unknownPort = dead;
    unknownPort.serverPort = 0;      // a source whose server port was never learned
    qDebug() << "input: dead LowID 1234 @10.0.0.1:4661; probes :4661 :4662 :0 ->"
             << list.globalDeadSourceList.isDeadSource(dead)
             << list.globalDeadSourceList.isDeadSource(otherServer)
             << list.globalDeadSourceList.isDeadSource(unknownPort);
    QVERIFY(list.globalDeadSourceList.isDeadSource(dead));
    QVERIFY(!list.globalDeadSourceList.isDeadSource(otherServer));
    QVERIFY(list.globalDeadSourceList.isDeadSource(unknownPort));
}

void tst_ClientList::findByUserID_KadPort()
{
    ClientList list;
    UpDownClient client;
    client.setUserIDHybrid(0x0A0B0C0D);
    client.setKadPort(4672);
    list.addClient(&client);
    QCOMPARE(list.findByUserID_KadPort(0x0A0B0C0D, 4672), &client);
}

void tst_ClientList::findByIP_KadPort()
{
    ClientList list;
    UpDownClient client;
    client.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    client.setKadPort(4672);
    list.addClient(&client);
    QCOMPARE(list.findByIP_KadPort(0xC0A80001u, 4672), &client);
}

void tst_ClientList::findByIP_notFound()
{
    ClientList list;
    UpDownClient client;
    client.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    list.addClient(&client);
    QCOMPARE(list.findByIP(0xDEADBEEFu), nullptr);
}

// MFC ClientList.cpp:700-703: a node we are running a firewall check with is no buddy.
void tst_ClientList::requestBuddy_refusesFirewallCheckAndBannedNodes()
{
    ClientList list;
    const uint8 id[16] = {0xB1};
    const uint32 checking = 0x4D020304, banned = 0x4D030405, fine = 0x4D040506;

    list.addKadFirewallRequest(qToBigEndian(checking));
    list.requestBuddy(checking, 4662, 4672, id, 0);
    QVERIFY(list.findByConnIP(qToBigEndian(checking), 4662) == nullptr);

    list.addBannedClient(Address::fromHostOrder(banned));
    list.requestBuddy(banned, 4662, 4672, id, 0);
    QVERIFY(list.findByConnIP(qToBigEndian(banned), 4662) == nullptr);

    list.requestBuddy(fine, 4662, 4672, id, 0);
    QVERIFY(list.findByConnIP(qToBigEndian(fine), 4662) != nullptr);
    list.deleteAll();
}

// aMule #2729: under "require obfuscation" a buddy only helps with NAT-T, and an offer
// we could reach only plain is ignored before the dial.
void tst_ClientList::requestBuddy_requireCryptSearchesWithNatTOnly()
{
    const bool supported = thePrefs.cryptLayerSupported(), requested = thePrefs.cryptLayerRequested();
    const bool required = thePrefs.cryptLayerRequired(), natT = thePrefs.natTraversal();
    thePrefs.setCryptLayerSupported(true);
    thePrefs.setCryptLayerRequested(true);
    thePrefs.setCryptLayerRequired(false);
    QVERIFY(kad::Kademlia::maySearchBuddy());
    thePrefs.setCryptLayerRequired(true);
    thePrefs.setNatTraversal(false);
    QVERIFY(!kad::Kademlia::maySearchBuddy());
    thePrefs.setNatTraversal(true);
    // needs a data path too: QUIC NAT-T running or the IPv6 handoff
    QCOMPARE(kad::Kademlia::maySearchBuddy(), natt::NatRendezvous::hasDataPath());

    ClientList list;
    const uint8 id[16] = {0xB2};
    const uint32 plain = 0x4D050607, crypt = 0x4D060708;
    list.requestBuddy(plain, 4662, 4672, id, 0);
    QVERIFY(list.findByConnIP(qToBigEndian(plain), 4662) == nullptr);
    list.requestBuddy(crypt, 4662, 4672, id, 0x03);
    QVERIFY(list.findByConnIP(qToBigEndian(crypt), 4662) != nullptr);
    list.deleteAll();

    thePrefs.setCryptLayerRequired(required);
    thePrefs.setCryptLayerRequested(requested);
    thePrefs.setCryptLayerSupported(supported);
    thePrefs.setNatTraversal(natT);
}

// MFC ClientList.cpp:662-692: one client per asking node, and no second check while
// the first is pending.
void tst_ClientList::requestTCP_reusesTheClientAndRefusesRepeats()
{
    ClientList list;
    const uint32 node = 0x4D060708;

    UpDownClient* first = list.requestTCP(node, 4662, 4672, nullptr, 0);
    QVERIFY(first != nullptr);
    QCOMPARE(first->kadState(), KadState::QueuedFwCheck);
    QCOMPARE(first->kadPort(), uint16{4672});
    QCOMPARE(list.clientCount(), 1);

    QVERIFY(list.requestTCP(node, 4662, 4672, nullptr, 0) == nullptr);
    QCOMPARE(list.clientCount(), 1);

    // Check done: the same client is taken again, not a new one.
    first->setKadState(KadState::None);
    QCOMPARE(list.requestTCP(node, 4662, 4672, nullptr, 0), first);
    QCOMPARE(list.clientCount(), 1);

    list.deleteAll();
}

// The buddy gates asked "UDP firewalled?", which reads open until a check proves
// otherwise, while the source publish asked for a proven open port. In between a
// node neither looked for a buddy nor published.
void tst_ClientList::setBuddy_lossRearmsTheSearchWhileUdpIsUnverified()
{
    eMule::testing::KadFixture kadFixture;   // TCP firewalled
    kad::UDPFirewallTester::reset();
    QVERIFY(!kad::UDPFirewallTester::isFirewalledUDP(true));
    QVERIFY(!kad::UDPFirewallTester::isVerified());

    ClientList list;
    UpDownClient buddy;
    list.setBuddy(&buddy, BuddyStatus::Connected);
    (void)kadFixture.kadPrefs().findBuddy();          // clear the one-shot flag
    list.setBuddy(nullptr, BuddyStatus::None);
    QVERIFY(kadFixture.kadPrefs().findBuddy());
}

// MFC sets the buddy only in ProcessKadList, and only while none is connected.
void tst_ClientList::infoPackets_neverReplaceAConnectedBuddy()
{
    ClientList list;
    theApp.clientList = &list;
    auto guard = qScopeGuard([] { theApp.clientList = nullptr; });

    UpDownClient first;
    UpDownClient second;
    list.setBuddy(&first, BuddyStatus::Connected);
    second.setKadState(KadState::ConnectedBuddy);
    second.onInfoPacketsReceived();
    QCOMPARE(list.getBuddy(), &first);

    list.setBuddy(nullptr, BuddyStatus::None);
    second.onInfoPacketsReceived();
    QCOMPARE(list.getBuddy(), &second);
    list.setBuddy(nullptr, BuddyStatus::None);
}

// As MFC a new client waits one interval. Not MFC: 4 min, not 10 (#388), and it takes a ping
// after 3.
void tst_ClientList::buddyPing_firstDueAfterOneInterval()
{
    UpDownClient client;
    QVERIFY(!client.sendBuddyPingPong());
    QVERIFY(!client.allowIncomingBuddyPingPong());
    client.setNextBuddyPingPongTime(getTickCount());
    QVERIFY(client.sendBuddyPingPong());

    // Above the receivers' 3-min limit, under a 5-min NAT timeout
    static_assert(UpDownClient::kBuddyPingIntervalMs > MIN2MS(3));
    static_assert(UpDownClient::kBuddyPingIntervalMs < MIN2MS(5));
}

// Not MFC: a ping or pong pushing our schedule no longer blocks the peer's next ping. MFC
// waits 13 min off the shared stamp, so every second 10-min ping went unanswered.
void tst_ClientList::buddyPing_incomingLimitIndependentOfOwnSchedule()
{
    UpDownClient client;
    client.setLastIncomingBuddyPingTime(getTickCount() - MIN2MS(3));
    client.setLastBuddyPingPongTime();   // a pong just arrived
    QVERIFY(client.allowIncomingBuddyPingPong());
    QVERIFY(!client.sendBuddyPingPong());

    client.setLastIncomingBuddyPingTime(getTickCount() - MIN2MS(2));
    QVERIFY2(!client.allowIncomingBuddyPingPong(), "the 3-min flood limit holds");
}

void tst_ClientList::processKadList_releasesAStaleIncomingBuddy()
{
    // Open: a node that needs a buddy itself (TCP firewalled, UDP not proven open)
    // lets every claim go at once.
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    ClientList list;
    const uint8 id[16] = {0xB2};

    QVERIFY(!list.incomingBuddy(0x4D070809, 4662, 4672, id, id).refused());
    UpDownClient* claimant = list.findByConnIP(qToBigEndian(uint32{0x4D070809}), 4662);
    QVERIFY(claimant != nullptr);

    list.processKadList();
    QCOMPARE(claimant->kadState(), KadState::IncomingBuddy);

    // Released after 5 minutes, not before
    claimant->setKadStateSince(std::time(nullptr) - 4 * 60);
    list.processKadList();
    QCOMPARE(claimant->kadState(), KadState::IncomingBuddy);

    claimant->setKadStateSince(std::time(nullptr) - 6 * 60);
    list.processKadList();
    QCOMPARE(claimant->kadState(), KadState::None);

    list.deleteAll();
}

// Not MFC: every offer is dialled when it arrives, not queued behind a slow candidate.
void tst_ClientList::requestBuddy_dialsEveryOfferAtOnce()
{
    eMule::testing::KadFixture kadFixture;
    ClientList list;
    const uint8 id[16] = {0xB3};
    const uint32 first = 0xC000020B, second = 0xC000020C;   // TEST-NET-1

    list.requestBuddy(first, 4662, 4672, id, 0);
    list.requestBuddy(second, 4662, 4672, id, 0);
    UpDownClient* a = list.findByConnIP(qToBigEndian(first), 4662);
    UpDownClient* b = list.findByConnIP(qToBigEndian(second), 4662);
    QVERIFY(a != nullptr && b != nullptr);
    QCOMPARE(a->kadState(), KadState::ConnectingBuddy);
    QCOMPARE(b->kadState(), KadState::ConnectingBuddy);
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connecting);

    // One fails, the other is still being dialled
    list.noteFailedBuddyCandidate(*a);
    a->setKadState(KadState::None);
    list.processKadList();
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connecting);
    QCOMPARE(b->kadState(), KadState::ConnectingBuddy);

    // The last one fails too
    list.noteFailedBuddyCandidate(*b);
    b->setKadState(KadState::None);
    list.processKadList();
    QCOMPARE(list.buddyStatus(), BuddyStatus::None);

    list.deleteAll();
}

// Two candidates dialled at once can both connect: the second is let go.
void tst_ClientList::processKadList_releasesASecondConnectedCandidate()
{
    eMule::testing::KadFixture kadFixture;
    ClientList list;
    const uint8 id[16] = {0xB5};

    kadFixture.kadPrefs().setLastContact();
    list.requestBuddy(0xC000020D, 4662, 4672, id, 0);
    list.requestBuddy(0xC000020E, 4662, 4672, id, 0);
    UpDownClient* a = list.findByConnIP(qToBigEndian(uint32{0xC000020D}), 4662);
    UpDownClient* b = list.findByConnIP(qToBigEndian(uint32{0xC000020E}), 4662);
    QVERIFY(a != nullptr && b != nullptr);
    a->setKadState(KadState::ConnectedBuddy);
    b->setKadState(KadState::ConnectedBuddy);
    b->setKadStateSince(a->kadStateSince() + 1);

    list.processKadList();
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connected);
    QCOMPARE(list.getBuddy(), a);
    QCOMPARE(b->kadState(), KadState::None);
    QVERIFY(!list.isFailedBuddyCandidate(0xC000020E));

    list.setBuddy(nullptr, BuddyStatus::None);
    list.deleteAll();
}

// A candidate we could not connect to is not taken again for an hour.
void tst_ClientList::requestBuddy_skipsAFailedCandidateForAnHour()
{
    eMule::testing::KadFixture kadFixture;
    ClientList list;
    const uint8 id[16] = {0xB4};
    const uint32 node = 0xC000020A;   // 192.0.2.10, TEST-NET-1

    list.requestBuddy(node, 4662, 4672, id, 0);
    UpDownClient* candidate = list.findByConnIP(qToBigEndian(node), 4662);
    QVERIFY(candidate != nullptr);
    QCOMPARE(candidate->kadState(), KadState::ConnectingBuddy);
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connecting);
    QVERIFY(!list.isFailedBuddyCandidate(node));

    // The dial failed (UpDownClient::disconnected())
    list.noteFailedBuddyCandidate(*candidate);
    candidate->setKadState(KadState::None);
    list.processKadList();
    QCOMPARE(list.buddyStatus(), BuddyStatus::None);
    QVERIFY(list.isFailedBuddyCandidate(node));

    // A new offer from it is ignored
    list.requestBuddy(node, 4662, 4672, id, 0);
    QCOMPARE(candidate->kadState(), KadState::None);

    // Other nodes are still taken
    list.requestBuddy(0x4D0A0B0D, 4662, 4672, id, 0);
    QVERIFY(list.findByConnIP(qToBigEndian(uint32{0x4D0A0B0D}), 4662) != nullptr);

    list.deleteAll();
}

void tst_ClientList::incomingBuddy_pendingClaimsAreBounded()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();

    ClientList list;
    const uint8 id[16] = {0xB3};
    const uint32 base = 0x4D080000;

    for (int i = 0; i < ClientList::kMaxPendingBuddyClaims; ++i)
        QVERIFY(!list.incomingBuddy(base + static_cast<uint32>(i) + 1, 4662, 4672, id, id).refused());
    QCOMPARE(list.pendingBuddyClaims(), ClientList::kMaxPendingBuddyClaims);

    UpDownClient* oldest = list.findByConnIP(qToBigEndian(base + 7), 4662);
    QVERIFY(oldest != nullptr);
    oldest->setKadStateSince(std::time(nullptr) - 60);

    // One more is accepted, not refused: the oldest claim makes room
    QVERIFY(!list.incomingBuddy(base + 0x1000, 4662, 4672, id, id).refused());
    QCOMPARE(list.pendingBuddyClaims(), ClientList::kMaxPendingBuddyClaims);
    QCOMPARE(oldest->kadState(), KadState::None);

    list.deleteAll();
}

void tst_ClientList::kadFirewallAck_oncePerAskedAddress()
{
    ClientList list;
    const uint32 ip = qToBigEndian(uint32{0x4D050607});
    QVERIFY(!list.takeKadFirewallAck(ip));
    list.addKadFirewallRequest(ip);
    list.addKadFirewallRequest(ip);   // asked twice is still one witness
    QVERIFY(list.takeKadFirewallAck(ip));
    QVERIFY(!list.takeKadFirewallAck(ip));
    QVERIFY(list.isKadFirewallCheckIP(ip));   // the callback is still let in

    // A new recheck: the same node vouches again, once
    list.resetKadFirewallAcks();
    QVERIFY(list.takeKadFirewallAck(ip));
    QVERIFY(!list.takeKadFirewallAck(ip));
}

// The relay takes servedBuddyLimit() (8 at the default capacity) KADEMLIA_CALLBACK_REQ per minute from one
// IP, as a token bucket. The reask relay has no per-IP rule.
void tst_ClientList::relayBudget_callbackBucketPerRelayIP()
{
    BuddyRelayBudget budget;
    const Address relay = Address::fromHostOrder(0x4D050607);
    const Address otherRelay = Address::fromHostOrder(0x4D050608);
    uint64 now = 1'000'000;

    // A fresh buddy ID each time keeps the per-buddy rule out of the picture
    uint8 id[16] = {};
    const auto callback = [&](const Address& to) {
        ++id[0];
        return budget.tryCharge(to, id, RelayRequest::KadCallback, 0, now);
    };

    for (int i = 0; i < kAssumedRelayServedBuddies; ++i)
        QVERIFY(callback(relay));
    QVERIFY(!callback(relay));
    QVERIFY(callback(otherRelay));                                       // per IP
    QVERIFY(budget.tryCharge(relay, id, RelayRequest::ReaskCallback, 50, now));   // not limited per IP

    now += 7'499;
    QVERIFY(!callback(relay));
    now += 1;               // one slot refilled; the refusals above cost nothing
    QVERIFY(callback(relay));
    QVERIFY(!callback(relay));

    now += MIN2MS(10);      // full again, never more than full
    for (int i = 0; i < kAssumedRelayServedBuddies; ++i)
        QVERIFY(callback(relay));
    QVERIFY(!callback(relay));
}

// 64 KiB relayed per served buddy in any minute, both kinds on one budget, charged at
// the relayed size (a reask in its IPv6 form).
void tst_ClientList::relayBudget_bytesPerBuddyInAnyMinute()
{
    BuddyRelayBudget budget;
    const Address relay = Address::fromHostOrder(0x4D050607);
    uint8 buddyID[16], otherID[16];
    fillHash(buddyID, 0x11);
    fillHash(otherID, 0x22);
    uint64 now = 1'000'000;

    static_assert(relayedReaskSize(kMaxReaskCallbackUdpSize, true) == 8234);
    static_assert(relayedReaskSize(kMaxReaskCallbackUdpSize, false) == 8218);

    // 7 of the largest reasks fit (57,638 B), an 8th does not
    for (int i = 0; i < 7; ++i, now += 1'000)
        QVERIFY(budget.tryCharge(relay, buddyID, RelayRequest::ReaskCallback,
                                 kMaxReaskCallbackUdpSize, now));
    QVERIFY(!budget.tryCharge(relay, buddyID, RelayRequest::ReaskCallback,
                              kMaxReaskCallbackUdpSize, now));
    QVERIFY(budget.tryCharge(relay, otherID, RelayRequest::ReaskCallback,
                             kMaxReaskCallbackUdpSize, now));                    // per buddy

    // What is left still takes small ones: 7,898 B
    QVERIFY(budget.tryCharge(relay, buddyID, RelayRequest::KadCallback, 0, now));       // 55, crypt fields
    QVERIFY(budget.tryCharge(relay, buddyID, RelayRequest::ReaskCallback, 7'837, now)); // 7,843
    QVERIFY(!budget.tryCharge(relay, buddyID, RelayRequest::ReaskCallback, 17, now));

    now = 1'000'000 + MIN2MS(1) - 1;
    QVERIFY(!budget.tryCharge(relay, buddyID, RelayRequest::ReaskCallback,
                              kMaxReaskCallbackUdpSize, now));
    now += 1;               // the first send is a minute old
    QVERIFY(budget.tryCharge(relay, buddyID, RelayRequest::ReaskCallback,
                             kMaxReaskCallbackUdpSize, now));
    QVERIFY(!budget.tryCharge(relay, buddyID, RelayRequest::ReaskCallback, 17, now));
}

// What the budget lets out must pass the relay's own counter (allowBuddyRelay(): 64 KiB
// per fixed minute), wherever that minute happens to start.
void tst_ClientList::relayBudget_staysInsideTheRelaysWindow()
{
    BuddyRelayBudget budget;
    const Address relay = Address::fromHostOrder(0x4D050607);
    uint8 buddyID[16];
    fillHash(buddyID, 0x11);

    // Ask every 100 ms for five minutes with mixed sizes, and a pause that shifts the bursts
    struct Sent { uint64 tick; uint32 bytes; };
    std::vector<Sent> sent;
    uint32 i = 0;
    for (uint64 now = 1'000'000; now < 1'000'000 + MIN2MS(5); now += 100, ++i) {
        if (now > 1'090'000 && now < 1'127'300)
            continue;
        const uint32 size = 17 + (i * 2'741) % (kMaxReaskCallbackUdpSize - 16);
        if (budget.tryCharge(relay, buddyID, RelayRequest::ReaskCallback, size, now))
            sent.push_back({now, relayedReaskSize(size, true)});
    }
    QVERIFY(sent.size() > 4 * 10);

    for (uint64 offset = 0; offset < MIN2MS(1); offset += 50) {
        uint64 windowStart = sent.front().tick - offset;
        uint32 bytes = 0;
        for (const auto& s : sent) {
            if (s.tick - windowStart >= MIN2MS(1)) {
                windowStart = s.tick;
                bytes = 0;
            }
            bytes += s.bytes;
            QVERIFY2(bytes <= kBuddyRelayBytesPerMin, "the relay would have dropped a packet");
        }
    }
}

// The relay side: 64 KiB of relayed bytes per served buddy and minute; a refusal costs nothing.
void tst_ClientList::allowBuddyRelay_countsBytes()
{
    UpDownClient buddy;
    const uint32 largest = relayedReaskSize(kMaxReaskCallbackUdpSize, false);   // 8,218
    for (int i = 0; i < 7; ++i)
        QVERIFY(buddy.allowBuddyRelay(largest));
    QVERIFY(!buddy.allowBuddyRelay(largest));                          // 65,744 > 65,536
    QVERIFY(buddy.allowBuddyRelay(kRelayedCallbackSize));
    QVERIFY(buddy.allowBuddyRelay(kBuddyRelayBytesPerMin - 7 * largest - kRelayedCallbackSize));
    QVERIFY(!buddy.allowBuddyRelay(1));

    UpDownClient other;                                                  // per served buddy
    QVERIFY(other.allowBuddyRelay(largest));
}

// OP_CALLBACK makes us dial an address taken from the packet. Its check value (our Kad
// ID inverted) and the file hash are public, so only our buddy may send it.
void tst_ClientList::callbackPacket_onlyFromBuddyToAVettedTarget()
{
    eMule::testing::KadFixture kadFixture;
    ClientList list;
    theApp.clientList = &list;
    DownloadQueue dq;
    theApp.downloadQueue = &dq;

    uint8 hash[16] = {0xCB, 1, 2, 3};
    auto* pf = new PartFile;
    pf->setFileName(QStringLiteral("callback.bin"));
    pf->setFileHash(hash);
    dq.addDownload(pf);

    const auto packet = [&](uint32 ipHost, uint16 port, const uint8* fileHash) {
        kad::UInt128 check(kadFixture.kadPrefs().kadId());
        check.xorWith(kad::UInt128(true));
        SafeMemFile io;
        kad::io::writeUInt128(io, check);
        kad::io::writeUInt128(io, kad::UInt128(fileHash));
        io.writeUInt32(ipHost);
        io.writeUInt16(port);
        return io.buffer();
    };
    const auto send = [](UpDownClient* from, const QByteArray& data) {
        from->processCallbackPacket(reinterpret_cast<const uint8*>(data.constData()),
                                    static_cast<uint32>(data.size()));
    };
    const uint32 target = 0x4D0A0B0C;   // 77.10.11.12
    const Address targetAddr = Address::fromHostOrder(target);
    const auto dialled = [&] { return !list.allowCallbackRequest(targetAddr); };

    auto* stranger = new UpDownClient();
    list.addClient(stranger);
    auto* buddy = new UpDownClient();
    buddy->setKadState(KadState::ConnectedBuddy);
    list.addClient(buddy);
    list.setBuddy(buddy, BuddyStatus::Connected);

    send(stranger, packet(target, 4662, hash));
    QVERIFY2(!dialled(), "a client that is not our buddy made us dial out");

    const uint8 unknown[16] = {0xEE};
    send(buddy, packet(target, 4662, unknown));
    QVERIFY(!dialled());

    send(buddy, packet(0xC0A80105, 4662, hash));   // 192.168.1.5
    QVERIFY(list.allowCallbackRequest(Address::fromHostOrder(0xC0A80105)));
    send(buddy, packet(target, 0, hash));
    QVERIFY(!dialled());

    list.addBannedClient(targetAddr);
    send(buddy, packet(target, 4662, hash));
    QVERIFY(!dialled());
    list.removeBannedClient(targetAddr);

    send(buddy, packet(target, 4662, hash));
    QVERIFY(dialled());

    list.setBuddy(nullptr, BuddyStatus::None);
    list.deleteAll();
    dq.deleteAll();
    theApp.downloadQueue = nullptr;
    theApp.clientList = nullptr;
}

// amule#2922: the requester's crypt fields, in OP_CALLBACK or a 0xAD reask, make us dial
// with its hash. Requiring obfuscation, a callback without them waits for the 0xAD behind a
// legacy buddy, and is not dialled behind one that relays them (bit 12).
void tst_ClientList::callbackPacket_cryptFieldsDialWithTheHash()
{
    eMule::testing::KadFixture kadFixture;
    ClientList list;
    theApp.clientList = &list;
    DownloadQueue dq;
    theApp.downloadQueue = &dq;
    const bool oldRequired = thePrefs.cryptLayerRequired();
    const auto restore = qScopeGuard([&] {
        thePrefs.setCryptLayerRequired(oldRequired);
        list.setBuddy(nullptr, BuddyStatus::None);
        list.deleteAll();
        dq.deleteAll();
        theApp.downloadQueue = nullptr;
        theApp.clientList = nullptr;
    });

    uint8 hash[16] = {0xCC, 1, 2, 3};
    auto* pf = new PartFile;
    pf->setFileName(QStringLiteral("callbackcrypt.bin"));
    pf->setFileHash(hash);
    dq.addDownload(pf);

    std::array<uint8, 16> requesterHash{};
    requesterHash.fill(0x5D);
    constexpr uint8 kOptions = 0x07;   // supports, requests, requires

    // OP_CALLBACK, with the crypt fields when asked
    const auto callback = [&](uint32 ipHost, uint16 port, bool withFields) {
        kad::UInt128 check(kadFixture.kadPrefs().kadId());
        check.xorWith(kad::UInt128(true));
        SafeMemFile io;
        kad::io::writeUInt128(io, check);
        kad::io::writeUInt128(io, kad::UInt128(hash));
        io.writeUInt32(ipHost);
        io.writeUInt16(port);
        if (withFields) {
            io.writeUInt8(kOptions);
            io.writeHash16(requesterHash.data());
        }
        return io.buffer();
    };
    // OP_REASKCALLBACKTCP with a 0xAD, as the buddy forwards it
    const auto reask = [&](uint32 ipHost, uint16 port) {
        kad::callbackcrypt::Fields f;
        f.cryptOptions = kOptions;
        f.userHash = requesterHash;
        const uint8 buddyID[16] = {};
        const auto udp = kad::callbackcrypt::buildReask(buddyID, f, hash, port);
        SafeMemFile io;
        io.writeUInt32(htonl(ipHost));   // ED2K wire order
        io.writeUInt16(4672);            // requester's UDP port
        io.write(udp.data() + 16, static_cast<qint64>(udp.size() - 16));
        return io.buffer();
    };
    auto* buddy = new UpDownClient();
    buddy->setKadState(KadState::ConnectedBuddy);
    list.addClient(buddy);
    list.setBuddy(buddy, BuddyStatus::Connected);
    const auto sendCallback = [&](const QByteArray& d) {
        buddy->processCallbackPacket(reinterpret_cast<const uint8*>(d.constData()), static_cast<uint32>(d.size()));
    };
    const auto sendReask = [&](const QByteArray& d) {
        buddy->processReaskCallbackTCP(reinterpret_cast<const uint8*>(d.constData()), static_cast<uint32>(d.size()));
    };
    const auto dialled = [&](uint32 ipHost) { return !list.allowCallbackRequest(Address::fromHostOrder(ipHost)); };
    const auto requester = [&](uint32 ipHost, uint16 port) { return list.findByConnIP(htonl(ipHost), port); };

    // Fields in OP_CALLBACK: dialled with the hash
    constexpr uint32 a = 0x4D0A0B01;
    sendCallback(callback(a, 4662, true));
    QVERIFY(dialled(a));
    QVERIFY(requester(a, 4662) && requester(a, 4662)->hasValidHash());
    QVERIFY(md4equ(requester(a, 4662)->userHash(), requesterHash.data()));
    QVERIFY(requester(a, 4662)->requiresCryptLayer());

    // Fields from a 0xAD that came first
    constexpr uint32 b = 0x4D0A0B02;
    sendReask(reask(b, 4662));
    QVERIFY(!dialled(b));   // a 0xAD alone dials nothing
    sendCallback(callback(b, 4662, false));
    QVERIFY(dialled(b));
    QVERIFY(requester(b, 4662) && md4equ(requester(b, 4662)->userHash(), requesterHash.data()));

    // We require obfuscation, legacy buddy: the callback waits for the 0xAD
    thePrefs.setCryptLayerRequired(true);
    QVERIFY(UpDownClient::weRequireCryptLayer());
    constexpr uint32 c = 0x4D0A0B03;
    sendCallback(callback(c, 4662, false));
    QVERIFY(!dialled(c));
    sendReask(reask(c, 4662));
    QVERIFY(dialled(c));
    QVERIFY(requester(c, 4662) && md4equ(requester(c, 4662)->userHash(), requesterHash.data()));

    // No 0xAD in time: no dial
    constexpr uint32 d = 0x4D0A0B04;
    sendCallback(callback(d, 4662, false));
    QVERIFY(!dialled(d));

    // A buddy with bit 12 relays the fields: none means the requester sent none
    buddy->setRelaysKadCallbackCrypt(true);
    constexpr uint32 e = 0x4D0A0B05;
    sendReask(reask(e, 4662));       // ignored behind such a buddy
    sendCallback(callback(e, 4662, false));
    QVERIFY(!dialled(e));
    sendCallback(callback(e, 4662, true));
    QVERIFY(dialled(e));

    // Not requiring: dialled plain at once. The 0xAD comes while that dial runs: it goes on,
    // the hash is for the dial after it
    thePrefs.setCryptLayerRequired(false);
    buddy->setRelaysKadCallbackCrypt(false);
    constexpr uint32 f = 0x4D0A0B06;
    sendCallback(callback(f, 4662, false));
    QVERIFY(dialled(f));
    QVERIFY(requester(f, 4662) && !requester(f, 4662)->hasValidHash());
    sendReask(reask(f, 4662));
    QVERIFY(requester(f, 4662) && !requester(f, 4662)->hasValidHash());

    // The requester takes the plain dial and closes it unanswered: dialled again with the hash
    const bool oldFilter = thePrefs.filterLANIPs();
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(oldFilter); });
    thePrefs.setFilterLANIPs(false);
    QTcpServer peer;
    QVERIFY(peer.listen(QHostAddress::LocalHost));
    constexpr uint32 g = 0x7F000001;
    std::vector<uint8> firstBytes;
    connect(&peer, &QTcpServer::newConnection, &peer, [&] {
        QTcpSocket* s = peer.nextPendingConnection();
        connect(s, &QTcpSocket::readyRead, s, [&, s] {
            firstBytes.push_back(static_cast<uint8>(s->readAll().at(0)));
            s->disconnectFromHost();
        });
    });
    sendCallback(callback(g, peer.serverPort(), false));
    sendReask(reask(g, peer.serverPort()));
    QTRY_VERIFY_WITH_TIMEOUT(firstBytes.size() >= 2, 10'000);
    QCOMPARE(firstBytes[0], uint8(OP_EDONKEYPROT));   // plain hello
    // MFC's obfuscated handshake never starts with a protocol byte
    QVERIFY(firstBytes[1] != OP_EDONKEYPROT && firstBytes[1] != OP_EMULEPROT && firstBytes[1] != OP_PACKEDPROT);
}

// A banned IPv6 peer used to be back on the next address of its own prefix.
void tst_ClientList::ban_coversTheIPv6Prefix()
{
    ClientList list;
    const auto banned = Address::fromString(QStringLiteral("2606:4700:1:2::10"));
    const auto neighbour = Address::fromString(QStringLiteral("2606:4700:1:2:ffff::99"));
    const auto elsewhere = Address::fromString(QStringLiteral("2606:4700:1:3::10"));

    list.addBannedClient(banned);
    QVERIFY(list.isBannedClient(banned));
    QVERIFY(list.isBannedClient(neighbour));
    QVERIFY(!list.isBannedClient(elsewhere));
    QCOMPARE(list.bannedCount(), 1);

    list.removeBannedClient(neighbour);
    QVERIFY(!list.isBannedClient(banned));

    // The callback rate window follows the same key.
    list.addTrackCallbackRequests(banned);
    QVERIFY(!list.allowCallbackRequest(neighbour));
    QVERIFY(list.allowCallbackRequest(elsewhere));

    // IPv4 stays exact.
    list.addBannedClient(Address::fromHostOrder(0x4D010203));
    QVERIFY(!list.isBannedClient(Address::fromHostOrder(0x4D010204)));
}

void tst_ClientList::addBannedClient()
{
    ClientList list;
    list.addBannedClient(Address::fromNetworkOrder(0xC0A80001));
    QCOMPARE(list.bannedCount(), 1);
}

void tst_ClientList::isBannedClient_true()
{
    ClientList list;
    list.addBannedClient(Address::fromNetworkOrder(0xC0A80001));
    QVERIFY(list.isBannedClient(Address::fromNetworkOrder(0xC0A80001)));
    QVERIFY(!list.isBannedClient(Address::fromNetworkOrder(0xC0A80002)));
}

void tst_ClientList::uploadOnlyBan_keepsDownloadSource()
{
    ClientList list;
    const auto addr = Address::fromNetworkOrder(0xC0A80001);
    list.addBannedClient(addr, 0, true);
    QVERIFY(!list.isBannedClient(addr));
    QVERIFY(list.isUploadBannedClient(addr));

    // A full ban wins and stays full
    list.addBannedClient(addr);
    QVERIFY(list.isBannedClient(addr));
    list.addBannedClient(addr, 0, true);
    QVERIFY(list.isBannedClient(addr));
    QVERIFY(list.isUploadBannedClient(addr));
}

void tst_ClientList::removeBannedClient()
{
    ClientList list;
    list.addBannedClient(Address::fromNetworkOrder(0xC0A80001));
    QVERIFY(list.isBannedClient(Address::fromNetworkOrder(0xC0A80001)));
    list.removeBannedClient(Address::fromNetworkOrder(0xC0A80001));
    QVERIFY(!list.isBannedClient(Address::fromNetworkOrder(0xC0A80001)));
    QCOMPARE(list.bannedCount(), 0);
}

void tst_ClientList::bannedCount()
{
    ClientList list;
    QCOMPARE(list.bannedCount(), 0);
    list.addBannedClient(Address::fromNetworkOrder(0xC0A80001));
    list.addBannedClient(Address::fromNetworkOrder(0xC0A80002));
    QCOMPARE(list.bannedCount(), 2);
    list.removeAllBannedClients();
    QCOMPARE(list.bannedCount(), 0);
}

void tst_ClientList::signal_clientAdded()
{
    ClientList list;
    UpDownClient client;
    QSignalSpy spy(&list, &ClientList::clientAdded);
    list.addClient(&client);
    QCOMPARE(spy.count(), 1);
}

void tst_ClientList::signal_clientRemoved()
{
    ClientList list;
    UpDownClient client;
    list.addClient(&client);
    QSignalSpy spy(&list, &ClientList::clientRemoved);
    list.removeClient(&client);
    QCOMPARE(spy.count(), 1);
}

void tst_ClientList::globalDeadSourceList_initialized()
{
    ClientList list;
    // The public DeadSourceList member should be usable
    DeadSourceKey key;
    key.userID = 0x01020304;
    key.port = 4662;
    list.globalDeadSourceList.addDeadSource(key, false);
    QVERIFY(list.globalDeadSourceList.isDeadSource(key));
}

// ---------------------------------------------------------------------------
// attachToAlreadyKnown
//
// These drive the matcher directly. A null `sender` exercises matching alone, which is
// why the function deliberately does not delete or de-list anything: stack-allocated
// clients stay valid and the socket-free cases need no networking at all.
// ---------------------------------------------------------------------------

void tst_ClientList::attach_matchesByUserHash()
{
    ClientList list;
    UpDownClient known, incoming;
    uint8 hash[16];
    fillHash(hash, 0xAA);

    // Same identity, different address/port — only the user hash can match these two.
    known.setUserHash(hash);
    known.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    known.setUserPort(4662);
    incoming.setUserHash(hash);
    incoming.setUserAddress(Address::fromNetworkOrder(0x0A0A0A0A));
    incoming.setUserPort(5000);

    list.addClient(&known);
    list.addClient(&incoming);

    QCOMPARE(list.attachToAlreadyKnown(&incoming, nullptr), &known);
}

void tst_ClientList::attach_matchesByAddressWithoutHash()
{
    ClientList list;
    UpDownClient known, incoming;

    // No user hashes at all, so the address/port branch is the only one that can fire.
    known.setUserAddress(Address::fromNetworkOrder(0xC0A80005));
    known.setUserPort(4662);
    incoming.setUserAddress(Address::fromNetworkOrder(0xC0A80005));
    incoming.setUserPort(4662);

    list.addClient(&known);
    list.addClient(&incoming);

    QCOMPARE(list.attachToAlreadyKnown(&incoming, nullptr), &known);
}

void tst_ClientList::attach_noMatchReturnsNull()
{
    ClientList list;
    UpDownClient known, incoming;
    uint8 hashA[16], hashB[16];
    fillHash(hashA, 0xAA);
    fillHash(hashB, 0xBB);

    known.setUserHash(hashA);
    known.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    known.setUserPort(4662);
    incoming.setUserHash(hashB);
    incoming.setUserAddress(Address::fromNetworkOrder(0x0A0A0A0A));
    incoming.setUserPort(5000);

    list.addClient(&known);
    list.addClient(&incoming);

    QCOMPARE(list.attachToAlreadyKnown(&incoming, nullptr), nullptr);
}

void tst_ClientList::attach_skipsTheNewClientItself()
{
    // handleIncomingConnection() adds the throwaway before its hello arrives, so it is
    // always in the list when we look. It must never match itself — otherwise the scan
    // would short-circuit on its own address and never reach the real client.
    ClientList list;
    UpDownClient incoming;
    uint8 hash[16];
    fillHash(hash, 0xCC);
    incoming.setUserHash(hash);
    incoming.setUserAddress(Address::fromNetworkOrder(0xC0A80009));
    incoming.setUserPort(4662);

    list.addClient(&incoming);
    QCOMPARE(list.clientCount(), 1);

    QCOMPARE(list.attachToAlreadyKnown(&incoming, nullptr), nullptr);
}

void tst_ClientList::attach_leavesNewClientInList()
{
    // Contract: unlike MFC, this never deletes or de-lists newClient — the caller does,
    // because the only production caller runs inside newClient's own signal handler.
    ClientList list;
    UpDownClient known, incoming;
    uint8 hash[16];
    fillHash(hash, 0xDD);
    known.setUserHash(hash);
    known.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    known.setUserPort(4662);
    incoming.setUserHash(hash);
    incoming.setUserAddress(Address::fromNetworkOrder(0x0A0A0A0A));
    incoming.setUserPort(5000);

    list.addClient(&known);
    list.addClient(&incoming);

    QCOMPARE(list.attachToAlreadyKnown(&incoming, nullptr), &known);
    QCOMPARE(list.clientCount(), 2);
    QVERIFY(list.isValidClient(&incoming));
}

void tst_ClientList::attach_rehomesSocketToKnownClient()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    auto* sender = new ClientReqSocket();
    sender->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(sender->waitForConnected(5000));

    ClientList list;
    UpDownClient known, incoming;
    uint8 hash[16];
    fillHash(hash, 0xEE);
    known.setUserHash(hash);
    known.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    known.setUserPort(4662);
    incoming.setUserHash(hash);
    incoming.setUserAddress(Address::fromNetworkOrder(0x0A0A0A0A));
    incoming.setUserPort(5000);
    incoming.wireIncomingSocket(sender);
    QCOMPARE(incoming.socket(), sender);

    list.addClient(&known);
    list.addClient(&incoming);

    QCOMPARE(list.attachToAlreadyKnown(&incoming, sender), &known);
    QCOMPARE(known.socket(), sender);          // the survivor now owns the connection
    QCOMPARE(incoming.socket(), nullptr);      // and the throwaway has let go

    known.setSocket(nullptr);
    sender->deleteLater();
    QCoreApplication::processEvents();
}

void tst_ClientList::attach_refusesAndBansIdentifiedImpostor()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    auto* knownSocket = new ClientReqSocket();
    knownSocket->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(knownSocket->waitForConnected(5000));
    auto* sender = new ClientReqSocket();
    sender->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(sender->waitForConnected(5000));

    ClientList list;
    theApp.clientList = &list;   // UpDownClient::ban() posts the ban through theApp

    UpDownClient known, incoming;
    uint8 hash[16];
    fillHash(hash, 0xAB);

    const uint32 knownIPNet = 0xC0A80001;
    known.setUserHash(hash);
    known.setUserAddress(Address::fromNetworkOrder(knownIPNet));
    known.setUserPort(4662);
    known.setSocket(knownSocket);

    // Secure identification pins the hash to this address, so a same-hash peer arriving
    // from anywhere else is the forger.
    ClientCredits credits(hash);
    uint8 pubKey[10];
    std::memset(pubKey, 0xBB, sizeof(pubKey));
    QVERIFY(credits.setSecureIdent(pubKey, 10));
    credits.verified(known.userAddress());
    QCOMPARE(credits.currentIdentState(known.userAddress()),
             IdentState::Identified);
    known.setCredits(&credits);

    incoming.setUserHash(hash);
    incoming.setUserAddress(Address::fromNetworkOrder(0x0A0A0A0A));
    incoming.setUserPort(5000);
    incoming.wireIncomingSocket(sender);

    list.addClient(&known);
    list.addClient(&incoming);

    QCOMPARE(list.attachToAlreadyKnown(&incoming, sender), nullptr);   // merge refused
    QCOMPARE(incoming.uploadState(), UploadState::Banned);
    QVERIFY(list.isBannedClient(incoming.connectAddress()));
    QCOMPARE(known.socket(), knownSocket);     // the identified client keeps its socket

    known.setSocket(nullptr);
    incoming.setSocket(nullptr);
    theApp.clientList = nullptr;
    knownSocket->deleteLater();
    sender->deleteLater();
    QCoreApplication::processEvents();
}

void tst_ClientList::attach_refusesUnidentifiedCollisionWithoutBanning()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    auto* knownSocket = new ClientReqSocket();
    knownSocket->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(knownSocket->waitForConnected(5000));
    auto* sender = new ClientReqSocket();
    sender->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(sender->waitForConnected(5000));

    ClientList list;
    theApp.clientList = &list;

    UpDownClient known, incoming;
    uint8 hash[16];
    fillHash(hash, 0xAC);

    // Same collision as above, but without secure identification there is no way to tell
    // which side is lying — so refuse the merge and ban nobody.
    known.setUserHash(hash);
    known.setUserAddress(Address::fromNetworkOrder(0xC0A80001));
    known.setUserPort(4662);
    known.setSocket(knownSocket);

    incoming.setUserHash(hash);
    incoming.setUserAddress(Address::fromNetworkOrder(0x0A0A0A0A));
    incoming.setUserPort(5000);
    incoming.wireIncomingSocket(sender);

    list.addClient(&known);
    list.addClient(&incoming);

    QCOMPARE(list.attachToAlreadyKnown(&incoming, sender), nullptr);
    QVERIFY(incoming.uploadState() != UploadState::Banned);
    QVERIFY(!list.isBannedClient(incoming.connectAddress()));

    known.setSocket(nullptr);
    incoming.setSocket(nullptr);
    theApp.clientList = nullptr;
    knownSocket->deleteLater();
    sender->deleteLater();
    QCoreApplication::processEvents();
}


// ===========================================================================
// Kad state machine — MFC srchybrid/ClientList.cpp:470-620
//
// The port kept every KadState and set them from the Kad handlers, but nothing ever drove
// the transitions: ClientList::process() only kept such clients alive. The buddy leg was
// therefore inert, and an established buddy link had no keep-alive.
// ===========================================================================

void tst_ClientList::processKadList_clearsEveryStateWhenKadIsNotRunning()
{
    ClientList list;

    auto* fwCheck = new UpDownClient();
    fwCheck->setKadState(KadState::QueuedFwCheck);
    list.addClient(fwCheck);

    auto* buddy = new UpDownClient();
    buddy->setKadState(KadState::ConnectedBuddy);
    list.addClient(buddy);

    // No Kad instance in this fixture, so nothing Kad-related can be pending.
    list.processKadList();

    QCOMPARE(fwCheck->kadState(), KadState::None);
    QCOMPARE(buddy->kadState(), KadState::None);
}

void tst_ClientList::processKadList_adoptsConnectedBuddyAndDropsOthers()
{
    // Kad has to be running, or the very first thing processKadList() does is clear every
    // pending Kad interaction — see the test above.
    eMule::testing::KadFixture kadFixture;
    kadFixture.kadPrefs().setLastContact();   // connected: a buddy is dropped otherwise

    ClientList list;

    auto* buddy = new UpDownClient();
    buddy->setUserAddress(Address::fromString(QStringLiteral("10.7.0.1")));
    buddy->setKadState(KadState::ConnectedBuddy);
    list.addClient(buddy);

    // A second candidate that arrived while the first was completing. One buddy at a time,
    // so this one is dropped rather than left queued behind a link we already have.
    auto* alsoWants = new UpDownClient();
    alsoWants->setUserAddress(Address::fromString(QStringLiteral("10.7.0.2")));
    alsoWants->setKadState(KadState::IncomingBuddy);
    list.addClient(alsoWants);

    list.setBuddy(buddy, BuddyStatus::Connected);
    list.processKadList();

    QCOMPARE(list.getBuddy(), buddy);
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connected);
    QCOMPARE(alsoWants->kadState(), KadState::None);
}

void tst_ClientList::helloID_followsKadWithoutAServer()
{
    // No server: the hello ID comes from Kad. 0 would read as HighID on the far side.
    QCOMPARE(theApp.getID(), 0u);
    {
        eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Firewalled);
        QCOMPARE(theApp.getID(), 0u);                 // running, not yet connected
        kadFixture.kadPrefs().setLastContact();
        QCOMPARE(theApp.getID(), 1u);
    }
    {
        eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
        kadFixture.kadPrefs().setLastContact();
        kadFixture.kadPrefs().setIPAddress(0x01020304u);
        QCOMPARE(kadFixture.kad().getIPAddress(), 0x01020304u);
        // eD2K ID form: first octet in the low byte.
        QCOMPARE(theApp.getID(), htonl(0x01020304u));
    }
}

void tst_ClientList::processKadList_dropsAnOpenBuddy()
{
    // We are reachable, so we are the relay: the buddy is the firewalled side, and one
    // that opened its port no longer needs us. MFC srchybrid/ClientList.cpp:611-618.
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();

    ClientList list;

    auto* buddy = new UpDownClient();
    buddy->setUserAddress(Address::fromString(QStringLiteral("10.7.0.3")));
    buddy->setUserIDHybrid(0x0A070003u);              // High ID
    buddy->setKadState(KadState::ConnectedBuddy);
    list.addClient(buddy);
    list.setBuddy(buddy, BuddyStatus::Connected);

    QVERIFY(!buddy->hasLowID());
    list.processKadList();

    QCOMPARE(buddy->kadState(), KadState::None);
}

void tst_ClientList::processKadList_firewalledKeepsItsOpenBuddy()
{
    // The other direction: we are firewalled (TCP and UDP), and our buddy is an open
    // node — that is what makes it a relay. Applying the "buddy must be firewalled"
    // rule here too dropped every buddy in the pass that adopted it, and the buddy
    // search restarted forever.
    eMule::testing::KadFixture kadFixture;
    kadFixture.kadPrefs().setLastContact();
    kad::UDPFirewallTester::reset();
    kad::UDPFirewallTester::debugAddUsedTestClient(0x0A000001, 4672);
    kad::UDPFirewallTester::setUDPFWCheckResult(false, false, 0x0A000001, 4672);
    kad::UDPFirewallTester::debugAddUsedTestClient(0x0A000002, 4672);
    kad::UDPFirewallTester::setUDPFWCheckResult(false, false, 0x0A000002, 4672);
    const auto resetTester = qScopeGuard([] { kad::UDPFirewallTester::reset(); });
    QVERIFY(kadFixture.kad().isFirewalled());
    QVERIFY(kad::UDPFirewallTester::isFirewalledUDP(true));

    ClientList list;

    auto* buddy = new UpDownClient();
    buddy->setUserAddress(Address::fromString(QStringLiteral("10.7.0.5")));
    buddy->setUserIDHybrid(0x0A070005u);              // High ID
    buddy->setKadState(KadState::ConnectedBuddy);
    list.addClient(buddy);
    list.setBuddy(buddy, BuddyStatus::Connected);
    QVERIFY(!buddy->hasLowID());

    list.processKadList();
    list.processKadList();

    QCOMPARE(buddy->kadState(), KadState::ConnectedBuddy);
    QCOMPARE(list.getBuddy(), buddy);
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connected);
}

void tst_ClientList::processKadList_dropsTheBuddyWhenKadLosesContact()
{
    // Running but no contact: MFC srchybrid/ClientList.cpp:620-623.
    eMule::testing::KadFixture kadFixture;
    QVERIFY(!kadFixture.kad().isConnected());

    ClientList list;

    auto* buddy = new UpDownClient();
    buddy->setUserAddress(Address::fromString(QStringLiteral("10.7.0.6")));
    buddy->setKadState(KadState::ConnectedBuddy);
    list.addClient(buddy);
    list.setBuddy(buddy, BuddyStatus::Connected);

    list.processKadList();
    QCOMPARE(buddy->kadState(), KadState::None);

    list.processKadList();
    QVERIFY(list.getBuddy() == nullptr);
}

void tst_ClientList::processKadList_detectsBuddyLoss()
{
    eMule::testing::KadFixture kadFixture;

    ClientList list;

    auto* buddy = new UpDownClient();
    buddy->setUserAddress(Address::fromString(QStringLiteral("10.7.0.4")));
    buddy->setKadState(KadState::ConnectedBuddy);
    list.addClient(buddy);
    list.setBuddy(buddy, BuddyStatus::Connected);
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connected);

    // The buddy went away. Loss is detected from the list itself, so it cannot depend on
    // whichever call site happened to clear m_buddy last.
    buddy->setKadState(KadState::None);
    list.processKadList();

    QCOMPARE(list.buddyStatus(), BuddyStatus::None);
    QVERIFY(list.getBuddy() == nullptr);
}

// ---------------------------------------------------------------------------
// Served buddies — an open node relays for several firewalled nodes (not MFC)
// ---------------------------------------------------------------------------

namespace {

/// A firewalled node whose buddy connection to us is up.
UpDownClient* addServedBuddy(ClientList& list, uint32 ipHost, uint8 idByte, std::time_t since)
{
    auto* client = new UpDownClient();
    client->setConnectAddress(Address::fromHostOrder(ipHost));
    client->setUserAddress(Address::fromHostOrder(ipHost));
    client->setUserIDHybrid(1);                       // Low ID
    const uint8 id[16] = {idByte, 0x01, 0x02, 0x03};
    client->setBuddyID(id);
    client->setServedBuddy(true);
    client->setKadState(KadState::ConnectedBuddy);
    client->setKadStateSince(since);
    list.addClient(client);
    return client;
}

} // namespace

// One served buddy per IP, pending or connected; a second one that connects is released.
void tst_ClientList::incomingBuddy_oneServedBuddyPerIP()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();
    ClientList list;
    const uint8 id[16] = {0xB6};
    const uint32 pendingIP = 0x4D090A0B, connectedIP = 0x4D090A0C;

    // Same IP, other port: refused while the first claim is pending
    QVERIFY(!list.incomingBuddy(pendingIP, 4662, 4672, id, id).refused());
    QCOMPARE(list.incomingBuddy(pendingIP, 4663, 4673, id, id).code, kad::IncomingRefusal::IpServed);

    // ... and while one from that IP is connected
    const std::time_t now = std::time(nullptr);
    auto* first = addServedBuddy(list, connectedIP, 0xE4, now - 100);
    QCOMPARE(list.incomingBuddy(connectedIP, 4663, 4673, id, id).code, kad::IncomingRefusal::IpServed);
    // Another IP is fine
    QVERIFY(!list.incomingBuddy(connectedIP + 1, 4662, 4672, id, id).refused());

    // A second one from that IP that connected anyway is released, the older one stays
    auto* second = addServedBuddy(list, connectedIP, 0xE5, now - 10);
    list.processKadList();
    QCOMPARE(first->kadState(), KadState::ConnectedBuddy);
    QCOMPARE(second->kadState(), KadState::None);

    list.deleteAll();
}

// The buddy keeps the UDP port it saw per served client; the hello's Kad port does not
// replace it, and a refresh needs the same IP and user hash.
void tst_ClientList::refreshServedBuddy_keepsTheSeenUdpPort()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();
    ClientList list;
    uint8 hash[16];
    std::memset(hash, 0xA7, 16);
    const uint8 id[16] = {0xB7};
    const uint32 ip = 0x4D0A0B0C;

    QVERIFY(!list.incomingBuddy(ip, 4662, 40000, hash, id).refused());
    UpDownClient* served = list.refreshServedBuddy(ip, 40000, hash);
    QVERIFY(served);
    QCOMPARE(served->servedUdpPort(), uint16{40000});

    served->setKadPort(4672);   // what the hello reports
    QCOMPARE(eMule::natt::KadBuddyNatPath::ServedPeer::fromClient(*served).udp.port(), uint16{40000});

    QCOMPARE(list.refreshServedBuddy(ip, 40001, hash), served);
    QCOMPARE(served->servedUdpPort(), uint16{40001});

    // the block after the refresh is kept for the hints; a refresh without one clears it
    const QByteArray ext = eMule::natt::KadBuddyNatPath::extUdp6(
        eMule::natt::KadBuddyNatPath::kExtServedUdp6,
        Endpoint(Address::fromString(QStringLiteral("2a00:1450:4001:803::5")), 7000));
    const std::span<const uint8> block(reinterpret_cast<const uint8*>(ext.constData()), size_t(ext.size()));
    QCOMPARE(list.refreshServedBuddy(ip, 40001, hash, block), served);
    QCOMPARE(eMule::natt::KadBuddyNatPath::ServedPeer::fromClient(*served).block, ext);
    QCOMPARE(list.refreshServedBuddy(ip, 40001, hash), served);
    QVERIFY(served->servedBlock().isEmpty());

    uint8 otherHash[16];
    std::memset(otherHash, 0xA8, 16);
    QVERIFY(!list.refreshServedBuddy(ip, 40002, otherHash));
    QVERIFY(!list.refreshServedBuddy(ip + 1, 40002, hash));
    QCOMPARE(served->servedUdpPort(), uint16{40001});

    list.deleteAll();
}

void tst_ClientList::servedBuddies_claimsUpToTheLimit()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();
    QCOMPARE(thePrefs.maxServedBuddies(), static_cast<uint16>(0));   // auto
    thePrefs.setMaxServedBuddies(3);
    const auto restore = qScopeGuard([] { thePrefs.setMaxServedBuddies(0); });

    ClientList list;
    const uint8 id[16] = {0xC1, 0x02};

    QVERIFY(!list.incomingBuddy(0x4D070801, 4662, 4672, id, id).refused());
    // One pending claim per IP, whatever the port
    QCOMPARE(list.incomingBuddy(0x4D070801, 4663, 4673, id, id).code, kad::IncomingRefusal::IpServed);
    QVERIFY(!list.incomingBuddy(0x4D070802, 4662, 4672, id, id).refused());
    QCOMPARE(list.pendingBuddyClaims(), 2);

    // A claim reserves nothing (as MFC): 1 connected + 2 pending leaves the limit open
    addServedBuddy(list, 0x4D070803, 0xC3, std::time(nullptr));
    QCOMPARE(list.servedBuddyCount(), 1);
    QVERIFY(list.canServeAnotherBuddy());
    QVERIFY(!list.incomingBuddy(0x4D070804, 4662, 4672, id, id).refused());
    QCOMPARE(list.pendingBuddyClaims(), 3);

    // Claims stay through a pass although a buddy is connected (MFC drops them)
    list.processKadList();
    QCOMPARE(list.pendingBuddyClaims(), 3);
    QCOMPARE(list.servedBuddyCount(), 1);

    UpDownClient* claimant = list.findByConnIP(qToBigEndian(uint32{0x4D070801}), 4662);
    QVERIFY(claimant && claimant->isServedBuddy());

    // A claim that ran out is released
    claimant->setKadStateSince(std::time(nullptr) - 6 * 60);
    list.processKadList();
    QCOMPARE(claimant->kadState(), KadState::None);
    QVERIFY(!claimant->isServedBuddy());

    // Only connected buddies fill the limit
    addServedBuddy(list, 0x4D070805, 0xC5, std::time(nullptr));
    QVERIFY(list.canServeAnotherBuddy());
    addServedBuddy(list, 0x4D070806, 0xC6, std::time(nullptr));
    QCOMPARE(list.servedBuddyCount(), 3);
    QVERIFY(!list.canServeAnotherBuddy());
    QCOMPARE(list.incomingBuddy(0x4D070807, 4662, 4672, id, id).code, kad::IncomingRefusal::SlotsFull);

    list.deleteAll();
}

void tst_ClientList::servedBuddies_neverBecomeOurBuddy()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();

    ClientList list;
    auto* a = addServedBuddy(list, 0x4D070811, 0xD1, std::time(nullptr));
    auto* b = addServedBuddy(list, 0x4D070812, 0xD2, std::time(nullptr));

    list.processKadList();
    list.processKadList();

    QCOMPARE(a->kadState(), KadState::ConnectedBuddy);
    QCOMPARE(b->kadState(), KadState::ConnectedBuddy);
    QCOMPARE(list.servedBuddyCount(), 2);
    QVERIFY(list.getBuddy() == nullptr);
    QCOMPARE(list.buddyStatus(), BuddyStatus::None);

    // No socket, no relay target
    const uint8 idA[16] = {0xD1, 0x01, 0x02, 0x03};
    QVERIFY(list.findServedBuddy(idA) == nullptr);

    // One that opened its port no longer needs us (MFC ClientList.cpp:618-622)
    b->setUserIDHybrid(0x4D070812u);
    QVERIFY(!b->hasLowID());
    list.processKadList();
    QCOMPARE(a->kadState(), KadState::ConnectedBuddy);
    QCOMPARE(b->kadState(), KadState::None);

    list.deleteAll();
}

void tst_ClientList::servedBuddies_loweredLimitDropsTheNewest()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();
    const auto restore = qScopeGuard([] { thePrefs.setMaxServedBuddies(0); });

    ClientList list;
    const std::time_t now = std::time(nullptr);
    auto* newest = addServedBuddy(list, 0x4D070821, 0xE1, now - 10);
    auto* oldest = addServedBuddy(list, 0x4D070822, 0xE2, now - 300);
    auto* middle = addServedBuddy(list, 0x4D070823, 0xE3, now - 100);

    list.processKadList();
    QCOMPARE(list.servedBuddyCount(), 3);
    QCOMPARE(list.servedBuddies().front(), oldest);

    thePrefs.setMaxServedBuddies(2);
    list.processKadList();
    QCOMPARE(oldest->kadState(), KadState::ConnectedBuddy);
    QCOMPARE(middle->kadState(), KadState::ConnectedBuddy);
    QCOMPARE(newest->kadState(), KadState::None);

    // Fewer connections lower the limit in effect: a tenth of them
    const uint16 savedConnections = thePrefs.maxConnections();
    const auto restoreConnections =
        qScopeGuard([savedConnections] { thePrefs.setMaxConnections(savedConnections); });
    thePrefs.setMaxConnections(10);
    QVERIFY(!list.canServeAnotherBuddy());
    list.processKadList();
    QCOMPARE(oldest->kadState(), KadState::ConnectedBuddy);
    QCOMPARE(middle->kadState(), KadState::None);

    list.deleteAll();
}

void tst_ClientList::servedBuddies_droppedWhenWeNeedABuddy()
{
    // TCP and UDP firewalled: we cannot relay for anyone.
    eMule::testing::KadFixture kadFixture;
    kadFixture.kadPrefs().setLastContact();
    // reset() keeps the asked clients, so these two are not the ones used above
    kad::UDPFirewallTester::reset();
    kad::UDPFirewallTester::debugAddUsedTestClient(0x0A000011, 4672);
    kad::UDPFirewallTester::setUDPFWCheckResult(false, false, 0x0A000011, 4672);
    kad::UDPFirewallTester::debugAddUsedTestClient(0x0A000012, 4672);
    kad::UDPFirewallTester::setUDPFWCheckResult(false, false, 0x0A000012, 4672);
    const auto resetTester = qScopeGuard([] { kad::UDPFirewallTester::reset(); });
    QVERIFY(kadFixture.kad().isFirewalled());
    QVERIFY(kad::UDPFirewallTester::isFirewalledUDP(true));

    ClientList list;
    auto* served = addServedBuddy(list, 0x4D070831, 0xF1, std::time(nullptr));
    auto* claim = new UpDownClient();
    claim->setConnectAddress(Address::fromHostOrder(0x4D070832));
    claim->setServedBuddy(true);
    claim->setKadState(KadState::IncomingBuddy);
    list.addClient(claim);

    list.processKadList();
    QCOMPARE(served->kadState(), KadState::None);
    QCOMPARE(claim->kadState(), KadState::None);
    QCOMPARE(list.servedBuddyCount(), 0);

    list.deleteAll();
}

void tst_ClientList::servedBuddies_droppedWhenKadLosesContact()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    QVERIFY(!kadFixture.kad().isConnected());

    ClientList list;
    auto* served = addServedBuddy(list, 0x4D070841, 0xA1, std::time(nullptr));
    list.processKadList();
    QCOMPARE(served->kadState(), KadState::None);

    list.deleteAll();
}

void tst_ClientList::servedBuddies_refusedWhileWeUseABuddy()
{
    eMule::testing::KadFixture kadFixture;
    kadFixture.kadPrefs().setLastContact();

    ClientList list;
    auto* buddy = new UpDownClient();
    buddy->setUserAddress(Address::fromString(QStringLiteral("10.7.0.9")));
    buddy->setKadState(KadState::ConnectedBuddy);
    list.addClient(buddy);
    list.setBuddy(buddy, BuddyStatus::Connected);

    const uint8 id[16] = {0xB7, 0x02};
    QVERIFY(!list.canServeAnotherBuddy());
    QCOMPARE(list.incomingBuddy(0x4D070851, 4662, 4672, id, id).code, kad::IncomingRefusal::OwnBuddy);

    list.deleteAll();
}

// ---------------------------------------------------------------------------
// OP_BUDDYCLAIM — docs/protocol/extxs-buddy-route.md
// ---------------------------------------------------------------------------

namespace {

/// Open on Kad with UDP verified: what buddyOfferPort() asks of the serving side. Own IPs:
/// the tester keeps its used-client list across reset() and ignores a second answer.
void verifyOpenUdp()
{
    kad::UDPFirewallTester::reset();
    kad::UDPFirewallTester::debugAddUsedTestClient(0x0A0000F1, 4672);
    kad::UDPFirewallTester::setUDPFWCheckResult(true, false, 0x0A0000F1, 4672);
    kad::UDPFirewallTester::debugAddUsedTestClient(0x0A0000F2, 4672);
    kad::UDPFirewallTester::setUDPFWCheckResult(true, false, 0x0A0000F2, 4672);
}

UpDownClient* makeClaimClient(ClientList& list, const char* ip, uint32 hybridId, uint16 port = 4662)
{
    auto* c = new UpDownClient();
    const Address addr = Address::fromString(QLatin1StringView(ip));
    c->setUserAddress(addr);
    c->setConnectAddress(addr);
    c->setUserIDHybrid(hybridId == 0 ? addr.toUint32() : hybridId);   // 0 = HighID at its IP
    c->setUserPort(port);
    c->setKadPort(4672);
    c->setKadVersion(9);
    list.addClient(c);
    return c;
}

} // namespace

void tst_ClientList::tcpBuddyClaim_servedOverTheOpenLink()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Connected);
    verifyOpenUdp();
    const uint16 savedUdp = thePrefs.udpPort();
    thePrefs.setUdpPort(4672);   // our Kad port: what the offer advertises
    const auto resetTester = qScopeGuard([savedUdp] {
        kad::UDPFirewallTester::reset();
        thePrefs.setUdpPort(savedUdp);
    });
    QVERIFY(kad::UDPFirewallTester::isVerified());
    QVERIFY(UpDownClient::ownAdvertisedKadPort() != 0);

    ClientList list;
    theApp.clientList = &list;
    const auto restore = qScopeGuard([&list] { theApp.clientList = nullptr; list.deleteAll(); });

    const uint8 id1[16] = {0xC1, 0x01};
    const uint8 id2[16] = {0xC1, 0x02};

    // A known LowID on Kad without buddy: served at once, no new client
    auto* first = makeClaimClient(list, "77.1.1.1", 0x201);
    QCOMPARE(list.acceptBuddyClaim(*first, id1), uint8{0});
    QVERIFY(first->isServedBuddy());
    QCOMPARE(first->kadState(), KadState::ConnectedBuddy);
    QVERIFY(md4equ(first->buddyID(), id1));
    QCOMPARE(list.servedBuddyCount(), 1);
    QCOMPARE(list.clientCount(), 1);

    // Same IP, other port: one served buddy per IP
    auto* sameIp = makeClaimClient(list, "77.1.1.1", 0x202, 4663);
    QCOMPARE(list.acceptBuddyClaim(*sameIp, id2), uint8{BUDDYCLAIM_REFUSE_DUP});
    // Same buddy ID from another IP
    auto* sameId = makeClaimClient(list, "77.1.1.3", 0x203);
    QCOMPARE(list.acceptBuddyClaim(*sameId, id1), uint8{BUDDYCLAIM_REFUSE_DUP});
    QVERIFY(!sameId->isServedBuddy());

    // Not eligible: HighID, busy in another Kad state, no Kad port, no Kad version
    auto* high = makeClaimClient(list, "77.1.1.4", 0);
    QCOMPARE(list.acceptBuddyClaim(*high, id2), uint8{BUDDYCLAIM_REFUSE_STATE});
    auto* busy = makeClaimClient(list, "77.1.1.5", 0x205);
    busy->setKadState(KadState::QueuedFwCheck);
    QCOMPARE(list.acceptBuddyClaim(*busy, id2), uint8{BUDDYCLAIM_REFUSE_STATE});
    QCOMPARE(busy->kadState(), KadState::QueuedFwCheck);
    auto* noKadPort = makeClaimClient(list, "77.1.1.6", 0x206);
    noKadPort->setKadPort(0);
    QCOMPARE(list.acceptBuddyClaim(*noKadPort, id2), uint8{BUDDYCLAIM_REFUSE_STATE});
    auto* noKadVer = makeClaimClient(list, "77.1.1.7", 0x207);
    noKadVer->setKadVersion(0);
    QCOMPARE(list.acceptBuddyClaim(*noKadVer, id2), uint8{BUDDYCLAIM_REFUSE_STATE});

    // A short claim packet is dropped without an answer or state change
    auto* shortClaim = makeClaimClient(list, "77.1.1.8", 0x208);
    const uint8 bare[] = {BUDDYCLAIM_CLAIM, 0x01};
    shortClaim->processBuddyClaim(bare, sizeof(bare));
    QVERIFY(!shortClaim->isServedBuddy());

    // The full packet path serves the next one
    auto* viaPacket = makeClaimClient(list, "77.1.1.9", 0x209);
    uint8 claim[17] = {BUDDYCLAIM_CLAIM};
    std::memcpy(claim + 1, id2, 16);
    viaPacket->processBuddyClaim(claim, sizeof(claim));
    QVERIFY(viaPacket->isServedBuddy());
    QCOMPARE(viaPacket->kadState(), KadState::ConnectedBuddy);
}

void tst_ClientList::tcpBuddyClaim_answerEndsTheClaim()
{
    eMule::testing::KadFixture kadFixture;   // firewalled
    kadFixture.kadPrefs().setLastContact();
    kad::UDPFirewallTester::reset();

    ClientList list;
    theApp.clientList = &list;
    const auto restore = qScopeGuard([&list] { theApp.clientList = nullptr; list.deleteAll(); });

    const uint8 accept[] = {BUDDYCLAIM_ACCEPT};
    const uint8 refuse[] = {BUDDYCLAIM_REFUSE, BUDDYCLAIM_REFUSE_BUSY};

    // Refused: failed candidate for an hour, the held source is let go
    auto* refuser = makeClaimClient(list, "88.1.1.3", 0);
    refuser->setKadState(KadState::ClaimingBuddy);
    auto* held = makeClaimClient(list, "88.2.2.2", 0x302);
    list.holdForBuddyClaim(*held);
    QVERIFY(list.buddyClaimPending());
    refuser->processBuddyClaim(refuse, sizeof(refuse));
    QCOMPARE(refuser->kadState(), KadState::None);
    QVERIFY(list.isFailedBuddyCandidate(refuser->connectAddress().toUint32()));
    QVERIFY(!held->heldForBuddyClaim());
    QVERIFY(!list.buddyClaimPending());

    // An answer without our claim is ignored
    auto* stranger = makeClaimClient(list, "88.1.1.2", 0);
    stranger->processBuddyClaim(accept, sizeof(accept));
    QCOMPARE(stranger->kadState(), KadState::None);
    QCOMPARE(list.getBuddy(), nullptr);

    // Accepted: our buddy now, before the next processKadList pass, and the hold ends
    auto* offerer = makeClaimClient(list, "88.1.1.1", 0);
    offerer->setKadState(KadState::ClaimingBuddy);
    list.holdForBuddyClaim(*held);
    offerer->processBuddyClaim(accept, sizeof(accept));
    QCOMPARE(offerer->kadState(), KadState::ConnectedBuddy);
    QCOMPARE(list.getBuddy(), offerer);
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connected);
    QVERIFY(!offerer->isServedBuddy());
    QVERIFY(!held->heldForBuddyClaim());

    list.processKadList();
    QCOMPARE(list.getBuddy(), offerer);
    QCOMPARE(offerer->kadState(), KadState::ConnectedBuddy);
}

void tst_ClientList::tcpBuddyClaim_takeGatesAndTimeout()
{
    eMule::testing::KadFixture kadFixture;   // firewalled
    kadFixture.kadPrefs().setLastContact();
    kad::UDPFirewallTester::reset();

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    auto* link = new ClientReqSocket();
    link->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(link->waitForConnected(5000));
    QCoreApplication::processEvents();

    ClientList list;
    auto* offerer = makeClaimClient(list, "88.3.3.1", 0);
    auto* second = makeClaimClient(list, "88.3.3.2", 0);
    const auto restore = qScopeGuard([&] {
        offerer->setSocket(nullptr);
        second->setSocket(nullptr);
        list.deleteAll();
        link->deleteLater();
        QCoreApplication::processEvents();
    });

    // No open link: nothing to claim over
    QVERIFY(!list.takeBuddyOffer(*offerer, 4673));
    QCOMPARE(offerer->kadState(), KadState::None);

    offerer->setSocket(link);
    QVERIFY(offerer->socket()->isConnected());
    QVERIFY(list.takeBuddyOffer(*offerer, 4673));
    QCOMPARE(offerer->kadState(), KadState::ClaimingBuddy);
    QCOMPARE(offerer->kadPort(), uint16{4673});
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connecting);

    // One claim at a time
    second->setSocket(link);
    QVERIFY(!list.takeBuddyOffer(*second, 4673));
    QCOMPARE(second->kadState(), KadState::None);

    auto* held = makeClaimClient(list, "88.4.4.4", 0x404);
    list.holdForBuddyClaim(*held);

    // Waits up to kBuddyClaimTimeoutSecs, then fails and lets the held sources go
    list.processKadList();
    QCOMPARE(offerer->kadState(), KadState::ClaimingBuddy);
    QCOMPARE(list.buddyStatus(), BuddyStatus::Connecting);
    QVERIFY(held->heldForBuddyClaim());

    offerer->setKadStateSince(std::time(nullptr) - ClientList::kBuddyClaimTimeoutSecs - 1);
    list.processKadList();
    QCOMPARE(offerer->kadState(), KadState::None);
    QVERIFY(list.isFailedBuddyCandidate(offerer->connectAddress().toUint32()));
    QVERIFY(!held->heldForBuddyClaim());
    QCOMPARE(list.buddyStatus(), BuddyStatus::None);

    // A failed offerer is not claimed again
    QVERIFY(!list.takeBuddyOffer(*offerer, 4673));
}

// A client kept alive only by its chat state is never collected (ClientList.cpp:465-466),
// and its socket timeout stays doubled. Before EndChatSession existed nothing ever put
// that state back, so every peer we had ever chatted with leaked for the daemon's life.
void tst_ClientList::process_reapsAChatterOnceTheSessionEnds()
{
    ClientList list;
    auto* client = new UpDownClient();   // reaped clients are deleteLater()d
    client->setChatState(ChatState::Chatting);
    list.addClient(client);

    list.process();
    QCOMPARE(list.clientCount(), 1);     // mid-conversation: kept, as MFC keeps it

    client->endChatSession();
    list.process();
    QCOMPARE(list.clientCount(), 0);
}

void tst_ClientList::process_reapsABannedClientOnceTheBanIsOver()
{
    ClientList list;
    auto* prev = theApp.clientList;
    theApp.clientList = &list;
    const auto restore = qScopeGuard([prev] { theApp.clientList = prev; });

    auto* client = new UpDownClient();   // reaped clients are deleteLater()d
    client->setConnectAddress(Address::fromString(QStringLiteral("10.9.0.7")));
    list.addClient(client);
    client->ban(QStringLiteral("test"));

    list.process();
    QCOMPARE(list.clientCount(), 1);     // banned: the object carries the state

    list.removeBannedClient(client->connectAddress());
    list.process();
    QCOMPARE(list.clientCount(), 0);
}

void tst_ClientList::handshakeFailures_banAtTheThreshold()
{
    ClientList list;
    const Address peer = Address::fromHostOrder(0x08080404);
    const Address other = Address::fromHostOrder(0x08080405);

    for (int i = 0; i < HANDSHAKEFAIL_BAN_COUNT - 1; ++i)
        list.noteHandshakeFailure(peer);
    list.noteHandshakeFailure(other);
    QVERIFY(!list.isBannedClient(peer));

    list.noteHandshakeFailure(peer);
    QVERIFY(list.isBannedClient(peer));
    QVERIFY(!list.isBannedClient(other));
}

void tst_ClientList::handshakeFailures_neverBanAListedServer()
{
    ServerList servers;
    QVERIFY(servers.addServer(std::make_unique<Server>(htonl(0x08080808), 4661)));
    theApp.serverList = &servers;
    const auto restore = qScopeGuard([] { theApp.serverList = nullptr; });

    ClientList list;
    const Address server = Address::fromHostOrder(0x08080808);
    for (int i = 0; i < 3 * HANDSHAKEFAIL_BAN_COUNT; ++i)
        list.noteHandshakeFailure(server);
    QVERIFY(!list.isBannedClient(server));
}

// ---------------------------------------------------------------------------
// FruitlessSessionLedger
// ---------------------------------------------------------------------------

namespace {
using Ledger = eMule::FruitlessSessionLedger;
constexpr uint64 kMin = 60 * 1000;

std::array<uint8, 16> ledgerHash(uint32 n)
{
    std::array<uint8, 16> h{};
    h[0] = 0x51;
    std::memcpy(h.data() + 4, &n, sizeof(n));
    return h;
}
} // namespace

void tst_ClientList::fruitlessLedger_secondSessionInTheWindowPauses()
{
    Ledger ledger;
    const auto peer = ledgerHash(1);
    const auto other = ledgerHash(2);
    uint64 now = 1'000'000;

    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now), Ledger::Verdict::Noted);
    QCOMPARE(ledger.heldBackFor(peer.data(), now), uint64{0});

    // outside the window the first one is forgotten
    now += Ledger::kWindowMs + 1;
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now), Ledger::Verdict::Noted);
    now += kMin;
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now), Ledger::Verdict::Paused);
    QCOMPARE(ledger.heldBackFor(peer.data(), now), Ledger::kPauseMs);
    QVERIFY(!ledger.isQuarantined(peer.data(), now));
    QCOMPARE(ledger.heldBackFor(other.data(), now), uint64{0});

    now += Ledger::kPauseMs;
    QCOMPARE(ledger.heldBackFor(peer.data(), now), uint64{0});
}

void tst_ClientList::fruitlessLedger_secondPauseQuarantines()
{
    Ledger ledger;
    const auto peer = ledgerHash(3);
    uint64 now = 1'000'000;

    ledger.noteFruitlessSession(peer.data(), now);
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now + kMin), Ledger::Verdict::Paused);

    // an hour later, the same again
    now += 60 * kMin;
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now), Ledger::Verdict::Noted);
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now + kMin), Ledger::Verdict::Quarantined);
    now += kMin;
    QVERIFY(ledger.isQuarantined(peer.data(), now));
    QCOMPARE(ledger.heldBackFor(peer.data(), now), Ledger::kQuarantineMs);

    // a good session cannot buy it out
    ledger.noteProductiveSession(peer.data());
    QVERIFY(ledger.isQuarantined(peer.data(), now + kMin));

    // served: the peer starts clean
    now += Ledger::kQuarantineMs;
    QVERIFY(!ledger.isQuarantined(peer.data(), now));
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now), Ledger::Verdict::Noted);
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now + kMin), Ledger::Verdict::Paused);
}

void tst_ClientList::fruitlessLedger_tenEventsQuarantine()
{
    Ledger ledger;
    const auto peer = ledgerHash(4);
    uint64 now = 1'000'000;

    ledger.noteFruitlessSession(peer.data(), now);
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now + 1000), Ledger::Verdict::Paused);
    // the peer keeps accepting us during the pause: events 3..9 change nothing
    for (uint32 i = 3; i < Ledger::kEventsToQuarantine; ++i)
        QCOMPARE(ledger.noteDeclinedAccept(peer.data(), now + i * 1000), Ledger::Verdict::Paused);
    QCOMPARE(ledger.noteDeclinedAccept(peer.data(), now + 10'000), Ledger::Verdict::Quarantined);
    QVERIFY(ledger.isQuarantined(peer.data(), now + 11'000));

    // spread over more than the window, declined accepts alone do nothing
    const auto slow = ledgerHash(5);
    for (uint32 i = 0; i < 3 * Ledger::kEventsToQuarantine; ++i)
        QCOMPARE(ledger.noteDeclinedAccept(slow.data(), now + i * kMin), Ledger::Verdict::Noted);
}

void tst_ClientList::fruitlessLedger_productiveSessionStartsOver()
{
    Ledger ledger;
    const auto peer = ledgerHash(6);
    uint64 now = 1'000'000;

    ledger.noteFruitlessSession(peer.data(), now);
    ledger.noteProductiveSession(peer.data());
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now + kMin), Ledger::Verdict::Noted);

    // and it wipes an earlier pause from the count towards quarantine
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now + 2 * kMin), Ledger::Verdict::Paused);
    now += 30 * kMin;
    ledger.noteProductiveSession(peer.data());
    ledger.noteFruitlessSession(peer.data(), now);
    QCOMPARE(ledger.noteFruitlessSession(peer.data(), now + kMin), Ledger::Verdict::Paused);
}

void tst_ClientList::fruitlessLedger_isBounded()
{
    Ledger ledger;
    uint64 now = 1'000'000;
    for (uint32 i = 0; i < Ledger::kMaxEntries; ++i)
        ledger.noteFruitlessSession(ledgerHash(100 + i).data(), now + i);
    QCOMPARE(ledger.count(), Ledger::kMaxEntries);

    // full, nothing expired: the least recently used one goes
    now += Ledger::kMaxEntries;
    ledger.noteFruitlessSession(ledgerHash(1).data(), now);
    QCOMPARE(ledger.count(), Ledger::kMaxEntries);
    QCOMPARE(ledger.noteFruitlessSession(ledgerHash(100).data(), now + 1), Ledger::Verdict::Noted);
    QCOMPARE(ledger.noteFruitlessSession(ledgerHash(101 + 5).data(), now + 2), Ledger::Verdict::Paused);

    // everything idle past the TTL is dropped when room is needed
    now += Ledger::kEntryTtlMs + Ledger::kMaxEntries;
    ledger.noteFruitlessSession(ledgerHash(2).data(), now);
    QCOMPARE(ledger.count(), std::size_t{1});
}

// The requester mirrors the relay's one KADEMLIA_CALLBACK_REQ a minute per sender and buddy.
void tst_ClientList::relayBudget_callbackOncePerMinutePerRelayAndBuddy()
{
    BuddyRelayBudget budget;
    const Address relay = Address::fromHostOrder(0xC0000214);       // TEST-NET-1
    const Address otherRelay = Address::fromHostOrder(0xC0000215);
    uint8 id[16], otherId[16];
    fillHash(id, 0x31);
    fillHash(otherId, 0x32);
    const uint64 start = 1'000'000;
    constexpr uint64 window = MinuteGate<uint32>::kWindowMs;

    QVERIFY(budget.tryCharge(relay, id, RelayRequest::KadCallback, 0, start));
    QVERIFY(!budget.tryCharge(relay, id, RelayRequest::KadCallback, 0, start + 1'000));
    QVERIFY(budget.tryCharge(relay, otherId, RelayRequest::KadCallback, 0, start));   // other buddy
    QVERIFY(budget.tryCharge(otherRelay, id, RelayRequest::KadCallback, 0, start));   // other relay
    QVERIFY(budget.tryCharge(relay, id, RelayRequest::ReaskCallback, 50, start));     // reask: no such rule
    QVERIFY(!budget.tryCharge(relay, id, RelayRequest::KadCallback, 0, start + window - 1));
    QVERIFY(budget.tryCharge(relay, id, RelayRequest::KadCallback, 0, start + window));
}

// Relay: kCallbacksPerSenderPerMin KADEMLIA_CALLBACK_REQ a minute per sender for each served
// buddy; more while all served buddies together use under half the combined budget.
void tst_ClientList::callbackRelay_perSenderAndBuddy()
{
    UpDownClient buddy, otherBuddy;
    const uint32 sender = 0xC0000220;
    for (uint32 i = 0; i < kCallbacksPerSenderPerMin; ++i) {
        QVERIFY(buddy.callbackSenderUnderLimit(sender));
        buddy.noteCallbackRelayed(sender);
    }
    QVERIFY(!buddy.callbackSenderUnderLimit(sender));
    QVERIFY(buddy.callbackSenderUnderLimit(sender + 1));              // other sender
    QVERIFY(otherBuddy.callbackSenderUnderLimit(sender));             // other buddy
    buddy.setKadState(KadState::ConnectedBuddy);                     // a new link starts over
    QVERIFY(buddy.callbackSenderUnderLimit(sender));

    MinuteGate<uint32> gate;
    gate.pass(1, 1'000);
    QVERIFY(!gate.isOpen(1, 1'000 + MinuteGate<uint32>::kWindowMs - 1));
    QVERIFY(gate.isOpen(1, 1'000 + MinuteGate<uint32>::kWindowMs));
    QVERIFY(gate.isOpen(2, 1'000));
    gate.pass(1, 2'000);                                              // same window as the first
    QCOMPARE(gate.count(1, 2'000), uint32{2});
    QVERIFY(gate.isOpen(1, 2'000, 3));
    QVERIFY(!gate.isOpen(1, 2'000, 2));
    gate.pass(1, 61'000);                                             // a new window
    QCOMPARE(gate.count(1, 61'000), uint32{1});
    gate.pass(2, 200'000);                                            // prunes the old pass
    QCOMPARE(gate.size(), size_t{1});
}

// A served buddy that held its link 15 min without a ping and with nothing relayed is not
// served again for 30 min (aMule #1809 run 7: silent 2.3.1 nodes re-link every few minutes).
void tst_ClientList::silentServedBuddy_coolOff()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    kadFixture.kadPrefs().setLastContact();
    ClientList list;
    theApp.clientList = &list;
    const auto restore = qScopeGuard([&list] { theApp.clientList = nullptr; list.deleteAll(); });

    const std::time_t longAgo = std::time(nullptr) - ClientList::kSilentBuddyMinLinkSecs;
    const uint32 base = 0xC0000230;
    const auto served = [&](uint32 ip, uint8 idByte, uint8 kadVersion) {
        auto* c = addServedBuddy(list, ip, idByte, longAgo);
        c->setKadVersion(kadVersion);
        return c;
    };

    auto* silent = served(base, 0xF1, 9);
    QVERIFY(silent->servedBuddyLinkWasSilent());
    auto* young = served(base + 1, 0xF2, 9);
    young->setKadStateSince(longAgo + 60);
    QVERIFY(!young->servedBuddyLinkWasSilent());
    auto* kadV0 = served(base + 2, 0xF3, 0);                          // never pings
    QVERIFY(!kadV0->servedBuddyLinkWasSilent());
    auto* relayed = served(base + 3, 0xF4, 9);
    QVERIFY(relayed->allowBuddyRelay(kRelayedCallbackSize));
    QVERIFY(!relayed->servedBuddyLinkWasSilent());
    auto* pinged = served(base + 4, 0xF5, 9);
    pinged->processBuddyPing();
    QVERIFY(!pinged->servedBuddyLinkWasSilent());

    // Links end: only the silent one's IP cools off
    for (auto* c : {silent, young, kadV0, relayed, pinged})
        c->disconnected(QStringLiteral("test"));
    const Address silentAddr = Address::fromHostOrder(base);
    QVERIFY(list.silentBuddyCoolOffLeft(silentAddr) > ClientList::kSilentBuddyCoolOffSecs - 5);
    for (uint32 i = 1; i < 5; ++i)
        QCOMPARE(list.silentBuddyCoolOffLeft(Address::fromHostOrder(base + i)), std::time_t{0});

    const uint8 id[16] = {0xB7};
    QCOMPARE(list.incomingBuddy(base, 4662, 4672, id, id).code, kad::IncomingRefusal::SilentCoolOff);
    QVERIFY(!list.incomingBuddy(base + 1, 4662, 4672, id, id).refused());
}

// A claimed buddy is not near ~KadID, so no Kad search finds it again: on loss it is dialled
// and claimed once more. A Kad-found buddy is left to the search.
void tst_ClientList::claimedBuddyLoss_isClaimedAgain()
{
    eMule::testing::KadFixture kadFixture;   // firewalled
    kadFixture.kadPrefs().setLastContact();
    kad::UDPFirewallTester::reset();

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    auto* link = new ClientReqSocket();
    link->connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(link->waitForConnected(5000));
    QCoreApplication::processEvents();

    ClientList list;
    theApp.clientList = &list;
    UpDownClient* reached = nullptr;
    const auto restore = qScopeGuard([&] {
        if (reached)
            reached->setSocket(nullptr);
        theApp.clientList = nullptr;
        list.deleteAll();
        link->deleteLater();
        QCoreApplication::processEvents();
    });
    const uint8 accept[] = {BUDDYCLAIM_ACCEPT};

    // From a Kad offer: lost, not dialled
    auto* kadBuddy = makeClaimClient(list, "192.0.2.40", 0);
    kadBuddy->setKadState(KadState::ConnectedBuddy);
    list.setBuddy(kadBuddy, BuddyStatus::Connected);
    QCOMPARE(list.buddyOrigin(), BuddyOrigin::KadOffer);
    kadBuddy->setKadState(KadState::None);
    list.processKadList();
    QCOMPARE(list.buddyStatus(), BuddyStatus::None);
    QCOMPARE(list.buddyOrigin(), BuddyOrigin::None);
    QCOMPARE(kadBuddy->reclaimBuddyPort(), uint16{0});

    // Claimed: lost, dialled to claim it again
    auto* claimed = makeClaimClient(list, "192.0.2.41", 0);
    claimed->setKadState(KadState::ClaimingBuddy);
    claimed->processBuddyClaim(accept, sizeof(accept));
    QCOMPARE(list.buddyOrigin(), BuddyOrigin::Claim);
    claimed->setKadState(KadState::None);                            // link closed
    list.processKadList();
    QCOMPARE(list.buddyStatus(), BuddyStatus::None);
    QCOMPARE(claimed->reclaimBuddyPort(), uint16{4672});

    // The dial failed: a failed candidate, not dialled again
    claimed->disconnected(QStringLiteral("test"));
    QCOMPARE(claimed->reclaimBuddyPort(), uint16{0});
    QVERIFY(list.isFailedBuddyCandidate(claimed->connectAddress().toUint32()));

    // Reached: the claim goes out once the hello is done
    reached = makeClaimClient(list, "192.0.2.42", 0);
    reached->setSocket(link);
    reached->setReclaimBuddyPort(4673);
    reached->onInfoPacketsReceived();
    QCOMPARE(reached->reclaimBuddyPort(), uint16{0});
    QCOMPARE(reached->kadState(), KadState::ClaimingBuddy);
    QCOMPARE(reached->kadPort(), uint16{4673});
}

// The combined relay budget is 64 KiB a minute for each served-buddy slot, filled or not.
void tst_ClientList::servedRelay_combinedBudget()
{
    eMule::testing::KadFixture kadFixture(eMule::testing::KadMode::Open);
    const uint16 saved = thePrefs.maxServedBuddies();
    thePrefs.setMaxServedBuddies(4);
    ClientList list;
    const auto restore = qScopeGuard([&] { thePrefs.setMaxServedBuddies(saved); list.deleteAll(); });

    QCOMPARE(thePrefs.servedBuddyLimit(), uint16{4});
    const uint64 budget = list.servedRelayBudget();
    QCOMPARE(budget, uint64{kBuddyRelayBytesPerMin} * thePrefs.servedBuddyLimit());
    const std::time_t now = std::time(nullptr);
    auto* a = addServedBuddy(list, 0xC0000240, 0xA1, now);
    auto* b = addServedBuddy(list, 0xC0000241, 0xA2, now);
    QVERIFY(list.servedRelayBelowHalf());

    // Just under half: still below; one byte more is not
    const uint64 half = budget / 2;
    QVERIFY(a->allowBuddyRelay(kBuddyRelayBytesPerMin));
    QVERIFY(b->allowBuddyRelay(static_cast<uint32>(half - kBuddyRelayBytesPerMin - 1)));
    QCOMPARE(list.servedRelayBytesUsed(), half - 1);
    QVERIFY(list.servedRelayBelowHalf());
    QVERIFY(b->allowBuddyRelay(1));
    QVERIFY(!list.servedRelayBelowHalf());

    // A buddy no longer served stops counting
    b->setKadState(KadState::None);
    QVERIFY(list.servedRelayBelowHalf());
}

QTEST_MAIN(tst_ClientList)
#include "tst_ClientList.moc"
