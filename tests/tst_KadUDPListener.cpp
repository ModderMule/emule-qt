/// @file tst_KadUDPListener.cpp
/// @brief Tests for KadUDPListener.h — Kad UDP packet handler.

#include "TestFixtures.h"
#include "TestHelpers.h"

#include "app/AppContext.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadContact.h"
#include "kademlia/KadEntry.h"
#include "kademlia/KadIndexed.h"
#include "kademlia/KadIO.h"
#include "kademlia/KadLog.h"
#include "kademlia/KadMiscUtils.h"
#include "kademlia/KadNodeCensus.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadRoutingZone.h"
#include "kademlia/KadSearch.h"
#include "kademlia/KadSearchDefs.h"
#include "kademlia/KadUDPListener.h"
#include "kademlia/KadUDPKey.h"
#include "kademlia/KadUInt128.h"
#include "net/Packet.h"
#include "protocol/Tag.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"

#include <QFile>
#include <QLoggingCategory>
#include <QMutex>
#include <QScopeGuard>
#include <QTest>
#include <QtEndian>

#include <algorithm>

using namespace eMule;
using namespace eMule::kad;

class tst_KadUDPListener : public QObject {
    Q_OBJECT

private slots:
    void construct_basic();
    void processPacket_unknownOpcode();
    void sendPacket_emitsSignal();
    void buildWirePacket_packsLargePayloads();
    void sendNullPacket_basic();
    void findNodeIDByIP_queued();
    void expireClientSearch_noRequester();

    void publishKeyReq_namesTheKeyword();

    // Answers nobody asked for
    void findBuddyRes_unrequestedIsIgnored();
    void findBuddyRes_keepsOfferKeyForRefresh();
    void findBuddyRes_offerIsRememberedAcrossRestart();
    void buddySearch_asksRememberedNodeAfterRestart();
    void firewalledAckRes_countsOnlyAskedNodesOnce();
    void firewalledReq_repeatedMakesOneClient();
    void firewalled2Req_needsValidReceiverKey();
    void ipTrustingRequest_logsReceiverKeyState();
    void firewalled2_unkeyedSkipsAndDropsAreLogged();

    // Search requests we serve
    void searchSourceReq_minimalPacketIsServed();
    void searchNotesReq_minimalPacketIsServed();
    void publishSource_sizeFeedsTheServingFilter();
    void publishSource_bsobFileSizeIsRead();
    void publishSource_countsReachabilityPerSourceType();
    void searchSourceReq_pagingCountsBeforeTheSizeFilter();
    void publishNotes_rejectedNoteGetsNoAnswer();
    void publishNotes_unknownTagsDropped();
    void publishSource_injectedSourceIpTagIsDropped();
    void publishSource_routeRecordsNeedAReceiverKey();
    void searchKeyReq_brokenExpressionIsNotAnswered();
    void nodeLookupReq_notesAskerAndHandedContacts();
    void fileHashReqs_nameLookedUpFromIndex();

    // Bootstrap
    void bootstrapRes_contactsStartUnverified();
    void bootstrapRes_sendsHelloToEachContact();
    void bootstrapRes_emptyListIsAccepted();

    // Statistics
    void helloReq_firewalledNodeIsSeenButNotAdded();
    void helloReq_verifiedContactNeedsNoAck();
    void helloReq_refusedUpdateKeepsCryptoInfo();

    // createSearchExpressionTree
    void searchExprTree_tokenizesStringTerm();
    void searchExprTree_keepsShortAndQuotedTokens();
    void searchExprTree_metaTagIsLowercasedAndKeyed();
    void searchExprTree_rejectsRunawayNesting();
};

void tst_KadUDPListener::construct_basic()
{
    KademliaUDPListener listener;
    // Construction should succeed without crash
    QVERIFY(true);
}

void tst_KadUDPListener::processPacket_unknownOpcode()
{
    KademliaUDPListener listener;

    // Unknown opcode — should not crash, just log and return
    uint8 data[] = {0xFF}; // invalid opcode
    KadUDPKey senderKey(0);
    listener.processPacket(data, sizeof(data), 0x0A000001, 4672, false, senderKey);
    QVERIFY(true); // no crash
}

void tst_KadUDPListener::sendPacket_emitsSignal()
{
    KademliaUDPListener listener;
    // Without a bound socket sendPacket is a no-op — verify no crash.
    SafeMemFile file;
    file.writeUInt8(0x42); // dummy data
    KadUDPKey targetKey(0);
    listener.sendPacket(file, KADEMLIA2_BOOTSTRAP_REQ, 0x0A000001, 4672,
                        targetKey, nullptr);
    QVERIFY(true);
}

void tst_KadUDPListener::buildWirePacket_packsLargePayloads()
{
    // MFC SendPacket: a payload over 200 bytes goes out zlib-packed when that is smaller.
    QByteArray small(1 + 100, 'a');
    small[0] = char(KADEMLIA2_RES);
    auto plain = KademliaUDPListener::buildWirePacket(small);
    QVERIFY(plain);
    QCOMPARE(plain->prot, uint8{OP_KADEMLIAHEADER});
    QCOMPARE(plain->size, uint32{100});

    QByteArray large(1 + 400, 'a');
    large[0] = char(KADEMLIA2_RES);
    auto packed = KademliaUDPListener::buildWirePacket(large);
    QVERIFY(packed);
    QCOMPARE(packed->prot, uint8{OP_KADEMLIAPACKEDPROT});
    QCOMPARE(packed->opcode, uint8{KADEMLIA2_RES});
    QVERIFY(packed->size < 400);

    // what the receive path does with it
    QVERIFY(packed->unPackPacket());
    QCOMPARE(packed->prot, uint8{OP_KADEMLIAHEADER});
    QCOMPARE(QByteArray(packed->pBuffer, packed->size), large.mid(1));

    QVERIFY(!KademliaUDPListener::buildWirePacket({}));
}

void tst_KadUDPListener::sendNullPacket_basic()
{
    KademliaUDPListener listener;
    // Without a bound socket sendNullPacket is a no-op — verify no crash.
    KadUDPKey targetKey(0);
    listener.sendNullPacket(KADEMLIA2_BOOTSTRAP_REQ, 0x0A000001, 4672,
                            targetKey, nullptr);
    QVERIFY(true);
}

void tst_KadUDPListener::findNodeIDByIP_queued()
{
    KademliaUDPListener listener;

    // With null requester, should return false
    bool result = listener.findNodeIDByIP(nullptr, 0x0A000001, 4662, 4672);
    QVERIFY(!result);
}

void tst_KadUDPListener::expireClientSearch_noRequester()
{
    KademliaUDPListener listener;

    // Expire with no requester should not crash
    listener.expireClientSearch(nullptr);
    QVERIFY(true);
}

// ---------------------------------------------------------------------------
// Answers nobody asked for
// ---------------------------------------------------------------------------

namespace {

constexpr uint32 kNodeIP = 0x4D010203;   // 77.1.2.3, host order
constexpr uint16 kNodeUdp = 4672;
constexpr uint16 kNodeTcp = 4662;

/// KADEMLIA_FINDBUDDY_RES as a helper node would send it to us.
QByteArray buddyAnswer()
{
    UInt128 check(Kademlia::getInstancePrefs()->kadId());
    check.xorWith(UInt128(true));
    SafeMemFile io;
    io.writeUInt8(KADEMLIA_FINDBUDDY_RES);
    io::writeUInt128(io, check);
    io::writeUInt128(io, UInt128(uint32{0xB0DD1E}));
    io.writeUInt16(kNodeTcp);
    return io.buffer();
}

void deliver(const QByteArray& packet, uint32 ip)
{
    Kademlia::getInstanceUDPListener()->processPacket(
        reinterpret_cast<const uint8*>(packet.constData()), static_cast<uint32>(packet.size()),
        ip, kNodeUdp, false, KadUDPKey(0));
}

} // namespace

// The wire has the hash of the lower-case word only; the name has its own case.
void tst_KadUDPListener::publishKeyReq_namesTheKeyword()
{
    eMule::testing::KadFixture kadFixture;
    UInt128 key;
    getKeywordHash(QStringLiteral("urban"), key);
    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_PUBLISH_KEY_REQ);
    io::writeUInt128(io, key);
    io.writeUInt16(1);
    io::writeUInt128(io, UInt128(uint32{0x1234}));
    io::writeKadTagList(io, {Tag(FT_FILENAME, QStringLiteral("Urban Legend.avi")), Tag(FT_FILESIZE, uint32{1000})});
    deliver(io.buffer(), 0xC0A80105);   // 192.168.1.5: no distance check
    const auto rows = Kademlia::getInstanceUDPListener()->incomingLog().snapshot();
    QCOMPARE(rows.size(), std::size_t{1});
    QCOMPARE(rows.front().name, QStringLiteral("urban: Urban Legend.avi"));
}

// The check value is our Kad ID inverted, which anyone can compute: without the
// "did we ask" test one datagram made its sender our callback relay.
void tst_KadUDPListener::findBuddyRes_unrequestedIsIgnored()
{
    ClientList clients;
    theApp.clientList = &clients;
    Kademlia::setClientList(&clients);
    eMule::testing::KadFixture kadFixture;

    deliver(buddyAnswer(), kNodeIP);
    QVERIFY(clients.findByConnIP(qToBigEndian(kNodeIP), kNodeTcp) == nullptr);

    // Asked: the same answer is taken, once.
    Kademlia::getInstanceUDPListener()->sendNullPacket(KADEMLIA_FINDBUDDY_REQ, kNodeIP, kNodeUdp,
                                                       KadUDPKey(0), nullptr);
    deliver(buddyAnswer(), kNodeIP);
    UpDownClient* buddy = clients.findByConnIP(qToBigEndian(kNodeIP), kNodeTcp);
    QVERIFY(buddy != nullptr);
    QCOMPARE(buddy->kadState(), KadState::ConnectingBuddy);   // dialled at once

    clients.deleteAll();
    Kademlia::setClientList(nullptr);
    theApp.clientList = nullptr;
}

// The node's sender key is our receiver key for the buddy refresh when it is not in
// the routing table; it was read but never stored, so every refresh was skipped.
void tst_KadUDPListener::findBuddyRes_keepsOfferKeyForRefresh()
{
    ClientList clients;
    theApp.clientList = &clients;
    Kademlia::setClientList(&clients);
    eMule::testing::KadFixture kadFixture;
    auto* listener = Kademlia::getInstanceUDPListener();

    QVERIFY(listener->buddyOfferKey(kNodeIP, kNodeUdp).isEmpty());
    const KadUDPKey nodeKey(0x5EED1234, 0x0A0B0C0D);
    listener->sendFindBuddyReq(kNodeIP, kNodeUdp, KadUDPKey(0), nullptr);
    const QByteArray answer = buddyAnswer();
    listener->processPacket(reinterpret_cast<const uint8*>(answer.constData()),
                            static_cast<uint32>(answer.size()), kNodeIP, kNodeUdp, false, nodeKey);

    const KadUDPKey stored = listener->buddyOfferKey(kNodeIP, kNodeUdp);
    QVERIFY(!stored.isEmpty());
    QCOMPARE(stored.getKeyValue(0x0A0B0C0D), uint32{0x5EED1234});
    QVERIFY(listener->buddyOfferKey(kNodeIP, kNodeUdp + 1).isEmpty());

    clients.deleteAll();
    Kademlia::setClientList(nullptr);
    theApp.clientList = nullptr;
}

// A node that offered is kept in kadbuddies.dat and asked directly after a restart.
void tst_KadUDPListener::findBuddyRes_offerIsRememberedAcrossRestart()
{
    ClientList clients;
    theApp.clientList = &clients;
    Kademlia::setClientList(&clients);
    eMule::testing::KadFixture kadFixture;

    // The direct ask is out-tracked, so the answer is taken.
    Kademlia::getInstanceUDPListener()->sendFindBuddyReq(kNodeIP, kNodeUdp, KadUDPKey(0), nullptr);
    deliver(buddyAnswer(), kNodeIP);
    QVERIFY(Kademlia::buddyStore() != nullptr);
    QCOMPARE(Kademlia::buddyStore()->entries().size(), size_t{1});
    QCOMPARE(Kademlia::buddyStore()->entries().front().tcpPort, kNodeTcp);

    kadFixture.kad().stop();
    QVERIFY(Kademlia::buddyStore() == nullptr);
    QVERIFY(QFile::exists(kadFixture.configDir() + QStringLiteral("/kadbuddies.dat")));

    kadFixture.kad().start(&kadFixture.kadPrefs());
    QVERIFY(Kademlia::buddyStore() != nullptr);
    QCOMPARE(Kademlia::buddyStore()->entries().size(), size_t{1});
    QCOMPARE(Kademlia::buddyStore()->entries().front().ip, kNodeIP);

    clients.deleteAll();
    Kademlia::setClientList(nullptr);
    theApp.clientList = nullptr;
}

// End to end: offer stored, Kad restarted, the next buddy search asks the stored node
// straight away (it is not in the routing table), and its answer queues it as our buddy.
void tst_KadUDPListener::buddySearch_asksRememberedNodeAfterRestart()
{
    ClientList clients;
    theApp.clientList = &clients;
    Kademlia::setClientList(&clients);
    eMule::testing::KadFixture kadFixture;   // TCP firewalled, UDP unverified

    // The offer is dialled at once, which marks the list Connecting; deleteAll() does not
    // reset that. A separate list keeps it out of the restarted session.
    {
        ClientList offerClients;
        theApp.clientList = &offerClients;
        Kademlia::setClientList(&offerClients);
        Kademlia::getInstanceUDPListener()->sendFindBuddyReq(kNodeIP, kNodeUdp, KadUDPKey(0), nullptr);
        deliver(buddyAnswer(), kNodeIP);
        QCOMPARE(Kademlia::buddyStore()->entries().size(), size_t{1});
        offerClients.deleteAll();
        theApp.clientList = &clients;
        Kademlia::setClientList(&clients);
    }

    kadFixture.kad().stop();
    kadFixture.kad().start(&kadFixture.kadPrefs());

    QByteArray request;
    uint32 requestIP = 0;
    uint16 requestPort = 0;
    const auto conn = QObject::connect(
        Kademlia::getInstanceUDPListener(), &KademliaUDPListener::packetToSend,
        [&](const QByteArray& data, uint32 ip, uint16 port) {
            if (ip == kNodeIP && !data.isEmpty()
                && static_cast<uint8>(data[0]) == KADEMLIA_FINDBUDDY_REQ) {
                request = data;
                requestIP = ip;
                requestPort = port;
            }
        });
    const auto disconnect = qScopeGuard([&] { QObject::disconnect(conn); });

    // Connected and due: the next process() tick starts the search.
    kadFixture.kadPrefs().setLastContact();
    kadFixture.kadPrefs().setFindBuddy(true);
    QTRY_VERIFY_WITH_TIMEOUT(!request.isEmpty(), 5000);
    QCOMPARE(requestPort, kNodeUdp);

    // [opcode] BuddyID (~our Kad ID), our client hash, our TCP port, our connect options
    QCOMPARE(request.size(), 1 + 35);
    SafeMemFile in(reinterpret_cast<const uint8*>(request.constData()) + 1, 35);
    UInt128 buddyID = io::readUInt128(in);
    buddyID.xorWith(UInt128(true));
    QVERIFY(buddyID == kadFixture.kadPrefs().kadId());
    QVERIFY(io::readUInt128(in) == kadFixture.kadPrefs().clientHash());
    in.readUInt16();
    QCOMPARE(in.readUInt8(), kadFixture.kadPrefs().myConnectOptions());

    // Out-tracked, so the answer is taken and refreshes the stored offer.
    const std::time_t askedAt = Kademlia::buddyStore()->entries().front().lastAsked;
    QVERIFY(askedAt != 0);
    deliver(buddyAnswer(), kNodeIP);
    UpDownClient* buddy = clients.findByConnIP(qToBigEndian(kNodeIP), kNodeTcp);
    QVERIFY(buddy != nullptr);
    QCOMPARE(buddy->kadState(), KadState::ConnectingBuddy);   // dialled at once
    QVERIFY(Kademlia::buddyStore()->entries().front().lastOffered >= askedAt);

    clients.deleteAll();
    Kademlia::setClientList(nullptr);
    theApp.clientList = nullptr;
}

// Each request used to allocate a client of its own, with whatever TCP port it named.
void tst_KadUDPListener::firewalledReq_repeatedMakesOneClient()
{
    ClientList clients;
    theApp.clientList = &clients;
    Kademlia::setClientList(&clients);
    eMule::testing::KadFixture kadFixture;

    SafeMemFile io;
    io.writeUInt8(KADEMLIA_FIREWALLED_REQ);
    io.writeUInt16(kNodeTcp);

    // Unkeyed from no known contact: a forged source could aim our TCP dial
    // anywhere, so it is dropped.
    // (own IP per case: the flood tracker would drop repeats from one IP)
    const uint32 unknown = kNodeIP + 1, unverified = kNodeIP + 2;
    deliver(io.buffer(), unknown);
    QCOMPARE(clients.clientCount(), 0);

    // An unverified pre-v7 contact: still dropped (its HELLO is forgeable too).
    auto* zone = Kademlia::getInstanceRoutingZone();
    QVERIFY(zone->addOrUpdateContact(UInt128(uint32{0x0BAE}), unverified, kNodeUdp, kNodeTcp,
                                     KADEMLIA_VERSION6_49aBETA, KadUDPKey(0), false));
    deliver(io.buffer(), unverified);
    QCOMPARE(clients.clientCount(), 0);

    // Legacy pre-v7 peers send KADEMLIA_FIREWALLED_REQ without UDP receiver keys;
    // from a verified one, unkeyed requests are accepted and deduplicated per IP.
    QVERIFY(zone->addOrUpdateContact(UInt128(uint32{0x0BAD}), kNodeIP, kNodeUdp, kNodeTcp,
                                     KADEMLIA_VERSION6_49aBETA, KadUDPKey(0), true));
    deliver(io.buffer(), kNodeIP);
    deliver(io.buffer(), kNodeIP);

    QCOMPARE(clients.clientCount(), 1);
    UpDownClient* probe = clients.findByConnIP(qToBigEndian(kNodeIP), kNodeTcp);
    QVERIFY(probe != nullptr);
    QCOMPARE(probe->kadState(), KadState::QueuedFwCheck);

    clients.deleteAll();
    Kademlia::setClientList(nullptr);
    theApp.clientList = nullptr;
}

// FIREWALLED2_REQ is only ever sent from a hello handler with that hello's key, so
// one without a valid receiver key has a forged source (aMule #2315). Unkeyed is
// fine only after our own unkeyed HELLO_REQ to that IP.
void tst_KadUDPListener::firewalled2Req_needsValidReceiverKey()
{
    ClientList clients;
    theApp.clientList = &clients;
    Kademlia::setClientList(&clients);
    eMule::testing::KadFixture kadFixture;
    auto cleanup = qScopeGuard([&] {
        clients.deleteAll();
        Kademlia::setClientList(nullptr);
        theApp.clientList = nullptr;
    });

    SafeMemFile io;
    io.writeUInt8(KADEMLIA_FIREWALLED2_REQ);
    io.writeUInt16(kNodeTcp);
    io::writeUInt128(io, UInt128(uint32{0xC0FFEE}));
    io.writeUInt8(0);
    const QByteArray packet = io.buffer();
    auto send = [&](uint32 ip, bool validKey) {
        Kademlia::getInstanceUDPListener()->processPacket(
            reinterpret_cast<const uint8*>(packet.constData()), static_cast<uint32>(packet.size()),
            ip, kNodeUdp, validKey, KadUDPKey(0x1234, 0x0A000001), validKey);
    };
    auto probe = [&](uint32 ip) { return clients.findByConnIP(qToBigEndian(ip), kNodeTcp); };

    const uint32 forged = 0x4D010210, keyed = 0x4D010211, helloed = 0x4D010212;
    send(forged, false);
    QVERIFY(probe(forged) == nullptr);

    send(keyed, true);
    QVERIFY(probe(keyed) != nullptr);

    // Unkeyed HELLO_REQ, as findNodeIDByIP sends: its unkeyed check is dropped too (as aMule)
    Kademlia::getInstanceUDPListener()->sendMyDetails(KADEMLIA2_HELLO_REQ, helloed, kNodeUdp,
                                                      KADEMLIA_VERSION, KadUDPKey(), nullptr, false);
    send(helloed, false);
    QVERIFY(probe(helloed) == nullptr);
}

namespace {
// the index load thread logs too
QMutex g_kadLinesMutex;
QStringList g_kadLines;
QStringList kadLines()
{
    const QMutexLocker lock(&g_kadLinesMutex);
    return g_kadLines;
}
void clearKadLines()
{
    const QMutexLocker lock(&g_kadLinesMutex);
    g_kadLines.clear();
}
void captureKad(QtMsgType, const QMessageLogContext& ctx, const QString& msg)
{
    if (ctx.category && qstrcmp(ctx.category, "emule.kad") == 0) {
        const QMutexLocker lock(&g_kadLinesMutex);
        g_kadLines << msg;
    }
}
} // namespace

// Requests that trust the source IP log whether it was proven (audit 9c, aMule #2315).
// "missing" (key 0) and "wrong" (some other key) are told apart. Counted in the minute's
// tally line, not one line per packet.
void tst_KadUDPListener::ipTrustingRequest_logsReceiverKeyState()
{
    eMule::testing::KadFixture kadFixture;
    const bool wasOn = isKadLoggingEnabled();
    setKadLogging(true);
    QLoggingCategory::setFilterRules(QStringLiteral("emule.kad.debug=true"));
    clearKadLines();
    const QtMessageHandler prev = qInstallMessageHandler(captureKad);
    auto restore = qScopeGuard([&] {
        qInstallMessageHandler(prev);
        setKadLogging(wasOn);
        QLoggingCategory::setFilterRules(QString());
    });

    SafeMemFile io;   // CALLBACK_REQ: buddyID, fileID, TCP port
    io.writeUInt8(KADEMLIA_CALLBACK_REQ);
    io::writeUInt128(io, UInt128(uint32{1}));
    io::writeUInt128(io, UInt128(uint32{2}));
    io.writeUInt16(kNodeTcp);
    const QByteArray packet = io.buffer();

    struct Case { bool valid; uint32 senderKey; bool sent; const char* state; };
    const Case cases[] = {
        {true,  0x1234, true,  "valid"},
        {false, 0x1234, true,  "wrong"},
        {false, 0x1234, false, "missing"},
        {false, 0,      false, "unencrypted"},
    };
    uint32 ip = 0x0B000001;   // one IP per case, clear of the flood limit
    for (const Case& c : cases) {
        clearKadLines();
        Kademlia::getInstanceUDPListener()->processPacket(
            reinterpret_cast<const uint8*>(packet.constData()), static_cast<uint32>(packet.size()),
            ip++, kNodeUdp, c.valid, KadUDPKey(c.senderKey, 0x0A000001), c.sent);
        flushKadTally(true);
        const QString want = QStringLiteral("CALLBACK_REQ in, receiver key %1 ×1").arg(QLatin1StringView(c.state));
        const QStringList lines = kadLines();
        QVERIFY2(std::ranges::any_of(lines, [&](const QString& l) { return l.contains(want); }),
                 qPrintable(want + QStringLiteral(" | got: ") + lines.join(u'|')));
    }
}

// A source request is exactly 26 bytes (MFC KademliaUDPListener.cpp:1093-1101). A
// 32-byte floor dropped every one of them, so stored sources were never handed out.
// Unkeyed v2 checks are not sent (aMule drops them); both the skip and the
// receive-side drop leave a Kad log line.
void tst_KadUDPListener::firewalled2_unkeyedSkipsAndDropsAreLogged()
{
    eMule::testing::KadFixture kadFixture;
    const bool wasOn = isKadLoggingEnabled();
    setKadLogging(true);
    QLoggingCategory::setFilterRules(QStringLiteral("emule.kad.debug=true"));
    clearKadLines();
    const QtMessageHandler prev = qInstallMessageHandler(captureKad);
    auto restore = qScopeGuard([&] {
        qInstallMessageHandler(prev);
        setKadLogging(wasOn);
        QLoggingCategory::setFilterRules(QString());
    });
    auto* listener = Kademlia::getInstanceUDPListener();
    auto has = [](const char* text) {
        const QStringList lines = kadLines();
        return std::ranges::any_of(lines, [text](const QString& l) { return l.contains(QLatin1StringView(text)); });
    };

    listener->firewalledCheck(0x4D020001, kNodeUdp, KadUDPKey(), KADEMLIA_VERSION);
    QVERIFY(has("FIREWALLED2_REQ to 77.2.0.1"));
    QVERIFY(has("skipped"));
    QVERIFY(!has("Sent FIREWALLED2_REQ"));

    // Key bound to our IP while still unknown (0) is released on the wire, as in MFC
    clearKadLines();
    listener->firewalledCheck(0x4D020002, kNodeUdp, KadUDPKey(0x1234, theApp.publicIP()), KADEMLIA_VERSION);
    QVERIFY(has("Sent FIREWALLED2_REQ (v2) to 77.2.0.2"));

    // v1 has no key field: still sent
    clearKadLines();
    listener->firewalledCheck(0x4D020003, kNodeUdp, KadUDPKey(), KADEMLIA_VERSION6_49aBETA);
    QVERIFY(has("Sent FIREWALLED_REQ (v1)"));

    clearKadLines();
    SafeMemFile io;
    io.writeUInt8(KADEMLIA_FIREWALLED2_REQ);
    io.writeUInt16(kNodeTcp);
    io::writeUInt128(io, UInt128(uint32{0xC0FFEE}));
    io.writeUInt8(0);
    const QByteArray packet = io.buffer();
    listener->processPacket(reinterpret_cast<const uint8*>(packet.constData()),
                            static_cast<uint32>(packet.size()), 0x4D020004, kNodeUdp, false,
                            KadUDPKey(), false);
    QVERIFY(has("FIREWALLED2_REQ from 77.2.0.4"));
    QVERIFY(has("dropped"));
}

void tst_KadUDPListener::searchSourceReq_minimalPacketIsServed()
{
    eMule::testing::KadFixture kadFixture;
    auto* indexed = Kademlia::getInstanceIndexed();
    QTRY_VERIFY(indexed->isLoaded());

    const UInt128 fileID(uint32{0x51C0FFEE});
    auto* entry = new Entry();
    entry->m_address = Address::fromHostOrder(0x4D0A0B0C);
    entry->m_tcpPort = 4662;
    entry->m_udpPort = 4672;
    entry->addTag(Tag(uint8{FT_SOURCETYPE}, uint32{1}));
    uint8 load = 0;
    QVERIFY(indexed->addSources(fileID, UInt128(uint32{0x50}), entry, load));

    int answers = 0;
    QObject::connect(Kademlia::getInstanceUDPListener(), &KademliaUDPListener::packetToSend,
                     this, [&answers](const QByteArray& data) {
                         if (!data.isEmpty() && uint8(data[0]) == KADEMLIA2_SEARCH_RES)
                             ++answers;
                     });

    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_SEARCH_SOURCE_REQ);
    io::writeUInt128(io, fileID);
    io.writeUInt16(0);
    io.writeUInt64(0);
    QCOMPARE(io.buffer().size(), qsizetype{27});   // opcode + 26

    // One byte short: MFC's reader throws, we drop it.
    deliver(io.buffer().left(26), kNodeIP);
    QCOMPARE(answers, 0);

    deliver(io.buffer(), kNodeIP);
    QCOMPARE(answers, 1);

    QObject::disconnect(Kademlia::getInstanceUDPListener(), nullptr, this, nullptr);
}

namespace {

constexpr uint32 kLanIP = 0xC0A80105;   // 192.168.1.5: publishes pass the distance check

/// Collects what the listener sends: result counts of SEARCH_RES, number of PUBLISH_RES.
struct SentSpy {
    int results = 0;
    int publishAnswers = 0;
    QMetaObject::Connection conn;

    SentSpy()
    {
        conn = QObject::connect(Kademlia::getInstanceUDPListener(),
                                &KademliaUDPListener::packetToSend,
                                [this](const QByteArray& data) {
            if (data.isEmpty())
                return;
            if (uint8(data[0]) == KADEMLIA2_PUBLISH_RES)
                ++publishAnswers;
            // opcode, sender ID, key ID, count
            if (uint8(data[0]) == KADEMLIA2_SEARCH_RES && data.size() >= 35)
                results += qFromLittleEndian<quint16>(data.constData() + 33);
        });
    }
    ~SentSpy() { QObject::disconnect(conn); }
};

QByteArray publishRequest(uint8 opcode, const UInt128& fileID, const UInt128& sourceID,
                          const std::vector<Tag>& tags)
{
    SafeMemFile io;
    io.writeUInt8(opcode);
    io::writeUInt128(io, fileID);
    io::writeUInt128(io, sourceID);
    io::writeKadTagList(io, tags);
    return io.buffer();
}

/// Tag lists of every result in the SEARCH_RES packets sent while alive.
struct ResultTagSpy {
    std::vector<std::vector<Tag>> results;
    QMetaObject::Connection conn;

    ResultTagSpy()
    {
        conn = QObject::connect(Kademlia::getInstanceUDPListener(),
                                &KademliaUDPListener::packetToSend,
                                [this](const QByteArray& data) {
            if (data.size() < 35 || uint8(data[0]) != KADEMLIA2_SEARCH_RES)
                return;
            SafeMemFile io(data.mid(33));   // past opcode, sender ID, key ID
            for (uint16 n = io.readUInt16(); n > 0; --n) {
                io::readUInt128(io);         // answer
                results.push_back(io::readKadTagList(io));
            }
        });
    }
    ~ResultTagSpy() { QObject::disconnect(conn); }
};

int countTags(const std::vector<Tag>& tags, uint8 id)
{
    return static_cast<int>(std::ranges::count_if(tags, [id](const Tag& t) { return t.nameId() == id; }));
}

const Tag* findTag(const std::vector<Tag>& tags, uint8 id)
{
    const auto it = std::ranges::find_if(tags, [id](const Tag& t) { return t.nameId() == id; });
    return it == tags.end() ? nullptr : &*it;
}

QByteArray sourceRequest(const UInt128& fileID, uint16 start, uint64 size)
{
    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_SEARCH_SOURCE_REQ);
    io::writeUInt128(io, fileID);
    io.writeUInt16(start);
    io.writeUInt64(size);
    return io.buffer();
}

} // namespace

// C90: the publisher's size went into the tag list, never into the field the
// serving filter compares (MFC KademliaUDPListener.cpp:1322-1330).
void tst_KadUDPListener::publishSource_sizeFeedsTheServingFilter()
{
    eMule::testing::KadFixture kadFixture;
    QTRY_VERIFY(Kademlia::getInstanceIndexed()->isLoaded());
    const UInt128 fileID(uint32{0x51C0FFE1});
    SentSpy spy;

    deliver(publishRequest(KADEMLIA2_PUBLISH_SOURCE_REQ, fileID, UInt128(uint32{0x50}),
                           {Tag(uint8{FT_SOURCETYPE}, uint32{1}),
                            Tag(uint8{FT_SOURCEPORT}, uint32{4662}),
                            Tag(uint8{FT_FILESIZE}, uint32{1000})}),
            kLanIP);
    QCOMPARE(spy.publishAnswers, 1);

    deliver(sourceRequest(fileID, 0, 2000), kNodeIP);   // another file size
    QCOMPARE(spy.results, 0);
    deliver(sourceRequest(fileID, 0, 1000), kNodeIP);
    QCOMPARE(spy.results, 1);
    deliver(sourceRequest(fileID, 0, 0), kNodeIP);      // size unknown to the asker
    QCOMPARE(spy.results, 2);
}

// 0.50a publishes a > 4 GiB size as an 8-byte BSOB (MFC KademliaUDPListener.cpp:1324);
// it read as 0, so the entry was refused although PUBLISH_RES went out.
void tst_KadUDPListener::publishSource_bsobFileSizeIsRead()
{
    eMule::testing::KadFixture kadFixture;
    QTRY_VERIFY(Kademlia::getInstanceIndexed()->isLoaded());
    const UInt128 fileID(uint32{0x51C0FFE5});
    constexpr uint64 kSize = 5ull * 1024 * 1024 * 1024 + 123;   // 5 GiB + 123
    QByteArray sizeLE(8, '\0');
    qToLittleEndian<quint64>(kSize, sizeLE.data());
    SentSpy spy;

    deliver(publishRequest(KADEMLIA2_PUBLISH_SOURCE_REQ, fileID, UInt128(uint32{0x51}),
                           {Tag(uint8{FT_SOURCETYPE}, uint32{1}),
                            Tag(uint8{FT_SOURCEPORT}, uint32{4662}),
                            Tag::makeBsob(uint8{FT_FILESIZE}, sizeLE)}),
            kLanIP);
    QCOMPARE(spy.publishAnswers, 1);

    deliver(sourceRequest(fileID, 0, 1000), kNodeIP);    // another size: filtered
    QCOMPARE(spy.results, 0);
    deliver(sourceRequest(fileID, 0, kSize), kNodeIP);   // stored with the BSOB size
    QCOMPARE(spy.results, 1);
}

// Stored source publishes are counted by how the publisher says it is reachable.
void tst_KadUDPListener::publishSource_countsReachabilityPerSourceType()
{
    eMule::testing::ScopedStatistics stats;
    eMule::testing::KadFixture kadFixture;
    QTRY_VERIFY(Kademlia::getInstanceIndexed()->isLoaded());
    const UInt128 fileID(uint32{0x51C0FFE2});
    SentSpy spy;

    uint32 nextSource = 0x60;
    const auto publish = [&](std::vector<Tag> tags) {
        tags.emplace_back(uint8{FT_SOURCEPORT}, uint32{4662});
        // one sender each: the flood limit is per IP
        deliver(publishRequest(KADEMLIA2_PUBLISH_SOURCE_REQ, fileID, UInt128(nextSource), tags),
                kLanIP + (nextSource << 8));
        ++nextSource;
    };
    const Tag buddyIP(uint8{FT_SERVERIP}, uint32{0x0A0B0C0D});

    publish({Tag(uint8{FT_SOURCETYPE}, uint32{1})});
    publish({Tag(uint8{FT_SOURCETYPE}, uint32{4})});
    publish({Tag(uint8{FT_SOURCETYPE}, uint32{3}), buddyIP});
    publish({Tag(uint8{FT_SOURCETYPE}, uint32{5})});            // firewalled, no buddy
    publish({Tag(uint8{FT_SOURCETYPE}, uint32{6})});
    publish({Tag(uint8{FT_SOURCETYPE}, uint32{9})});            // unknown type
    publish({});                                                // not a source: not stored
    QCOMPARE(spy.publishAnswers, 6);

    const KadCounters& kad = stats->kadSession();
    QCOMPARE(kad.sourcesOpen, uint64{2});
    QCOMPARE(kad.sourcesBuddy, uint64{1});
    QCOMPARE(kad.sourcesNoBuddy, uint64{1});
    QCOMPARE(kad.sourcesDirectCallback, uint64{1});
}

// C99: the start position counts stored sources, whatever their size
// (MFC Indexed.cpp:723-728) — else pages overlap for a client that pages.
void tst_KadUDPListener::searchSourceReq_pagingCountsBeforeTheSizeFilter()
{
    eMule::testing::KadFixture kadFixture;
    auto* indexed = Kademlia::getInstanceIndexed();
    QTRY_VERIFY(indexed->isLoaded());
    const UInt128 fileID(uint32{0x51C0FFE2});

    const auto add = [&](uint32 ip, uint32 sourceID, uint64 size) {
        auto* entry = new Entry();
        entry->m_address = Address::fromHostOrder(ip);
        entry->m_tcpPort = 4662;
        entry->m_udpPort = 4672;
        entry->m_size = size;
        entry->addTag(Tag(uint8{FT_SOURCETYPE}, uint32{1}));
        uint8 load = 0;
        return indexed->addSources(fileID, UInt128(sourceID), entry, load);
    };
    // newest first in the list: [2000, 1000]
    QVERIFY(add(0x4D0A0B01, 0x51, 1000));
    QVERIFY(add(0x4D0A0B02, 0x52, 2000));

    SentSpy spy;
    deliver(sourceRequest(fileID, 1, 1000), kNodeIP);
    QCOMPARE(spy.results, 1);
}

// C100: a rejected note (here: no tags) gets no PUBLISH_RES. C90: a note's size
// is a field the serving filter reads (MFC KademliaUDPListener.cpp:1540-1574).
void tst_KadUDPListener::publishNotes_rejectedNoteGetsNoAnswer()
{
    eMule::testing::KadFixture kadFixture;
    QTRY_VERIFY(Kademlia::getInstanceIndexed()->isLoaded());
    const UInt128 fileID(uint32{0x0707E6});
    SentSpy spy;

    deliver(publishRequest(KADEMLIA2_PUBLISH_NOTES_REQ, fileID, UInt128(uint32{0x60}), {}),
            kLanIP);
    QCOMPARE(spy.publishAnswers, 0);

    deliver(publishRequest(KADEMLIA2_PUBLISH_NOTES_REQ, fileID, UInt128(uint32{0x60}),
                           {Tag(uint8{FT_FILENAME}, QStringLiteral("a.avi")),
                            Tag(uint8{FT_FILESIZE}, uint32{1000}),
                            Tag(uint8{FT_FILERATING}, uint32{4})}),
            kLanIP);
    QCOMPARE(spy.publishAnswers, 1);

    // the size is a field now: a request for another size finds nothing
    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_SEARCH_NOTES_REQ);
    io::writeUInt128(io, fileID);
    io.writeUInt64(2000);
    deliver(io.buffer(), kNodeIP);
    QCOMPARE(spy.results, 0);
}

// A note keeps name, size, rating and a capped comment; any other tag is dropped.
void tst_KadUDPListener::publishNotes_unknownTagsDropped()
{
    eMule::testing::KadFixture kadFixture;
    QTRY_VERIFY(Kademlia::getInstanceIndexed()->isLoaded());
    const UInt128 fileID(uint32{0x0707E7});
    SentSpy spy;

    deliver(publishRequest(KADEMLIA2_PUBLISH_NOTES_REQ, fileID, UInt128(uint32{0x61}),
                           {Tag(uint8{FT_FILENAME}, QStringLiteral("a.avi")),
                            Tag(uint8{FT_FILESIZE}, uint32{1000}),
                            Tag(uint8{FT_FILERATING}, uint32{4}),
                            Tag(uint8{FT_DESCRIPTION}, QString(600, u'x')),
                            Tag(uint8{FT_MEDIA_ARTIST}, QStringLiteral("junk")),
                            Tag(QByteArrayLiteral("spam"), QStringLiteral("junk"))}),
            kLanIP);
    QCOMPARE(spy.publishAnswers, 1);

    ResultTagSpy tags;
    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_SEARCH_NOTES_REQ);
    io::writeUInt128(io, fileID);
    io.writeUInt64(1000);
    deliver(io.buffer(), kNodeIP);
    QCOMPARE(tags.results.size(), size_t{1});
    const std::vector<Tag>& note = tags.results.front();
    QCOMPARE(note.size(), size_t{4});   // name, size, rating, comment
    QVERIFY(findTag(note, FT_FILERATING) != nullptr);
    const Tag* comment = findTag(note, FT_DESCRIPTION);
    QVERIFY(comment != nullptr);
    QCOMPARE(comment->strValue().size(), qsizetype{512});
    QVERIFY(findTag(note, FT_MEDIA_ARTIST) == nullptr);
}

// The stored source IP is the packet's; one the publisher sends would win on
// serving and on reload, pointing searchers at any host.
void tst_KadUDPListener::publishSource_injectedSourceIpTagIsDropped()
{
    eMule::testing::KadFixture kadFixture;
    QTRY_VERIFY(Kademlia::getInstanceIndexed()->isLoaded());
    const UInt128 fileID(uint32{0x51C0FFE3});
    SentSpy spy;

    deliver(publishRequest(KADEMLIA2_PUBLISH_SOURCE_REQ, fileID, UInt128(uint32{0x52}),
                           {Tag(uint8{FT_SOURCEIP}, uint32{0x01020304}),   // before ours
                            Tag(uint8{FT_SOURCETYPE}, uint32{1}),
                            Tag(uint8{FT_SOURCEPORT}, uint32{4662}),
                            Tag(uint8{FT_SOURCEIP}, uint32{0x05060708})}), // after ours
            kLanIP);
    QCOMPARE(spy.publishAnswers, 1);

    ResultTagSpy tags;
    deliver(sourceRequest(fileID, 0, 0), kNodeIP);
    QCOMPARE(tags.results.size(), size_t{1});
    const std::vector<Tag>& source = tags.results.front();
    QCOMPARE(countTags(source, FT_SOURCEIP), 1);
    QCOMPARE(findTag(source, FT_SOURCEIP)->intValue(), kLanIP);
}

// ipv6-spec §5.6.2: type 7, bpv and pointer records only with a valid receiver key —
// the key proves the publisher receives at the IPv4 stamped into FT_SOURCEIP.
void tst_KadUDPListener::publishSource_routeRecordsNeedAReceiverKey()
{
    eMule::testing::KadFixture kadFixture;
    QTRY_VERIFY(Kademlia::getInstanceIndexed()->isLoaded());
    const UInt128 fileID(uint32{0x51C0FFE4});
    SentSpy spy;

    uint32 nextSource = 0x70;
    const auto publish = [&](const UInt128& key, std::vector<Tag> tags, bool keyed) {
        tags.emplace_back(uint8{FT_SOURCEPORT}, uint32{4662});
        const QByteArray packet = publishRequest(KADEMLIA2_PUBLISH_SOURCE_REQ, key, UInt128(nextSource), tags);
        Kademlia::getInstanceUDPListener()->processPacket(
            reinterpret_cast<const uint8*>(packet.constData()), static_cast<uint32>(packet.size()),
            kLanIP + (nextSource << 8), kNodeUdp, keyed, KadUDPKey(0));
        ++nextSource;
    };
    const Tag bpv(QByteArrayLiteral(TAG_BUDDYPOINTER), uint32{KAD_POINTER_VERSION});
    const Tag type3(uint8{FT_SOURCETYPE}, uint32{3});
    const Tag type7(uint8{FT_SOURCETYPE}, uint32{7});
    const Tag buddyIP(uint8{FT_SERVERIP}, uint32{0x0A0B0C0D});

    // Without the key: refused, no PUBLISH_RES
    publish(fileID, {type7, bpv}, false);
    publish(fileID, {type3, buddyIP, bpv}, false);
    publish(Search::pointerKey(UInt128(nextSource)), {type3, buddyIP}, false);
    QCOMPARE(spy.publishAnswers, 0);

    // A classic record stays open to the installed base
    publish(fileID, {type3, buddyIP}, false);
    QCOMPARE(spy.publishAnswers, 1);

    // With the key: stored, bpv once
    publish(fileID, {type3, buddyIP, bpv, bpv}, true);
    publish(Search::pointerKey(UInt128(nextSource)), {type3, buddyIP}, true);
    QCOMPARE(spy.publishAnswers, 3);

    ResultTagSpy tags;
    deliver(sourceRequest(fileID, 0, 0), kNodeIP);
    QCOMPARE(tags.results.size(), size_t{2});
    int bpvCount = 0;
    for (const auto& r : tags.results)
        bpvCount += static_cast<int>(std::ranges::count_if(r, [](const Tag& t) {
            return t.nameId() == 0 && t.name() == QByteArrayLiteral(TAG_BUDDYPOINTER);
        }));
    QCOMPARE(bpvCount, 1);
}

// A restrictive request whose expression does not parse must not be served as
// "everything for this keyword". MFC throws "Invalid search expression".
void tst_KadUDPListener::searchKeyReq_brokenExpressionIsNotAnswered()
{
    eMule::testing::KadFixture kadFixture;
    auto* indexed = Kademlia::getInstanceIndexed();
    QTRY_VERIFY(indexed->isLoaded());
    const UInt128 keyID(uint32{0x4B3E1});
    auto* entry = new KeyEntry();
    entry->m_address = Address::fromHostOrder(0x4D0A0B0C);
    entry->setFileName(QStringLiteral("ubuntu.iso"));
    entry->m_size = 1024;
    uint8 load = 0;
    QVERIFY(indexed->addKeyword(keyID, UInt128(uint32{0x70}), entry, load));

    const auto request = [&](uint16 startPos, const QByteArray& expr) {
        SafeMemFile io;
        io.writeUInt8(KADEMLIA2_SEARCH_KEY_REQ);
        io::writeUInt128(io, keyID);
        io.writeUInt16(startPos);
        if (!expr.isEmpty())
            io.write(expr.constData(), expr.size());
        return io.buffer();
    };

    SentSpy spy;
    deliver(request(0x8000, QByteArray(1, char(0x07))), kNodeIP);   // unknown operator
    deliver(request(0x8000, {}), kNodeIP + 0x100);                  // flag, no expression
    QCOMPARE(spy.results, 0);

    deliver(request(0, {}), kNodeIP + 0x200);                       // plain: answered
    QCOMPARE(spy.results, 1);
}

namespace {

constexpr uint32 kBootstrapIP = 0x4E010101;   // 78.1.1.1

struct ListedContact {
    UInt128 id;
    uint32 ip;
    uint8 version;
};

/// BOOTSTRAP_RES from kBootstrapIP listing @p contacts. Asks for it first, so it
/// passes the out-track check.
void bootstrapAnswer(const std::vector<ListedContact>& contacts)
{
    Kademlia::getInstanceUDPListener()->sendNullPacket(KADEMLIA2_BOOTSTRAP_REQ, kBootstrapIP,
                                                       kNodeUdp, KadUDPKey(0), nullptr);
    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_BOOTSTRAP_RES);
    io::writeUInt128(io, UInt128(uint32{0xB007}));
    io.writeUInt16(kNodeTcp);
    io.writeUInt8(KADEMLIA_VERSION);
    io.writeUInt16(static_cast<uint16>(contacts.size()));
    for (const auto& c : contacts) {
        io::writeUInt128(io, c.id);
        io.writeUInt32(c.ip);
        io.writeUInt16(kNodeUdp);
        io.writeUInt16(kNodeTcp);
        io.writeUInt8(c.version);
    }
    deliver(io.buffer(), kBootstrapIP);
}

const std::vector<ListedContact> kListed = {
    {UInt128(uint32{0xC0A1}), 0x4D020001, KADEMLIA_VERSION},        // 77.2.0.1
    {UInt128(uint32{0xC0A2}), 0x4F030001, KADEMLIA_VERSION8_49b},   // 79.3.0.1
    {UInt128(uint32{0xC0A3}), 0x50040001, KADEMLIA_VERSION5_48a},   // 80.4.0.1, legacy
};

} // namespace

// Cold start used to take every listed contact as IP-verified (MFC does), so one
// forged answer could seed the table that lookups draw from.
void tst_KadUDPListener::bootstrapRes_contactsStartUnverified()
{
    eMule::testing::KadFixture kadFixture;
    auto* zone = Kademlia::getInstanceRoutingZone();
    QCOMPARE(zone->getNumContacts(), uint32{0});

    bootstrapAnswer(kListed);
    for (const auto& c : kListed) {
        const Contact* contact = zone->getContact(c.id);
        QVERIFY(contact != nullptr);
        QVERIFY(!contact->isIpVerified());
    }
}

// Each new listed contact gets a HELLO right away; its answer verifies it.
void tst_KadUDPListener::bootstrapRes_sendsHelloToEachContact()
{
    eMule::testing::KadFixture kadFixture;
    std::vector<uint32> helloTo;
    const auto conn = QObject::connect(Kademlia::getInstanceUDPListener(),
                                       &KademliaUDPListener::packetToSend,
                                       [&helloTo](const QByteArray& data, uint32 destIP) {
        if (!data.isEmpty() && uint8(data[0]) == KADEMLIA2_HELLO_REQ)
            helloTo.push_back(destIP);
    });
    const auto guard = qScopeGuard([&] { QObject::disconnect(conn); });

    bootstrapAnswer(kListed);
    QCOMPARE(helloTo.size(), kListed.size());
    for (const auto& c : kListed)
        QVERIFY(std::ranges::find(helloTo, c.ip) != helloTo.end());

    // Already known: listed again, no update and no second HELLO.
    helloTo.clear();
    bootstrapAnswer(kListed);
    QVERIFY(helloTo.empty());
}

// The incoming search graph: who asked (by address in our table), our ID, whom we handed out.
// 16 + 2 + 1 + 2 = 21 bytes is a whole answer listing no contacts; the old 23-byte
// minimum dropped it. The responder is added, but not as a HELLO (MFC bFromHello=false).
void tst_KadUDPListener::bootstrapRes_emptyListIsAccepted()
{
    eMule::testing::KadFixture kadFixture;
    QVERIFY(Kademlia::s_bootstrapList.empty());
    bootstrapAnswer({});
    const Contact* responder = Kademlia::getInstanceRoutingZone()->getContact(UInt128(uint32{0xB007}));
    QVERIFY(responder != nullptr);
    QVERIFY(!responder->getReceivedHelloPacket());
}

void tst_KadUDPListener::nodeLookupReq_notesAskerAndHandedContacts()
{
    eMule::testing::KadFixture kadFixture;
    auto* zone = Kademlia::getInstanceRoutingZone();
    const UInt128 asker(uint32{0xA5C0});
    QVERIFY(zone->addUnfiltered(asker, kNodeIP, kNodeUdp, kNodeTcp, 8, KadUDPKey(0), true, false, false, false));
    zone->getContact(asker)->updateType();
    for (uint32 i = 1; i <= 5; ++i) {
        const UInt128 id(i * 0x1000);
        QVERIFY(zone->addUnfiltered(id, 0x4D000000 + (i << 16) + 7, 4672, 4662, 8, KadUDPKey(0), true, false, false, false));
        zone->getContact(id)->updateType();   // type 2: handed out
    }

    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_REQ);
    io.writeUInt8(KADEMLIA_FIND_NODE);
    io::writeUInt128(io, UInt128(uint32{0x3000}));
    io::writeUInt128(io, RoutingZone::localKadId());
    deliver(io.buffer(), kNodeIP);

    const auto& log = Kademlia::getInstanceUDPListener()->incomingLog();
    const auto all = log.snapshot();
    QVERIFY(!all.empty());
    QCOMPARE(log.size(), all.size());   // count-only tab title
    const IncomingRequest& r = all.front();
    QCOMPARE(r.type, IncomingType::NodeLookup);
    QVERIFY(r.answered);
    QCOMPARE(r.wanted, int32_t{KADEMLIA_FIND_NODE});
    QVERIFY(r.hasAsker);
    QCOMPARE(r.asker, asker);
    QCOMPARE(r.own, RoutingZone::localKadId());
    QVERIFY(!r.handed.empty());
    QCOMPARE(static_cast<int32_t>(r.handed.size()), r.contacts);
    for (const auto& h : r.handed)
        QVERIFY(zone->getContact(h.id) != nullptr);

    const auto found = log.find(r.id);
    QVERIFY(found.has_value());
    QCOMPARE(found->handed.size(), r.handed.size());
    QVERIFY(!log.find(r.id + 1000).has_value());
}

// Source/notes requests carry the file hash only: the incoming log names the file from
// the index (keyword entry, stored note) and marks the name as looked up.
void tst_KadUDPListener::fileHashReqs_nameLookedUpFromIndex()
{
    eMule::testing::KadFixture kadFixture;
    auto* indexed = Kademlia::getInstanceIndexed();
    QTRY_VERIFY(indexed->isLoaded());

    const UInt128 keyedFile(uint32{0x0A11CE});
    auto* key = new KeyEntry();
    key->m_address = Address::fromHostOrder(0x4D0A0B0C);
    key->setFileName(QStringLiteral("holiday video.avi"));
    key->m_size = 4096;
    key->addTag(Tag(uint8{FT_FILETYPE}, QStringLiteral("Video")));
    uint8 load = 0;
    QVERIFY(indexed->addKeyword(UInt128(uint32{0x77}), keyedFile, key, load));

    const UInt128 notedFile(uint32{0x0B0B});
    auto* note = new Entry();
    note->m_address = Address::fromHostOrder(0x4D0A0B0D);
    note->setFileName(QStringLiteral("noted.iso"));
    note->addTag(Tag(QByteArrayLiteral("comment"), QStringLiteral("fine")));
    QVERIFY(indexed->addNotes(notedFile, UInt128(uint32{0x61}), note, load));

    SafeMemFile src;
    src.writeUInt8(KADEMLIA2_SEARCH_SOURCE_REQ);
    io::writeUInt128(src, keyedFile);
    src.writeUInt16(0);
    src.writeUInt64(4096);
    deliver(src.buffer(), kNodeIP);

    SafeMemFile notes;
    notes.writeUInt8(KADEMLIA2_SEARCH_NOTES_REQ);
    io::writeUInt128(notes, notedFile);
    notes.writeUInt64(0);
    deliver(notes.buffer(), kNodeIP);

    SafeMemFile unknown;
    unknown.writeUInt8(KADEMLIA2_SEARCH_SOURCE_REQ);
    io::writeUInt128(unknown, UInt128(uint32{0xDEAD}));
    unknown.writeUInt16(0);
    unknown.writeUInt64(0);
    deliver(unknown.buffer(), kNodeIP);

    const auto all = Kademlia::getInstanceUDPListener()->incomingLog().snapshot();
    const auto byTarget = [&all](const UInt128& t) {
        return std::ranges::find_if(all, [&t](const IncomingRequest& r) { return r.hasTarget && r.target == t; });
    };
    const auto s = byTarget(keyedFile);
    QVERIFY(s != all.end());
    QCOMPARE(s->type, IncomingType::SourceSearch);
    QCOMPARE(s->name, QStringLiteral("holiday video.avi"));
    QVERIFY(s->nameLookedUp);
    const auto n = byTarget(notedFile);
    QVERIFY(n != all.end());
    QCOMPARE(n->name, QStringLiteral("noted.iso"));
    QVERIFY(n->nameLookedUp);
    const auto u = byTarget(UInt128(uint32{0xDEAD}));
    QVERIFY(u != all.end());
    QVERIFY(u->name.isEmpty());
    QVERIFY(!u->nameLookedUp);
}

// A notes request is 24 bytes (MFC KademliaUDPListener.cpp:1457-1464).
void tst_KadUDPListener::searchNotesReq_minimalPacketIsServed()
{
    eMule::testing::KadFixture kadFixture;
    auto* indexed = Kademlia::getInstanceIndexed();
    QTRY_VERIFY(indexed->isLoaded());

    const UInt128 fileID(uint32{0x0707E5});
    auto* entry = new Entry();
    entry->m_address = Address::fromHostOrder(0x4D0A0B0C);
    entry->addTag(Tag(QByteArrayLiteral("comment"), QStringLiteral("Great file!")));
    uint8 load = 0;
    QVERIFY(indexed->addNotes(fileID, UInt128(uint32{0x60}), entry, load));

    int answers = 0;
    QObject::connect(Kademlia::getInstanceUDPListener(), &KademliaUDPListener::packetToSend,
                     this, [&answers](const QByteArray& data) {
                         if (!data.isEmpty() && uint8(data[0]) == KADEMLIA2_SEARCH_RES)
                             ++answers;
                     });

    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_SEARCH_NOTES_REQ);
    io::writeUInt128(io, fileID);
    io.writeUInt64(0);
    QCOMPARE(io.buffer().size(), qsizetype{25});   // opcode + 24

    deliver(io.buffer().left(24), kNodeIP);
    QCOMPARE(answers, 0);

    deliver(io.buffer(), kNodeIP);
    QCOMPARE(answers, 1);

    QObject::disconnect(Kademlia::getInstanceUDPListener(), nullptr, this, nullptr);
}

// A UDP-firewalled node never enters the routing table, but it did talk to us:
// it belongs in the census and in the firewalled ratio.
void tst_KadUDPListener::helloReq_firewalledNodeIsSeenButNotAdded()
{
    eMule::testing::ScopedStatistics stats;
    KadNodeCensus census;
    theApp.kadNodeCensus = &census;
    {
        eMule::testing::KadFixture kadFixture;

        const auto hello = [](uint32 idSeed, uint32 miscOptions) {
            SafeMemFile io;
            io.writeUInt8(KADEMLIA2_HELLO_REQ);
            io::writeUInt128(io, UInt128(idSeed));
            io.writeUInt16(kNodeTcp);
            io.writeUInt8(KADEMLIA_VERSION);
            io.writeUInt8(1);   // tag count
            io::writeKadTag(io, Tag(FT_KADMISCOPTIONS, miscOptions));
            return io.buffer();
        };

        deliver(hello(0xF1FE, 0x01), kNodeIP);          // UDP firewalled
        deliver(hello(0xF1FE, 0x01), kNodeIP);          // the same node again
        deliver(hello(0x0BE4, 0x00), kNodeIP + 0x100);  // open, another /24

        QCOMPARE(census.contacted(KadNodeCensus::Scope::Session), uint64{2});
        QCOMPARE(stats->kadSession().udpFirewalledNodes, uint64{2});   // per HELLO, as MFC counts
        QCOMPARE(stats->kadSession().udpOpenNodes, uint64{1});
        QCOMPARE(stats->kadSession().tcpOpenNodes, uint64{3});

        auto* zone = Kademlia::getInstanceRoutingZone();
        QVERIFY(zone->getContact(UInt128(uint32{0xF1FE})) == nullptr);
        QVERIFY(zone->getContact(UInt128(uint32{0x0BE4})) != nullptr);
        QCOMPARE(stats->kadSession().contactsAdded, uint64{1});
    }
    theApp.kadNodeCensus = nullptr;
}

namespace {

/// KADEMLIA2_HELLO_REQ from Kad ID @p idSeed with @p tags.
QByteArray helloReq(uint32 idSeed, const std::vector<Tag>& tags)
{
    SafeMemFile io;
    io.writeUInt8(KADEMLIA2_HELLO_REQ);
    io::writeUInt128(io, UInt128(idSeed));
    io.writeUInt16(kNodeTcp);
    io.writeUInt8(KADEMLIA_VERSION);
    io::writeKadTagList(io, tags);
    return io.buffer();
}

void deliverKeyed(const QByteArray& packet, uint32 ip, bool validReceiverKey, const KadUDPKey& key)
{
    Kademlia::getInstanceUDPListener()->processPacket(
        reinterpret_cast<const uint8*>(packet.constData()), static_cast<uint32>(packet.size()),
        ip, kNodeUdp, validReceiverKey, key);
}

/// KADEMLIA2_HELLO_RES packets sent while alive: did each ask for an ACK?
struct HelloResSpy {
    std::vector<bool> askedAck;
    QMetaObject::Connection conn;

    HelloResSpy()
    {
        conn = QObject::connect(Kademlia::getInstanceUDPListener(),
                                &KademliaUDPListener::packetToSend,
                                [this](const QByteArray& data) {
            if (data.isEmpty() || uint8(data[0]) != KADEMLIA2_HELLO_RES)
                return;
            SafeMemFile io(data.mid(1 + 16 + 2 + 1));   // past opcode, ID, TCP port, version
            bool ack = false;
            for (const Tag& tag : io::readKadTagList(io))
                if (tag.nameId() == FT_KADMISCOPTIONS && tag.isInt())
                    ack = (tag.intValue() & 0x04) != 0;
            askedAck.push_back(ack);
        });
    }
    ~HelloResSpy() { QObject::disconnect(conn); }
};

} // namespace

// ipVerified went in by value, so a HELLO without a valid receiver key from a contact
// already verified in the table still asked for an ACK. MFC hands the stored flag back.
void tst_KadUDPListener::helloReq_verifiedContactNeedsNoAck()
{
    eMule::testing::KadFixture kadFixture;
    const KadUDPKey key(0x1357, theApp.publicIP());
    HelloResSpy spy;

    deliverKeyed(helloReq(0x7E41, {}), kNodeIP, false, key);   // new, unverified
    const Contact* c = Kademlia::getInstanceRoutingZone()->getContact(UInt128(uint32{0x7E41}));
    QVERIFY(c != nullptr);
    QVERIFY(!c->isIpVerified());
    QVERIFY(Kademlia::getInstanceRoutingZone()->verifyContact(UInt128(uint32{0x7E41}), kNodeIP));

    deliverKeyed(helloReq(0x7E41, {}), kNodeIP, false, key);   // known and verified
    QCOMPARE(spy.askedAck.size(), std::size_t{2});
    QVERIFY(spy.askedAck[0]);
    QVERIFY(!spy.askedAck[1]);
}

// A HELLO carrying a known (public) Kad ID with the wrong sender key is refused as an
// update, but its crypto tags still rewrote the stored contact.
void tst_KadUDPListener::helloReq_refusedUpdateKeepsCryptoInfo()
{
    eMule::testing::KadFixture kadFixture;
    const uint32 myIP = theApp.publicIP();
    uint8 hash[16];
    std::fill(std::begin(hash), std::end(hash), uint8{0xAB});

    deliverKeyed(helloReq(0x0C47, {Tag(uint8{FT_ENCRYPTION}, uint32{0x01})}),
                 kNodeIP, false, KadUDPKey(0x1111, myIP));
    const Contact* c = Kademlia::getInstanceRoutingZone()->getContact(UInt128(uint32{0x0C47}));
    QVERIFY(c != nullptr);
    QCOMPARE(c->connectOptions(), uint8{0x01});

    // Same ID from elsewhere, another sender key: update denied, nothing rewritten.
    deliverKeyed(helloReq(0x0C47, {Tag(uint8{FT_ENCRYPTION}, uint32{0x07}),
                                   Tag(uint8{FT_USER_COUNT}, hash)}),
                 kNodeIP + 0x10000, false, KadUDPKey(0x2222, myIP));
    QCOMPARE(c->connectOptions(), uint8{0x01});
    QVERIFY(c->clientHash() == 0u);
    QCOMPARE(c->address().toUint32(), kNodeIP);
}

void tst_KadUDPListener::firewalledAckRes_countsOnlyAskedNodesOnce()
{
    ClientList clients;
    theApp.clientList = &clients;
    eMule::testing::KadFixture kadFixture;
    KadPrefs* prefs = Kademlia::getInstancePrefs();
    prefs->setFirewalled();   // counter 0
    prefs->incFirewalled();   // one honest witness
    QVERIFY(prefs->firewalled());

    const QByteArray ack(1, static_cast<char>(KADEMLIA_FIREWALLED_ACK_RES));

    // Two forged datagrams used to be enough to look reachable.
    deliver(ack, kNodeIP);
    deliver(ack, kNodeIP);
    QVERIFY(prefs->firewalled());

    // A node we asked counts, but only once.
    prefs->setFirewalled();
    clients.addKadFirewallRequest(qToBigEndian(kNodeIP));
    deliver(ack, kNodeIP);
    deliver(ack, kNodeIP);
    QVERIFY(prefs->firewalled());

    // A second asked node completes it.
    clients.addKadFirewallRequest(qToBigEndian(kNodeIP + 0x10000));
    deliver(ack, kNodeIP + 0x10000);
    QVERIFY(!prefs->firewalled());

    theApp.clientList = nullptr;
}

// ---------------------------------------------------------------------------
// createSearchExpressionTree — decodes the blob a keyword search travels with
// ---------------------------------------------------------------------------

namespace {

/// Encode `01 <u16 len> <utf8>` — a string search term.
QByteArray encodeStringTerm(const QByteArray& s)
{
    QByteArray r;
    r += char(0x01);
    r += char(s.size() & 0xFF);
    r += char((s.size() >> 8) & 0xFF);
    r += s;
    return r;
}

std::unique_ptr<SearchTerm> decode(const QByteArray& blob)
{
    SafeMemFile io(reinterpret_cast<const uint8*>(blob.constData()),
                   static_cast<qint64>(blob.size()));
    return KademliaUDPListener::createSearchExpressionTree(io, 0);
}

} // namespace

void tst_KadUDPListener::searchExprTree_tokenizesStringTerm()
{
    // A string term carries several words and is matched as an AND of all of
    // them. Keeping it as one unsplit string meant it could never match a
    // tokenized file name.
    auto term = decode(encodeStringTerm(QByteArray("Ubuntu Desktop AMD64")));
    QVERIFY(term != nullptr);
    QCOMPARE(term->type, SearchTerm::Type::String);
    QCOMPARE(term->strings.size(), std::size_t{3});
    QCOMPARE(term->strings[0], QStringLiteral("ubuntu"));
    QCOMPARE(term->strings[1], QStringLiteral("desktop"));
    QCOMPARE(term->strings[2], QStringLiteral("amd64"));
}

// MFC keeps every token of a string term (TokenizeOptQuotedSearchTerm). The keyword
// splitter drops words under three bytes, so the term left over from "terminator 2"
// tokenized to nothing and an empty term matches no entry at all.
void tst_KadUDPListener::searchExprTree_keepsShortAndQuotedTokens()
{
    auto shortTerm = decode(encodeStringTerm(QByteArray("2")));
    QVERIFY(shortTerm != nullptr);
    QCOMPARE(shortTerm->strings.size(), std::size_t{1});
    QCOMPARE(shortTerm->strings[0], QStringLiteral("2"));

    // A short last word is not an extension to pop, and repeats are kept.
    auto trailing = decode(encodeStringTerm(QByteArray("mint iso mint")));
    QVERIFY(trailing != nullptr);
    QCOMPARE(trailing->strings.size(), std::size_t{3});
    QCOMPARE(trailing->strings[1], QStringLiteral("iso"));

    // A quoted run is one token, delimiters included.
    auto quoted = decode(encodeStringTerm(QByteArray("\"foo bar\" baz.x")));
    QVERIFY(quoted != nullptr);
    QCOMPARE(quoted->strings.size(), std::size_t{3});
    QCOMPARE(quoted->strings[0], QStringLiteral("foo bar"));
    QCOMPARE(quoted->strings[1], QStringLiteral("baz"));
    QCOMPARE(quoted->strings[2], QStringLiteral("x"));

    // Unterminated quote is skipped, an empty one adds nothing.
    auto open = decode(encodeStringTerm(QByteArray("\"\" \"foo bar")));
    QVERIFY(open != nullptr);
    QCOMPARE(open->strings.size(), std::size_t{2});
    QCOMPARE(open->strings[0], QStringLiteral("foo"));
    QCOMPARE(open->strings[1], QStringLiteral("bar"));
}

void tst_KadUDPListener::searchExprTree_metaTagIsLowercasedAndKeyed()
{
    // 02 <u16 len> <utf8 value> <u16 namelen=1> <tag id>
    QByteArray blob;
    blob += char(0x02);
    blob += char(0x05); blob += char(0x00);
    blob += QByteArray("AuDiO");
    blob += char(0x01); blob += char(0x00);
    blob += char(FT_FILETYPE);

    auto term = decode(blob);
    QVERIFY(term != nullptr);
    QCOMPARE(term->type, SearchTerm::Type::MetaTag);
    // Value lowercased — entry data is compared in lower case.
    QCOMPARE(term->tag.strValue(), QStringLiteral("audio"));
    // A single-byte name is a numeric tag ID, normalized the same way
    // io::readKadTag normalizes stored entry tags. Without this the term keyed
    // on a raw byte-array name that no entry ever carries, so no meta or
    // numeric filter could match.
    QCOMPARE(term->tag.nameId(), uint8{FT_FILETYPE});
}

void tst_KadUDPListener::searchExprTree_rejectsRunawayNesting()
{
    // Deeply nested boolean operators must not blow the stack.
    QByteArray blob;
    for (int i = 0; i < 64; ++i) {
        blob += char(0x00);
        blob += char(0x00); // AND
    }
    QVERIFY(decode(blob) == nullptr);
}

QTEST_GUILESS_MAIN(tst_KadUDPListener)
#include "tst_KadUDPListener.moc"
