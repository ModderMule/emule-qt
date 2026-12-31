/// @file tst_NatRendezvous.cpp
/// @brief NAT rendezvous hub: gating, punch, IPv6 handoff, dial rules, timeouts,
///        driven through the ed2k-server path (0x60/0x61/0x62, 0x9F).

#include "NatTestEnv.h"
#include "net/natt/Ed2kServerHolePunchPath.h"
#include "net/natt/UdpKeyIpTable.h"

#include "app/AppContext.h"
#include "stats/Statistics.h"
#include "utils/OtherFunctions.h"

#include <QDateTime>
#include <QSignalSpy>
#include <algorithm>
#include <QTest>

using namespace eMule;
using namespace eMule::natt;
using namespace eMule::natt::test;

namespace {

const Address kServerIP = Address::fromString(QStringLiteral("93.184.216.34"));
constexpr uint16 kServerPort = 4661;
const Address kPeerIP = Address::fromString(QStringLiteral("8.8.4.4"));
constexpr uint16 kPeerUdp = 31000;
constexpr uint16 kPeerTcp = 31001;
const Address kPeerV6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::7"));

/// 0x61 payload; @p withId adds the 0.9.84 peer_id field.
QByteArray info(const Address& ip, uint16 tcp, uint16 udp, const Hash16& hash, uint32 peerId, bool withId = true)
{
    QByteArray b(withId ? 29 : 25, '\0');
    auto* p = reinterpret_cast<uint8*>(b.data());
    pokeUInt32(p, ip.toNetworkUint32());
    pokeUInt16(p + 4, tcp);
    pokeUInt16(p + 6, udp);
    std::memcpy(p + 8, hash.data(), 16);
    p[24] = 0;
    if (withId)
        pokeUInt32(p + 25, peerId);
    return b;
}

constexpr uint16 kObfPort = 4675;
constexpr uint32 kServerKey = 0x11223344;

/// 30-byte 0x61 of an extension pair.
QByteArray infoExt(const Hash16& hash, uint32 peerId, uint8 role, uint8 peerCrypt)
{
    QByteArray b = info(kPeerIP, kPeerTcp, kPeerUdp, hash, peerId);
    b[24] = char(role);
    b.append(char(peerCrypt));
    return b;
}

/// 36-byte 0x61 (0.9.88): + our own UDP endpoint as the server saw it.
QByteArray infoOwn(const Hash16& hash, uint32 peerId, const Address& ownIP, uint16 ownPort)
{
    QByteArray b = infoExt(hash, peerId, 1, CONNECT_OPT_CRYPT_SUPPORTED);
    char tail[6];
    pokeUInt32(tail, ownIP.toNetworkUint32());
    pokeUInt16(tail + 4, ownPort);
    b.append(tail, 6);
    return b;
}

/// 54-byte 0x61 (ed2k-server#69) from a 30-byte one: no own endpoint, + the peer's IPv6 one.
QByteArray infoIPv6(QByteArray ext, const Endpoint& peer6)
{
    ext.append(6, '\0');
    ext.append(reinterpret_cast<const char*>(peer6.address().ipv6Bytes().data()), 16);
    char port[2];
    pokeUInt16(port, peer6.port());
    ext.append(port, 2);
    return ext;
}

/// OP_NATT_ADDR_ECHO payload <ip 4><port 2>.
QByteArray addrEcho(const Address& ip, uint16 port)
{
    QByteArray b(6, '\0');
    pokeUInt32(b.data(), ip.toNetworkUint32());
    pokeUInt16(b.data() + 4, port);
    return b;
}

const Address kOurTcpIP = Address::fromString(QStringLiteral("9.9.9.9"));
const Address kOurUdpIP = Address::fromString(QStringLiteral("9.9.9.10"));

/// Lugdunum's 0x37 body: <ip 4><port 2><id 4><flags 1>
QByteArray wakeUp(uint32 requesterId, uint8 flags)
{
    QByteArray b(11, '\0');
    auto* p = reinterpret_cast<uint8*>(b.data());
    pokeUInt32(p, kPeerIP.toNetworkUint32());
    pokeUInt16(p + 4, kPeerUdp);
    pokeUInt32(p + 6, requesterId);
    p[10] = flags;
    return b;
}

/// ed2k-server 0.9.85 with the extension; we announced 0x100000 | 0x1000.
Server& logInExtension(HubFixture& f, bool withKey = true)
{
    // the server key is valid only for a known public IP
    theApp.setPublicIP(Address::fromString(QStringLiteral("198.51.100.20")).toNetworkUint32());
    Server& s = f.env->logIn(kServerIP, kServerPort,
                             SrvTcpFlag::LowIdHolePunch | SrvTcpFlag::LugdunumNat | SrvTcpFlag::HolePunchExtension);
    s.setIdChangeLength(24);
    s.setObfuscationPortUDP(kObfPort);
    s.setUDPFlags(SrvUdpFlag::UdpObfuscation);
    if (withKey)
        s.setServerKeyUDP(kServerKey);
    return s;
}

} // namespace

class tst_NatRendezvous : public QObject {
    Q_OBJECT

private slots:
    void canStart_gates();
    void start_sendsHolePunchRequest();
    void pathOrder_prefersSameServerPaths();
    void info_startsPunchAndHandoff();
    void info_withoutPeerId_matchesSingleRequest();
    void info_unsolicited_targetDialsOnHandoff();
    void requester_dialsAfterDelay();
    void proxied_dialsOnlyThroughAnIPv6Proxy();
    void handoff_fromStrangerOrWrongHash_dropped();
    void handoff_withoutIPv6_failsAndMarks();
    void attempt_timesOut();
    void holePunch_updatesPort();
    void notice_rateCappedPerIp();
    void notice_bannedEndpoint_dropped();
    void fail_0x62_endsRequest();
    void keepalive_0x9F_every60s();
    void keepalive_pausedWhileUdpAddressDiffers();
    void keepalive_tokenSentWhileUdpAddressDiffers();
    void keepalive_proofReplacesToken();
    void keepalive_heldDuringRelogin();
    void keepalive_ipv6Proof();
    void info_ipv6Endpoint();
    void info_ipv6Only();
    void info_foreignWakeOverIPv6();
    void ext_ipv6SessionWithToken_punchesOverIPv4();
    void connected_finishesAttempt();
    void info_repeatAfterConnect_ignored();
    // hole-punch extension (ed2k-server#39)
    void ext_keepaliveObfuscatedOnceKeyKnown();
    void ext_requestCarriesKeepalive();
    void ext_evenTargetPunchedButNotOverIPv6();
    void fail_0x62_triesKadBuddy();
    void ext_keyOutlivesLostPublicIP();
    void sessionKeyUDP_rules();
    void ext_wakeUp_burstsAndWaitsForInfo();
    void ext_info_roleDecidesDialer();
    void ext_noInfo_fallsBackToLugdunum();
    void ext_peerCrypt_obfuscatesOrFails();
    void ext_foreignWake_infoMatchedByAddress();
    void ext_foreignWake_noFallback();
    // split TCP/UDP public IPv4 (ed2k-server#40)
    void split_info36_keysTowardPeer();
    void split_undecodable_echoedOnce();
    void split_echo_setsKeyAndResends();
    void split_keyIpTable_rules();
    // QUIC NAT-T
    void quic_requesterDialsWithoutHandoff();
    void quic_targetWaitsThenFallsBack();
    void quic_ipv6HandoffWins();
    void quic_peerWithoutQuicOrIPv6_failsAtHandoff();
    void quic_peerWithoutQuic_usesTcpV6();
    void quic_syncIPv6PrefersQuic();
    void quic_fallbackAfterTcpV6();
    void quic_framesGoToTransport();
};

void tst_NatRendezvous::canStart_gates()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->canStart(peer));

    f.env->isEnabled = false;
    QVERIFY(!f.hub->canStart(peer));
    f.env->isEnabled = true;

    f.env->isFirewalled = false;            // we are reachable: a plain callback does it
    QVERIFY(!f.hub->canStart(peer));
    f.env->isFirewalled = true;

    f.env->publicIPv6 = Address();           // no data path yet without IPv6
    QVERIFY(!f.hub->canStart(peer));
    f.env->publicIPv6 = Address::fromString(QStringLiteral("2a00:1450:4001:800::1"));

    PeerInfo other = peer;
    other.serverAddress = Address::fromString(QStringLiteral("1.2.3.4"));
    QVERIFY(f.hub->canStart(other));         // its server gets probed (foreign callback)
    f.env->dialUnlisted = false;
    f.env->foreignServers.clear();
    QVERIFY(!f.hub->canStart(other));        // unlisted not allowed, no buddy
    f.env->dialUnlisted = true;

    PeerInfo high = peer;
    high.clientID = 0x05060708;              // HighID
    QVERIFY(!f.hub->canStart(high));

    f.env->server->setTCPFlags(0);           // server does not coordinate
    QVERIFY(!f.hub->canStart(peer));
}

void tst_NatRendezvous::start_sendsHolePunchRequest()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    QVERIFY(f.hub->start(f.peerOnServer(77)));
    QCOMPARE(f.env->tcp.size(), size_t{1});
    QCOMPARE(f.env->tcp[0].opcode, uint8{OP_LOWID_HOLEPUNCH_REQUEST});
    QCOMPARE(f.env->tcp[0].payload.size(), 6);
    QCOMPARE(peekUInt32(bytes(f.env->tcp[0].payload)), 77u);
    QCOMPARE(peekUInt16(bytes(f.env->tcp[0].payload) + 4), f.env->udpPort);

    // joining an active attempt sends nothing new
    QVERIFY(f.hub->start(f.peerOnServer(77)));
    QCOMPARE(f.env->tcp.size(), size_t{1});

    // re-asked every 10 s while nothing came back, at most 3 times
    for (int i = 0; i < 4; ++i)
        f.advance(10000);
    QCOMPARE(f.env->tcp.size(), size_t{3});
}

void tst_NatRendezvous::pathOrder_prefersSameServerPaths()
{
    {
        HubFixture f;
        f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch | SrvTcpFlag::NatRendezvous);
        QVERIFY(f.hub->start(f.peerOnServer(77)));
        QCOMPARE(f.hub->attempts().front()->path, PathKind::Ed2kServer);
    }
    {
        HubFixture f;
        f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::NatRendezvous);
        QVERIFY(!f.hub->canStart(f.peerOnServer(77, false)));   // PR_NAT pairs by hash
        QVERIFY(f.hub->start(f.peerOnServer(77)));
        QCOMPARE(f.hub->attempts().front()->path, PathKind::EnodeNat);
    }
    {
        HubFixture f;
        f.env->isKadConnected = true;
        PeerInfo p;
        p.hashKnown = true;
        p.hash.fill(0x42);
        p.clientID = 1;
        p.buddyValid = true;
        p.buddyEndpoint = Endpoint(Address::fromString(QStringLiteral("9.9.9.9")), 4672);
        QVERIFY(f.hub->start(p));
        QCOMPARE(f.hub->attempts().front()->path, PathKind::KadBuddy);
    }
}

void tst_NatRendezvous::info_startsPunchAndHandoff()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QSignalSpy ready(f.hub.get(), &NatRendezvous::peerEndpointReady);
    QVERIFY(f.hub->start(peer));

    QVERIFY(f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77)));
    QCOMPARE(ready.count(), 1);
    const Endpoint peerEp(kPeerIP, kPeerUdp);
    QCOMPARE(ready.first().at(1).value<Endpoint>(), peerEp);

    const auto punches = f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH);
    QCOMPARE(punches.size(), size_t{1});
    QCOMPARE(punches[0].to, peerEp);
    QVERIFY(punches[0].payload.isEmpty());

    const auto handoffs = f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF);
    QCOMPARE(handoffs.size(), size_t{1});
    const QByteArray& h = handoffs[0].payload;
    QCOMPARE(h.size(), 41);
    QCOMPARE(uint8(h[0]), uint8{1});
    QCOMPARE(uint8(h[1]), uint8{0x05});                             // has IPv6 + caps, not an answer
    QCOMPARE(uint8(h[22]) & CONNECT_OPT_NATT_QUIC, 0);               // no QUIC transport here
    QCOMPARE(peekUInt32(bytes(h) + 2), f.env->clientID);
    QCOMPARE(std::memcmp(h.constData() + 6, f.env->hash.data(), 16), 0);
    QCOMPARE(peekUInt16(bytes(h) + 23), f.env->tcpPort);
    QCOMPARE(Address::fromIPv6Bytes(bytes(h) + 25), f.env->publicIPv6);
    QVERIFY(handoffs[0].encrypted);                                  // keyed on the peer hash
    QVERIFY(handoffs[0].cryptHash == peer.hash);

    // punch every second for the window, handoff every 2 s until answered
    f.advance(1000);
    f.advance(1000);
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).size(), size_t{3});
    QCOMPARE(f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF).size(), size_t{2});
}

void tst_NatRendezvous::info_withoutPeerId_matchesSingleRequest()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    PeerInfo peer = f.peerOnServer(77, false);   // server source without hash
    QVERIFY(f.hub->start(peer));
    Hash16 hash{};
    hash.fill(0x5A);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, hash, 0, false));
    const auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QCOMPARE(list[0]->role, Role::Requester);
    QVERIFY(list[0]->peer.hashKnown);
    QVERIFY(list[0]->peer.hash == hash);
    QCOMPARE(list[0]->state, Attempt::State::Punching);
}

void tst_NatRendezvous::info_unsolicited_targetDialsOnHandoff()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    Hash16 hash{};
    hash.fill(0x33);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, hash, 55));
    auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QCOMPARE(list[0]->role, Role::Target);
    QCOMPARE(list[0]->peerTcpPort, kPeerTcp);

    const QByteArray h = handoff(hash, 55, kPeerTcp, kPeerV6);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);

    // the target is the connector: it dials right away, and answers the handoff
    QCOMPARE(f.env->dials.size(), size_t{1});
    QCOMPARE(f.env->dials[0].second, kPeerV6);
    const auto handoffs = f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF);
    QCOMPARE(handoffs.size(), size_t{2});
    QCOMPARE(uint8(handoffs.back().payload[1]) & 0x02, 0x02);
}

// behind a proxy our IPv6 is never named; a peer's is dialled when the proxy has IPv6
void tst_NatRendezvous::proxied_dialsOnlyThroughAnIPv6Proxy()
{
    for (const bool v6Proxy : {false, true}) {
        HubFixture f;
        f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
        f.env->isProxied = true;
        f.env->proxyIPv6 = v6Proxy;
        f.env->quic = true;   // the IPv4 path stays
        const PeerInfo peer = f.peerOnServer(77);
        QVERIFY(f.hub->start(peer));
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
        const auto handoffs = f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF);
        QCOMPARE(handoffs.size(), size_t{1});
        QCOMPARE(handoffs[0].payload.size(), 25);
        QCOMPARE(uint8(handoffs[0].payload[1]) & 0x01, 0);

        // the peer cannot dial us: we do, at once, though we are the requester
        const QByteArray h = handoff(peer.hash, 77, kPeerTcp, kPeerV6, true, 1);
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
        QCOMPARE(f.env->dials.size(), size_t(v6Proxy ? 1 : 0));

        // UDP bypasses the proxy: none of it goes to an IPv6 address
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerV6, kPeerUdp), true);
        f.advance(1000);
        f.advance(1000);
        for (const auto& u : f.env->udp)
            QVERIFY(!u.to.address().isIPv6());
    }
}

void tst_NatRendezvous::requester_dialsAfterDelay()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    const QByteArray h = handoff(peer.hash, 77, kPeerTcp, kPeerV6, true);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    QVERIFY(f.env->dials.empty());
    // an answer is not answered again
    QCOMPARE(f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF).size(), size_t{1});

    f.advance(1000);
    f.advance(3000);
    QVERIFY(f.env->dials.empty());
    f.advance(1000);                          // 5 s after the handoff
    QCOMPARE(f.env->dials.size(), size_t{1});
    QCOMPARE(f.env->dials[0].second, kPeerV6);

    // the target got there first: no dial
    HubFixture g;
    g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    QVERIFY(g.hub->start(peer));
    g.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    g.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    g.env->connected = true;
    g.advance(1000);
    g.advance(6000);
    QVERIFY(g.env->dials.empty());
    QVERIFY(g.hub->attempts().empty());
}

void tst_NatRendezvous::handoff_fromStrangerOrWrongHash_dropped()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));

    QByteArray h = handoff(peer.hash, 77, kPeerTcp, kPeerV6);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()),
                       Endpoint(Address::fromString(QStringLiteral("8.8.8.8")), kPeerUdp), true);
    QVERIFY(!f.hub->attempts().front()->peerHandoffSeen);

    Hash16 other{};
    other.fill(0x99);
    h = handoff(other, 77, kPeerTcp, kPeerV6);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    QVERIFY(!f.hub->attempts().front()->peerHandoffSeen);

    // truncated
    h = handoff(peer.hash, 77, kPeerTcp).left(20);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    QVERIFY(!f.hub->attempts().front()->peerHandoffSeen);

    // filtered address in the handoff: seen, but nothing to dial -> fails
    f.env->banned.insert(kPeerV6.toString());
    h = handoff(peer.hash, 77, kPeerTcp, kPeerV6);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    QVERIFY(f.env->dials.empty());
    QCOMPARE(f.env->failed.size(), size_t{1});
}

namespace {

// theApp.statistics for one test: the hub counts into it
struct StatsGuard {
    Statistics stats;
    StatsGuard() { theApp.statistics = &stats; }
    ~StatsGuard() { theApp.statistics = nullptr; }
    StatsGuard(const StatsGuard&) = delete;
    StatsGuard& operator=(const StatsGuard&) = delete;
};

} // namespace

void tst_NatRendezvous::handoff_withoutIPv6_failsAndMarks()
{
    StatsGuard g;
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QSignalSpy finished(f.hub.get(), &NatRendezvous::attemptFinished);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    const QByteArray h = handoff(peer.hash, 77, kPeerTcp);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), false);
    QCOMPARE(f.env->failed.size(), size_t{1});
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.first().at(1).toBool(), false);
    QVERIFY(f.hub->hasFailed(peer));
    f.advance(1000);
    QVERIFY(!f.hub->canStart(peer));
    QVERIFY(!f.hub->mayKeepLowIdSource(peer));
    QCOMPARE(g.stats.nattSession().requestsFailed, uint64{1});
    QCOMPARE(g.stats.nattSession().requestsOk, uint64{0});
}

void tst_NatRendezvous::attempt_timesOut()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    f.advance(NatRendezvous::kAttemptTimeoutMs - 1000);
    QVERIFY(f.env->failed.empty());
    f.advance(1000);
    QCOMPARE(f.env->failed.size(), size_t{1});
    QVERIFY(f.hub->attempts().empty());
}

void tst_NatRendezvous::holePunch_updatesPort()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    f.hub->handlePeerPacket(OP_HOLEPUNCH, nullptr, 0, Endpoint(kPeerIP, 40000));
    QCOMPARE(f.hub->attempts().front()->peerUdp, Endpoint(kPeerIP, 40000));
    f.advance(1000);
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).back().to, Endpoint(kPeerIP, 40000));
    // a stranger's punch changes nothing
    f.hub->handlePeerPacket(OP_HOLEPUNCH, nullptr, 0, Endpoint(Address::fromString(QStringLiteral("1.1.1.1")), 5));
    QCOMPARE(f.hub->attempts().front()->peerUdp, Endpoint(kPeerIP, 40000));
}

void tst_NatRendezvous::notice_rateCappedPerIp()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    Hash16 a{}, b{};
    a.fill(1);
    b.fill(2);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, a, 55));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp + 1, b, 56));
    QCOMPARE(f.hub->attempts().size(), size_t{1});
    f.advance(NatRendezvous::kNoticePerIpMs);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp + 1, b, 56));
    QCOMPARE(f.hub->attempts().size(), size_t{2});
}

void tst_NatRendezvous::notice_bannedEndpoint_dropped()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    f.env->banned.insert(kPeerIP.toString());
    Hash16 a{};
    a.fill(1);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, a, 55));
    QVERIFY(f.hub->attempts().empty());
    QVERIFY(f.env->udp.empty());

    f.env->isEnabled = false;
    f.env->banned.clear();
    QVERIFY(!f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, a, 55)));
    QVERIFY(f.hub->attempts().empty());
}

void tst_NatRendezvous::fail_0x62_endsRequest()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    QVERIFY(f.hub->start(f.peerOnServer(77)));
    QByteArray fail(5, '\0');
    pokeUInt32(fail.data(), 78);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_FAIL, fail);
    QVERIFY(f.env->failed.empty());          // other target
    pokeUInt32(fail.data(), 77);
    fail[4] = 2;
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_FAIL, fail);
    QCOMPARE(f.env->failed.size(), size_t{1});
}

void tst_NatRendezvous::fail_0x62_triesKadBuddy()
{
    // even LowID without a UDP port: 0x62 reason 4 hands over to its Kad buddy
    HubFixture f;
    logInExtension(f);
    f.env->isKadConnected = true;
    f.env->publicIPv4 = Address::fromString(QStringLiteral("198.51.100.20")).toNetworkUint32();
    PeerInfo peer = f.peerOnServer(78);
    peer.buddyValid = true;
    peer.buddyEndpoint = Endpoint(Address::fromString(QStringLiteral("9.9.9.9")), 4672);
    peer.buddyID.fill(0xB0);
    peer.kadEndpoint = Endpoint(kPeerIP, kPeerUdp);
    peer.fileHash.fill(0xF0);
    QVERIFY(f.hub->start(peer));
    QVERIFY(std::ranges::any_of(f.env->tcp, [](const SentTcp& t) { return t.opcode == OP_LOWID_HOLEPUNCH_REQUEST; }));
    QVERIFY(f.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP).empty());

    QByteArray fail(5, '\0');
    pokeUInt32(fail.data(), 78);
    fail[4] = 4;                              // FAIL_TARGET_NO_UDP
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_FAIL, fail);
    QVERIFY(f.env->failed.empty());
    QVERIFY(!f.hub->hasFailed(peer));
    const auto env = f.env->udpWith(OP_EMULEPROT, OP_REASKCALLBACKUDP);
    QCOMPARE(env.size(), size_t{1});
    QCOMPARE(env[0].to, peer.buddyEndpoint);
}

void tst_NatRendezvous::keepalive_0x9F_every60s()
{
    HubFixture f;
    f.hub->process();
    QVERIFY(f.env->udp.empty());              // offline
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    f.hub->process();
    auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{1});
    QCOMPARE(ka[0].kind, SentUdp::Kind::Server);
    QCOMPARE(ka[0].serverKey, 0u);           // plain
    QCOMPARE(ka[0].to, Endpoint(kServerIP, kServerPort + 4));
    QCOMPARE(ka[0].payload, QByteArray(reinterpret_cast<const char*>(f.env->hash.data()), 16));
    f.advance(59000);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{1});
    f.advance(1000);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{2});

    // not for a server without the flag
    HubFixture g;
    g.env->logIn(kServerIP, kServerPort, 0);
    g.hub->process();
    QVERIFY(g.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).empty());
}

// Carrier NAT: TCP and UDP leave from different public IPv4s, the server drops every 0x9F
// (ed2k-server#40); the periodic one pauses, the one with 0x60 still goes.
void tst_NatRendezvous::keepalive_pausedWhileUdpAddressDiffers()
{
    const auto ip = [](const char* s) { return Address::fromString(QString::fromLatin1(s)).toNetworkUint32(); };
    const auto count = [](HubFixture& f) { return f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(); };
    HubFixture f;
    f.env->serverSeenIP = ip("194.30.55.134");
    f.env->udpSeenIP = ip("195.16.154.198");
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    f.hub->process();
    QCOMPARE(count(f), size_t{0});
    f.advance(120000);
    QCOMPARE(count(f), size_t{0});

    // only one side known: keep sending
    f.env->udpSeenIP = 0;
    f.advance(60000);
    QCOMPARE(count(f), size_t{1});

    // the addresses agree again
    f.env->udpSeenIP = f.env->serverSeenIP;
    f.advance(60000);
    QCOMPARE(count(f), size_t{2});
}

void tst_NatRendezvous::keepalive_tokenSentWhileUdpAddressDiffers()
{
    const auto ip = [](const char* s) { return Address::fromString(QString::fromLatin1(s)).toNetworkUint32(); };
    std::array<uint8, 16> token{};
    for (size_t i = 0; i < token.size(); ++i)
        token[i] = static_cast<uint8>(0x30 + i);
    HubFixture f;
    f.env->serverSeenIP = ip("194.30.55.134");
    f.env->udpSeenIP = ip("195.16.154.198");
    Server& s = logInExtension(f);
    s.setNatToken(token.data());
    f.hub->process();
    // ed2k-server 0.9.87 believes a token 0x9F from any address: no pause, and plain even
    // with a key (the key is bound to the stat ping's source address)
    auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{1});
    QCOMPARE(ka[0].serverKey, 0u);
    QCOMPARE(ka[0].to, Endpoint(kServerIP, kServerPort + 4));
    QCOMPARE(ka[0].payload.size(), 32);
    QCOMPARE(QByteArray(ka[0].payload.constData(), 16),
             QByteArray(reinterpret_cast<const char*>(f.env->hash.data()), 16));
    QCOMPARE(ka[0].payload.mid(16), QByteArray(reinterpret_cast<const char*>(token.data()), 16));
    f.advance(60000);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{2});

    // token arrives after an obfuscated one went out: plain from then on, never skipped
    HubFixture h;
    Server& t = logInExtension(h);
    h.hub->process();
    ka = h.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{1});
    QCOMPARE(ka[0].serverKey, kServerKey);
    t.setNatToken(token.data());
    h.advance(60000);
    ka = h.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{2});
    QCOMPARE(ka[1].serverKey, 0u);
    QCOMPARE(ka[1].payload.size(), 32);

    // no token: 16 bytes, as before
    HubFixture g;
    logInExtension(g);
    g.hub->process();
    ka = g.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{1});
    QCOMPARE(ka[0].payload.size(), 16);
}

void tst_NatRendezvous::keepalive_proofReplacesToken()
{
    // andrey's vector (ed2k-server#40, 0.9.88)
    std::array<uint8, 16> token{};
    Hash16 hash{};
    for (uint8 i = 0; i < 16; ++i) {
        token[i] = i;
        hash[i] = static_cast<uint8>(0x10 + i);
    }
    QCOMPARE(Ed2kServerHolePunchPath::proofMac(token, hash, 1).toHex(),
             QByteArray("57f631c901f652e692307db3ea25be83"));

    HubFixture f;
    Server& s = logInExtension(f);
    s.setNatToken(token.data());
    s.setNatProof(true);
    f.hub->process();
    f.advance(60000);
    // <hash 16><counter LE 4><mac 16>, plain to TCP + 4, token never on the wire
    const auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{2});
    const QByteArray tokenBytes(reinterpret_cast<const char*>(token.data()), 16);
    for (size_t i = 0; i < ka.size(); ++i) {
        const QByteArray& p = ka[i].payload;
        QCOMPARE(p.size(), 36);
        QCOMPARE(ka[i].serverKey, 0u);
        QCOMPARE(ka[i].to, Endpoint(kServerIP, kServerPort + 4));
        QVERIFY(!p.contains(tokenBytes));
        const uint32 counter = peekUInt32(p.constData() + 16);
        QCOMPARE(counter, static_cast<uint32>(i + 1));
        QCOMPARE(p.mid(20), Ed2kServerHolePunchPath::proofMac(token, f.env->hash, counter));
    }
}

void tst_NatRendezvous::keepalive_ipv6Proof()
{
    const Address serverV6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::53"));
    std::array<uint8, 16> token{};
    token.fill(0x33);
    const auto sentTo = [](HubFixture& f, const Address& to) {
        auto all = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
        std::erase_if(all, [&](const SentUdp& u) { return u.to.address() != to; });
        return all;
    };
    HubFixture f;
    Server& s = logInExtension(f);
    s.setNatToken(token.data());
    s.setNatProof(true);
    s.setNattIPv6(serverV6);
    f.hub->process();
    f.advance(1000);
    QCOMPARE(sentTo(f, kServerIP).size(), size_t{1});
    QCOMPARE(sentTo(f, serverV6).size(), size_t{0});    // too close to the IPv4 one
    f.advance(2000);
    auto v6 = sentTo(f, serverV6);
    QCOMPARE(v6.size(), size_t{1});
    QCOMPARE(v6[0].to.port(), uint16(kServerPort + 4));
    QCOMPARE(v6[0].serverKey, 0u);
    QCOMPARE(v6[0].payload.size(), 36);
    // one counter for both families
    QCOMPARE(peekUInt32(v6[0].payload.constData() + 16), 2u);
    QCOMPARE(v6[0].payload.mid(20), Ed2kServerHolePunchPath::proofMac(token, f.env->hash, 2));
    f.advance(1000);
    QCOMPARE(sentTo(f, serverV6).size(), size_t{1});
    for (int i = 0; i < 62; ++i)
        f.advance(1000);
    QCOMPARE(sentTo(f, serverV6).size(), size_t{2});
    QCOMPARE(sentTo(f, kServerIP).size(), size_t{2});

    // not offered, or no public IPv6 of ours: IPv4 only
    for (const bool offered : {false, true}) {
        HubFixture g;
        Server& t = logInExtension(g);
        t.setNatToken(token.data());
        t.setNatProof(true);
        t.setNattIPv6(offered ? serverV6 : Address());
        if (offered)
            g.env->publicIPv6 = {};
        g.hub->process();
        for (int i = 0; i < 5; ++i)
            g.advance(1000);
        QCOMPARE(g.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{1});
    }
}

void tst_NatRendezvous::info_ipv6Endpoint()
{
    const Endpoint peer6(Address::fromString(QStringLiteral("2a00:1450:4001:802::7")), 6005);
    for (const bool requester : {true, false}) {
        HubFixture f;
        logInExtension(f);
        const PeerInfo peer = f.peerOnServer(79);
        if (requester)
            QVERIFY(f.hub->start(peer));
        // no own endpoint: zeros, the IPv6 stays at offset 36
        const QByteArray body = infoIPv6(infoExt(peer.hash, 79, 0, CONNECT_OPT_CRYPT_SUPPORTED), peer6);
        QCOMPARE(body.size(), 54);
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, body);
        const Attempt* a = f.hub->findForPeer(peer);
        QVERIFY(a);
        QCOMPARE(a->role, requester ? Role::Requester : Role::Target);
        QCOMPARE(a->peerUdp, Endpoint(kPeerIP, kPeerUdp));
        QCOMPARE(a->peerUdp6, peer6);
        QVERIFY(f.env->keyIps.empty());
        const auto punches = f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH);
        QVERIFY(std::ranges::any_of(punches, [](const SentUdp& u) { return u.to == Endpoint(kPeerIP, kPeerUdp); }));
        QVERIFY(std::ranges::any_of(punches, [&](const SentUdp& u) { return u.to == peer6; }));
    }
}

void tst_NatRendezvous::info_foreignWakeOverIPv6()
{
    // ed2k-server#70: the requester is logged in elsewhere, peer ID 0xFFFFFFFF, IPv6 endpoint only
    const Endpoint peer6(kPeerV6, 6005);
    const auto wake = [&](const Hash16& hash, const Endpoint& from, uint8 crypt = CONNECT_OPT_CRYPT_SUPPORTED) {
        QByteArray body = infoIPv6(infoExt(hash, 0xFFFFFFFFu, 1, crypt), from);
        pokeUInt32(body.data(), 0);
        pokeUInt16(body.data() + 6, 0);
        return body;
    };
    HubFixture f;
    f.env->quic = true;
    logInExtension(f);
    // a running attempt for a peer of ours, whose hash a requester could claim
    const PeerInfo known = f.peerOnServer(77);
    QVERIFY(f.hub->start(known));
    f.env->udp.clear();

    QVERIFY(f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, wake(known.hash, peer6)));
    auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{2});                 // the claim did not redirect ours
    QCOMPARE(list[0]->state, Attempt::State::Requested);
    const Attempt* a = list[1];
    QCOMPARE(a->role, Role::Target);
    QVERIFY(a->foreignWake);
    QVERIFY(!a->peer.hashKnown);
    QCOMPARE(a->peerUdp6, peer6);
    const auto punches = f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH);
    QCOMPARE(punches.size(), size_t{1});
    QCOMPARE(punches[0].to, peer6);
    QVERIFY(punches[0].cryptHash == known.hash);      // but it keys what we send there

    // the server's repeat joins it, we never dial
    f.advance(NatRendezvous::kNoticePerIpMs + 1000);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, wake(known.hash, peer6));
    QCOMPARE(f.hub->attempts().size(), size_t{2});
    for (int i = 0; i < 15; ++i)
        f.advance(1000);
    QVERIFY(f.env->quicDials.empty());
    QVERIFY(f.env->dials.empty());

    // we require what it cannot do
    HubFixture g;
    logInExtension(g);
    g.env->connectOptions = CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_CRYPT_REQUIRED;
    g.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, wake(known.hash, peer6, 0));
    QVERIFY(g.hub->attempts().empty());
}

void tst_NatRendezvous::info_ipv6Only()
{
    const Address serverV6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::53"));
    const Endpoint peer6(Address::fromString(QStringLiteral("2a00:1450:4001:802::7")), 6005);
    std::array<uint8, 16> token{};
    token.fill(0x33);
    HubFixture f;
    // IPv6 session, server IPv4 unknown
    Server& s = f.env->logIn(serverV6, kServerPort,
                             SrvTcpFlag::LowIdHolePunch | SrvTcpFlag::LugdunumNat | SrvTcpFlag::HolePunchExtension);
    s.setIdChangeLength(24);
    s.setNatToken(token.data());
    s.setNatProof(true);
    const PeerInfo peer = f.peerOnServer(79);
    Ed2kServerHolePunchPath path(*f.hub);
    QVERIFY(!path.canServe(peer));
    s.setNattIPv6(serverV6);
    QVERIFY(path.canServe(peer));

    QVERIFY(f.hub->start(peer));
    const auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QVERIFY(!ka.empty());
    QCOMPARE(ka[0].to, Endpoint(serverV6, kServerPort + 4));
    QCOMPARE(ka[0].payload.size(), 36);

    QByteArray body = infoIPv6(infoExt(peer.hash, 79, 0, CONNECT_OPT_CRYPT_SUPPORTED), peer6);
    pokeUInt32(body.data(), 0);
    pokeUInt16(body.data() + 6, 0);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, body);
    const Attempt* a = f.hub->findForPeer(peer);
    QVERIFY(a);
    QCOMPARE(a->peerUdp, peer6);
    QCOMPARE(a->peerUdp6, peer6);
    QVERIFY(!f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).empty());
}

void tst_NatRendezvous::keepalive_heldDuringRelogin()
{
    std::array<uint8, 16> oldToken{};
    oldToken.fill(0x11);
    std::array<uint8, 16> newToken{};
    newToken.fill(0x22);
    HubFixture f;
    Server& s = logInExtension(f);
    s.setNatToken(oldToken.data());
    s.setNatProof(true);
    f.hub->process();
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{1});

    // background re-login out: the server may have dropped the old token, send nothing
    f.env->reloginPending = true;
    f.advance(60000);
    QVERIFY(f.hub->start(f.peerOnServer(79)));
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{1});

    // new session, before its ident: no token yet, nothing due
    f.env->reloginPending = false;
    Server& n = logInExtension(f);
    f.advance(1000);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{1});

    // ident brings the new token: a proof for it goes out at once
    n.setNatToken(newToken.data());
    n.setNatProof(true);
    f.advance(1000);
    const auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{2});
    const QByteArray& p = ka.back().payload;
    QCOMPARE(p.size(), 36);
    QCOMPARE(p.mid(20), Ed2kServerHolePunchPath::proofMac(newToken, f.env->hash, peekUInt32(p.constData() + 16)));
}

void tst_NatRendezvous::ext_ipv6SessionWithToken_punchesOverIPv4()
{
    const auto sent0x60 = [](HubFixture& f) {
        return std::ranges::any_of(f.env->tcp, [](const SentTcp& t) { return t.opcode == OP_LOWID_HOLEPUNCH_REQUEST; });
    };
    const Address v6 = Address::fromString(QStringLiteral("2001:db8::34"));
    std::array<uint8, 16> token{};
    token.fill(0x5A);
    HubFixture f;
    Server& s = logInExtension(f);
    QVERIFY(s.addAddress(v6));
    f.env->sessionAddress = v6;
    s.setNatToken(token.data());
    QVERIFY(f.hub->start(f.peerOnServer(79)));
    QVERIFY(sent0x60(f));
    // plain to the server's IPv4: the key is no good for an IPv6 session
    const auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QVERIFY(!ka.empty());
    QCOMPARE(ka.back().to, Endpoint(kServerIP, kServerPort + 4));
    QCOMPARE(ka.back().serverKey, 0u);
    QCOMPARE(ka.back().payload.mid(16), QByteArray(16, '\x5A'));

    // no IPv4 known for the server: still no 0x60
    HubFixture g;
    Server& t = g.env->logIn(v6, kServerPort,
                             SrvTcpFlag::LowIdHolePunch | SrvTcpFlag::LugdunumNat | SrvTcpFlag::HolePunchExtension);
    t.setNatToken(token.data());
    g.hub->start(g.peerOnServer(79));
    QVERIFY(!sent0x60(g));
}

void tst_NatRendezvous::connected_finishesAttempt()
{
    StatsGuard g;
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QSignalSpy finished(f.hub.get(), &NatRendezvous::attemptFinished);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    f.env->connected = true;
    f.advance(1000);
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.first().at(1).toBool(), true);
    QVERIFY(f.hub->attempts().empty());
    QVERIFY(!f.hub->hasFailed(peer));
    const NattCounters& c = g.stats.nattSession();
    QCOMPARE(c.requests, uint64{1});
    QCOMPARE(c.punches, uint64{1});
    QCOMPARE(c.requestsOk, uint64{1});
    QCOMPARE(c.requestsFailed + c.answers, uint64{0});
}

// ed2k-server re-sends 0x61 for a few s; a copy after the attempt ended must not start a
// target attempt (seen live: requester turned target and dialed its own source again).
void tst_NatRendezvous::info_repeatAfterConnect_ignored()
{
    HubFixture f;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    f.env->connected = true;
    f.advance(1000);
    QVERIFY(f.hub->attempts().empty());

    f.env->connected = false;
    f.advance(1000);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    QVERIFY(f.hub->attempts().empty());

    // A fresh request from the peer later is served again.
    f.advance(NatRendezvous::kRepeatNoticeMs);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    QCOMPARE(f.hub->attempts().size(), size_t{1});
    QCOMPARE(f.hub->attempts().front()->role, Role::Target);
}

// ---------------------------------------------------------------------------
// Hole-punch extension (ed2k-server#39)
// ---------------------------------------------------------------------------

void tst_NatRendezvous::ext_keepaliveObfuscatedOnceKeyKnown()
{
    // no key yet: plain, as on 0.9.84
    HubFixture f;
    Server& s = logInExtension(f, false);
    f.hub->process();
    auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{1});
    QCOMPARE(ka[0].serverKey, 0u);
    QCOMPARE(ka[0].to, Endpoint(kServerIP, kServerPort + 4));

    // key known: obfuscated to the obfuscation port
    s.setServerKeyUDP(kServerKey);
    f.advance(60000);
    ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{2});
    QCOMPARE(ka[1].serverKey, kServerKey);
    QCOMPARE(ka[1].to, Endpoint(kServerIP, kObfPort));

    // key lost: no plain one (the server would ignore it), ask for a fresh key
    s.setServerKeyUDP(0);
    const int refreshes = f.env->keyRefreshes;
    f.advance(60000);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{2});
    QVERIFY(f.env->keyRefreshes > refreshes);

    // a key from an earlier session (server.met) does not count: plain, fresh key asked for
    HubFixture e;
    e.env->sessionStartMs = QDateTime::currentMSecsSinceEpoch() + 60000;
    logInExtension(e);
    e.hub->process();
    ka = e.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{1});
    QCOMPARE(ka[0].serverKey, 0u);
    QVERIFY(e.env->keyRefreshes > 0);

    // a 0.9.84 server gets it plain even with a key
    HubFixture g;
    theApp.setPublicIP(Address::fromString(QStringLiteral("198.51.100.20")).toNetworkUint32());
    Server& old = g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    old.setObfuscationPortUDP(kObfPort);
    old.setServerKeyUDP(kServerKey);
    g.hub->process();
    ka = g.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{1});
    QCOMPARE(ka[0].serverKey, 0u);
}

void tst_NatRendezvous::ext_requestCarriesKeepalive()
{
    HubFixture f;
    logInExtension(f);
    f.hub->process();
    f.env->udp.clear();
    QVERIFY(f.hub->start(f.peerOnServer(79)));     // odd: 0x1000 target, ed2k-server path first
    QCOMPARE(f.env->tcp.size(), size_t{1});
    auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{1});
    QCOMPARE(ka[0].serverKey, kServerKey);
    f.advance(10000);                              // repeat 0x60, again with a 0x9F
    QCOMPARE(f.env->tcp.size(), size_t{2});
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{2});

    // not without the extension
    HubFixture g;
    g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    g.hub->process();
    g.env->udp.clear();
    QVERIFY(g.hub->start(g.peerOnServer(78)));
    QVERIFY(g.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).empty());
}

void tst_NatRendezvous::ext_wakeUp_burstsAndWaitsForInfo()
{
    HubFixture f;
    logInExtension(f);
    f.hub->process();
    f.env->udp.clear();

    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, wakeUp(77, CONNECT_OPT_CRYPT_SUPPORTED)));
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());   // no reciprocal 0xA6
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).size(), size_t{1});    // punching at once
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{1});
    auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QCOMPARE(list[0]->role, Role::Target);
    QCOMPARE(list[0]->path, PathKind::Ed2kServer);
    QVERIFY(list[0]->awaitingInfo);

    f.env->clock += 499;
    f.hub->processFast();
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{1});
    f.env->clock += 1;
    f.hub->processFast();
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{2});
    f.env->clock += 500;
    f.hub->processFast();
    f.env->clock += 500;
    f.hub->processFast();
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{3});

    // no dial before 0x61, even with the peer's handoff in
    Hash16 hash{};
    hash.fill(0x44);
    const QByteArray h = handoff(hash, 77, kPeerTcp, kPeerV6);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    QVERIFY(f.env->dials.empty());

    // the 0x61 that releases us joins the same attempt
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(hash, 77, 0, CONNECT_OPT_CRYPT_SUPPORTED));
    list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QVERIFY(!list[0]->awaitingInfo);
    QCOMPARE(list[0]->serverRole, int8{0});
    QVERIFY(list[0]->peer.hashKnown);
    f.advance(1000);
    QCOMPARE(f.env->dials.size(), size_t{1});
}

void tst_NatRendezvous::ext_info_roleDecidesDialer()
{
    // requester told to wait: never dials, also not after the usual delay
    {
        HubFixture f;
        logInExtension(f);
        const PeerInfo peer = f.peerOnServer(79);
        QVERIFY(f.hub->start(peer));
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(peer.hash, 79, 1, CONNECT_OPT_CRYPT_SUPPORTED));
        const QByteArray h = handoff(peer.hash, 79, kPeerTcp, kPeerV6);
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
        for (int i = 0; i < 10; ++i)
            f.advance(1000);
        QVERIFY(f.env->dials.empty());
    }
    // requester told to dial: at once, no 5 s wait
    {
        HubFixture f;
        logInExtension(f);
        const PeerInfo peer = f.peerOnServer(79);
        QVERIFY(f.hub->start(peer));
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(peer.hash, 79, 0, CONNECT_OPT_CRYPT_SUPPORTED));
        const QByteArray h = handoff(peer.hash, 79, kPeerTcp, kPeerV6, true);
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
        QCOMPARE(f.env->dials.size(), size_t{1});
    }
    // 29 bytes: role stays advisory, today's rule (target dials)
    {
        HubFixture f;
        logInExtension(f);
        Hash16 hash{};
        hash.fill(0x33);
        QByteArray b = info(kPeerIP, kPeerTcp, kPeerUdp, hash, 55);
        b[24] = 1;
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, b);
        QCOMPARE(f.hub->attempts().front()->serverRole, int8{-1});
        const QByteArray h = handoff(hash, 55, kPeerTcp, kPeerV6);
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
        QCOMPARE(f.env->dials.size(), size_t{1});
    }
}

void tst_NatRendezvous::ext_noInfo_fallsBackToLugdunum()
{
    // a 0x37 from a plain 0xA6 (Lugdunum-only requester): no 0x61 ever comes
    HubFixture f;
    logInExtension(f);
    f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, wakeUp(77, CONNECT_OPT_CRYPT_SUPPORTED));
    for (int i = 0; i < 3; ++i)
        f.advance(1000);
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());
    f.advance(1000);                               // 4 s
    const auto req = f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST);
    QCOMPARE(req.size(), size_t{1});
    QCOMPARE(peekUInt32(bytes(req[0].payload)), 77u);
    QCOMPARE(req[0].serverKey, kServerKey);
    QCOMPARE(f.hub->attempts().front()->path, PathKind::Lugdunum);
    QVERIFY(!f.hub->attempts().front()->awaitingInfo);
}

void tst_NatRendezvous::ext_foreignWake_infoMatchedByAddress()
{
    // 0x37 with requester ID 0 (logged in elsewhere); the 0x61 names its own-server ID
    HubFixture f;
    logInExtension(f);
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, wakeUp(0, CONNECT_OPT_CRYPT_SUPPORTED)));
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{1});
    QVERIFY(f.hub->attempts().front()->foreignWake);
    Hash16 hash{};
    hash.fill(0x45);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(hash, 1234567, 0, CONNECT_OPT_CRYPT_SUPPORTED));
    const auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QVERIFY(!list[0]->awaitingInfo);
    QCOMPARE(list[0]->serverRole, int8{0});
    QVERIFY(list[0]->peer.hash == hash);
}

void tst_NatRendezvous::ext_foreignWake_noFallback()
{
    HubFixture f;
    logInExtension(f);
    QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, wakeUp(0, 0)));
    for (int i = 0; i < 6; ++i)
        f.advance(1000);
    // no 0x61 came: nobody to name in an 0xA6, the attempt punches on
    QVERIFY(f.env->udpWith(OP_EDONKEYPROT, OP_NAT_CALLBACKREQUEST).empty());
    const auto list = f.hub->attempts();
    QCOMPARE(list.size(), size_t{1});
    QCOMPARE(list[0]->path, PathKind::Ed2kServer);
    QVERIFY(!list[0]->awaitingInfo);
    QVERIFY(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).size() > 1);
}

void tst_NatRendezvous::split_info36_keysTowardPeer()
{
    Hash16 hash{};
    hash.fill(0x33);
    // UDP leaves from another IPv4: key toward this peer, before the first punch
    {
        HubFixture f;
        logInExtension(f);
        f.env->publicIPv4 = kOurTcpIP.toNetworkUint32();
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoOwn(hash, 55, kOurUdpIP, 40000));
        QCOMPARE(f.env->keyIps.size(), size_t{1});
        QCOMPARE(f.env->keyIps[0].peer, kPeerIP);
        QCOMPARE(f.env->keyIps[0].ourIP, kOurUdpIP);
        QVERIFY(!f.env->keyIps[0].fromPeer);
        QCOMPARE(f.env->keyIps[0].udpBefore, size_t{0});
        QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).size(), size_t{1});
    }
    // same IPv4 as the TCP session: back to our public IP
    {
        HubFixture f;
        logInExtension(f);
        f.env->publicIPv4 = kOurTcpIP.toNetworkUint32();
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoOwn(hash, 55, kOurTcpIP, 40000));
        QCOMPARE(f.env->keyIps.size(), size_t{1});
        QVERIFY(f.env->keyIps[0].ourIP.isNull());
    }
    // 30 bytes, or a non-public own_ip: nothing
    {
        HubFixture f;
        logInExtension(f);
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(hash, 55, 1, CONNECT_OPT_CRYPT_SUPPORTED));
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO,
                               infoOwn(hash, 56, Address::fromString(QStringLiteral("10.0.0.2")), 40000));
        QVERIFY(f.env->keyIps.empty());
    }
}

void tst_NatRendezvous::split_undecodable_echoedOnce()
{
    Hash16 hash{};
    hash.fill(0x33);
    {
        HubFixture f;
        logInExtension(f);
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(hash, 55, 1, CONNECT_OPT_CRYPT_SUPPORTED));
        // another host first: no echo
        f.hub->handleUndecodable(Endpoint(Address::fromString(QStringLiteral("8.8.8.8")), kPeerUdp));
        QVERIFY(f.env->udpWith(OP_EMULEPROT, OP_NATT_ADDR_ECHO).empty());
        // the punched host, from another port (its NAT remapped): echo that source, obfuscated
        const Endpoint src(kPeerIP, 40001);
        f.hub->handleUndecodable(src);
        f.hub->handleUndecodable(src);
        const auto echo = f.env->udpWith(OP_EMULEPROT, OP_NATT_ADDR_ECHO);
        QCOMPARE(echo.size(), size_t{1});
        QCOMPARE(echo[0].to, src);
        QVERIFY(echo[0].encrypted);
        QCOMPARE(echo[0].cryptHash, hash);
        QCOMPARE(echo[0].payload, addrEcho(kPeerIP, 40001));
    }
    // after the punch window: nothing
    {
        HubFixture f;
        logInExtension(f);
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(hash, 55, 1, CONNECT_OPT_CRYPT_SUPPORTED));
        f.env->clock += NatRendezvous::kPunchWindowMs;
        f.hub->handleUndecodable(Endpoint(kPeerIP, kPeerUdp));
        QVERIFY(f.env->udpWith(OP_EMULEPROT, OP_NATT_ADDR_ECHO).empty());
    }
    // foreign wake, no hash yet: no plain echo
    {
        HubFixture f;
        logInExtension(f);
        QVERIFY(f.hub->handleServerTcp(OP_NAT_CALLBACKREQUESTED, wakeUp(0, CONNECT_OPT_CRYPT_SUPPORTED)));
        f.hub->handleUndecodable(Endpoint(kPeerIP, kPeerUdp));
        QVERIFY(f.env->udpWith(OP_EMULEPROT, OP_NATT_ADDR_ECHO).empty());
    }
}

void tst_NatRendezvous::split_echo_setsKeyAndResends()
{
    Hash16 hash{};
    hash.fill(0x33);
    HubFixture f;
    logInExtension(f);
    f.env->publicIPv4 = kOurTcpIP.toNetworkUint32();
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(hash, 55, 1, CONNECT_OPT_CRYPT_SUPPORTED));
    const size_t punches = f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).size();
    const size_t handoffs = f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF).size();
    const Endpoint peer(kPeerIP, kPeerUdp);

    // stranger, short, non-public: ignored
    QByteArray e = addrEcho(kOurUdpIP, 40000);
    f.hub->handlePeerPacket(OP_NATT_ADDR_ECHO, bytes(e), 6, Endpoint(Address::fromString(QStringLiteral("8.8.8.8")), 1));
    f.hub->handlePeerPacket(OP_NATT_ADDR_ECHO, bytes(e), 5, peer);
    const QByteArray lan = addrEcho(Address::fromString(QStringLiteral("192.168.1.2")), 40000);
    f.hub->handlePeerPacket(OP_NATT_ADDR_ECHO, bytes(lan), 6, peer);
    QVERIFY(f.env->keyIps.empty());

    f.hub->handlePeerPacket(OP_NATT_ADDR_ECHO, bytes(e), 6, peer);
    QCOMPARE(f.env->keyIps.size(), size_t{1});
    QCOMPARE(f.env->keyIps[0].peer, kPeerIP);
    QCOMPARE(f.env->keyIps[0].ourIP, kOurUdpIP);
    QVERIFY(f.env->keyIps[0].fromPeer);
    // punch and handoff again with the new key
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).size(), punches + 1);
    QCOMPARE(f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF).size(), handoffs + 1);
    // a repeat changes nothing
    f.hub->handlePeerPacket(OP_NATT_ADDR_ECHO, bytes(e), 6, peer);
    QCOMPARE(f.env->keyIps.size(), size_t{1});
    // after the punch window: ignored
    f.env->clock += NatRendezvous::kPunchWindowMs;
    const QByteArray later = addrEcho(Address::fromString(QStringLiteral("9.9.9.11")), 40000);
    f.hub->handlePeerPacket(OP_NATT_ADDR_ECHO, bytes(later), 6, peer);
    QCOMPARE(f.env->keyIps.size(), size_t{1});
}

void tst_NatRendezvous::split_keyIpTable_rules()
{
    using Src = UdpKeyIpTable::Source;
    UdpKeyIpTable t;
    uint64 now = 1000;
    QVERIFY(t.lookup(kPeerIP, now).isNull());
    t.set(kPeerIP, kOurUdpIP, Src::Server, now);
    QCOMPARE(t.lookup(kPeerIP, now), kOurUdpIP);
    // the echo replaces a server value, a server value doesn't replace a fresh echo
    const Address echoed = Address::fromString(QStringLiteral("9.9.9.11"));
    t.set(kPeerIP, echoed, Src::Peer, now);
    t.set(kPeerIP, kOurUdpIP, Src::Server, now + 1000);
    t.set(kPeerIP, Address{}, Src::Server, now + 1000);
    QCOMPARE(t.lookup(kPeerIP, now + 1000), echoed);
    // ...once the echo is older than the hold, it does
    now += UdpKeyIpTable::kPeerHoldMs;
    t.set(kPeerIP, kOurUdpIP, Src::Server, now);
    QCOMPARE(t.lookup(kPeerIP, now), kOurUdpIP);
    // null clears
    t.set(kPeerIP, Address{}, Src::Server, now);
    QVERIFY(t.lookup(kPeerIP, now).isNull());
    // unused for the TTL: gone; each use refreshes
    t.set(kPeerIP, kOurUdpIP, Src::Server, now);
    QCOMPARE(t.lookup(kPeerIP, now + UdpKeyIpTable::kTtlMs - 1), kOurUdpIP);
    QCOMPARE(t.lookup(kPeerIP, now + 2 * UdpKeyIpTable::kTtlMs - 2), kOurUdpIP);
    QVERIFY(t.lookup(kPeerIP, now + 3 * UdpKeyIpTable::kTtlMs).isNull());
    // full: the least recently used goes
    t.clear();
    for (uint32 i = 0; i < UdpKeyIpTable::kMaxEntries; ++i)
        t.set(Address::fromNetworkOrder(0x01000000u + i), kOurUdpIP, Src::Server, 10 + i);
    QCOMPARE(t.size(), UdpKeyIpTable::kMaxEntries);
    t.set(kPeerIP, kOurUdpIP, Src::Server, 100000);
    QCOMPARE(t.size(), UdpKeyIpTable::kMaxEntries);
    QVERIFY(t.lookup(Address::fromNetworkOrder(0x01000000u), 100000).isNull());
    QCOMPARE(t.lookup(kPeerIP, 100000), kOurUdpIP);
}

void tst_NatRendezvous::ext_peerCrypt_obfuscatesOrFails()
{
    Hash16 hash{};
    hash.fill(0x33);
    // peer supports crypt: punch obfuscated from the first one
    {
        HubFixture f;
        logInExtension(f);
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(hash, 55, 1, CONNECT_OPT_CRYPT_SUPPORTED));
        const auto punch = f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH);
        QCOMPARE(punch.size(), size_t{1});
        QVERIFY(punch[0].encrypted);
        QCOMPARE(punch[0].cryptHash, hash);
        QVERIFY(f.hub->attempts().front()->peer.cryptKnown);
    }
    // peer can't: everything plain, the handoff too
    {
        HubFixture f;
        logInExtension(f);
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(hash, 55, 1, 0));
        QVERIFY(!f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).front().encrypted);
        QVERIFY(!f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF).front().encrypted);
    }
    // we require it, the peer can't: our own request fails
    {
        HubFixture f;
        logInExtension(f);
        f.env->connectOptions = CONNECT_OPT_CRYPT_SUPPORTED | CONNECT_OPT_CRYPT_REQUESTED | CONNECT_OPT_CRYPT_REQUIRED;
        const PeerInfo peer = f.peerOnServer(79);
        QVERIFY(f.hub->start(peer));
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(peer.hash, 79, 0, 0));
        QCOMPARE(f.env->failed.size(), size_t{1});
        QVERIFY(f.env->udpWith(OP_EMULEPROT, OP_HOLEPUNCH).empty());
        // and an unsolicited one starts nothing
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, infoExt(hash, 55, 1, 0));
        QVERIFY(f.hub->attempts().empty() || f.hub->attempts().front()->finished);
    }
}

void tst_NatRendezvous::quic_requesterDialsWithoutHandoff()
{
    HubFixture f;
    f.env->quic = true;
    f.env->publicIPv6 = Address();
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    QVERIFY(f.hub->hasDataPathNow());
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    QCOMPARE(f.env->quicArms.size(), size_t{1});
    QVERIFY(f.env->quicDials.empty());
    f.advance(1000);                       // the dial time is set on the first tick
    QVERIFY(f.env->quicDials.empty());
    f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{1});
    QCOMPARE(f.env->quicDials[0].second, Endpoint(kPeerIP, kPeerUdp));
    QVERIFY(f.env->dials.empty());
    // once dialled, never again
    f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{1});
}

void tst_NatRendezvous::quic_targetWaitsThenFallsBack()
{
    HubFixture f;
    f.env->quic = true;
    f.env->publicIPv6 = Address();
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    Hash16 hash{};
    hash.fill(0x33);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, hash, 55));
    QCOMPARE(f.hub->attempts().front()->role, Role::Target);
    QCOMPARE(f.env->quicArms.size(), size_t{1});
    f.advance(1000);
    f.advance(5000);
    QVERIFY(f.env->quicDials.empty());     // the downloader dials, not us
    f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{1});   // nobody came: a peer that cannot dial

    // a link that came in meanwhile stops the fallback
    HubFixture g;
    g.env->quic = true;
    g.env->publicIPv6 = Address();
    g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    g.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, hash, 55));
    g.env->quicLinkUp = true;
    g.advance(1000);
    g.advance(7000);
    QVERIFY(g.env->quicDials.empty());
}

void tst_NatRendezvous::quic_ipv6HandoffWins()
{
    HubFixture f;
    f.env->quic = true;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    const QByteArray h = handoff(peer.hash, 77, kPeerTcp, kPeerV6, true);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    for (int i = 0; i < 5; ++i)
        f.advance(1000);
    QCOMPARE(f.env->dials.size(), size_t{1});
    QVERIFY(f.env->quicDials.empty());
    // TCP/IPv6 did not connect: QUIC after kQuicAfterTcpMs
    f.advance(2000);
    QCOMPARE(f.env->quicDials.size(), size_t{1});
    QCOMPARE(f.env->quicDials[0].second, Endpoint(kPeerIP, kPeerUdp));

    // a handoff without IPv6 no longer fails the attempt: QUIC carries it
    HubFixture g;
    g.env->quic = true;
    g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    QVERIFY(g.hub->start(peer));
    g.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    const QByteArray h4 = handoff(peer.hash, 77, kPeerTcp, Address(), true);
    g.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h4), uint32(h4.size()), Endpoint(kPeerIP, kPeerUdp), true);
    QVERIFY(g.env->failed.empty());
    g.advance(1000);
    g.advance(1000);
    QCOMPARE(g.env->quicDials.size(), size_t{1});
}

void tst_NatRendezvous::quic_peerWithoutQuicOrIPv6_failsAtHandoff()
{
    // we run QUIC, the peer has neither QUIC nor IPv6: fail at its handoff, not after 45 s
    HubFixture f;
    f.env->quic = true;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    // our handoff advertises QUIC
    const auto ours = f.env->udpWith(OP_UDPRESERVEDPROT2, OP_NATT_FRAME_IPV6HANDOFF);
    QVERIFY(!ours.empty());
    QCOMPARE(uint8(ours[0].payload[1]) & 0x04, 0x04);
    QCOMPARE(uint8(ours[0].payload[22]) & CONNECT_OPT_NATT_QUIC, CONNECT_OPT_NATT_QUIC);

    const QByteArray h = handoff(peer.hash, 77, kPeerTcp, Address(), true, 0);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    f.advance(1000);
    QCOMPARE(f.env->failed.size(), size_t{1});
    QVERIFY(f.env->quicDials.empty());
    QVERIFY(f.hub->hasFailed(peer));

    // the same handoff with the QUIC bit: QUIC carries it
    HubFixture g;
    g.env->quic = true;
    g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    QVERIFY(g.hub->start(peer));
    g.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    const QByteArray hq = handoff(peer.hash, 77, kPeerTcp, Address(), true, 1);
    g.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(hq), uint32(hq.size()), Endpoint(kPeerIP, kPeerUdp), true);
    g.advance(1000);
    g.advance(1000);
    QVERIFY(g.env->failed.empty());
    QCOMPARE(g.env->quicDials.size(), size_t{1});
}

void tst_NatRendezvous::quic_peerWithoutQuic_usesTcpV6()
{
    // peer has IPv6 but no QUIC: TCP/IPv6 right away, never a QUIC dial
    HubFixture f;
    f.env->quic = true;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    const PeerInfo peer = f.peerOnServer(77);
    QVERIFY(f.hub->start(peer));
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
    const QByteArray h = handoff(peer.hash, 77, kPeerTcp, kPeerV6, true, 0);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    for (int i = 0; i < 10; ++i)
        f.advance(1000);
    QCOMPARE(f.env->dials.size(), size_t{1});
    QVERIFY(f.env->quicDials.empty());
    QVERIFY(f.env->failed.empty());
}

void tst_NatRendezvous::quic_syncIPv6PrefersQuic()
{
    const Endpoint peerV6Udp(kPeerV6, kPeerUdp);
    // requester: the server gave the peer's IPv6 UDP endpoint (PR_NAT SYNC_IPV6)
    {
        HubFixture f;
        f.env->quic = true;
        f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
        const PeerInfo peer = f.peerOnServer(77);
        QVERIFY(f.hub->start(peer));
        Attempt* a = f.hub->findForPeer(peer);
        QVERIFY(a);
        f.hub->endpointKnown(*a, peerV6Udp, kPeerTcp);
        const QByteArray h = handoff(peer.hash, 77, kPeerTcp, kPeerV6, true);
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), peerV6Udp, true);
        QVERIFY(f.env->dials.empty());               // no TCP/IPv6 first
        f.advance(1000);
        QCOMPARE(f.env->quicDials.size(), size_t{1});
        QCOMPARE(f.env->quicDials[0].second, peerV6Udp);
        QVERIFY(f.env->dials.empty());
        for (int i = 0; i < 4; ++i)
            f.advance(1000);
        QCOMPARE(f.env->dials.size(), size_t{1});   // TCP/IPv6 fallback
        QCOMPARE(f.env->dials[0].second, kPeerV6);
        QCOMPARE(f.env->quicDials.size(), size_t{1});
    }
    // ... no TCP fallback once connected
    {
        HubFixture f;
        f.env->quic = true;
        f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
        const PeerInfo peer = f.peerOnServer(77);
        QVERIFY(f.hub->start(peer));
        f.hub->endpointKnown(*f.hub->findForPeer(peer), peerV6Udp, kPeerTcp);
        const QByteArray h = handoff(peer.hash, 77, kPeerTcp, kPeerV6, true);
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), peerV6Udp, true);
        f.advance(1000);
        QCOMPARE(f.env->quicDials.size(), size_t{1});
        f.env->connected = true;
        f.advance(5000);
        QVERIFY(f.env->dials.empty());
    }
    // target: waits for the QUIC dial instead of dialling TCP/IPv6 at once
    {
        HubFixture f;
        f.env->quic = true;
        f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
        Hash16 hash{};
        hash.fill(0x33);
        f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, hash, 55));
        Attempt* a = f.hub->findAttempt([](const Attempt&) { return true; });
        QVERIFY(a);
        QCOMPARE(a->role, Role::Target);
        f.hub->endpointKnown(*a, peerV6Udp, kPeerTcp);
        const QByteArray h = handoff(hash, 55, kPeerTcp, kPeerV6);
        f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), peerV6Udp, true);
        QVERIFY(f.env->dials.empty());
        for (int i = 0; i < 4; ++i)
            f.advance(1000);
        QVERIFY(f.env->dials.empty());
        QVERIFY(f.env->quicDials.empty());
        f.advance(1000);
        QCOMPARE(f.env->dials.size(), size_t{1});   // TCP/IPv6 fallback
        f.advance(1000);
        QCOMPARE(f.env->quicDials.size(), size_t{1}); // QUIC target fallback
        QCOMPARE(f.env->quicDials[0].second, peerV6Udp);
    }
}

void tst_NatRendezvous::quic_fallbackAfterTcpV6()
{
    // target: TCP/IPv6 at once, QUIC only after kQuicAfterTcpTargetMs
    HubFixture f;
    f.env->quic = true;
    f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
    Hash16 hash{};
    hash.fill(0x33);
    f.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, hash, 55));
    const QByteArray h = handoff(hash, 55, kPeerTcp, kPeerV6);
    f.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h), uint32(h.size()), Endpoint(kPeerIP, kPeerUdp), true);
    QCOMPARE(f.env->dials.size(), size_t{1});
    for (int i = 0; i < 11; ++i)
        f.advance(1000);
    QVERIFY(f.env->quicDials.empty());
    f.advance(1000);
    QCOMPARE(f.env->quicDials.size(), size_t{1});
    QCOMPARE(f.env->quicDials[0].second, Endpoint(kPeerIP, kPeerUdp));

    // requester: none once TCP connected, nor while a QUIC link is up
    for (const bool linkUp : {false, true}) {
        HubFixture g;
        g.env->quic = true;
        g.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
        const PeerInfo peer = g.peerOnServer(77);
        QVERIFY(g.hub->start(peer));
        g.hub->handleServerTcp(OP_LOWID_HOLEPUNCH_INFO, info(kPeerIP, kPeerTcp, kPeerUdp, peer.hash, 77));
        const QByteArray h6 = handoff(peer.hash, 77, kPeerTcp, kPeerV6, true);
        g.hub->handleFrame(OP_NATT_FRAME_IPV6HANDOFF, bytes(h6), uint32(h6.size()), Endpoint(kPeerIP, kPeerUdp), true);
        g.advance(1000);
        if (linkUp)
            g.env->quicLinkUp = true;
        else
            g.env->connected = true;
        for (int i = 0; i < 10; ++i)
            g.advance(1000);
        QVERIFY(g.env->quicDials.empty());
    }
}

void tst_NatRendezvous::quic_framesGoToTransport()
{
    HubFixture f;
    f.env->quic = true;
    const uint8 frame[4] = {0xC3, 0, 0, 1};
    for (uint8 type : {uint8(OP_NATT_FRAME_QUIC), uint8(OP_NATT_FRAME_CAPS), uint8(OP_NATT_FRAME_CAPS_ACK),
                       uint8(OP_NATT_FRAME_KEY)})
        f.hub->handleFrame(type, frame, sizeof(frame), Endpoint(kPeerIP, kPeerUdp), true);
    QCOMPARE(f.env->quicFrames.size(), size_t{4});
}

void tst_NatRendezvous::ext_evenTargetPunchedButNotOverIPv6()
{
    const auto sent0x60 = [](const HubFixture& f) {
        return std::ranges::any_of(f.env->tcp, [](const SentTcp& t) { return t.opcode == OP_LOWID_HOLEPUNCH_REQUEST; });
    };
    // our LowID odd (Lugdunum IDs): even = no 0x1000, but it may have sent 0xF9 (emule-qt#245)
    {
        HubFixture f;
        logInExtension(f);
        QVERIFY(f.hub->start(f.peerOnServer(78)));
        QVERIFY(sent0x60(f));
    }
    // no Lugdunum IDs here either
    {
        HubFixture f;
        theApp.setPublicIP(Address::fromString(QStringLiteral("198.51.100.20")).toNetworkUint32());
        f.env->logIn(kServerIP, kServerPort, SrvTcpFlag::LowIdHolePunch);
        QVERIFY(f.hub->start(f.peerOnServer(78)));
        QVERIFY(sent0x60(f));
    }
    // a session over IPv6 has no IPv4 endpoint to hand out (0x62 reason 5)
    {
        HubFixture f;
        logInExtension(f);
        f.env->sessionAddress = Address::fromString(QStringLiteral("2001:db8::34"));
        f.hub->start(f.peerOnServer(79));
        QVERIFY(!sent0x60(f));
    }
}

void tst_NatRendezvous::ext_keyOutlivesLostPublicIP()
{
    const Address ourIP = Address::fromString(QStringLiteral("198.51.100.20"));
    HubFixture f;
    f.env->sessionStartMs = QDateTime::currentMSecsSinceEpoch() - 1000;
    logInExtension(f);                              // key stamped with ourIP, this session
    f.hub->process();
    auto ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{1});
    QCOMPARE(ka[0].serverKey, kServerKey);

    // Kad gone, our IP unknown: the session's key still holds
    theApp.setPublicIP(0);
    const int refreshes = f.env->keyRefreshes;
    f.advance(60000);
    ka = f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE);
    QCOMPARE(ka.size(), size_t{2});
    QCOMPARE(ka[1].serverKey, kServerKey);
    QCOMPARE(ka[1].to, Endpoint(kServerIP, kObfPort));
    QCOMPARE(f.env->keyRefreshes, refreshes);

    // another known IP contradicts the stamp: skipped, fresh key asked for
    theApp.setPublicIP(Address::fromString(QStringLiteral("203.0.113.9")).toNetworkUint32());
    f.advance(60000);
    QCOMPARE(f.env->udpWith(OP_EDONKEYPROT, OP_SERVER_NATT_KEEPALIVE).size(), size_t{2});
    QVERIFY(f.env->keyRefreshes > refreshes);
    theApp.setPublicIP(ourIP.toNetworkUint32());
}

void tst_NatRendezvous::sessionKeyUDP_rules()
{
    const uint32 ipA = Address::fromString(QStringLiteral("198.51.100.20")).toNetworkUint32();
    const uint32 ipB = Address::fromString(QStringLiteral("203.0.113.9")).toNetworkUint32();
    const qint64 before = QDateTime::currentMSecsSinceEpoch() - 1000;
    const qint64 after = QDateTime::currentMSecsSinceEpoch() + 60000;
    Server s(kServerIP, kServerPort);

    theApp.setPublicIP(0);
    s.setServerKeyUDP(kServerKey);                  // stamped for no IP
    QCOMPARE(s.serverKeyUDP(), 0u);
    QCOMPARE(s.sessionKeyUDP(before), kServerKey);  // received this session
    QCOMPARE(s.sessionKeyUDP(after), 0u);           // from an earlier session
    QCOMPARE(s.sessionKeyUDP(0), 0u);               // logged out
    theApp.setPublicIP(ipA);                        // learned later: no contradiction
    QCOMPARE(s.sessionKeyUDP(before), kServerKey);

    s.setServerKeyUDP(kServerKey);                  // stamped ipA
    QCOMPARE(s.sessionKeyUDP(after), 0u);           // valid the MFC way, but an earlier session
    QCOMPARE(s.sessionKeyUDP(0), kServerKey);       // login time unknown: the MFC rule
    theApp.setPublicIP(0);
    QCOMPARE(s.sessionKeyUDP(before), kServerKey);
    QCOMPARE(s.sessionKeyUDP(after), 0u);
    theApp.setPublicIP(ipB);                        // contradiction
    QCOMPARE(s.sessionKeyUDP(before), 0u);
    theApp.setPublicIP(ipA);
}

QTEST_GUILESS_MAIN(tst_NatRendezvous)
#include "tst_NatRendezvous.moc"
