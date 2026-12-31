/// @file tst_NatRendezvousPaths.cpp
/// @brief Wire formats of the Lugdunum, eNode-go PR_NAT and Kad buddy rendezvous paths.

#include "NatTestEnv.h"
#include "ServerCryptHelper.h"
#include "TestHelpers.h"

#include "app/AppContext.h"
#include "crypto/MD5Hash.h"
#include "net/EncryptedDatagramSocket.h"
#include "net/natt/DirectUdpNatPath.h"
#include "net/natt/Ed2kServerHolePunchPath.h"
#include "net/natt/EnodeNatPath.h"
#include "net/natt/ForeignCallbackPath.h"
#include "net/natt/KadBuddyNatPath.h"
#include "utils/OtherFunctions.h"

#include <QDateTime>
#include <QSignalSpy>
#include <QTest>
#include <QtEndian>

#include <algorithm>
#include <utility>

using namespace eMule;
using namespace eMule::natt;
using namespace eMule::natt::test;
using eMule::testing::encryptForServer;

namespace {

const Address kServerIP = Address::fromString(QStringLiteral("93.184.216.34"));
constexpr uint16 kServerPort = 4661;
constexpr uint16 kObfPort = 4675;
constexpr uint32 kServerKey = 0x11223344;
const Address kPeerIP = Address::fromString(QStringLiteral("8.8.4.4"));
constexpr uint16 kPeerUdp = 31000;
const Address kBuddyIP = Address::fromString(QStringLiteral("9.9.9.9"));
constexpr uint16 kBuddyPort = 4672;
const Address kOurIP = Address::fromString(QStringLiteral("198.51.100.20"));

/// Lugdunum notice: <ip 4><port 2><id 4><flags 1>[<hash 16>]
QByteArray notice(const Address& ip, uint16 port, uint32 id, uint8 flags, const Hash16* hash = nullptr)
{
    QByteArray b(11, '\0');
    auto* p = reinterpret_cast<uint8*>(b.data());
    pokeUInt32(p, ip.toNetworkUint32());
    pokeUInt16(p + 4, port);
    pokeUInt32(p + 6, id);
    p[10] = flags;
    if (hash)
        b.append(reinterpret_cast<const char*>(hash->data()), 16);
    return b;
}

/// Lugdunum-ready fixture: 24-byte OP_IDCHANGE, flag 0x1000, UDP key + obfuscation port.
void logInLugdunum(HubFixture& f)
{
    theApp.setPublicIP(kOurIP.toNetworkUint32());
    Server& s = f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LugdunumNat);
    s.setIdChangeLength(24);
    s.setObfuscationPortUDP(kObfPort);
    s.setUDPFlags(SrvUdpFlag::UdpObfuscation);
    s.setServerKeyUDP(kServerKey);
}

QByteArray serverDatagram(uint8 opcode, const QByteArray& payload)
{
    QByteArray b;
    b.append(eMule::testing::byteChar(OP_EDONKEYPROT));
    b.append(char(opcode));
    b.append(payload);
    return b;
}

QByteArray natPayload(std::initializer_list<QByteArray> parts)
{
    QByteArray b;
    for (const auto& p : parts)
        b.append(p);
    return b;
}

QByteArray be32(uint32 v)
{
    char b[4];
    qToBigEndian(v, b);
    return {b, 4};
}

QByteArray be16(uint16 v)
{
    char b[2];
    qToBigEndian(v, b);
    return {b, 2};
}

QByteArray hashBytes(const Hash16& h)
{
    return {reinterpret_cast<const char*>(h.data()), 16};
}

} // namespace

class tst_NatRendezvousPaths : public QObject {
    Q_OBJECT

private slots:
    void cleanup() { theApp.setPublicIP(0); }

    // Lugdunum
    void lugdunum_needsLongIdChange();
    void lugdunum_skipsEvenLowId();
    void lugdunum_waitsForServerKey();
    void lugdunum_unansweredRequests_refreshKeyOnce();
    void lugdunum_requestIsObfuscatedToObfPort();
    void lugdunum_tcpNotice_targetAnswersMutually();
    void lugdunum_noticeWithHash();
    void lugdunum_sameIdOtherServer_notOurAnswer();
    void lugdunum_udpNotice_plainAndObfuscated();
    void lugdunum_otherServerDatagram_notConsumed();
    void lugdunum_selfNotice_ignored();
    void lugdunum_skipsIPv6Session();

    // eNode-go: Lugdunum and PR_NAT on one server
    void enode_prefersPrNatWhenHashKnown();
    void enode_timedOutPathFallsThrough();

    // eNode-go PR_NAT
    void prnat_registersAndKeepsAlive();
    void prnat_sync2AndSyncV4();
    void prnat_syncIPv6_andUnsolicited();
    void prnat_ipv6Session();
    void prnat_failed();
    void prnat_badSourceOrFrame();
    void prnat_failedFallsThroughToLugdunum();
    void prnat_reregistersWhenPingsStop();
    void prnat_wake_noStandingRegistration();
    void prnat_wake_registersOnWake();
    void prnat_wake_needsOurLoginBit();
    void prnat_wake_requesterRegistersOtherFamily();
    void prnat_wake_bitBeforeDataPath();
    void prnat_ack_movesToServerEndpoint();
    void prnat_ack_zeroKeepsDefault();
    void prnat_ack_ipv6PortOnly();
    void prnat_ack_lostPingsBackToDefault();
    void prnat_ack_resetOnServerChange();
    void prnat_register_backsOffWhenRefused();
    void prnat_ipv6Session_registersIPv4Too();

    // eNode-go PR_NAT, same server only
    void prnat_peerElsewhere_notServed();
    void prnat_otherServer_notHeard();

    // Foreign callback (ed2k-server#40)
    void foreign_requestToPeersServer();
    void foreign_notLoggedInAnywhere();
    void foreign_unlistedProbedOnce();
    void foreign_unlistedOff();
    void foreign_routeViewNeverProbes();
    void foreign_highIdUsesOnlyForeignCallback();
    void foreign_waitsForKey();
    void foreign_answerOnlyFromThatServer();
    void foreign_answerHashWithoutFlag();
    void foreign_noFlagFails();
    void foreign_target_noReciprocalRequest();
    void foreign_target_hashKeysPunchOnly();
    void foreign_target_plainBurstWithoutKey();
    void foreign_target_requestersKeptApart();
    void foreign_hashlessSourceFailsOnce();
    void foreign_requesterDialsTcpAtOnce();
    void foreign_target_waitsToBeDialled();
    // ... over IPv6 (ed2k-server#70)
    void foreign6_requestWhileThePunchRuns();
    void foreign6_requestWithoutIPv4Answer();
    void foreign6_onlyWhenItCanHelp();
    void foreign6_answerRedialsQuic();
    void foreign6_answerChecked();
    void foreign_deadPunchTriesKadBuddy();

    // Kad buddy
    void kad_requestEnvelopeAndPunches();
    void kad_endpointHint();
    void kad_buddyRelay_sendsHint();
    void kad_servedRefresh_hintsAgainWhenMoved();
    void kad_rendezvousFromBuddy();
    void kad_envelopeCarriesUdp6Block();
    void kad_rendezvousUdp6Block();
    void kad_requesterTakesHandoffOverIPv6();
    void kad_servedBlock();
    void kad_hintCarriesServedBlock();
    void kad_requesterPunchesHintedIPv6();
    void kad_deadHintedIPv6KeepsIPv4();
    void kad_handoffOverIPv6RedialsQuic();
    void kad_punchBringsHandoffAtOnce();
    void kad_bothIPv6Firewalled_connect();
    void kad_ipv4Only_bothSidesReachQuic();

    // direct UDP (Kad type 6 + TAG_NATT)
    void direct_requestSendsCallbackAndDialsQuic();
    void direct_needsQuicAndFlag();
    void direct_acceptArmsQuic();

    // failure frame (OP_NATT_FRAME_FAILED, aMule)
    void failure_buddyUnknownTargetEndsAttempt();
    void failure_buddyUnknownTargetSkipsItsRoute();
    void failure_refusedRepeatsThenRetriesLater();
    void failure_noTransportFromTargetIsSessionLong();
    void failure_directRefusedEndsAtOnce();
    void failure_buddyRelayRefusedSendsFrame();
    void failure_servedNodeSendsFrame();
};

// ---------------------------------------------------------------------------
// Lugdunum
// ---------------------------------------------------------------------------

void tst_NatRendezvousPaths::lugdunum_needsLongIdChange()
{
    HubFixture f;
    logInLugdunum(f);
    const PeerInfo peer = f.peerOnServer(77, false);
    QVERIFY(f.hub->canStart(peer));
    f.env->server->setIdChangeLength(16);         // flag alone is not enough
    QVERIFY(!f.hub->canStart(peer));
    f.env->server->setIdChangeLength(24);
    f.env->server->setObfuscationPortUDP(0);      // key and port come later, from a stat ping
    QVERIFY(f.hub->canStart(peer));
}

void tst_NatRendezvousPaths::lugdunum_skipsEvenLowId()
{
    // Even LowID = target never set 0x1000: no 0xA6 for it
    HubFixture f;
    logInLugdunum(f);
    QVERIFY(!f.hub->canStart(f.peerOnServer(78, false)));
    QVERIFY(!f.hub->start(f.peerOnServer(78, false)));
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());
    QVERIFY(f.hub->canStart(f.peerOnServer(79, false)));
}

void tst_NatRendezvousPaths::lugdunum_waitsForServerKey()
{
    // Sources arrive ~0.2 s after login, the stat ping answers seconds later
    HubFixture f;
    logInLugdunum(f);
    f.env->server->setServerKeyUDP(0);
    f.env->server->setObfuscationPortUDP(0);
    QVERIFY(f.hub->start(f.peerOnServer(77, false)));
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());   // never plaintext
    QVERIFY(f.env->keyRefreshes > 0);
    f.env->server->setServerKeyUDP(kServerKey);
    f.env->server->setObfuscationPortUDP(kObfPort);
    f.advance(1000);
    auto req = f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST);
    QCOMPARE(req.size(), size_t{1});
    QCOMPARE(req[0].serverKey, kServerKey);
    QCOMPARE(req[0].to, Endpoint(kServerIP, kObfPort));
}

void tst_NatRendezvousPaths::lugdunum_unansweredRequests_refreshKeyOnce()
{
    // A restarted eserver silently ignores 0xA6 under our old key
    HubFixture f;
    logInLugdunum(f);
    QVERIFY(f.hub->start(f.peerOnServer(77, false)));
    f.advance(5000);
    QCOMPARE(f.env->keyRefreshes, 0);
    f.advance(5000);                               // third request
    QCOMPARE(f.env->keyRefreshes, 1);
    f.advance(5000);
    f.advance(5000);
    QCOMPARE(f.env->keyRefreshes, 1);
}

void tst_NatRendezvousPaths::lugdunum_requestIsObfuscatedToObfPort()
{
    HubFixture f;
    logInLugdunum(f);
    QVERIFY(f.hub->start(f.peerOnServer(77, false)));
    auto req = f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST);
    QCOMPARE(req.size(), size_t{1});
    QCOMPARE(req[0].kind, SentUdp::Kind::Server);
    QCOMPARE(req[0].serverKey, kServerKey);        // never plaintext
    QCOMPARE(req[0].to, Endpoint(kServerIP, kObfPort));
    QCOMPARE(req[0].payload.size(), 8);
    QCOMPARE(peekUInt32(bytes(req[0].payload)), 77u);
    QCOMPARE(peekUInt32(bytes(req[0].payload) + 4), f.env->clientID);
    // repeated every 5 s while unanswered
    f.advance(5000);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).size(), size_t{2});
}

void tst_NatRendezvousPaths::lugdunum_tcpNotice_targetAnswersMutually()
{
    HubFixture f;
    logInLugdunum(f);
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 55, 0x01)));
    auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QCOMPARE(list[0]->role, Role::Target);
    QCOMPARE(list[0]->peer.clientID, 55u);
    QVERIFY(!list[0]->peer.hashKnown);
    QCOMPARE(list[0]->peerUdp, Endpoint(kPeerIP, kPeerUdp));
    // reciprocal 0xA6 naming the requester, so it learns our endpoint
    auto req = f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST);
    QCOMPARE(req.size(), size_t{1});
    QCOMPARE(peekUInt32(bytes(req[0].payload)), 55u);
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).size(), size_t{1});
    // without a hash the handoff goes out plain
    QVERIFY(!f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF).front().encrypted);
}

void tst_NatRendezvousPaths::lugdunum_noticeWithHash()
{
    HubFixture f;
    logInLugdunum(f);
    Hash16 h{};
    h.fill(0x7E);
    f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 55, 0x83, &h));
    const auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QVERIFY(list[0]->peer.hashKnown);
    QVERIFY(list[0]->peer.hash == h);
    // truncated notice: ignored
    HubFixture g;
    logInLugdunum(g);
    g.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 55, 0x01).left(10));
    QVERIFY(g.hub->attempts().empty());
}

// A LowID is only unique per server: an 0xA7 from another server naming the same number
// is a different peer calling us, not the answer to our own 0xA6.
void tst_NatRendezvousPaths::lugdunum_sameIdOtherServer_notOurAnswer()
{
    HubFixture f;
    logInLugdunum(f);
    QVERIFY(f.hub->start(f.peerOnServer(77, false)));
    QCOMPARE(f.hub->attempts().size(), size_t{1});

    // The notice arrives on a session with another server (same IP, another port).
    Server& other = f.env->logIn(kServerIP, kServerPort + 1, SrvTcpFlag::LugdunumNat);
    other.setIdChangeLength(24);
    other.setObfuscationPortUDP(kObfPort);
    other.setUDPFlags(SrvUdpFlag::UdpObfuscation);
    other.setServerKeyUDP(kServerKey);
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 77, 0x01)));

    const auto list = f.hub->attempts();
    qDebug() << "input: our 0xA6 for 77 on :4661, 0xA7 for 77 from :4662; output: attempts" << list.size();
    QCOMPARE(list.size(), size_t{2});
    QCOMPARE(list[0]->role, Role::Requester);
    QCOMPARE(list[0]->state, Attempt::State::Requested);   // not answered by the stranger
    QCOMPARE(list[1]->role, Role::Target);
    QCOMPARE(list[1]->peer.serverPort, uint16(kServerPort + 1));
}

void tst_NatRendezvousPaths::lugdunum_udpNotice_plainAndObfuscated()
{
    HubFixture f;
    logInLugdunum(f);
    QVERIFY(f.hub->start(f.peerOnServer(77, false)));
    // the target's reciprocal request reaches us as 0xA7 naming it
    const QByteArray plain = serverDatagram(OP_NAT_CALLBACKREQUESTED_UDP, notice(kPeerIP, kPeerUdp, 77, 0x01));
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kServerIP, kObfPort), bytes(plain), plain.size()));
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Punching);
    QCOMPARE(f.hub->attempts().front()->peerUdp, Endpoint(kPeerIP, kPeerUdp));

    HubFixture g;
    logInLugdunum(g);
    QVERIFY(g.hub->start(g.peerOnServer(77, false)));
    const QByteArray enc = encryptForServer(plain, kServerKey);
    QVERIFY(g.hub->handleServerDatagram(Endpoint(kServerIP, kObfPort), bytes(enc), enc.size()));
    QCOMPARE(g.hub->attempts().front()->state, Attempt::State::Punching);
}

void tst_NatRendezvousPaths::lugdunum_otherServerDatagram_notConsumed()
{
    HubFixture f;
    logInLugdunum(f);
    const QByteArray other = encryptForServer(serverDatagram(OP_GLOBSERVSTATRES, QByteArray(12, '\1')), kServerKey);
    const QByteArray before = other;
    QVERIFY(!f.hub->handleServerDatagram(Endpoint(kServerIP, kObfPort), bytes(other), other.size()));
    QCOMPARE(other, before);
    // a 0xA7 from someone else is not a notice
    const QByteArray plain = serverDatagram(OP_NAT_CALLBACKREQUESTED_UDP, notice(kPeerIP, kPeerUdp, 77, 0x01));
    QVERIFY(!f.hub->handleServerDatagram(Endpoint(kPeerIP, kObfPort), bytes(plain), plain.size()));
}

void tst_NatRendezvousPaths::lugdunum_selfNotice_ignored()
{
    HubFixture f;
    logInLugdunum(f);
    f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, f.env->clientID, 0x01));
    QVERIFY(f.hub->attempts().empty());
}

// ---------------------------------------------------------------------------
// eNode-go PR_NAT
// ---------------------------------------------------------------------------

void tst_NatRendezvousPaths::lugdunum_skipsIPv6Session()
{
    // The callback is IPv4 only: on an IPv6 session the server cannot tie our 0xA6 to us
    HubFixture f;
    logInLugdunum(f);
    f.env->sessionAddress = Address::fromString(QStringLiteral("2a00:1450:4001:800::77"));
    QVERIFY(!f.hub->start(f.peerOnServer(77, false)));
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());
}

// ---------------------------------------------------------------------------
// eNode-go: both Lugdunum (0x1000) and PR_NAT (0x40000)
// ---------------------------------------------------------------------------

namespace {

void logInEnode(HubFixture& f)
{
    logInLugdunum(f);
    f.env->server->setTCPFlags(SrvTcpFlag::LugdunumNat | SrvTcpFlag::NatRendezvous);
}

} // namespace

void tst_NatRendezvousPaths::enode_prefersPrNatWhenHashKnown()
{
    HubFixture f;
    logInEnode(f);
    QVERIFY(f.hub->start(f.peerOnServer(77)));                  // hash known: PR_NAT
    QCOMPARE(f.hub->attempts().front()->path, PathKind::EnodeNat);
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());

    QVERIFY(f.hub->start(f.peerOnServer(79, false)));           // no hash: only Lugdunum can
    QCOMPARE(f.hub->attempts().back()->path, PathKind::Lugdunum);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).size(), size_t{1});
}

void tst_NatRendezvousPaths::enode_timedOutPathFallsThrough()
{
    HubFixture f;
    logInEnode(f);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    QCOMPARE(f.hub->attempts().front()->path, PathKind::EnodeNat);

    f.advance(NatRendezvous::kAttemptTimeoutMs);                // PR_NAT never answered
    QCOMPARE(f.hub->attempts().size(), size_t{1});
    QCOMPARE(f.hub->attempts().front()->path, PathKind::Lugdunum);
    QVERIFY(!f.hub->hasFailed(peer));
    QVERIFY(!f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());

    f.advance(NatRendezvous::kAttemptTimeoutMs);                // nothing left to try
    QVERIFY(f.hub->attempts().empty());
    QVERIFY(f.hub->hasFailed(peer));
    QCOMPARE(f.hub->retryInMs(peer), uint64{0});                // for the session
}

void tst_NatRendezvousPaths::prnat_registersAndKeepsAlive()
{
    HubFixture f;
    Server& s = f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    s.setNatPort(2010);
    f.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:800::1"));
    f.hub->process();
    auto raw = f.env->raw();
    QCOMPARE(raw.size(), size_t{1});              // server has no IPv6: v4 only
    QCOMPARE(raw[0].to, Endpoint(kServerIP, 2010));
    QCOMPARE(raw[0].payload, EnodeNatPath::frame(OP_NAT_REGISTER, hashBytes(f.env->hash)));
    QCOMPARE(uint8(raw[0].payload[0]), uint8{PR_NAT});
    QCOMPARE(peekUInt32(bytes(raw[0].payload) + 1), 17u);

    // re-registered every 5 s until acked
    f.advance(5000);
    QCOMPARE(f.env->raw().size(), size_t{2});
    const QByteArray ack = EnodeNatPath::frame(OP_NAT_REGISTER, natPayload({be16(2010), be32(kServerIP.toUint32())}));
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kServerIP, 2010), bytes(ack), ack.size()));
    f.advance(5000);
    QCOMPARE(f.env->raw().size(), size_t{2});
    f.advance(EnodeNatPath::kKeepaliveMs - 5000);  // a keepalive interval after the last register
    raw = f.env->raw();
    QCOMPARE(raw.size(), size_t{3});
    QCOMPARE(raw.back().payload, EnodeNatPath::frame(OP_NAT_KEEPALIVE, {}));

    // not registered while reachable
    HubFixture g;
    g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    g.env->isFirewalled = false;
    g.hub->process();
    QVERIFY(g.env->raw().empty());
}

void tst_NatRendezvousPaths::prnat_sync2AndSyncV4()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);   // no ST_NAT_PORT -> 2004
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    auto raw = f.env->raw();
    QCOMPARE(raw.size(), size_t{1});
    QCOMPARE(raw[0].to, Endpoint(kServerIP, EnodeNatPath::kDefaultPort));
    const QByteArray& sync2 = raw[0].payload;
    QCOMPARE(sync2.size(), 6 + 36);
    QCOMPARE(uint8(sync2[5]), uint8{OP_NAT_SYNC2});
    QCOMPARE(sync2.mid(6, 16), hashBytes(f.env->hash));
    const uint32 connAck = qFromBigEndian<quint32>(sync2.constData() + 22);
    QCOMPARE(connAck, f.hub->attempts().front()->connAck);
    QCOMPARE(sync2.mid(26, 16), hashBytes(peer.hash));

    // SYNC: big-endian endpoint
    const QByteArray sync = EnodeNatPath::frame(OP_NAT_SYNC, natPayload({be32(kPeerIP.toUint32()), be16(kPeerUdp),
                                                                      hashBytes(peer.hash), be32(connAck)}));
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kServerIP, EnodeNatPath::kDefaultPort), bytes(sync), sync.size()));
    QCOMPARE(f.hub->attempts().front()->peerUdp, Endpoint(kPeerIP, kPeerUdp));
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Punching);
}

void tst_NatRendezvousPaths::prnat_syncIPv6_andUnsolicited()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    Hash16 other{};
    other.fill(0x64);
    const Address peerV6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::9"));
    QByteArray p6 = QByteArray(reinterpret_cast<const char*>(peerV6.ipv6Bytes().data()), 16);
    const QByteArray sync = EnodeNatPath::frame(OP_NAT_SYNC_IPV6,
        natPayload({p6, be16(5555), hashBytes(other), be32(9), QByteArray(1, '\0')}));
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kServerIP, kServerPort + 4), bytes(sync), sync.size()));
    const auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QCOMPARE(list[0]->role, Role::Target);
    QCOMPARE(list[0]->peerUdp, Endpoint(peerV6, 5555));
    QCOMPARE(list[0]->peerUdp6, Endpoint(peerV6, 5555));
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).front().to, Endpoint(peerV6, 5555));

    // with QUIC: armed at once, the target's fallback dial goes to the IPv6 endpoint
    HubFixture g;
    g.env->quic = true;
    g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    QVERIFY(g.hub->handleServerDatagram(Endpoint(kServerIP, kServerPort + 4), bytes(sync), sync.size()));
    QCOMPARE(g.env->quicArms.size(), size_t{1});
    for (int i = 0; i < 7; ++i)
        g.advance(1000);
    QCOMPARE(g.env->quicDials.size(), size_t{1});
    QCOMPARE(g.env->quicDials.front().second, Endpoint(peerV6, 5555));
    QVERIFY(g.env->dials.empty());
}

void tst_NatRendezvousPaths::prnat_ipv6Session()
{
    // Logged in over IPv6: server sources carry no server IPv4, the server copy has no IPv4
    HubFixture f;
    const Address serverV6 = Address::fromString(QStringLiteral("2a00:1450:4001:800::77"));
    f.env->logIn(serverV6, kServerPort, SrvTcpFlag::NatRendezvous);
    f.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::1"));
    f.hub->process();
    auto raw = f.env->raw();
    QCOMPARE(raw.size(), size_t{1});              // v6 register only
    QCOMPARE(raw[0].to, Endpoint(serverV6, EnodeNatPath::kDefaultPort));

    PeerInfo peer = f.peerOnServer(77);
    peer.serverAddress = {};                      // DownloadQueue stamps 0 on a v6 session
    QVERIFY(f.hub->mayKeepLowIdSource(peer));
    QVERIFY(f.hub->start(peer));
    raw = f.env->raw();
    QCOMPARE(raw.back().to, Endpoint(serverV6, EnodeNatPath::kDefaultPort));
    QCOMPARE(uint8(raw.back().payload[5]), uint8{OP_NAT_SYNC2});

    // another server's LowID with no address stays out
    peer.serverPort = kServerPort + 1;
    QVERIFY(!f.hub->mayKeepLowIdSource(peer));
}

void tst_NatRendezvousPaths::prnat_failed()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    const QByteArray failed = EnodeNatPath::frame(OP_NAT_FAILED, natPayload({QByteArray(1, '\1'), hashBytes(peer.hash)}));
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kServerIP, EnodeNatPath::kDefaultPort), bytes(failed), failed.size()));
    QCOMPARE(f.env->failed.size(), size_t{1});
}

void tst_NatRendezvousPaths::prnat_badSourceOrFrame()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    Hash16 other{};
    other.fill(0x64);
    const QByteArray sync = EnodeNatPath::frame(OP_NAT_SYNC, natPayload({be32(kPeerIP.toUint32()), be16(kPeerUdp),
                                                                      hashBytes(other), be32(1)}));
    // from a peer, not the server: left to the client path
    QVERIFY(!f.hub->handleServerDatagram(Endpoint(kPeerIP, EnodeNatPath::kDefaultPort), bytes(sync), sync.size()));
    // size field longer than the datagram: consumed, ignored
    QByteArray cut = sync.left(20);
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kServerIP, EnodeNatPath::kDefaultPort), bytes(cut), cut.size()));
    QVERIFY(f.hub->attempts().empty());
    // server without the flag
    f.env->server->setTCPFlags(0);
    QVERIFY(!f.hub->handleServerDatagram(Endpoint(kServerIP, EnodeNatPath::kDefaultPort), bytes(sync), sync.size()));
}

void tst_NatRendezvousPaths::prnat_failedFallsThroughToLugdunum()
{
    // FAILED (e.g. a woken target that never registered) is not the end: Lugdunum next.
    HubFixture f;
    logInEnode(f);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    QCOMPARE(f.hub->attempts().front()->path, PathKind::EnodeNat);
    const QByteArray failed = EnodeNatPath::frame(OP_NAT_FAILED, natPayload({QByteArray(1, '\1'), hashBytes(peer.hash)}));
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kServerIP, EnodeNatPath::kDefaultPort), bytes(failed), failed.size()));
    QCOMPARE(f.hub->attempts().front()->path, PathKind::Lugdunum);
    QVERIFY(!f.hub->hasFailed(peer));
    QVERIFY(f.env->failed.empty());
}

void tst_NatRendezvousPaths::prnat_reregistersWhenPingsStop()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    const Endpoint nat(kServerIP, EnodeNatPath::kDefaultPort);
    f.hub->process();
    const QByteArray ack = EnodeNatPath::frame(OP_NAT_REGISTER, natPayload({be16(2004), be32(kServerIP.toUint32())}));
    QVERIFY(f.hub->handleServerDatagram(nat, bytes(ack), ack.size()));
    const QByteArray ping = EnodeNatPath::frame(OP_NAT_PING, {});
    // answered keepalives: no new REGISTER
    for (int i = 0; i < 3; ++i) {
        f.advance(EnodeNatPath::kKeepaliveMs);
        QVERIFY(f.hub->handleServerDatagram(nat, bytes(ping), ping.size()));
    }
    const QByteArray reg = EnodeNatPath::frame(OP_NAT_REGISTER, hashBytes(f.env->hash));
    auto registers = [&] {
        return std::ranges::count_if(f.env->raw(), [&](const auto& r) { return r.payload == reg; });
    };
    QCOMPARE(registers(), 1);
    // the server stops answering: register again after kPingLossMs
    for (uint64 t = 0; t <= EnodeNatPath::kPingLossMs; t += 1000)
        f.advance(1000);
    QCOMPARE(registers(), 2);
}

void tst_NatRendezvousPaths::prnat_wake_noStandingRegistration()
{
    HubFixture f;
    Server& s = f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous | SrvTcpFlag::NatWake);
    s.setLoginCaps(SRVCAP_NAT_WAKE);
    f.hub->process();
    f.advance(60000);
    QVERIFY(f.env->raw().empty());
}

void tst_NatRendezvousPaths::prnat_wake_registersOnWake()
{
    HubFixture f;
    Server& s = f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatWake);   // wake without 0x40000
    s.setLoginCaps(SRVCAP_NAT_WAKE);
    s.setNatPort(2010);
    QVERIFY(f.hub->handleServerTcp(OP_NAT_WAKE, QByteArray(1, char(EnodeNatPath::kWakeIPv4 | EnodeNatPath::kWakeIPv6))));
    auto raw = f.env->raw();
    QCOMPARE(raw.size(), size_t{1});              // the server has no IPv6: v4 only
    QCOMPARE(raw[0].to, Endpoint(kServerIP, 2010));
    QCOMPARE(raw[0].payload, EnodeNatPath::frame(OP_NAT_REGISTER, hashBytes(f.env->hash)));
    // the SYNC that follows is accepted from the NAT port
    Hash16 other{};
    other.fill(0x64);
    const QByteArray sync = EnodeNatPath::frame(OP_NAT_SYNC, natPayload({be32(kPeerIP.toUint32()), be16(kPeerUdp),
                                                                      hashBytes(other), be32(5)}));
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kServerIP, 2010), bytes(sync), sync.size()));
    QCOMPARE(f.hub->attempts().size(), size_t{1});
    QCOMPARE(f.hub->attempts().front()->role, Role::Target);

    // not a usable target: consumed, nothing sent
    HubFixture g;
    g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatWake).setLoginCaps(SRVCAP_NAT_WAKE);
    g.env->isFirewalled = false;
    QVERIFY(g.hub->handleServerTcp(OP_NAT_WAKE, QByteArray(1, char(EnodeNatPath::kWakeIPv4))));
    QVERIFY(g.env->raw().empty());
}

void tst_NatRendezvousPaths::prnat_wake_needsOurLoginBit()
{
    // Flag set, but our login did not carry the bit: the server will not wake us.
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous | SrvTcpFlag::NatWake);
    QVERIFY(!f.env->server->supportsNatWake());
    f.hub->process();
    QCOMPARE(f.env->raw().size(), size_t{1});
    QCOMPARE(f.env->raw()[0].payload, EnodeNatPath::frame(OP_NAT_REGISTER, hashBytes(f.env->hash)));
}

void tst_NatRendezvousPaths::prnat_wake_requesterRegistersOtherFamily()
{
    HubFixture f;
    const Address serverV6 = Address::fromString(QStringLiteral("2a00:1450:4001:800::77"));
    Server& s = f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous | SrvTcpFlag::NatWake);
    s.setLoginCaps(SRVCAP_NAT_WAKE);
    s.addAddress(serverV6);
    f.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::1"));
    QVERIFY(f.hub->start(f.peerOnServer(77)));
    const auto raw = f.env->raw();
    QCOMPARE(raw.size(), size_t{2});
    QCOMPARE(raw[0].to, Endpoint(kServerIP, EnodeNatPath::kDefaultPort));     // REGISTER over IPv4
    QCOMPARE(raw[0].payload, EnodeNatPath::frame(OP_NAT_REGISTER, hashBytes(f.env->hash)));
    QCOMPARE(raw[1].to, Endpoint(serverV6, EnodeNatPath::kDefaultPort));      // SYNC2 over IPv6
    QCOMPARE(uint8(raw[1].payload[5]), uint8{OP_NAT_SYNC2});
}

// ---------------------------------------------------------------------------
// eNode-go PR_NAT, same server only
// ---------------------------------------------------------------------------

namespace {

const Endpoint kOwnNat(kServerIP, EnodeNatPath::kDefaultPort);
const Endpoint kForeignA(Address::fromString(QStringLiteral("203.0.113.10")), 4665);

/// A LowID with a known hash and no server, as a Kad source.
PeerInfo peerElsewhere(const HubFixture& f, uint32 id)
{
    PeerInfo p = f.peerOnServer(id);
    p.serverAddress = {};
    p.serverPort = 0;
    return p;
}

std::vector<Endpoint> sync2Targets(const HubFixture& f)
{
    std::vector<Endpoint> out;
    for (const auto& r : f.env->raw()) {
        if (r.payload.size() > 5 && uint8(r.payload[5]) == OP_NAT_SYNC2)
            out.push_back(r.to);
    }
    return out;
}

bool natFailedFrom(HubFixture& f, const Endpoint& from, const PeerInfo& peer)
{
    const QByteArray failed = EnodeNatPath::frame(OP_NAT_FAILED, natPayload({QByteArray(1, '\1'), hashBytes(peer.hash)}));
    return f.hub->handleServerDatagram(from, bytes(failed), failed.size());
}

bool natSyncFrom(HubFixture& f, const Endpoint& from, const Hash16& hash)
{
    const QByteArray sync = EnodeNatPath::frame(OP_NAT_SYNC, natPayload({be32(kPeerIP.toUint32()), be16(kPeerUdp),
                                                                      hashBytes(hash), be32(1)}));
    return f.hub->handleServerDatagram(from, bytes(sync), sync.size());
}

} // namespace

namespace {

const Address kServerOwnIP = Address::fromString(QStringLiteral("93.184.216.40"));
constexpr uint16 kServerMainUdp = 5559;

QByteArray ackV4(uint16 port, const Address& ip)
{
    return EnodeNatPath::frame(OP_NAT_REGISTER, natPayload({be16(port), be32(ip.toUint32())}));
}

/// Raw PR_NAT frames with @p opcode, in send order.
std::vector<SentUdp> natFrames(const HubFixture& f, uint8 opcode)
{
    std::vector<SentUdp> out;
    for (const auto& r : f.env->raw()) {
        if (r.payload.size() > 5 && uint8(r.payload[5]) == opcode)
            out.push_back(r);
    }
    return out;
}

} // namespace

void tst_NatRendezvousPaths::prnat_wake_bitBeforeDataPath()
{
    // Login bit set while IPv6 was not yet trusted: no standing registration either way,
    // the wake is ignored until we have a data path and answered after.
    HubFixture f;
    Server& s = f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous | SrvTcpFlag::NatWake);
    s.setLoginCaps(SRVCAP_NAT_WAKE);
    f.env->publicIPv6 = {};
    f.advance(30000);
    QVERIFY(f.env->raw().empty());
    QVERIFY(f.hub->handleServerTcp(OP_NAT_WAKE, QByteArray(1, char(EnodeNatPath::kWakeIPv4))));
    QVERIFY(f.env->raw().empty());

    f.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::1"));
    f.advance(60000);
    QVERIFY(f.env->raw().empty());                          // still wake mode
    QVERIFY(f.hub->handleServerTcp(OP_NAT_WAKE, QByteArray(1, char(EnodeNatPath::kWakeIPv4))));
    QCOMPARE(f.env->raw().size(), size_t{1});
    QCOMPARE(f.env->raw()[0].payload, EnodeNatPath::frame(OP_NAT_REGISTER, hashBytes(f.env->hash)));
}

void tst_NatRendezvousPaths::prnat_ack_movesToServerEndpoint()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    const Endpoint learned(kServerOwnIP, kServerMainUdp);
    f.hub->process();
    QCOMPARE(natFrames(f, OP_NAT_REGISTER).back().to, kOwnNat);
    // an ack from elsewhere moves nothing
    const QByteArray ack = ackV4(kServerMainUdp, kServerOwnIP);
    QVERIFY(!f.hub->handleServerDatagram(Endpoint(kPeerIP, EnodeNatPath::kDefaultPort), bytes(ack), ack.size()));
    QVERIFY(f.hub->handleServerDatagram(kOwnNat, bytes(ack), ack.size()));

    f.advance(EnodeNatPath::kKeepaliveMs);
    const auto keepalives = natFrames(f, OP_NAT_KEEPALIVE);
    QCOMPARE(keepalives.size(), size_t{1});
    QCOMPARE(keepalives[0].to, learned);
    // PING from the learned endpoint keeps the registration
    const QByteArray ping = EnodeNatPath::frame(OP_NAT_PING, {});
    QVERIFY(f.hub->handleServerDatagram(learned, bytes(ping), ping.size()));
    f.advance(EnodeNatPath::kKeepaliveMs);
    QCOMPARE(natFrames(f, OP_NAT_REGISTER).size(), size_t{1});
    QCOMPARE(natFrames(f, OP_NAT_KEEPALIVE).back().to, learned);

    // SYNC2 goes there too, and its SYNC is accepted from there
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    QCOMPARE(sync2Targets(f), (std::vector<Endpoint>{learned}));
    const uint32 connAck = f.hub->attempts().front()->connAck;
    const QByteArray sync = EnodeNatPath::frame(OP_NAT_SYNC, natPayload({be32(kPeerIP.toUint32()), be16(kPeerUdp),
                                                                      hashBytes(peer.hash), be32(connAck)}));
    QVERIFY(f.hub->handleServerDatagram(learned, bytes(sync), sync.size()));
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Punching);
    // the default endpoint still counts as our server
    QVERIFY(natFailedFrom(f, kOwnNat, f.peerOnServer(78)));
}

void tst_NatRendezvousPaths::prnat_ack_zeroKeepsDefault()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    f.hub->process();
    const QByteArray ack = ackV4(0, Address());
    QVERIFY(f.hub->handleServerDatagram(kOwnNat, bytes(ack), ack.size()));
    f.advance(EnodeNatPath::kKeepaliveMs);
    QCOMPARE(natFrames(f, OP_NAT_KEEPALIVE).size(), size_t{1});
    QCOMPARE(natFrames(f, OP_NAT_KEEPALIVE)[0].to, kOwnNat);
    QVERIFY(f.hub->start(f.peerOnServer(77)));
    QCOMPARE(sync2Targets(f), (std::vector<Endpoint>{kOwnNat}));
    // a datagram from the would-be port is not ours
    Hash16 other{};
    other.fill(0x64);
    QVERIFY(!natSyncFrom(f, Endpoint(kServerOwnIP, kServerMainUdp), other));
}

void tst_NatRendezvousPaths::prnat_ack_ipv6PortOnly()
{
    // v6 ack, all-zero address and a port: same address, new port
    HubFixture f;
    const Address serverV6 = Address::fromString(QStringLiteral("2a00:1450:4001:800::77"));
    f.env->logIn(serverV6, kServerPort, SrvTcpFlag::NatRendezvous);
    f.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::1"));
    f.hub->process();
    const Endpoint def(serverV6, EnodeNatPath::kDefaultPort);
    QCOMPARE(natFrames(f, OP_NAT_REGISTER).back().to, def);
    const QByteArray ack = EnodeNatPath::frame(OP_NAT_REGISTER_IPV6, natPayload({be16(kServerMainUdp), QByteArray(16, '\0')}));
    QVERIFY(f.hub->handleServerDatagram(def, bytes(ack), ack.size()));
    f.advance(EnodeNatPath::kKeepaliveMs);
    QCOMPARE(natFrames(f, OP_NAT_KEEPALIVE).back().to, Endpoint(serverV6, kServerMainUdp));
}

void tst_NatRendezvousPaths::prnat_ack_lostPingsBackToDefault()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    const Endpoint learned(kServerOwnIP, kServerMainUdp);
    f.hub->process();
    const QByteArray ack = ackV4(kServerMainUdp, kServerOwnIP);
    QVERIFY(f.hub->handleServerDatagram(kOwnNat, bytes(ack), ack.size()));
    for (uint64 t = 0; t <= EnodeNatPath::kPingLossMs; t += 1000)
        f.advance(1000);
    QCOMPARE(natFrames(f, OP_NAT_KEEPALIVE).back().to, learned);
    const auto registers = natFrames(f, OP_NAT_REGISTER);
    QCOMPARE(registers.size(), size_t{2});
    QCOMPARE(registers.back().to, kOwnNat);                 // the learned one may be what broke
    // and the old learned endpoint is not ours any more
    Hash16 other{};
    other.fill(0x64);
    QVERIFY(!natSyncFrom(f, learned, other));
    f.advance(EnodeNatPath::kRegisterMs);                   // back to 5 s until acked
    QCOMPARE(natFrames(f, OP_NAT_REGISTER).size(), size_t{3});
    QCOMPARE(natFrames(f, OP_NAT_REGISTER).back().to, kOwnNat);
}

void tst_NatRendezvousPaths::prnat_ack_resetOnServerChange()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    f.hub->process();
    const QByteArray ack = ackV4(kServerMainUdp, kServerOwnIP);
    QVERIFY(f.hub->handleServerDatagram(kOwnNat, bytes(ack), ack.size()));

    f.env->server.reset();                                  // disconnect, then the same server
    f.advance(1000);
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    f.advance(1000);
    QCOMPARE(natFrames(f, OP_NAT_REGISTER).back().to, kOwnNat);
    QVERIFY(!natSyncFrom(f, Endpoint(kServerOwnIP, kServerMainUdp), f.env->hash));
}

void tst_NatRendezvousPaths::prnat_register_backsOffWhenRefused()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    f.hub->process();
    for (uint64 t = 1000; t <= 60000; t += 1000)
        f.advance(1000);
    // 0, 5 .. 25 s at kRegisterMs, then one kRegisterSlowMs after the last
    QCOMPARE(natFrames(f, OP_NAT_REGISTER).size(), size_t{EnodeNatPath::kRegisterTries});
    for (uint64 t = 0; t < EnodeNatPath::kRegisterSlowMs; t += 1000)
        f.advance(1000);
    QCOMPARE(natFrames(f, OP_NAT_REGISTER).size(), size_t{EnodeNatPath::kRegisterTries + 1});

    // an ack resets it: after a lost registration it is 5 s again
    const QByteArray ack = ackV4(0, Address());
    QVERIFY(f.hub->handleServerDatagram(kOwnNat, bytes(ack), ack.size()));
    for (uint64 t = 0; t <= EnodeNatPath::kPingLossMs; t += 1000)
        f.advance(1000);
    const size_t before = natFrames(f, OP_NAT_REGISTER).size();
    f.advance(EnodeNatPath::kRegisterMs);
    QCOMPARE(natFrames(f, OP_NAT_REGISTER).size(), before + 1);
}

void tst_NatRendezvousPaths::prnat_ipv6Session_registersIPv4Too()
{
    // eNode-go: an IPv6 session has no IPv4 to check, so an IPv4 REGISTER is accepted
    HubFixture f;
    const Address serverV6 = Address::fromString(QStringLiteral("2a00:1450:4001:800::77"));
    Server& s = f.env->logIn(serverV6, kServerPort, SrvTcpFlag::NatRendezvous);
    QVERIFY(s.addAddress(kServerIP));
    f.env->sessionAddress = serverV6;
    f.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::1"));
    f.hub->process();
    std::vector<Endpoint> to;
    for (const auto& r : natFrames(f, OP_NAT_REGISTER))
        to.push_back(r.to);
    QCOMPARE(to, (std::vector<Endpoint>{kOwnNat, Endpoint(serverV6, EnodeNatPath::kDefaultPort)}));
}

void tst_NatRendezvousPaths::prnat_peerElsewhere_notServed()
{
    // A peer on another server, or a Kad source without one: the server pairs only its
    // own clients (ed2k-server#40), so PR_NAT does not serve it.
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    QVERIFY(!f.hub->path(PathKind::EnodeNat)->canServe(peerElsewhere(f, 77)));
    PeerInfo other = f.peerOnServer(77);
    other.serverAddress = kForeignA.address();
    QVERIFY(!f.hub->path(PathKind::EnodeNat)->canServe(other));
    QVERIFY(f.hub->path(PathKind::EnodeNat)->canServe(f.peerOnServer(77)));
    QVERIFY(!f.hub->start(peerElsewhere(f, 77)));
    QVERIFY(sync2Targets(f).empty());
}

void tst_NatRendezvousPaths::prnat_otherServer_notHeard()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
    for (int i = 0; i < 5; ++i)
        f.advance(EnodeNatPath::kRegisterMs);
    for (const auto& r : f.env->raw())
        QCOMPARE(r.to, kOwnNat);                            // we register only where logged in
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    QVERIFY(!natSyncFrom(f, kForeignA, peer.hash));         // not our server: not read
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Requested);
    QVERIFY(natSyncFrom(f, kOwnNat, peer.hash));
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Punching);
}

// ---------------------------------------------------------------------------
// Foreign callback
// ---------------------------------------------------------------------------

namespace {

const Address kForeignIP = Address::fromString(QStringLiteral("203.0.113.10"));
constexpr uint16 kForeignPort = 4661;
constexpr uint16 kForeignObf = 4675;
constexpr uint32 kForeignKey = 0xCAFEBABE;

/// A LowID logged in to the foreign server.
PeerInfo peerOnForeign(uint32 id)
{
    PeerInfo p;
    p.clientID = id;
    p.serverAddress = kForeignIP;
    p.serverPort = kForeignPort;
    p.hash.fill(0x5A);
    p.hashKnown = true;
    return p;
}

} // namespace

void tst_NatRendezvousPaths::foreign_requestToPeersServer()
{
    HubFixture f;
    logInLugdunum(f);
    f.env->connectOptions = CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_CRYPT_REQUESTED;
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    const PeerInfo peer = peerOnForeign(77);
    QVERIFY(f.hub->start(peer));
    QCOMPARE(f.hub->attempts().front()->path, PathKind::ForeignCallback);
    const auto req = f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST);
    QCOMPARE(req.size(), size_t{1});
    QCOMPARE(req[0].to, Endpoint(kForeignIP, kForeignObf));
    QCOMPARE(req[0].serverKey, kForeignKey);
    qDebug() << "foreign 0xA6 payload" << req[0].payload.toHex();
    QCOMPARE(req[0].payload.size(), qsizetype{25});
    QCOMPARE(peekUInt32(bytes(req[0].payload)), 77u);
    QCOMPARE(peekUInt32(bytes(req[0].payload) + 4), 0u);   // we are not logged in there
    QCOMPARE(uint8(req[0].payload[8]), uint8{CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_CRYPT_REQUESTED});
    QCOMPARE(req[0].payload.mid(9), hashBytes(f.env->hash));   // eNode-go#4: our hash follows

    // re-sent every 5 s, 3 times in all
    for (int i = 0; i < 4; ++i)
        f.advance(LugdunumNatPath::kRepeatMs);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).size(),
             size_t{ForeignCallbackPath::kMaxForeignRequests});

    // a peer on our own server is Lugdunum's, an even LowID nobody's
    QVERIFY(!f.hub->path(PathKind::ForeignCallback)->canServe(f.peerOnServer(79)));
    QVERIFY(!f.hub->path(PathKind::ForeignCallback)->canServe(peerOnForeign(78)));
}

void tst_NatRendezvousPaths::foreign_notLoggedInAnywhere()
{
    // Kad-only: no server login of ours, the source's server still introduces us
    HubFixture f;
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    QVERIFY(f.hub->start(peerOnForeign(77)));
    const auto req = f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST);
    QCOMPARE(req.size(), size_t{1});
    QCOMPARE(peekUInt32(bytes(req[0].payload) + 4), 0u);
}

void tst_NatRendezvousPaths::foreign_unlistedProbedOnce()
{
    HubFixture f;
    logInLugdunum(f);
    const PeerInfo peer = peerOnForeign(77);
    QVERIFY(f.hub->mayKeepLowIdSource(peer));                // probe out: kept meanwhile
    QVERIFY(f.hub->mayKeepLowIdSource(peer));
    QCOMPARE(f.env->foreignProbes.size(), size_t{1});        // one ping per address
    QVERIFY(f.hub->start(peer));
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());   // waits for the answer
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf, false);
    f.advance(LugdunumNatPath::kRepeatMs);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).size(), size_t{1});
    QCOMPARE(f.env->foreignProbes.size(), size_t{1});
}

void tst_NatRendezvousPaths::foreign_unlistedOff()
{
    HubFixture f;
    logInLugdunum(f);
    f.env->dialUnlisted = false;
    QVERIFY(!f.hub->mayKeepLowIdSource(peerOnForeign(77)));
    QVERIFY(f.env->foreignProbes.empty());
    // a listed server with the flag still works
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    QVERIFY(f.hub->mayKeepLowIdSource(peerOnForeign(77)));
}

void tst_NatRendezvousPaths::foreign_routeViewNeverProbes()
{
    // Client Details: an unknown server is not pinged just to fill the dialog
    HubFixture f;
    logInLugdunum(f);
    const PeerInfo peer = peerOnForeign(77);
    auto v = f.hub->routeView(peer);
    QVERIFY(v.enabled);
    QVERIFY(v.firewalled);
    QVERIFY(v.paths.empty());
    QVERIFY(f.env->foreignProbes.empty());
    // once its server announced 0x100000, the view lists the foreign callback
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    v = f.hub->routeView(peer);
    QCOMPARE(v.paths.size(), size_t{1});
    QCOMPARE(v.paths.front(), PathKind::ForeignCallback);
    QVERIFY(!v.active);
    QVERIFY(f.env->foreignProbes.empty());
}

void tst_NatRendezvousPaths::foreign_highIdUsesOnlyForeignCallback()
{
    // HighID: server/Kad/direct callbacks cover the rest; a peer of another server is
    // reached only through its server's foreign callback
    HubFixture f;
    logInLugdunum(f);
    f.env->isFirewalled = false;
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    QVERIFY(!f.hub->canStart(f.peerOnServer(79)));
    QVERIFY(f.hub->routeView(f.peerOnServer(79)).paths.empty());
    const PeerInfo peer = peerOnForeign(77);
    QVERIFY(f.hub->mayKeepLowIdSource(peer));
    QVERIFY(f.hub->start(peer));
    QCOMPARE(f.hub->attempts().front()->path, PathKind::ForeignCallback);
    const auto req = f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST);
    QCOMPARE(req.size(), size_t{1});
    QCOMPARE(peekUInt32(bytes(req[0].payload) + 4), 0u);
}

void tst_NatRendezvousPaths::foreign_waitsForKey()
{
    HubFixture f;
    logInLugdunum(f);
    f.env->foreignReady(kForeignIP, kForeignPort, 0, kForeignObf);
    QVERIFY(f.hub->start(peerOnForeign(77)));
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());   // never plain
    QCOMPARE(f.env->foreignKeyRefreshes.size(), size_t{1});
    QCOMPARE(f.env->keyRefreshes, 0);                         // not our own server's key
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    f.advance(LugdunumNatPath::kRepeatMs);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).size(), size_t{1});
}

void tst_NatRendezvousPaths::foreign_answerOnlyFromThatServer()
{
    HubFixture f;
    logInLugdunum(f);
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    QVERIFY(f.hub->start(peerOnForeign(77)));
    const QByteArray plain = serverDatagram(OP_NAT_CALLBACKREQUESTED_UDP,
                                            notice(kPeerIP, kPeerUdp, 77, CONNECT_OPT_CRYPT_SUPPORTED));
    // plaintext, or from another address: not ours
    QVERIFY(!f.hub->handleServerDatagram(Endpoint(kForeignIP, kForeignPort + 4), bytes(plain), plain.size()));
    const QByteArray enc = encryptForServer(plain, kForeignKey);
    const Endpoint stranger(Address::fromString(QStringLiteral("203.0.113.99")), kForeignPort + 4);
    QVERIFY(!f.hub->handleServerDatagram(stranger, bytes(enc), enc.size()));
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Requested);
    // the server we asked, with its key
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kForeignIP, kForeignPort + 4), bytes(enc), enc.size()));
    const Attempt* a = f.hub->attempts().front();
    QCOMPARE(a->state, Attempt::State::Punching);
    QCOMPARE(a->peerUdp, Endpoint(kPeerIP, kPeerUdp));
    QVERIFY(a->peer.cryptKnown);
}

void tst_NatRendezvousPaths::foreign_answerHashWithoutFlag()
{
    // ed2k-server 0.9.86: the foreign 0xA7 always has the hash; 0x80 only = use crypt layer
    HubFixture f;
    logInLugdunum(f);
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    QVERIFY(f.hub->start(peerOnForeign(77)));
    Hash16 h{};
    h.fill(0x5A);
    const QByteArray enc = encryptForServer(
        serverDatagram(OP_NAT_CALLBACKREQUESTED_UDP, notice(kPeerIP, kPeerUdp, 77, CONNECT_OPT_CRYPT_SUPPORTED, &h)),
        kForeignKey);
    QVERIFY(f.hub->handleServerDatagram(Endpoint(kForeignIP, kForeignPort + 4), bytes(enc), enc.size()));
    const Attempt* a = f.hub->attempts().front();
    QCOMPARE(a->state, Attempt::State::Punching);
    QVERIFY(a->peer.hashKnown);
    QVERIFY(a->peer.hash == h);
    QCOMPARE(a->peer.cryptOptions, uint8{CONNECT_OPT_CRYPT_SUPPORTED});
}

void tst_NatRendezvousPaths::foreign_noFlagFails()
{
    HubFixture f;
    logInLugdunum(f);
    QVERIFY(f.hub->start(peerOnForeign(77)));                // unlisted, probe out
    ForeignServer no;
    no.state = ForeignServer::State::No;
    f.env->foreignServers[QStringLiteral("%1:%2").arg(kForeignIP.toString()).arg(kForeignPort)] = no;
    f.advance(1000);
    QCOMPARE(f.env->failed.size(), size_t{1});
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());
    QVERIFY(!f.hub->mayKeepLowIdSource(peerOnForeign(77)));
}

void tst_NatRendezvousPaths::foreign_target_noReciprocalRequest()
{
    // Our Lugdunum-style server wakes us for a requester logged in elsewhere (ID 0).
    HubFixture f;
    logInLugdunum(f);
    f.env->quic = true;
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 0, 0)));
    auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QCOMPARE(list[0]->role, Role::Target);
    QVERIFY(list[0]->foreignWake);
    QVERIFY(!list[0]->peer.cryptKnown);                      // flags 0: not sent
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).size(), size_t{1});
    // 0x9F burst, obfuscated with our server's key, so it passes our port on
    for (int i = 0; i < 3; ++i) {
        f.env->clock += Ed2kServerHolePunchPath::kBurstStepMs;
        f.hub->processFast();
    }
    const auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{3});
    for (const auto& k : ka) {
        QCOMPARE(k.serverKey, kServerKey);
        QCOMPARE(k.to, Endpoint(kServerIP, kObfPort));
        QVERIFY(k.payload == hashBytes(f.env->hash));
    }
    // and no 0xA6 naming ID 0, ever
    for (int i = 0; i < 10; ++i)
        f.advance(1000);
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());
    // punch and wait to be dialled: QUIC armed, never dialled from this side
    QVERIFY(!f.env->quicArms.empty());
    QVERIFY(f.env->quicDials.empty());
    // a repeat 0x37 from the same requester joins the attempt and bursts 0x9F again,
    // so the server's next 0xA7 has our port
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp + 1, 0, 0)));
    QCOMPARE(f.hub->attempts().size(), size_t{1});
    for (int i = 0; i < 3; ++i) {
        f.env->clock += Ed2kServerHolePunchPath::kBurstStepMs;
        f.hub->processFast();
    }
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{6});
    // a repeat inside a running burst does not stack another one
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp + 2, 0, 0)));
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp + 3, 0, 0)));
    for (int i = 0; i < 6; ++i) {
        f.env->clock += Ed2kServerHolePunchPath::kBurstStepMs;
        f.hub->processFast();
    }
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{9});
    f.advance(NatRendezvous::kQuicTargetFallbackMs + 1000);
    QVERIFY(f.env->quicDials.empty());
}

void tst_NatRendezvousPaths::foreign_target_hashKeysPunchOnly()
{
    // eNode-go#4: a 0x37 with requester ID 0 may carry the requester's hash (0x80 set). We
    // require obfuscation: the punches are keyed with that hash, but the attempt stays keyed
    // by the requester's address and never joins an attempt for that hash.
    HubFixture f;
    logInLugdunum(f);
    f.env->connectOptions = CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_CRYPT_REQUESTED | CONNECT_OPT_CRYPT_REQUIRED;
    Hash16 claimed;
    claimed.fill(0x42);
    const uint8 flags = 0x80 | CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_CRYPT_REQUESTED | CONNECT_OPT_CRYPT_REQUIRED;
    const QByteArray body = notice(kPeerIP, kPeerUdp, 0, flags, &claimed);
    qDebug() << "0x37 with hash" << body.toHex();
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, body));
    auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QVERIFY(list[0]->foreignWake);
    QVERIFY(!list[0]->peer.hashKnown);                        // not an identity
    QVERIFY(list[0]->peer.cryptHashKnown);
    QCOMPARE(list[0]->peer.cryptHash, claimed);
    QCOMPARE(list[0]->startKey, QStringLiteral("ep:%1").arg(kPeerIP.toString()));
    const auto punches = f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH);
    qDebug() << "punches" << punches.size() << "encrypted" << (punches.empty() ? false : punches[0].encrypted);
    QCOMPARE(punches.size(), size_t{1});
    QVERIFY(punches[0].encrypted);
    QCOMPARE(punches[0].cryptHash, claimed);

    // A second wake from another address naming the same hash is its own attempt.
    const Address other = Address::fromString(QStringLiteral("8.8.8.8"));
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(other, kPeerUdp, 0, flags, &claimed)));
    QCOMPARE(f.hub->attempts().size(), size_t{2});
    QCOMPARE(f.hub->attempts()[0]->peerUdp, Endpoint(kPeerIP, kPeerUdp));   // not redirected

    // Without a hash and with us requiring obfuscation, the punch stays plain as before.
    HubFixture g;
    logInLugdunum(g);
    g.env->connectOptions = CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_CRYPT_REQUESTED | CONNECT_OPT_CRYPT_REQUIRED;
    QVERIFY(g.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 0, flags & 0x07)));
    const auto plain = g.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH);
    QCOMPARE(plain.size(), size_t{1});
    QVERIFY(!plain[0].encrypted);
}

void tst_NatRendezvousPaths::foreign_target_requestersKeptApart()
{
    HubFixture f;
    logInLugdunum(f);
    const Address other = Address::fromString(QStringLiteral("8.8.8.8"));
    PeerInfo a;
    a.kadEndpoint = Endpoint(kPeerIP, kPeerUdp);
    PeerInfo b;
    b.kadEndpoint = Endpoint(other, kPeerUdp);
    QVERIFY(NatRendezvous::peerKey(a) != NatRendezvous::peerKey(b));

    // one fails: the other is still let in
    f.env->banned.insert(kPeerIP.toString());
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 0, 0)));
    QVERIFY(f.hub->attempts().empty());
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(other, kPeerUdp, 0, 0)));
    QCOMPARE(f.hub->attempts().size(), size_t{1});
    // and even when we require obfuscation, unknown crypt bits are no mismatch
    HubFixture g;
    logInLugdunum(g);
    g.env->connectOptions = CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_CRYPT_REQUESTED | CONNECT_OPT_CRYPT_REQUIRED;
    QVERIFY(g.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 0, 0)));
    QCOMPARE(g.hub->attempts().size(), size_t{1});
}

// ---------------------------------------------------------------------------
// Kad buddy
// ---------------------------------------------------------------------------

namespace {

PeerInfo kadPeer()
{
    PeerInfo p;
    p.hashKnown = true;
    p.hash.fill(0x42);
    p.clientID = 1;
    p.buddyValid = true;
    p.buddyEndpoint = Endpoint(kBuddyIP, kBuddyPort);
    p.buddyID.fill(0xB0);
    p.kadEndpoint = Endpoint(kPeerIP, kPeerUdp);
    p.fileHash.fill(0xF0);
    return p;
}

} // namespace

// Two IPv4-only LowIDs (no public IPv6 on either side) meet through the target's Kad buddy:
// the handoffs carry no address, and QUIC alone is the data path.
void tst_NatRendezvousPaths::kad_ipv4Only_bothSidesReachQuic()
{
    const PeerInfo peer = kadPeer();
    const Endpoint requesterSeen(Address::fromString(QStringLiteral("8.8.4.4")), 6000);
    const Endpoint targetSeen(Address::fromString(QStringLiteral("8.8.8.8")), 4444);

    HubFixture req;
    req.env->isKadConnected = true;
    req.env->publicIPv4 = kOurIP.toNetworkUint32();
    req.env->publicIPv6 = {};
    req.env->quic = true;
    req.env->hash.fill(0x77);
    QVERIFY(req.hub->hasDataPathNow());
    QVERIFY(req.hub->start(peer));
    const QByteArray envelope = req.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP).front().payload;
    QCOMPARE(envelope.size(), 73 + 2);                    // no IPv6 block

    HubFixture tgt;
    tgt.env->publicIPv6 = {};
    tgt.env->quic = true;
    tgt.env->hash = peer.hash;
    QVERIFY(tgt.hub->hasDataPathNow());
    // the buddy forwards the envelope from byte 33 on (OP_RENDEZVOUS stripped)
    QVERIFY(tgt.hub->handleRendezvousFromBuddy(requesterSeen, bytes(envelope) + 33,
                                               uint32(envelope.size() - 33)));
    QCOMPARE(tgt.hub->attempts().front()->peerUdp, requesterSeen);

    // the buddy's hint tells the requester where the target is
    QByteArray hint(56, '\0');
    auto* h = reinterpret_cast<uint8*>(hint.data());
    h[0] = 1;
    std::memcpy(h + 1, peer.hash.data(), 16);
    std::memcpy(h + 17, peer.buddyID.data(), 16);
    std::memcpy(h + 33, peer.fileHash.data(), 16);
    pokeUInt32(h + 49, targetSeen.address().toNetworkUint32());
    pokeUInt16(h + 53, targetSeen.port());
    req.hub->handlePeerPacket(OP_NATT_ENDPOINT_HINT, h, 56, peer.buddyEndpoint);
    QCOMPARE(req.hub->attempts().front()->peerUdp, targetSeen);

    // trade the handoffs: neither has an IPv6 address, neither fails over it
    const auto fromReq = req.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF);
    const auto fromTgt = tgt.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF);
    QVERIFY(!fromReq.empty() && !fromTgt.empty());
    QCOMPARE(fromReq.back().to, targetSeen);
    QCOMPARE(fromTgt.back().to, requesterSeen);
    QCOMPARE(fromReq.back().payload.size(), 25);      // base size: no IPv6
    tgt.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(fromReq.back().payload),
                         uint32(fromReq.back().payload.size()), requesterSeen, true);
    req.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(fromTgt.back().payload),
                         uint32(fromTgt.back().payload.size()), targetSeen, true);
    QVERIFY(!req.hub->attempts().front()->finished);
    QVERIFY(!tgt.hub->attempts().front()->finished);
    QVERIFY(!req.hub->attempts().front()->peerNoQuic);

    // the downloader dials QUIC at the hinted endpoint; the target only waits
    req.advance(NatRendezvous::kQuicDialDelayMs);
    req.advance(NatRendezvous::kQuicDialDelayMs);
    tgt.advance(NatRendezvous::kQuicDialDelayMs);
    QCOMPARE(req.env->quicDials.size(), size_t{1});
    QCOMPARE(req.env->quicDials[0].second, targetSeen);
    QVERIFY(req.env->dials.empty());                  // no TCP/IPv6 dial
    QVERIFY(tgt.env->quicDials.empty());
    QVERIFY(!req.hub->attempts().front()->finished);
    QVERIFY(!tgt.hub->attempts().front()->finished);
}

namespace {

/// A Kad type 6 source with TAG_NATT: UDP open, QUIC, no buddy.
PeerInfo directPeer()
{
    PeerInfo p;
    p.hashKnown = true;
    p.hash.fill(0x43);
    p.clientID = 1;
    p.kadEndpoint = Endpoint(kPeerIP, kPeerUdp);
    p.directUdp = true;
    p.directUdpCrypt = true;
    p.fileHash.fill(0xF1);
    return p;
}

} // namespace

void tst_NatRendezvousPaths::direct_requestSendsCallbackAndDialsQuic()
{
    HubFixture f;
    f.env->quic = true;
    const PeerInfo peer = directPeer();
    QVERIFY(f.hub->start(peer));
    QCOMPARE(f.hub->attempts().front()->path, PathKind::DirectUdp);

    const auto req = f.env->udpWith(OP_EMULEPROT, OP_DIRECTCALLBACKREQ);
    QCOMPARE(req.size(), size_t{1});
    QCOMPARE(req[0].to, peer.kadEndpoint);
    QVERIFY(req[0].encrypted);
    const QByteArray& r = req[0].payload;
    QCOMPARE(r.size(), 19);
    QCOMPARE(peekUInt16(bytes(r)), f.env->tcpPort);
    QCOMPARE(r.mid(2, 16), hashBytes(f.env->hash));
    QCOMPARE(uint8(r[18]), uint8(CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_NATT_QUIC));

    // endpoint known at once: punch, QUIC armed, then the requester dials
    QVERIFY(!f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).empty());
    QCOMPARE(f.env->quicArms.size(), size_t{1});
    f.advance(100);                                         // dial time set
    f.advance(NatRendezvous::kQuicDialDelayV6Ms + 100);    // fake env has a public IPv6
    QCOMPARE(f.env->quicDials.size(), size_t{1});
    QCOMPARE(f.env->quicDials.front().second, peer.kadEndpoint);
    QVERIFY(f.env->udpWith(OP_EMULEPROT, OP_DIRECTCALLBACKREQ).size() <= DirectUdpNatPath::kMaxRequests);
}

void tst_NatRendezvousPaths::direct_needsQuicAndFlag()
{
    HubFixture f;
    PeerInfo peer = directPeer();
    QVERIFY(!f.hub->canStart(peer));     // no QUIC here
    f.env->quic = true;
    QVERIFY(f.hub->canStart(peer));
    peer.directUdp = false;
    QVERIFY(!f.hub->canStart(peer));     // stock type 6
    peer = directPeer();
    f.env->isFirewalled = false;
    QVERIFY(!f.hub->canStart(peer));     // the stock direct callback reaches us
}

void tst_NatRendezvousPaths::direct_acceptArmsQuic()
{
    Hash16 requester{};
    requester.fill(0x44);
    const Endpoint from(kPeerIP, kPeerUdp);

    HubFixture none;
    QVERIFY(!none.hub->acceptDirectUdp(requester.data(), from, 4662, CONNECT_OPT_CRYPT_SUPPORTED));

    HubFixture f;
    f.env->quic = true;
    QVERIFY(f.hub->acceptDirectUdp(requester.data(), from, 4662,
                                   CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_NATT_QUIC));
    const Attempt* a = f.hub->attempts().front();
    QCOMPARE(a->role, Role::Target);
    QCOMPARE(a->path, PathKind::DirectUdp);
    QCOMPARE(a->peerUdp, from);
    QCOMPARE(a->peerTcpPort, uint16{4662});
    QCOMPARE(f.env->quicArms.size(), size_t{1});
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).front().to, from);

    // crypt the requester can't meet
    HubFixture g;
    g.env->quic = true;
    g.env->connectOptions = 0;
    QVERIFY(!g.hub->acceptDirectUdp(requester.data(), from, 4662, CONNECT_OPT_CRYPT_REQUIRED | 0x01));
}

void tst_NatRendezvousPaths::kad_requestEnvelopeAndPunches()
{
    HubFixture f;
    f.env->isKadConnected = true;
    f.env->publicIPv4 = kOurIP.toNetworkUint32();
    f.env->publicIPv6 = {};                           // no extension block
    f.env->quic = true;                               // so a rendezvous is still useful
    const PeerInfo peer = kadPeer();
    QVERIFY(f.hub->start(peer));

    const auto punches = f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH);
    QCOMPARE(punches.size(), size_t{KadBuddyNatPath::kInitialPunches});
    QCOMPARE(punches[0].to, peer.kadEndpoint);

    const auto env = f.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP);
    QCOMPARE(env.size(), size_t{1});
    QCOMPARE(env[0].to, peer.buddyEndpoint);
    QVERIFY(!env[0].encrypted);
    const QByteArray& e = env[0].payload;
    QCOMPARE(e.size(), 73 + 2);
    QCOMPARE(e.mid(73), QByteArray("\x03\x00", 2));  // reads a block after a hint
    QCOMPARE(e.mid(0, 16), hashBytes(peer.buddyID));
    QCOMPARE(e.mid(16, 16), QByteArray(16, '\0'));
    QCOMPARE(uint8(e[32]), uint8{OP_RENDEZVOUS});
    QCOMPARE(e.mid(33, 16), hashBytes(f.env->hash));
    QCOMPARE(uint8(e[49]) & CONNECT_OPT_NATT_ENDPOINT_HINT, CONNECT_OPT_NATT_ENDPOINT_HINT);
    QCOMPARE(uint8(e[49]) & CONNECT_OPT_NATT_QUIC, CONNECT_OPT_NATT_QUIC);   // as eMuleAI
    QCOMPARE(e.mid(50, 16), hashBytes(peer.fileHash));
    QCOMPARE(Address::fromNetworkOrder(peekUInt32(bytes(e) + 66)), kOurIP);
    QCOMPARE(peekUInt16(bytes(e) + 70), f.env->udpPort);
    QCOMPARE(uint8(e[72]), uint8{2});                 // QUIC hint

    // without a known public IPv4 the tail is still sent, as zeros
    HubFixture g;
    g.env->isKadConnected = true;
    g.env->publicIPv6 = {};
    g.env->quic = true;
    QVERIFY(g.hub->start(peer));
    const QByteArray z = g.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP).front().payload;
    QCOMPARE(z.size(), 73 + 2);
    QCOMPARE(z.mid(66, 6), QByteArray(6, '\0'));
    QCOMPARE(uint8(z[49]) & CONNECT_OPT_NATT_QUIC, CONNECT_OPT_NATT_QUIC);   // transport without the tail

    // no QUIC (IPv6 keeps the rendezvous useful): no transport bit
    HubFixture h;
    h.env->isKadConnected = true;
    h.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::1"));
    h.env->quic = false;
    QVERIFY(h.hub->start(peer));
    const auto noQuic = h.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP);
    QCOMPARE(noQuic.size(), size_t{1});
    QCOMPARE(uint8(noQuic.front().payload[49]) & CONNECT_OPT_NATT_QUIC, 0);
    QVERIFY(!g.hub->attempts().front()->offeredUdp6);
}

void tst_NatRendezvousPaths::kad_endpointHint()
{
    HubFixture f;
    f.env->isKadConnected = true;
    const PeerInfo peer = kadPeer();
    QVERIFY(f.hub->start(peer));

    QByteArray hint(56, '\0');
    auto* p = reinterpret_cast<uint8*>(hint.data());
    p[0] = 1;
    std::memcpy(p + 1, peer.hash.data(), 16);
    std::memcpy(p + 17, peer.buddyID.data(), 16);
    std::memcpy(p + 33, peer.fileHash.data(), 16);
    const Address targetIP = Address::fromString(QStringLiteral("8.8.8.8"));
    pokeUInt32(p + 49, targetIP.toNetworkUint32());
    pokeUInt16(p + 53, 4444);

    // from someone other than the buddy: dropped
    f.hub->handlePeerPacket(OP_NATT_ENDPOINT_HINT, p, 56, Endpoint(kPeerIP, kBuddyPort));
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Requested);
    // wrong buddy ID: dropped
    QByteArray bad = hint;
    bad[20] = 0;
    f.hub->handlePeerPacket(OP_NATT_ENDPOINT_HINT, bytes(bad), 56, peer.buddyEndpoint);
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Requested);

    f.hub->handlePeerPacket(OP_NATT_ENDPOINT_HINT, p, 56, peer.buddyEndpoint);
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Punching);
    QCOMPARE(f.hub->attempts().front()->peerUdp, Endpoint(targetIP, 4444));

    // the target's own punch also tells us where it is
    HubFixture g;
    g.env->isKadConnected = true;
    QVERIFY(g.hub->start(peer));
    g.hub->handlePeerPacket(OP_HOLEPUNCH, nullptr, 0, Endpoint(kPeerIP, 40001));
    QCOMPARE(g.hub->attempts().front()->peerUdp, Endpoint(kPeerIP, 40001));
}

void tst_NatRendezvousPaths::kad_buddyRelay_sendsHint()
{
    HubFixture f;
    auto* kad = dynamic_cast<KadBuddyNatPath*>(f.hub->path(PathKind::KadBuddy));
    QVERIFY(kad);
    KadBuddyNatPath::ServedPeer served;
    served.hash.fill(0x55);
    served.udp = Endpoint(kPeerIP, kPeerUdp);
    served.connectOptions = CONNECT_OPT_CRYPT_SUPPORTED;

    QByteArray env(73, '\0');
    auto* e = reinterpret_cast<uint8*>(env.data());
    std::memset(e, 0xB0, 16);
    e[32] = OP_RENDEZVOUS;
    std::memset(e + 33, 0x42, 16);
    e[49] = CONNECT_OPT_NATT_ENDPOINT_HINT;
    std::memset(e + 50, 0xF0, 16);
    const Endpoint requester(Address::fromString(QStringLiteral("1.0.0.1")), 6000);

    kad->onBuddyRelay(requester, e, 73, served);
    const auto hints = f.env->udpWith(OP_EMULEPROT, OP_NATT_ENDPOINT_HINT);
    QCOMPARE(hints.size(), size_t{1});
    QCOMPARE(hints[0].to, requester);
    const QByteArray& h = hints[0].payload;
    QCOMPARE(h.size(), 56);
    QCOMPARE(uint8(h[0]), uint8{1});
    QCOMPARE(h.mid(1, 16), hashBytes(served.hash));
    QCOMPARE(h.mid(17, 16), QByteArray(16, '\xB0'));
    QCOMPARE(h.mid(33, 16), QByteArray(16, '\xF0'));
    QCOMPARE(Address::fromNetworkOrder(peekUInt32(bytes(h) + 49)), kPeerIP);
    QCOMPARE(peekUInt16(bytes(h) + 53), kPeerUdp);
    QCOMPARE(uint8(h[55]), uint8{CONNECT_OPT_CRYPT_SUPPORTED});
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).size(), size_t{1});

    // a stock reask (real file hash) or no hint option: nothing extra
    f.env->udp.clear();
    e[49] = 0;
    kad->onBuddyRelay(requester, e, 73, served);
    std::memset(e + 16, 1, 16);
    e[49] = CONNECT_OPT_NATT_ENDPOINT_HINT;
    kad->onBuddyRelay(requester, e, 73, served);
    QVERIFY(f.env->udp.empty());
}

// A refresh from the served node soon after a hint corrects the port, once per move.
void tst_NatRendezvousPaths::kad_servedRefresh_hintsAgainWhenMoved()
{
    HubFixture f;
    auto* kad = dynamic_cast<KadBuddyNatPath*>(f.hub->path(PathKind::KadBuddy));
    QVERIFY(kad);
    KadBuddyNatPath::ServedPeer served;
    served.hash.fill(0x55);
    served.udp = Endpoint(kPeerIP, kPeerUdp);

    QByteArray env(73, '\0');
    auto* e = reinterpret_cast<uint8*>(env.data());
    std::memset(e, 0xB0, 16);
    e[32] = OP_RENDEZVOUS;
    e[49] = CONNECT_OPT_NATT_ENDPOINT_HINT;
    std::memset(e + 50, 0xF0, 16);
    const Endpoint requester(Address::fromString(QStringLiteral("1.0.0.1")), 6000);
    kad->onBuddyRelay(requester, e, 73, served);
    f.env->udp.clear();

    // same port: nothing; other client: nothing
    kad->onServedRefresh(served);
    KadBuddyNatPath::ServedPeer other = served;
    other.hash.fill(0x66);
    other.udp = Endpoint(kPeerIP, 40001);
    kad->onServedRefresh(other);
    QVERIFY(f.env->udp.empty());

    // moved: a second hint with the new port, the rest unchanged
    KadBuddyNatPath::ServedPeer moved = served;
    moved.udp = Endpoint(kPeerIP, 40000);
    kad->onServedRefresh(moved);
    auto hints = f.env->udpWith(OP_EMULEPROT, OP_NATT_ENDPOINT_HINT);
    QCOMPARE(hints.size(), size_t{1});
    QCOMPARE(hints[0].to, requester);
    QCOMPARE(hints[0].payload.mid(17, 16), QByteArray(16, '\xB0'));
    QCOMPARE(peekUInt16(bytes(hints[0].payload) + 53), uint16{40000});
    kad->onServedRefresh(moved);
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_NATT_ENDPOINT_HINT).size(), size_t{1});

    // too late: kept only kRehintMs
    f.env->udp.clear();
    f.advance(KadBuddyNatPath::kRehintMs + 1);
    moved.udp = Endpoint(kPeerIP, 40002);
    kad->onServedRefresh(moved);
    QVERIFY(f.env->udp.empty());
}

void tst_NatRendezvousPaths::kad_rendezvousFromBuddy()
{
    HubFixture f;
    QByteArray r(33 + 7, '\0');
    auto* p = reinterpret_cast<uint8*>(r.data());
    std::memset(p, 0x42, 16);                       // requester hash
    p[16] = CONNECT_OPT_NATT_ENDPOINT_HINT | CONNECT_OPT_NATT_QUIC;
    std::memset(p + 17, 0xF0, 16);                  // file hash
    pokeUInt32(p + 33, kPeerIP.toNetworkUint32());  // self-reported tail
    pokeUInt16(p + 37, 7777);

    const Endpoint seen(Address::fromString(QStringLiteral("8.8.8.8")), 6000);
    f.env->quic = true;
    QVERIFY(f.hub->handleRendezvousFromBuddy(seen, p, uint32(r.size())));
    auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QCOMPARE(list[0]->role, Role::Target);
    QCOMPARE(list[0]->path, PathKind::KadBuddy);
    QCOMPARE(list[0]->peerUdp, seen);               // what the buddy saw wins
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).front().to, seen);

    // a private observed address falls back to the tail
    HubFixture g;
    g.env->quic = true;
    QVERIFY(g.hub->handleRendezvousFromBuddy(Endpoint(Address::fromString(QStringLiteral("10.0.0.5")), 6000),
                                             p, uint32(r.size())));
    QCOMPARE(g.hub->attempts().front()->peerUdp, Endpoint(kPeerIP, 7777));

    // too short
    HubFixture h;
    QVERIFY(!h.hub->handleRendezvousFromBuddy(seen, p, 20));
}

namespace {

const Address kOurV6 = Address::fromString(QStringLiteral("2a00:1450:4001:800::1"));
const Address kRequesterV6 = Address::fromString(QStringLiteral("2a00:1450:4001:802::9"));

/// Rendezvous body after the opcode: hash, opts, file hash, 7-byte tail, then @p block.
QByteArray rendezvousBody(const QByteArray& block)
{
    QByteArray r(33 + 7, '\0');
    auto* p = reinterpret_cast<uint8*>(r.data());
    std::memset(p, 0x42, 16);
    p[16] = CONNECT_OPT_NATT_ENDPOINT_HINT | CONNECT_OPT_NATT_QUIC;
    std::memset(p + 17, 0xF0, 16);
    return r + block;
}

QByteArray udp6Element(const Address& v6, uint16 port, uint8 type = KadBuddyNatPath::kExtUdp6)
{
    QByteArray b;
    b.append(char(type));
    b.append(char(KadBuddyNatPath::kExtUdp6Size));
    b.append(reinterpret_cast<const char*>(v6.ipv6Bytes().data()), 16);
    char pp[2];
    pokeUInt16(pp, port);
    b.append(pp, 2);
    return b;
}

} // namespace

void tst_NatRendezvousPaths::kad_envelopeCarriesUdp6Block()
{
    HubFixture f;
    f.env->isKadConnected = true;
    f.env->publicIPv6 = kOurV6;
    QVERIFY(f.hub->start(kadPeer()));
    const QByteArray e = f.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP).front().payload;
    QCOMPARE(e.size(), 73 + 2 + 18 + 2);
    QCOMPARE(e.mid(66, 6), QByteArray(6, '\0'));     // no IPv4 known: zero tail first
    QCOMPARE(e.mid(73), udp6Element(kOurV6, f.env->udpPort) + QByteArray("\x03\x00", 2));
    QVERIFY(f.hub->attempts().front()->offeredUdp6);
    QCOMPARE(f.hub->ownServedBlock(), udp6Element(kOurV6, f.env->udpPort, KadBuddyNatPath::kExtServedUdp6));

    // behind a proxy no IPv6 endpoint is named, to the buddy or in the request
    HubFixture g;
    g.env->isKadConnected = true;
    g.env->publicIPv6 = kOurV6;
    g.env->quic = true;
    g.env->isProxied = true;
    QVERIFY(g.hub->start(kadPeer()));
    QCOMPARE(g.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP).front().payload.mid(73), QByteArray("\x03\x00", 2));
    QVERIFY(!g.hub->attempts().front()->offeredUdp6);
    QVERIFY(g.hub->ownServedBlock().isEmpty());
}

void tst_NatRendezvousPaths::kad_rendezvousUdp6Block()
{
    const Endpoint seen(Address::fromString(QStringLiteral("8.8.8.8")), 6000);
    const Endpoint v6(kRequesterV6, 5662);

    // unknown type first, then ours: punched on both families, QUIC armed for both
    {
        HubFixture f;
        f.env->publicIPv6 = kOurV6;
        f.env->quic = true;
        const QByteArray r = rendezvousBody(QByteArray("\x7F\x03xyz", 5) + udp6Element(kRequesterV6, 5662));
        QVERIFY(f.hub->handleRendezvousFromBuddy(seen, bytes(r), uint32(r.size())));
        const Attempt* a = f.hub->attempts().front();
        QCOMPARE(a->peerUdp, seen);
        QCOMPARE(a->peerUdp6, v6);
        bool punchedV6 = false;
        for (const auto& u : f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH))
            punchedV6 |= u.to == v6;
        QVERIFY(punchedV6);
        bool handoffV6 = false;
        for (const auto& u : f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF))
            handoffV6 |= u.to == v6;
        QVERIFY(handoffV6);
        QCOMPARE(a->quicEndpoint(), v6);
    }
    // no IPv6 of our own: ignored
    {
        HubFixture f;
        f.env->publicIPv6 = {};
        f.env->quic = true;
        const QByteArray r = rendezvousBody(udp6Element(kRequesterV6, 5662));
        QVERIFY(f.hub->handleRendezvousFromBuddy(seen, bytes(r), uint32(r.size())));
        QCOMPARE(f.hub->attempts().front()->peerUdp6.port(), uint16{0});
    }
    // a length past the end voids the whole block
    {
        HubFixture f;
        f.env->publicIPv6 = kOurV6;
        f.env->quic = true;
        QByteArray r = rendezvousBody(udp6Element(kRequesterV6, 5662) + QByteArray("\x02\x09", 2));
        QVERIFY(f.hub->handleRendezvousFromBuddy(seen, bytes(r), uint32(r.size())));
        QCOMPARE(f.hub->attempts().front()->peerUdp6.port(), uint16{0});
    }
    // no usable IPv4 endpoint: the IPv6 one alone starts the attempt
    {
        HubFixture f;
        f.env->publicIPv6 = kOurV6;
        const QByteArray r = rendezvousBody(udp6Element(kRequesterV6, 5662));
        QVERIFY(f.hub->handleRendezvousFromBuddy(Endpoint(Address::fromString(QStringLiteral("10.0.0.5")), 6000),
                                                 bytes(r), uint32(r.size())));
        QCOMPARE(f.hub->attempts().front()->peerUdp6, v6);
    }
    QVERIFY(KadBuddyNatPath::parseExtUdp6(nullptr, 0).port() == 0);
}

void tst_NatRendezvousPaths::kad_requesterTakesHandoffOverIPv6()
{
    HubFixture f;
    f.env->isKadConnected = true;
    f.env->publicIPv6 = kOurV6;
    f.env->quic = true;
    const PeerInfo peer = kadPeer();
    QVERIFY(f.hub->start(peer));
    const Endpoint targetV6(Address::fromString(QStringLiteral("2a00:1450:4001:803::5")), 7000);

    // a wrong hash from an unknown IPv6: dropped
    Hash16 other{};
    other.fill(0x13);
    QByteArray h = handoff(other, 1, 4662);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), targetV6, true);
    QCOMPARE(f.hub->attempts().front()->state, Attempt::State::Requested);

    h = handoff(peer.hash, 1, 4662);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), targetV6, true);
    const Attempt* a = f.hub->attempts().front();
    QCOMPARE(a->state, Attempt::State::Punching);
    QCOMPARE(a->peerUdp6, targetV6);
    QCOMPARE(a->quicEndpoint(), targetV6);

    // the IPv4 hint later keeps the IPv6 endpoint for QUIC
    f.hub->handlePeerPacket(OP_HOLEPUNCH, nullptr, 0, Endpoint(kPeerIP, 40001));
    QCOMPARE(a->peerUdp6, targetV6);
}

namespace {

const Endpoint kSourceUdp6(Address::fromString(QStringLiteral("2a00:1450:4001:803::5")), 7000);

QByteArray servedElement(const Endpoint& ep)
{
    return udp6Element(ep.address(), ep.port(), KadBuddyNatPath::kExtServedUdp6);
}

QByteArray keepServed(const QByteArray& b)
{
    return KadBuddyNatPath::servedBlock(bytes(b), uint32(b.size()));
}

/// OP_NATT_ENDPOINT_HINT for @p peer as its buddy sends it, @p block after the 56 bytes.
QByteArray hintFor(const PeerInfo& peer, const Endpoint& udp, const QByteArray& block)
{
    QByteArray hint(56, '\0');
    auto* p = reinterpret_cast<uint8*>(hint.data());
    p[0] = 1;
    std::memcpy(p + 1, peer.hash.data(), 16);
    std::memcpy(p + 17, peer.buddyID.data(), 16);
    std::memcpy(p + 33, peer.fileHash.data(), 16);
    pokeUInt32(p + 49, udp.address().toNetworkUint32());
    pokeUInt16(p + 53, udp.port());
    return hint + block;
}

void giveHint(HubFixture& f, const PeerInfo& peer, const QByteArray& block, uint16 port = kPeerUdp)
{
    const QByteArray h = hintFor(peer, Endpoint(kPeerIP, port), block);
    f.hub->handlePeerPacket(OP_NATT_ENDPOINT_HINT, bytes(h), uint32(h.size()), peer.buddyEndpoint);
}

int sentTo(const HubFixture& f, uint8 prot, uint8 opcode, const Endpoint& to)
{
    int n = 0;
    for (const auto& u : f.env->udpWith(prot, opcode))
        n += u.to == to;
    return n;
}

/// A requester with IPv6 and QUIC that asked the buddy of @p peer.
void startV6Requester(HubFixture& f, const PeerInfo& peer)
{
    f.env->isKadConnected = true;
    f.env->publicIPv6 = kOurV6;
    f.env->quic = true;
    QVERIFY(f.hub->start(peer));
}

} // namespace

// What a buddy keeps of a refresh: checked 0x02 first, unknown types as received, 128 bytes.
void tst_NatRendezvousPaths::kad_servedBlock()
{
    const QByteArray v6 = servedElement(kSourceUdp6);
    const QByteArray unknown("\x7F\x03xyz", 5);
    QVERIFY(keepServed({}).isEmpty());
    QCOMPARE(keepServed(v6), v6);
    QCOMPARE(keepServed(unknown + v6), v6 + unknown);
    QCOMPARE(keepServed(unknown), unknown);
    // malformed: nothing
    QVERIFY(keepServed(v6 + QByteArray("\x7F", 1)).isEmpty());
    QVERIFY(keepServed(v6 + unknown + QByteArray("\x7F\x09x", 3)).isEmpty());
    // not a global address: the element goes, the rest stays
    QCOMPARE(keepServed(servedElement(Endpoint(Address::fromString(QStringLiteral("fe80::1")), 7000)) + unknown), unknown);
    // exactly 128 bytes pass, one more keeps only the endpoint
    const auto pad = [](int len) -> QByteArray { return QByteArray("\x7F", 1) + char(len) + QByteArray(len, 'p'); };
    QCOMPARE(keepServed(v6 + pad(106)).size(), 128);
    QCOMPARE(keepServed(v6 + pad(107)), v6);
}

// Buddy: the block goes only to a requester with 0x03, the IPv6 only to one with 0x01 too;
// a changed block within kRehintMs is hinted again.
void tst_NatRendezvousPaths::kad_hintCarriesServedBlock()
{
    const QByteArray unknown("\x7F\x03xyz", 5);
    const QByteArray reads("\x03\x00", 2);
    const QByteArray v6 = servedElement(kSourceUdp6);
    const QByteArray own = udp6Element(kRequesterV6, 5662);
    const Endpoint requester(Address::fromString(QStringLiteral("1.0.0.1")), 6000);

    const auto envelope = [](const QByteArray& block) -> QByteArray {
        QByteArray env(73, '\0');
        auto* e = reinterpret_cast<uint8*>(env.data());
        std::memset(e, 0xB0, 16);
        e[32] = OP_RENDEZVOUS;
        std::memset(e + 33, 0x42, 16);
        e[49] = CONNECT_OPT_NATT_ENDPOINT_HINT;
        return env + block;
    };
    KadBuddyNatPath::ServedPeer served;
    served.hash.fill(0x55);
    served.udp = Endpoint(kPeerIP, kPeerUdp);
    served.block = v6 + unknown;

    const struct { QByteArray block; QByteArray hinted; } rows[] = {
        {{}, {}},                                              // older requester: 56 bytes
        {own, {}},
        {reads, unknown},                                      // no IPv6 named: none shown
        {own + reads, v6 + unknown},
        {own + reads + QByteArray("\x09", 1), {}},             // malformed
    };
    for (const auto& row : rows) {
        HubFixture f;
        auto* kad = dynamic_cast<KadBuddyNatPath*>(f.hub->path(PathKind::KadBuddy));
        const QByteArray e = envelope(row.block);
        kad->onBuddyRelay(requester, bytes(e), uint32(e.size()), served);
        const auto hints = f.env->udpWith(OP_EMULEPROT, OP_NATT_ENDPOINT_HINT);
        QCOMPARE(hints.size(), size_t{1});
        QCOMPARE(hints[0].payload.mid(56), row.hinted);
    }

    // the block arrives with the refresh the rendezvous triggers: second hint, once, and
    // none to a requester that cannot use it
    for (const bool reader : {true, false}) {
        HubFixture f;
        auto* kad = dynamic_cast<KadBuddyNatPath*>(f.hub->path(PathKind::KadBuddy));
        KadBuddyNatPath::ServedPeer bare = served;
        bare.block.clear();
        const QByteArray e = envelope(reader ? own + reads : own);
        kad->onBuddyRelay(requester, bytes(e), uint32(e.size()), bare);
        QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_NATT_ENDPOINT_HINT).front().payload.size(), 56);
        f.env->udp.clear();
        kad->onServedRefresh(served);
        kad->onServedRefresh(served);
        const auto hints = f.env->udpWith(OP_EMULEPROT, OP_NATT_ENDPOINT_HINT);
        QCOMPARE(hints.size(), size_t(reader ? 1 : 0));
        if (reader)
            QCOMPARE(hints[0].payload.mid(56), v6 + unknown);
    }
}

void tst_NatRendezvousPaths::kad_requesterPunchesHintedIPv6()
{
    const PeerInfo peer = kadPeer();
    HubFixture f;
    startV6Requester(f, peer);
    giveHint(f, peer, servedElement(kSourceUdp6));
    const Attempt* a = f.hub->attempts().front();
    QCOMPARE(sentTo(f, OP_EMULEPROT, OP_HOLEPUNCH, kSourceUdp6), 1);
    QCOMPARE(a->peerUdp, Endpoint(kPeerIP, kPeerUdp));
    QCOMPARE(a->peerUdp6.port(), uint16{0});            // a hint proves nothing
    f.advance(NatRendezvous::kPunchIntervalMs);
    QCOMPARE(sentTo(f, OP_EMULEPROT, OP_HOLEPUNCH, kSourceUdp6), 2);

    // at most kMaxHintedUdp6 endpoints
    const Endpoint second(kSourceUdp6.address(), 7001);
    const Endpoint third(kSourceUdp6.address(), 7002);
    giveHint(f, peer, servedElement(second));
    giveHint(f, peer, servedElement(third));
    QVERIFY(sentTo(f, OP_EMULEPROT, OP_HOLEPUNCH, second) > 0);
    QCOMPARE(sentTo(f, OP_EMULEPROT, OP_HOLEPUNCH, third), 0);

    // the handoff, from a source nobody hinted, ends the punches to the hinted ones
    const Endpoint real(Address::fromString(QStringLiteral("2a00:1450:4001:803::77")), 7000);
    const QByteArray h = handoff(peer.hash, 1, 4662);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), real, true);
    QCOMPARE(a->peerUdp6, real);
    f.env->udp.clear();
    f.advance(NatRendezvous::kPunchIntervalMs);
    QCOMPARE(sentTo(f, OP_EMULEPROT, OP_HOLEPUNCH, kSourceUdp6), 0);
    QCOMPARE(sentTo(f, OP_EMULEPROT, OP_HOLEPUNCH, real), 1);

    // we named no IPv6 of ours: a hinted one is not punched
    HubFixture g;
    g.env->isKadConnected = true;
    g.env->publicIPv6 = {};
    g.env->quic = true;
    QVERIFY(g.hub->start(peer));
    giveHint(g, peer, servedElement(kSourceUdp6));
    QCOMPARE(sentTo(g, OP_EMULEPROT, OP_HOLEPUNCH, kSourceUdp6), 0);
    // nor a banned one
    HubFixture b;
    b.env->banned.insert(kSourceUdp6.address().toString());
    startV6Requester(b, peer);
    giveHint(b, peer, servedElement(kSourceUdp6));
    QCOMPARE(sentTo(b, OP_EMULEPROT, OP_HOLEPUNCH, kSourceUdp6), 0);
}

// Nothing answers on the hinted IPv6: the QUIC dial still goes to IPv4, as without the hint.
void tst_NatRendezvousPaths::kad_deadHintedIPv6KeepsIPv4()
{
    const PeerInfo peer = kadPeer();
    HubFixture f;
    startV6Requester(f, peer);
    giveHint(f, peer, servedElement(kSourceUdp6));
    for (int i = 0; i < 5; ++i)
        f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{1});
    QCOMPARE(f.env->quicDials.front().second, Endpoint(kPeerIP, kPeerUdp));
}

// IPv4 blocked and the handoff late: the QUIC dial to IPv4 is spent, IPv6 gets its own.
void tst_NatRendezvousPaths::kad_handoffOverIPv6RedialsQuic()
{
    const PeerInfo peer = kadPeer();
    HubFixture f;
    startV6Requester(f, peer);
    giveHint(f, peer, servedElement(kSourceUdp6));
    for (int i = 0; i < 5; ++i)
        f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{1});
    const QByteArray h = handoff(peer.hash, 1, 4662, {}, false, 1);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), kSourceUdp6, true);
    for (int i = 0; i < 5; ++i)
        f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{2});
    QCOMPARE(f.env->quicDials.back().second, kSourceUdp6);
}

// Target: the requester's first punch over IPv6 gets a handoff at once, a second one none.
void tst_NatRendezvousPaths::kad_punchBringsHandoffAtOnce()
{
    HubFixture f;
    f.env->publicIPv6 = kOurV6;
    f.env->quic = true;
    const Endpoint v6(kRequesterV6, 5662);
    const QByteArray r = rendezvousBody(udp6Element(kRequesterV6, 5662));
    QVERIFY(f.hub->handleRendezvousFromBuddy(Endpoint(kPeerIP, 6000), bytes(r), uint32(r.size())));
    f.env->udp.clear();
    f.hub->handlePeerPacket(OP_HOLEPUNCH, nullptr, 0, v6);
    QCOMPARE(sentTo(f, OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF, v6), 1);
    f.hub->handlePeerPacket(OP_HOLEPUNCH, nullptr, 0, v6);
    QCOMPARE(sentTo(f, OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF, v6), 1);
    f.advance(NatRendezvous::kHandoffIntervalMs);       // the repeats go on
    QCOMPARE(sentTo(f, OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF, v6), 2);
}

// All three roles, IPv4 between the peers dead, a stateful IPv6 firewall on both: without
// the block the requester never opens its own.
void tst_NatRendezvousPaths::kad_bothIPv6Firewalled_connect()
{
    for (const bool buddyKnowsBlock : {true, false}) {
        const Endpoint reqV4(Address::fromString(QStringLiteral("1.0.0.1")), 6000);
        const Endpoint srcV4(kPeerIP, kPeerUdp);
        HubFixture req, src, bud;
        PeerInfo peer = kadPeer();
        peer.hash = src.env->hash;
        req.env->hash.fill(0x42);
        const Endpoint reqV6(kOurV6, req.env->udpPort);
        src.env->publicIPv6 = kSourceUdp6.address();
        src.env->udpPort = kSourceUdp6.port();
        src.env->quic = true;
        startV6Requester(req, peer);

        auto* kad = dynamic_cast<KadBuddyNatPath*>(bud.hub->path(PathKind::KadBuddy));
        KadBuddyNatPath::ServedPeer served;
        served.hash = src.env->hash;
        served.udp = srcV4;
        if (buddyKnowsBlock)
            served.block = keepServed(src.hub->ownServedBlock());
        const QByteArray e = req.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP).front().payload;
        kad->onBuddyRelay(reqV4, bytes(e), uint32(e.size()), served);
        QVERIFY(src.hub->handleRendezvousFromBuddy(reqV4, bytes(e) + 33, uint32(e.size()) - 33));
        const QByteArray h = bud.env->udpWith(OP_EMULEPROT, OP_NATT_ENDPOINT_HINT).front().payload;
        req.hub->handlePeerPacket(OP_NATT_ENDPOINT_HINT, bytes(h), uint32(h.size()), peer.buddyEndpoint);

        // IPv6 only, let in once the receiver has sent there itself
        bool reqOpen = false;
        bool srcOpen = false;
        const auto pump = [](HubFixture& from, HubFixture& to, const Endpoint& fromEp, const Endpoint& toEp,
                             bool& fromOpen, const bool& toOpen) {
            const auto sent = std::exchange(from.env->udp, {});
            for (const auto& u : sent) {
                if (u.to != toEp)
                    continue;
                fromOpen = true;
                if (!toOpen)
                    continue;
                if (u.prot == OP_UDPRESERVEDPROT2)
                    to.hub->handleFrame(u.opcode, bytes(u.payload), uint32(u.payload.size()), fromEp, true);
                else
                    to.hub->handlePeerPacket(u.opcode, bytes(u.payload), uint32(u.payload.size()), fromEp);
            }
        };
        for (int i = 0; i < 10; ++i) {
            pump(src, req, kSourceUdp6, reqV6, srcOpen, reqOpen);
            pump(req, src, reqV6, kSourceUdp6, reqOpen, srcOpen);
            req.advance(1000);
            src.advance(1000);
        }
        const bool dialled = std::ranges::any_of(req.env->quicDials,
                                                 [](const auto& d) { return d.second == kSourceUdp6; });
        QCOMPARE(dialled, buddyKnowsBlock);
    }
}

namespace {

const Address kForeignPeerV6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::7"));
constexpr uint16 kForeignPeerTcp = 31001;

/// The foreign server's 0xA7 for target @p id, 27 bytes, obfuscated with its key.
bool foreignAnswer(HubFixture& f, uint32 id, const Hash16& hash)
{
    const QByteArray enc = encryptForServer(
        serverDatagram(OP_NAT_CALLBACKREQUESTED_UDP, notice(kPeerIP, kPeerUdp, id, CONNECT_OPT_CRYPT_SUPPORTED, &hash)),
        kForeignKey);
    return f.hub->handleServerDatagram(Endpoint(kForeignIP, kForeignPort + 4), bytes(enc), enc.size());
}

} // namespace

void tst_NatRendezvousPaths::foreign_hashlessSourceFailsOnce()
{
    // A source from a server answer has no hash; the 0xA7 brings one. The failure must
    // still block the source as we know it, or it is asked again every reask.
    HubFixture f;
    logInLugdunum(f);
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    PeerInfo src = peerOnForeign(77);
    src.hashKnown = false;
    src.hash.fill(0);
    QVERIFY(f.hub->start(src));
    Hash16 h{};
    h.fill(0x5A);
    QVERIFY(foreignAnswer(f, 77, h));
    QVERIFY(f.hub->attempts().front()->peer.hashKnown);
    f.advance(NatRendezvous::kAttemptTimeoutMs + 1000);
    QCOMPARE(f.env->failed.size(), size_t{1});
    QVERIFY(f.hub->hasFailed(src));
    QVERIFY(!f.hub->mayKeepLowIdSource(src));
    QVERIFY(!f.hub->canStart(src));
    // and under the hash it learned
    QVERIFY(f.hub->hasFailed(peerOnForeign(77)));
}

void tst_NatRendezvousPaths::foreign_requesterDialsTcpAtOnce()
{
    // ed2k-server#40: the requester dials, without the 5 s it leaves a same-server target.
    HubFixture f;
    logInLugdunum(f);
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    f.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:800::1"));
    const PeerInfo peer = peerOnForeign(77);
    QVERIFY(f.hub->start(peer));
    QVERIFY(foreignAnswer(f, 77, peer.hash));
    const QByteArray h = handoff(peer.hash, 77, kForeignPeerTcp, kForeignPeerV6);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    QCOMPARE(f.env->dials.size(), size_t{1});
    QCOMPARE(f.env->dials[0].second, kForeignPeerV6);
    QCOMPARE(f.hub->attempts().front()->peerTcpPort, kForeignPeerTcp);
}

void tst_NatRendezvousPaths::foreign_target_waitsToBeDialled()
{
    // Woken with requester ID 0: punch, answer the handoff, let the requester dial.
    // A late dial of our own only when it never got through.
    const auto wake = [](HubFixture& f) {
        logInLugdunum(f);
        f.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:800::1"));
        QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 0, 0)));
        Hash16 hash{};
        hash.fill(0x77);
        const QByteArray h = handoff(hash, 123, kForeignPeerTcp, kForeignPeerV6);
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), false);
        QVERIFY(f.hub->attempts().front()->peerHandoffSeen);
    };

    HubFixture f;
    wake(f);
    QVERIFY(f.env->dials.empty());
    QVERIFY(!f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF).empty());   // answered
    // 4 s for a 0x61 that never comes, then the fallback wait
    const uint64 noDialMs = Ed2kServerHolePunchPath::kInfoWaitMs + NatRendezvous::kForeignTargetDialFallbackMs - 1000;
    for (uint64 t = 0; t < noDialMs; t += 1000)
        f.advance(1000);
    QVERIFY(f.env->dials.empty());
    f.advance(1000);
    f.advance(1000);
    QCOMPARE(f.env->dials.size(), size_t{1});
    QCOMPARE(f.env->dials[0].second, kForeignPeerV6);

    // the requester's dial came in: no stream of our own
    HubFixture g;
    wake(g);
    g.advance(Ed2kServerHolePunchPath::kInfoWaitMs);
    g.env->connected = true;
    for (int i = 0; i < 20; ++i)
        g.advance(1000);
    QVERIFY(g.env->dials.empty());
}

void tst_NatRendezvousPaths::foreign_target_plainBurstWithoutKey()
{
    // A LowID on ed2k-server may not know its public IP (the server reports its own),
    // so a key from an earlier session is hidden. The burst still goes out, plain.
    HubFixture f;
    logInLugdunum(f);
    theApp.setPublicIP(0);
    f.env->server->setServerKeyUDP(kServerKey);
    f.env->sessionStartMs = QDateTime::currentMSecsSinceEpoch() + 60000;
    QCOMPARE(f.env->serverUdpCrypt().key, 0u);
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 0, 0)));
    for (int i = 0; i < 3; ++i) {
        f.env->clock += Ed2kServerHolePunchPath::kBurstStepMs;
        f.hub->processFast();
    }
    const auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{3});
    for (const auto& k : ka) {
        QCOMPARE(k.serverKey, 0u);
        QCOMPARE(k.to, Endpoint(kServerIP, static_cast<uint16>(kServerPort + 4)));
        QVERIFY(k.payload == hashBytes(f.env->hash));
    }

    // a key received in this session, stamped for no IP: obfuscated
    HubFixture g;
    logInLugdunum(g);
    theApp.setPublicIP(0);
    g.env->sessionStartMs = QDateTime::currentMSecsSinceEpoch() - 1000;
    g.env->server->setServerKeyUDP(kServerKey);
    QVERIFY(g.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, notice(kPeerIP, kPeerUdp, 0, 0)));
    for (int i = 0; i < 3; ++i) {
        g.env->clock += Ed2kServerHolePunchPath::kBurstStepMs;
        g.hub->processFast();
    }
    const auto kb = g.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(kb.size(), size_t{3});
    for (const auto& k : kb) {
        QCOMPARE(k.serverKey, kServerKey);
        QCOMPARE(k.to, Endpoint(kServerIP, kObfPort));
    }
    theApp.setPublicIP(kOurIP.toNetworkUint32());
}

// ---------------------------------------------------------------------------
// Failure frame
// ---------------------------------------------------------------------------

namespace {

QByteArray failureFrame(const Hash16& id, FailReason reason)
{
    return hashBytes(id) + QByteArray(1, char(reason));
}

void deliverFailure(HubFixture& f, const QByteArray& frame, const Endpoint& from)
{
    f.hub->handleFrame(OP_NATT_FRAME_FAILED, bytes(frame), uint32(frame.size()), from, true);
}

/// OP_REASKCALLBACKUDP payload with a rendezvous envelope.
QByteArray rendezvousEnvelope(uint8 opts)
{
    QByteArray env(73, '\0');
    auto* e = reinterpret_cast<uint8*>(env.data());
    std::memset(e, 0xB0, 16);
    e[32] = OP_RENDEZVOUS;
    std::memset(e + 33, 0x42, 16);
    e[49] = opts;
    std::memset(e + 50, 0xF0, 16);
    return env;
}

} // namespace

void tst_NatRendezvousPaths::failure_buddyUnknownTargetEndsAttempt()
{
    HubFixture f;
    f.env->isKadConnected = true;
    f.env->quic = true;
    const PeerInfo peer = kadPeer();
    QVERIFY(f.hub->start(peer));

    // not from the buddy, wrong ID, too short, zero ID: ignored
    deliverFailure(f, failureFrame(peer.buddyID, FailReason::UnknownTarget), Endpoint(kBuddyIP, kBuddyPort + 1));
    Hash16 other{};
    other.fill(0x77);
    deliverFailure(f, failureFrame(other, FailReason::UnknownTarget), peer.buddyEndpoint);
    deliverFailure(f, failureFrame(peer.buddyID, FailReason::UnknownTarget).left(16), peer.buddyEndpoint);
    deliverFailure(f, failureFrame(Hash16{}, FailReason::UnknownTarget), peer.buddyEndpoint);
    QVERIFY(!f.hub->attempts().front()->finished);

    // surplus bytes are read past
    deliverFailure(f, failureFrame(peer.buddyID, FailReason::UnknownTarget) + "xx", peer.buddyEndpoint);
    QVERIFY(f.hub->attempts().front()->finished);
    QCOMPARE(f.env->failed.size(), size_t{1});
    QVERIFY(f.hub->hasFailed(peer));
    auto view = f.hub->routeView(peer);                         // Client Details: the wait left
    QVERIFY(view.failed);
    QVERIFY(view.retryInMs > 0 && view.retryInMs <= NatRendezvous::kRetryLaterMs);

    // a gone buddy is not for the session: a new Kad search may name the next one
    f.advance(NatRendezvous::kRetryLaterMs + 1);
    QVERIFY(!f.hub->hasFailed(peer));
    view = f.hub->routeView(peer);
    QVERIFY(!view.failed);
    QCOMPARE(view.retryInMs, uint64{0});
    QVERIFY(f.hub->canStart(peer));
}

// The buddy serves no such node: every other source naming that buddy and ID (one stale
// record, many files) waits out kRetryLaterMs too, instead of one request each
void tst_NatRendezvousPaths::failure_buddyUnknownTargetSkipsItsRoute()
{
    HubFixture f;
    f.env->isKadConnected = true;
    f.env->quic = true;
    const PeerInfo peer = kadPeer();
    QVERIFY(f.hub->start(peer));
    deliverFailure(f, failureFrame(peer.buddyID, FailReason::UnknownTarget), peer.buddyEndpoint);
    QVERIFY(f.hub->attempts().front()->finished);

    PeerInfo sibling = peer;
    sibling.hash.fill(0x5A);
    QVERIFY(!f.hub->canStart(sibling));
    PeerInfo otherBuddy = sibling;
    otherBuddy.buddyID.fill(0x6B);
    QVERIFY(f.hub->canStart(otherBuddy));

    // only that route: a source with another one still takes it
    PeerInfo direct = sibling;
    direct.directUdp = true;
    const auto paths = f.hub->routeView(direct).paths;
    QCOMPARE(paths.size(), size_t{1});
    QCOMPARE(paths.front(), PathKind::DirectUdp);
    QVERIFY(!f.hub->hasFailed(direct));
    QVERIFY(f.hub->canStart(direct));

    f.advance(NatRendezvous::kRetryLaterMs + 1);
    QVERIFY(f.hub->canStart(sibling));
}

void tst_NatRendezvousPaths::failure_refusedRepeatsThenRetriesLater()
{
    HubFixture f;
    f.env->isKadConnected = true;
    f.env->quic = true;
    const PeerInfo peer = kadPeer();
    QVERIFY(f.hub->start(peer));
    const QByteArray refused = failureFrame(peer.buddyID, FailReason::Refused);

    // requests left: each repeat may pass
    deliverFailure(f, refused, peer.buddyEndpoint);
    QVERIFY(!f.hub->attempts().front()->finished);
    for (uint32 i = 1; i < KadBuddyNatPath::kMaxRequests; ++i)
        f.advance(KadBuddyNatPath::kRepeatMs);
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP).size(), size_t{KadBuddyNatPath::kMaxRequests});

    // the last one refused too: over, but only for a while
    deliverFailure(f, refused, peer.buddyEndpoint);
    QCOMPARE(f.env->failed.size(), size_t{1});
    QVERIFY(f.hub->hasFailed(peer));
    f.advance(NatRendezvous::kRetryLaterMs + 1);
    QVERIFY(!f.hub->hasFailed(peer));

    // a refused attempt that later times out also cools down only
    HubFixture g;
    g.env->isKadConnected = true;
    g.env->quic = true;
    QVERIFY(g.hub->start(peer));
    deliverFailure(g, refused, peer.buddyEndpoint);
    g.advance(NatRendezvous::kAttemptTimeoutMs + 1);
    QCOMPARE(g.env->failed.size(), size_t{1});
    g.advance(NatRendezvous::kRetryLaterMs + 1);
    QVERIFY(!g.hub->hasFailed(peer));
}

void tst_NatRendezvousPaths::failure_noTransportFromTargetIsSessionLong()
{
    HubFixture f;
    f.env->isKadConnected = true;
    f.env->quic = true;
    const PeerInfo peer = kadPeer();
    QVERIFY(f.hub->start(peer));

    // the target's address but another hash: ignored
    Hash16 other{};
    other.fill(0x77);
    deliverFailure(f, failureFrame(other, FailReason::NoTransport), Endpoint(kPeerIP, 40000));
    QVERIFY(!f.hub->attempts().front()->finished);

    // from the target's address (any port), naming its hash
    deliverFailure(f, failureFrame(peer.hash, FailReason::NoTransport), Endpoint(kPeerIP, 40000));
    QCOMPARE(f.env->failed.size(), size_t{1});
    f.advance(NatRendezvous::kRetryLaterMs + 1);
    QVERIFY(f.hub->hasFailed(peer));

    // after the peer's handoff the frame no longer counts
    HubFixture g;
    g.env->isKadConnected = true;
    g.env->quic = true;
    QVERIFY(g.hub->start(peer));
    auto list = g.hub->attempts();
    const_cast<Attempt*>(list.front())->peerHandoffSeen = true;
    deliverFailure(g, failureFrame(peer.hash, FailReason::NoTransport), Endpoint(kPeerIP, 40000));
    QVERIFY(!g.hub->attempts().front()->finished);
}

void tst_NatRendezvousPaths::failure_directRefusedEndsAtOnce()
{
    HubFixture f;
    f.env->quic = true;
    const PeerInfo peer = directPeer();
    QVERIFY(f.hub->start(peer));
    deliverFailure(f, failureFrame(peer.hash, FailReason::Refused), peer.kadEndpoint);
    QCOMPARE(f.env->failed.size(), size_t{1});
    QVERIFY(f.hub->hasFailed(peer));
    f.advance(NatRendezvous::kRetryLaterMs + 1);
    QVERIFY(!f.hub->hasFailed(peer));

    // the source side: a limit held a request back
    HubFixture s;
    s.env->quic = true;
    Hash16 requester{};
    requester.fill(0x44);
    s.hub->refuseDirectUdp(requester.data(), peer.kadEndpoint, CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_NATT_QUIC);
    const auto frames = s.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_FAILED);
    QCOMPARE(frames.size(), size_t{1});
    QCOMPARE(frames[0].to, peer.kadEndpoint);
    QCOMPARE(frames[0].payload, failureFrame(s.env->hash, FailReason::Refused));
    QVERIFY(frames[0].encrypted);
    QCOMPARE(frames[0].cryptHash, requester);

    // not served here anyway (no QUIC): nothing
    HubFixture n;
    n.hub->refuseDirectUdp(requester.data(), peer.kadEndpoint, CONNECT_OPT_NATT_QUIC);
    QVERIFY(n.env->udp.empty());
}

void tst_NatRendezvousPaths::failure_buddyRelayRefusedSendsFrame()
{
    HubFixture f;
    const Endpoint requester(Address::fromString(QStringLiteral("1.0.0.1")), 6000);
    QByteArray env = rendezvousEnvelope(CONNECT_OPT_NATT_ENDPOINT_HINT | CONNECT_OPT_CRYPT_SUPPORTED);

    f.hub->handleBuddyRelayRefused(requester, bytes(env), 73, FailReason::UnknownTarget);
    auto frames = f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_FAILED);
    QCOMPARE(frames.size(), size_t{1});
    QCOMPARE(frames[0].to, requester);
    QCOMPARE(frames[0].payload, QByteArray(16, '\xB0') + QByteArray(1, char(FailReason::UnknownTarget)));
    QVERIFY(frames[0].encrypted);                       // keyed with the requester's hash
    QCOMPARE(hashBytes(frames[0].cryptHash), QByteArray(16, '\x42'));

    // one per address every 3 s
    f.hub->handleBuddyRelayRefused(requester, bytes(env), 73, FailReason::Refused);
    QCOMPARE(f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_FAILED).size(), size_t{1});
    f.advance(NatRendezvous::kFailurePerIpMs);
    f.hub->handleBuddyRelayRefused(requester, bytes(env), 73, FailReason::Refused);
    frames = f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_FAILED);
    QCOMPARE(frames.size(), size_t{2});
    QCOMPARE(uint8(frames[1].payload[16]), uint8(FailReason::Refused));

    // no crypt bit: plain; a stock reask or a banned requester: nothing
    HubFixture g;
    QByteArray plain = rendezvousEnvelope(CONNECT_OPT_NATT_ENDPOINT_HINT);
    g.hub->handleBuddyRelayRefused(requester, bytes(plain), 73, FailReason::UnknownTarget);
    QVERIFY(!g.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_FAILED).front().encrypted);
    HubFixture h;
    QByteArray stock = plain;
    stock[20] = 1;                                     // real file hash
    h.hub->handleBuddyRelayRefused(requester, bytes(stock), 73, FailReason::UnknownTarget);
    h.env->banned.insert(requester.address().toString());
    h.hub->handleBuddyRelayRefused(requester, bytes(plain), 73, FailReason::UnknownTarget);
    QVERIFY(h.env->udp.empty());
}

void tst_NatRendezvousPaths::failure_servedNodeSendsFrame()
{
    const Endpoint seen(Address::fromString(QStringLiteral("8.8.8.8")), 6000);

    // the requester names no QUIC, we have no IPv6 for its handoff: no shared transport
    {
        HubFixture f;
        f.env->quic = true;
        f.env->publicIPv6 = {};
        QByteArray r = rendezvousBody({});
        r[16] = char(CONNECT_OPT_NATT_ENDPOINT_HINT | CONNECT_OPT_CRYPT_SUPPORTED);
        QVERIFY(!f.hub->handleRendezvousFromBuddy(seen, bytes(r), uint32(r.size())));
        QVERIFY(f.hub->attempts().empty());
        const auto frames = f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_FAILED);
        QCOMPARE(frames.size(), size_t{1});
        QCOMPARE(frames[0].to, seen);
        QCOMPARE(frames[0].payload, failureFrame(f.env->hash, FailReason::NoTransport));
        QVERIFY(frames[0].encrypted);
    }
    // an older eMule Qt names QUIC in the tail hint only: served
    {
        HubFixture f;
        f.env->quic = true;
        QByteArray r = rendezvousBody({});
        r[16] = char(CONNECT_OPT_NATT_ENDPOINT_HINT);
        r[39] = 2;
        QVERIFY(f.hub->handleRendezvousFromBuddy(seen, bytes(r), uint32(r.size())));
        QVERIFY(f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_FAILED).empty());
    }
    // a second requester from the same address within 5 s: refused for now
    {
        HubFixture f;
        f.env->quic = true;
        QByteArray r = rendezvousBody({});
        QVERIFY(f.hub->handleRendezvousFromBuddy(seen, bytes(r), uint32(r.size())));
        std::memset(r.data(), 0x43, 16);
        QVERIFY(!f.hub->handleRendezvousFromBuddy(seen, bytes(r), uint32(r.size())));
        const auto frames = f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_FAILED);
        QCOMPARE(frames.size(), size_t{1});
        QCOMPARE(frames[0].payload, failureFrame(f.env->hash, FailReason::Refused));
        QVERIFY(!frames[0].encrypted);                  // its opts take no obfuscation
    }
}

// ---------------------------------------------------------------------------
// Foreign callback over IPv6 (ed2k-server#70)
// ---------------------------------------------------------------------------

namespace {

const Endpoint kForeign6(Address::fromString(QStringLiteral("2a00:1450:4001:803::53")), 4675);
constexpr uint32 kForeignKey6 = 0x66666666;
const Endpoint kPeer6(Address::fromString(QStringLiteral("2a00:1450:4001:801::7")), 31006);

std::vector<SentUdp> requests6(const HubFixture& f)
{
    auto out = f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST);
    std::erase_if(out, [](const SentUdp& u) { return !u.to.address().isIPv6(); });
    return out;
}

/// The 0xA7 over IPv4, from the server we asked.
bool answer4(HubFixture& f)
{
    const QByteArray enc = encryptForServer(
        serverDatagram(OP_NAT_CALLBACKREQUESTED_UDP, notice(kPeerIP, kPeerUdp, 77, CONNECT_OPT_CRYPT_SUPPORTED)),
        kForeignKey);
    return f.hub->handleServerDatagram(Endpoint(kForeignIP, kForeignObf), bytes(enc), enc.size());
}

/// The 45-byte one over IPv6: <0 4><0 2><id 4><crypt 1><hash 16><ip6 16><udp6 2>.
bool answer6(HubFixture& f, const Endpoint& target = kPeer6, uint8 hashFill = 0x5A, uint32 id = 77,
             const Endpoint& from = kForeign6, uint32 key = kForeignKey6)
{
    Hash16 h{};
    h.fill(hashFill);
    QByteArray body = notice(Address(), 0, id, CONNECT_OPT_CRYPT_SUPPORTED, &h);
    body.append(reinterpret_cast<const char*>(target.address().ipv6Bytes().data()), 16);
    char port[2];
    pokeUInt16(port, target.port());
    body.append(port, 2);
    const QByteArray enc = encryptForServer(serverDatagram(OP_NAT_CALLBACKREQUESTED_UDP, body), key);
    return f.hub->handleServerDatagram(from, bytes(enc), enc.size());
}

/// An attempt for peerOnForeign(77) whose server also takes the request over IPv6.
void startForeign6(HubFixture& f)
{
    logInLugdunum(f);
    f.env->quic = true;
    f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
    f.env->foreignIPv6 = ForeignServerIPv6{kForeign6, kForeignKey6};
    QVERIFY(f.hub->start(peerOnForeign(77)));
}

} // namespace

void tst_NatRendezvousPaths::foreign6_requestWhileThePunchRuns()
{
    HubFixture f;
    startForeign6(f);
    f.advance(1000);
    QVERIFY(f.env->foreignIPv6Prepares > 0);          // the key is asked for ahead of time
    QVERIFY(answer4(f));                              // Punching, but nothing comes through
    f.advance(4000);
    QVERIFY(requests6(f).empty());
    f.advance(1000);                                  // 6 s after the first 0xA6
    auto req = requests6(f);
    QCOMPARE(req.size(), size_t{1});
    QCOMPARE(req[0].to, kForeign6);
    QCOMPARE(req[0].serverKey, kForeignKey6);
    // the same bytes as over IPv4
    QCOMPARE(req[0].payload, f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).front().payload);
    QCOMPARE(req[0].payload.size(), qsizetype{25});
    // again every 5 s, 3 in all
    for (int i = 0; i < 5; ++i)
        f.advance(LugdunumNatPath::kRepeatMs);
    QCOMPARE(requests6(f).size(), size_t{ForeignCallbackPath::kMaxForeignRequests});
}

void tst_NatRendezvousPaths::foreign6_requestWithoutIPv4Answer()
{
    HubFixture f;
    startForeign6(f);
    f.advance(ForeignCallbackPath::kIPv6DelayMs);
    QCOMPARE(requests6(f).size(), size_t{1});
    QVERIFY(answer6(f));
    const Attempt* a = f.hub->attempts().front();
    QCOMPARE(a->state, Attempt::State::Punching);
    QCOMPARE(a->peerUdp6, kPeer6);
    f.advance(1000);
    f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{1});
    QCOMPARE(f.env->quicDials[0].second, kPeer6);
    f.advance(LugdunumNatPath::kRepeatMs);
    QCOMPARE(requests6(f).size(), size_t{1});         // answered: not repeated
}

void tst_NatRendezvousPaths::foreign6_onlyWhenItCanHelp()
{
    const auto count = [](auto&& prepare) {
        HubFixture f;
        startForeign6(f);
        prepare(f);
        for (int i = 0; i < 10; ++i)
            f.advance(1000);
        return requests6(f).size();
    };
    QVERIFY(count([](HubFixture&) {}) > 0);
    QCOMPARE(count([](HubFixture& f) { f.env->foreignIPv6.reset(); }), size_t{0});    // not offered, or no key
    QCOMPARE(count([](HubFixture& f) { f.env->isFirewalled = false; }), size_t{0});   // HighID: IPv4 alone
    QCOMPARE(count([](HubFixture& f) { f.env->publicIPv6 = {}; }), size_t{0});
    QCOMPARE(count([](HubFixture& f) { f.env->isProxied = true; }), size_t{0});
    QCOMPARE(count([](HubFixture& f) { f.env->connected = true; }), size_t{0});
    // the peer's handoff came: the IPv4 punch works
    QCOMPARE(count([](HubFixture& f) {
        QVERIFY(answer4(f));
        const QByteArray h = handoff(peerOnForeign(77).hash, 77, 4662, {}, true, 1);
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    }), size_t{0});
}

void tst_NatRendezvousPaths::foreign6_answerRedialsQuic()
{
    HubFixture f;
    startForeign6(f);
    QVERIFY(answer4(f));
    for (int i = 0; i < 6; ++i)
        f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{1});     // the dead IPv4 dial went first
    QCOMPARE(f.env->quicDials[0].second, Endpoint(kPeerIP, kPeerUdp));
    QCOMPARE(requests6(f).size(), size_t{1});

    f.env->udp.clear();
    QVERIFY(answer6(f));
    const Attempt* a = f.hub->attempts().front();
    QCOMPARE(a->peerUdp, Endpoint(kPeerIP, kPeerUdp));
    QCOMPARE(a->peerUdp6, kPeer6);
    QCOMPARE(a->punchUntilMs, f.env->clock + NatRendezvous::kPunchWindowMs);
    QVERIFY(std::ranges::any_of(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH),
                                [](const SentUdp& u) { return u.to == kPeer6; }));
    f.advance(1000);
    f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{2});
    QCOMPARE(f.env->quicDials[1].second, kPeer6);
    // a repeated answer dials no third time
    QVERIFY(answer6(f));
    f.advance(1000);
    f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{2});
}

void tst_NatRendezvousPaths::foreign6_answerChecked()
{
    HubFixture f;
    startForeign6(f);
    QVERIFY(answer4(f));
    QVERIFY(!answer6(f));                             // not asked there yet
    for (int i = 0; i < 6; ++i)
        f.advance(1000);
    const Attempt* a = f.hub->attempts().front();
    const Endpoint stranger(Address::fromString(QStringLiteral("2a00:1450:4001:803::99")), kForeign6.port());
    QVERIFY(!answer6(f, kPeer6, 0x5A, 77, stranger));
    QVERIFY(!answer6(f, kPeer6, 0x5A, 77, kForeign6, kForeignKey));   // the IPv4 key
    answer6(f, kPeer6, 0x5A, 79);                     // another target
    answer6(f, kPeer6, 0x77);                         // the LowID is another client's now
    answer6(f, Endpoint(kPeer6.address(), 0));
    f.env->banned.insert(kPeer6.address().toString());
    answer6(f);
    // none of them touched the attempt, IPv4 goes on
    QCOMPARE(a->peerUdp6.port(), uint16{0});
    QVERIFY(!a->finished);
    f.env->banned.clear();
    answer6(f);
    QCOMPARE(a->peerUdp6, kPeer6);
}

void tst_NatRendezvousPaths::foreign_deadPunchTriesKadBuddy()
{
    const auto run = [](bool handoffSeen, bool buddy) {
        HubFixture f;
        logInLugdunum(f);
        f.env->quic = true;
        f.env->isKadConnected = true;
        f.env->publicIPv4 = kOurIP.toNetworkUint32();
        f.env->foreignReady(kForeignIP, kForeignPort, kForeignKey, kForeignObf);
        PeerInfo peer = peerOnForeign(77);
        if (buddy) {
            peer.buddyValid = true;
            peer.buddyEndpoint = Endpoint(kBuddyIP, kBuddyPort);
            peer.buddyID.fill(0xB0);
        }
        peer.kadEndpoint = Endpoint(kPeerIP, kPeerUdp);
        QVERIFY(f.hub->start(peer));
        QVERIFY(answer4(f));
        if (handoffSeen) {
            const QByteArray h = handoff(peer.hash, 77, 4662, {}, true, 1);
            f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
        }
        for (uint64 ms = 0; ms < NatRendezvous::kAttemptTimeoutMs; ms += 1000)
            f.advance(1000);
        const bool next = buddy && !handoffSeen;
        QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP).size(), size_t{next ? 1u : 0u});
        QCOMPARE(f.hub->hasFailed(peer), !next);
        if (!next)
            return;
        const Attempt* a = f.hub->attempts().front();
        QCOMPARE(a->path, PathKind::KadBuddy);
        QCOMPARE(a->state, Attempt::State::Requested);
        QCOMPARE(a->peerUdp.port(), uint16{0});
        QVERIFY(!a->quicDialed);
        // that one gets nowhere either: now the source is given up
        for (uint64 ms = 0; ms < NatRendezvous::kAttemptTimeoutMs; ms += 1000)
            f.advance(1000);
        QVERIFY(f.hub->hasFailed(peer));
    };
    run(false, true);
    run(false, false);
    run(true, true);      // the punch works: another introduction changes nothing
}

QTEST_GUILESS_MAIN(tst_NatRendezvousPaths)
#include "tst_NatRendezvousPaths.moc"
