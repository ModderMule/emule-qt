/// @file tst_ClientUDPSocket.cpp
/// @brief Tests for ClientUDPSocket — client-to-client UDP.

#include "NatTestEnv.h"
#include "TestHelpers.h"
#include "TestPorts.h"
#include "app/AppContext.h"
#include "net/ClientUDPSocket.h"
#include "net/EncryptedDatagramSocket.h"
#include "net/Packet.h"
#include "prefs/Preferences.h"
#include "stats/Statistics.h"
#include "utils/ByteOrder.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"

#include <QSignalSpy>
#include <QTest>
#include <QUdpSocket>

#include <cstring>

using namespace eMule;

class tst_ClientUDPSocket : public QObject {
    Q_OBJECT

private slots:
    void constructionDefaults();
    void createAndBind();
    void rebindToPort();
    void sendControlDataEmptyQueue();
    void sendPacketQueues();
    void sendPacket_queueIsCapped();
    void decompressKadPayload_triesTheCapItself_data();
    void decompressKadPayload_triesTheCapItself();
    void signalConnections();
    void receivesReservedProt_dispatchesInsteadOfDropping_data();
    void receivesReservedProt_dispatchesInsteadOfDropping();
    void reaskPackets_areFileRequestOverhead();
    void throwingHandler_doesNotEscapeReceiveLoop();
    void kadDatagram_fromNativeIPv6IsDropped();
    void natRendezvous_handoffAndPunchReachTheHub();
    void natRendezvous_rawAndServerKeyedSends();
    void natRendezvous_keyIpTowardPeer();
    void natRendezvous_undecodableFromPunchedPeerEchoes();
};

// ---------------------------------------------------------------------------
// Test: construction defaults
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::constructionDefaults()
{
    ClientUDPSocket sock;
    QCOMPARE(sock.connectedPort(), static_cast<uint16>(0));
}

// ---------------------------------------------------------------------------
// Test: create and bind
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::createAndBind()
{
    ClientUDPSocket sock;
    QVERIFY(sock.create());
    QVERIFY(sock.connectedPort() != 0);
    // Bursts of Kad answers overflow the OS default.
    QVERIFY2(sock.receiveBufferSize() >= 64 * 1024, qPrintable(QString::number(sock.receiveBufferSize())));
}

// ---------------------------------------------------------------------------
// Test: rebind to specific port
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::rebindToPort()
{
    ClientUDPSocket sock;
    QVERIFY(sock.create());
    uint16 originalPort = sock.connectedPort();
    QVERIFY(originalPort != 0);

    // Rebind to a different port (let OS choose)
    QVERIFY(sock.rebind(eMule::testing::freePort()));
    QVERIFY2(sock.receiveBufferSize() >= 64 * 1024, qPrintable(QString::number(sock.receiveBufferSize())));
}

// ---------------------------------------------------------------------------
// Test: sendControlData with empty queue returns 0
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::sendControlDataEmptyQueue()
{
    ClientUDPSocket sock;
    QVERIFY(sock.create());

    SocketSentBytes result = sock.sendControlData(1024, 64);
    QVERIFY(result.success);
    QCOMPARE(result.sentBytesControlPackets, 0u);
}

// ---------------------------------------------------------------------------
// Test: sendPacket adds to queue
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::sendPacketQueues()
{
    ClientUDPSocket sock;
    QVERIFY(sock.create());

    auto pkt = std::make_unique<Packet>(OP_REASKFILEPING, 0, OP_EMULEPROT);
    // Send to localhost
    uint32 ip = htonl(0x7F000001);
    QVERIFY(sock.sendPacket(std::move(pkt), ip, 12345, false, nullptr, false, 0));
}

void tst_ClientUDPSocket::sendPacket_queueIsCapped()
{
    // No throttler in this test, so nothing drains the queue.
    ClientUDPSocket sock;
    QVERIFY(sock.create());

    const uint32 ip = htonl(0x7F000001);
    for (int i = 0; i < 4096; ++i) {
        QVERIFY(sock.sendPacket(std::make_unique<Packet>(OP_REASKFILEPING, 0, OP_EMULEPROT),
                                ip, 12345, false, nullptr, false, 0));
    }
    QVERIFY(!sock.sendPacket(std::make_unique<Packet>(OP_REASKFILEPING, 0, OP_EMULEPROT),
                             ip, 12345, false, nullptr, false, 0));
}

void tst_ClientUDPSocket::decompressKadPayload_triesTheCapItself_data()
{
    QTest::addColumn<int>("bodySize");
    QTest::addColumn<bool>("fits");

    // Zeros pack ~1000:1: the doubling ladder's last rung below the cap is 192000.
    QTest::newRow("between last rung and cap") << 220000 << true;
    QTest::newRow("cap - 1") << 249999 << true;
    QTest::newRow("exactly the cap") << 250000 << true;
    QTest::newRow("cap + 1") << 250001 << false;
}

void tst_ClientUDPSocket::decompressKadPayload_triesTheCapItself()
{
    QFETCH(int, bodySize);
    QFETCH(bool, fits);

    const QByteArray body(bodySize, '\0');
    const QByteArray packed = qCompress(body).mid(4);   // drop Qt's length prefix
    QVERIFY(packed.size() * 10 + 300 < 192000);

    const QByteArray out = ClientUDPSocket::decompressKadPayload(
        reinterpret_cast<const uint8*>(packed.constData()), static_cast<int>(packed.size()));
    QCOMPARE(out.size(), fits ? bodySize : 0);
}

// ---------------------------------------------------------------------------
// Test: signal connections are valid
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::signalConnections()
{
    ClientUDPSocket sock;

    QSignalSpy reaskSpy(&sock, &ClientUDPSocket::reaskFilePingReceived);
    QSignalSpy kadSpy(&sock, &ClientUDPSocket::kadPacketReceived);
    QSignalSpy portTestSpy(&sock, &ClientUDPSocket::portTestReceived);

    QVERIFY(reaskSpy.isValid());
    QVERIFY(kadSpy.isValid());
    QVERIFY(portTestSpy.isValid());
}

// ---------------------------------------------------------------------------
// Test: a datagram with a reserved protocol header (OP_UDPRESERVEDPROT1 0xA3 /
// OP_UDPRESERVEDPROT2 0xB2) is dispatched to the reserved-prot stub rather than
// being silently dropped.
//
// Both bytes are obfuscation-transparent (isProtocolHeader), so they arrive in
// the clear and used to fall through every case in onReadyRead() with no log and
// no stat. The stub accounts the payload via Statistics::addDownDataOverheadOther,
// which the old drop path never touched — so the overhead-packet counter is a
// clean discriminator that the new dispatch branch ran.
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::receivesReservedProt_dispatchesInsteadOfDropping_data()
{
    QTest::addColumn<int>("protoByte");
    QTest::newRow("prot1 (0xA3)") << static_cast<int>(OP_UDPRESERVEDPROT1);
    QTest::newRow("prot2 (0xB2)") << static_cast<int>(OP_UDPRESERVEDPROT2);
}

void tst_ClientUDPSocket::reaskPackets_areFileRequestOverhead()
{
    // MFC books the reask family as file-request overhead, both ways.
    Statistics stats;
    theApp.statistics = &stats;

    ClientUDPSocket sock;
    QVERIFY(sock.rebind(eMule::testing::freePort()));
    QUdpSocket peer;
    QVERIFY(peer.bind(QHostAddress::LocalHost, 0));

    QByteArray dgram;
    dgram.append(static_cast<char>(OP_EMULEPROT));
    dgram.append(static_cast<char>(OP_QUEUEFULL));
    peer.writeDatagram(dgram, QHostAddress::LocalHost, sock.connectedPort());
    QTRY_COMPARE(stats.downDataOverheadFileRequestPackets(), uint64{1});
    QCOMPARE(stats.downDataOverheadOtherPackets(), uint64{0});

    auto ping = std::make_unique<Packet>(OP_REASKFILEPING, 16, OP_EMULEPROT);
    sock.sendPacket(std::move(ping),
                    Endpoint(Address::fromString(QStringLiteral("127.0.0.1")), peer.localPort()),
                    false, nullptr, false, 0);
    QCOMPARE(stats.upDataOverheadFileRequestPackets(), uint64{1});
    QCOMPARE(stats.upDataOverheadOtherPackets(), uint64{0});

    theApp.statistics = nullptr;
}

void tst_ClientUDPSocket::receivesReservedProt_dispatchesInsteadOfDropping()
{
    QFETCH(int, protoByte);

    Statistics stats;
    theApp.statistics = &stats;

    ClientUDPSocket sock;
    QVERIFY(sock.rebind(eMule::testing::freePort()));
    const uint16 port = sock.connectedPort();
    QVERIFY(port != 0);

    QUdpSocket sender;
    QVERIFY(sender.bind(QHostAddress::LocalHost, 0));

    // [proto][opcode=0x99][6 payload bytes] → the stub sees size = len - 2 = 6.
    QByteArray dgram;
    dgram.append(static_cast<char>(protoByte));
    dgram.append(static_cast<char>(0x99));
    dgram.append("payld!", 6);
    const uint64 expectedSize = 6;

    QCOMPARE(stats.downDataOverheadOtherPackets(), static_cast<uint64>(0));
    QCOMPARE(sender.writeDatagram(dgram, QHostAddress::LocalHost, port),
             static_cast<qint64>(dgram.size()));

    // Drive the receive; the stub increments the overhead counters (drop would not).
    QTRY_COMPARE(stats.downDataOverheadOtherPackets(), static_cast<uint64>(1));
    const uint64 gotBytes = stats.downDataOverheadOther();

    theApp.statistics = nullptr; // detach before the object leaves scope
    QCOMPARE(gotBytes, expectedSize);
}

// ---------------------------------------------------------------------------
// A throwing handler stays inside the receive loop — MFC ClientUDPSocket.cpp:87-155
//
// Every signal processPacket() emits runs its slot inline, so a SafeMemFile over-read in one
// (a 1-byte OP_REASKACK reaching CoreSession's handler) propagated out of onReadyRead() into
// the event loop and terminated the daemon. The datagram behind it must still be processed.
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::throwingHandler_doesNotEscapeReceiveLoop()
{
    Statistics stats;
    struct StatsGuard {
        ~StatsGuard() { theApp.statistics = nullptr; }
    } guard;
    theApp.statistics = &stats;

    ClientUDPSocket sock;
    QVERIFY(sock.rebind(eMule::testing::freePort()));
    const uint16 port = sock.connectedPort();
    QVERIFY(port != 0);

    int thrown = 0;
    connect(&sock, &ClientUDPSocket::reaskAckReceived, &sock,
            [&thrown](const Endpoint&, const uint8*, uint32) {
                ++thrown;
                throw FileException("read past end");
            });

    QUdpSocket sender;
    QVERIFY(sender.bind(QHostAddress::LocalHost, 0));

    QByteArray shortAck;
    shortAck.append(static_cast<char>(OP_EMULEPROT));
    shortAck.append(static_cast<char>(OP_REASKACK));
    shortAck.append('\x01');   // one byte where the rank needs two
    QByteArray reserved;
    reserved.append(static_cast<char>(OP_UDPRESERVEDPROT1));
    reserved.append(static_cast<char>(0x99));
    reserved.append("payld!", 6);

    QCOMPARE(sender.writeDatagram(shortAck, QHostAddress::LocalHost, port),
             static_cast<qint64>(shortAck.size()));
    QCOMPARE(sender.writeDatagram(reserved, QHostAddress::LocalHost, port),
             static_cast<qint64>(reserved.size()));

    // Both datagrams are metered as they are dispatched, the throwing one included
    // (the reask ack as file-request overhead).
    QTRY_COMPARE(stats.downDataOverheadOtherPackets(), static_cast<uint64>(1));
    QCOMPARE(stats.downDataOverheadFileRequestPackets(), static_cast<uint64>(1));
    QCOMPARE(thrown, 1);
}

// ---------------------------------------------------------------------------
// Kad handlers take a host-order IPv4; a native IPv6 sender would arrive as 0.0.0.0.
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::kadDatagram_fromNativeIPv6IsDropped()
{
    ClientUDPSocket sock;
    QVERIFY(sock.rebind(eMule::testing::freePort()));
    const uint16 port = sock.connectedPort();
    QVERIFY(port != 0);

    QSignalSpy kadSpy(&sock, &ClientUDPSocket::kadPacketReceived);

    QByteArray dgram;
    dgram.append(static_cast<char>(OP_KADEMLIAHEADER));
    dgram.append(static_cast<char>(KADEMLIA2_PING));

    QUdpSocket v6;
    if (!v6.bind(QHostAddress::LocalHostIPv6, 0)
        || v6.writeDatagram(dgram, QHostAddress::LocalHostIPv6, port) != dgram.size())
        QSKIP("no IPv6 loopback path to the socket");

    QUdpSocket v4;
    QVERIFY(v4.bind(QHostAddress::LocalHost, 0));
    QCOMPARE(v4.writeDatagram(dgram, QHostAddress::LocalHost, port),
             static_cast<qint64>(dgram.size()));

    QTRY_COMPARE(kadSpy.count(), 1);
    QTest::qWait(100);
    QCOMPARE(kadSpy.count(), 1);
    const auto sender = kadSpy.first().at(3).value<Endpoint>();
    QVERIFY(sender.address().isIPv4());
}

// ---------------------------------------------------------------------------
// NAT rendezvous: 0xB2 0x11 handoff frames and OP_HOLEPUNCH go to the hub
// ---------------------------------------------------------------------------

void tst_ClientUDPSocket::natRendezvous_handoffAndPunchReachTheHub()
{
    natt::test::HubFixture f;
    theApp.natRendezvous = f.hub.get();
    const auto restore = qScopeGuard([] { theApp.natRendezvous = nullptr; });

    ClientUDPSocket sock;
    QVERIFY(sock.rebind(eMule::testing::freePort()));
    QUdpSocket peer;
    QVERIFY(peer.bind(QHostAddress::LocalHost, 0));
    const Address loop = Address::fromString(QStringLiteral("127.0.0.1"));

    natt::PeerInfo info;
    info.hash.fill(0x21);
    info.hashKnown = true;
    natt::Attempt* a = f.hub->acceptNotice(natt::PathKind::Ed2kServer, info,
                                           Endpoint(loop, peer.localPort()), 0);
    QVERIFY(a);

    QByteArray dgram;
    dgram.append(eMule::testing::byteChar(OP_UDPRESERVEDPROT2));
    dgram.append(char(OP_NATT_FRAME_IPV6HANDOFF));
    dgram.append(natt::test::handoff(info.hash, 9, 5555));
    peer.writeDatagram(dgram, QHostAddress::LocalHost, sock.connectedPort());
    QTRY_VERIFY(a->peerHandoffSeen || a->finished);
    QCOMPARE(a->peerTcpPort, uint16{5555});

    // a punch from another port of the same host moves the endpoint
    natt::test::HubFixture g;
    theApp.natRendezvous = g.hub.get();
    natt::Attempt* b = g.hub->acceptNotice(natt::PathKind::Ed2kServer, info, Endpoint(loop, 1), 0);
    QVERIFY(b);
    QByteArray punch;
    punch.append(eMule::testing::byteChar(OP_EMULEPROT));
    punch.append(eMule::testing::byteChar(OP_HOLEPUNCH));
    peer.writeDatagram(punch, QHostAddress::LocalHost, sock.connectedPort());
    QTRY_COMPARE(b->peerUdp, Endpoint(loop, peer.localPort()));
}

void tst_ClientUDPSocket::natRendezvous_rawAndServerKeyedSends()
{
    ClientUDPSocket sock;
    QVERIFY(sock.rebind(eMule::testing::freePort()));
    QUdpSocket peer;
    QVERIFY(peer.bind(QHostAddress::LocalHost, 0));
    const Endpoint to(Address::fromString(QStringLiteral("127.0.0.1")), peer.localPort());

    // PR_NAT frames leave exactly as built
    const QByteArray frame = QByteArray::fromHex("f1050000000e4142434445");
    QVERIFY(sock.sendRawDatagram(frame, to));
    sock.sendControlData(100000, 0);
    QTRY_VERIFY(peer.hasPendingDatagrams());
    QCOMPARE(peer.receiveDatagram().data(), frame);

    // server-keyed: obfuscated, so never starting with the plain protocol byte
    auto packet = std::make_unique<Packet>(OP_NAT_CALLBACKREQUEST, 8, OP_EDONKEYPROT);
    QVERIFY(sock.sendServerPacket(std::move(packet), to, 0x11223344));
    sock.sendControlData(100000, 0);
    QTRY_VERIFY(peer.hasPendingDatagrams());
    const QByteArray enc = peer.receiveDatagram().data();
    QCOMPARE(enc.size(), 2 + 8 + EncryptedDatagramSocket::encryptOverheadSize(false));
    QVERIFY(uint8(enc[0]) != OP_EDONKEYPROT);

    // key 0: plain
    QVERIFY(sock.sendServerPacket(std::make_unique<Packet>(OP_SERVER_NATT_KEEPALIVE, 16, OP_EDONKEYPROT), to, 0));
    sock.sendControlData(100000, 0);
    QTRY_VERIFY(peer.hasPendingDatagrams());
    const QByteArray plain = peer.receiveDatagram().data();
    QCOMPARE(plain.size(), 18);
    QCOMPARE(uint8(plain[0]), uint8{OP_EDONKEYPROT});
    QCOMPARE(uint8(plain[1]), uint8{OP_SERVER_NATT_KEEPALIVE});
}

void tst_ClientUDPSocket::natRendezvous_keyIpTowardPeer()
{
    // TCP on A, UDP on B (ed2k-server#40): datagrams to that peer key with B
    const Address ipA = Address::fromString(QStringLiteral("9.9.9.9"));
    const Address ipB = Address::fromString(QStringLiteral("9.9.9.10"));
    theApp.setPublicIP(ipA.toNetworkUint32());
    const auto restore = qScopeGuard([] { theApp.setPublicIP(0); });

    ClientUDPSocket sock;
    QVERIFY(sock.rebind(eMule::testing::freePort()));
    QUdpSocket peer;
    QVERIFY(peer.bind(QHostAddress::LocalHost, 0));
    const Address loop = Address::fromString(QStringLiteral("127.0.0.1"));
    const Endpoint to(loop, peer.localPort());
    std::array<uint8, 16> peerHash{};
    peerHash.fill(0x42);

    // decodes with exactly one of the two sender IPs
    const auto keyedWith = [&](QByteArray d) -> Address {
        for (const Address& ip : {ipA, ipB}) {
            QByteArray c = d;
            const DecryptResult r = EncryptedDatagramSocket::decryptReceivedClient(
                reinterpret_cast<uint8*>(c.data()), int(c.size()), ip, peerHash.data(), nullptr, 0);
            if (!r.undecodable && r.length > 1 && r.data[0] == OP_EMULEPROT)
                return ip;
        }
        return {};
    };
    const auto sendOne = [&]() -> QByteArray {
        sock.sendPacket(std::make_unique<Packet>(OP_HOLEPUNCH, 0, OP_EMULEPROT), to, true,
                        peerHash.data(), false, 0);
        sock.sendControlData(100000, 0);
        if (!QTest::qWaitFor([&] { return peer.hasPendingDatagrams(); }))
            return {};
        return peer.receiveDatagram().data();
    };

    QCOMPARE(keyedWith(sendOne()), ipA);
    sock.setKeyIPv4(loop, ipB, natt::UdpKeyIpTable::Source::Server);
    QCOMPARE(keyedWith(sendOne()), ipB);

    // QUIC NAT-T frames too
    const uint8 payload[3] = {1, 2, 3};
    QVERIFY(sock.sendNattFrameNow(OP_NATT_FRAME_IPV6HANDOFF, payload, 3, to, peerHash.data()));
    QTRY_VERIFY(peer.hasPendingDatagrams());
    QByteArray frame = peer.receiveDatagram().data();
    const DecryptResult r = EncryptedDatagramSocket::decryptReceivedClient(
        reinterpret_cast<uint8*>(frame.data()), int(frame.size()), ipB, peerHash.data(), nullptr, 0);
    QVERIFY(!r.undecodable);
    QCOMPARE(r.data[0], uint8{OP_UDPRESERVEDPROT2});

    // cleared: back to our public IP
    sock.setKeyIPv4(loop, Address{}, natt::UdpKeyIpTable::Source::Server);
    QCOMPARE(keyedWith(sendOne()), ipA);
}

void tst_ClientUDPSocket::natRendezvous_undecodableFromPunchedPeerEchoes()
{
    natt::test::HubFixture f;
    theApp.natRendezvous = f.hub.get();
    const auto restore = qScopeGuard([] { theApp.natRendezvous = nullptr; });

    ClientUDPSocket sock;
    QVERIFY(sock.rebind(eMule::testing::freePort()));
    QUdpSocket peer;
    QVERIFY(peer.bind(QHostAddress::LocalHost, 0));
    const Address loop = Address::fromString(QStringLiteral("127.0.0.1"));
    natt::PeerInfo info;
    info.hash.fill(0x21);
    info.hashKnown = true;
    QVERIFY(f.hub->acceptNotice(natt::PathKind::Ed2kServer, info, Endpoint(loop, peer.localPort()), 0));

    // the peer keyed with an IP we don't see it on
    QByteArray buf(32 + 2, '\0');
    buf[32] = eMule::testing::byteChar(OP_EMULEPROT);
    buf[33] = eMule::testing::byteChar(OP_HOLEPUNCH);
    const auto ours = thePrefs.userHash();
    const uint32 len = EncryptedDatagramSocket::encryptSendClient(
        reinterpret_cast<uint8*>(buf.data()) + 32 - EncryptedDatagramSocket::encryptOverheadSize(false), 2,
        ours.data(), false, 0, 0, Address::fromString(QStringLiteral("9.9.9.9")));
    const QByteArray wire = buf.right(qsizetype(len));
    peer.writeDatagram(wire, QHostAddress::LocalHost, sock.connectedPort());
    QTRY_COMPARE(f.env->udpWith(OP_EMULEPROT, OP_NATT_ADDR_ECHO).size(), size_t{1});
    QCOMPARE(f.env->udpWith(OP_EMULEPROT, OP_NATT_ADDR_ECHO)[0].to, Endpoint(loop, peer.localPort()));
}

QTEST_MAIN(tst_ClientUDPSocket)
#include "tst_ClientUDPSocket.moc"
