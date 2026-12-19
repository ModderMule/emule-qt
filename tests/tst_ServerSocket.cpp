/// @file tst_ServerSocket.cpp
/// @brief Tests for ServerSocket — server TCP protocol handling.

#include "TestHelpers.h"
#include "app/AppContext.h"
#include "net/ServerSocket.h"
#include "net/Packet.h"
#include "server/Server.h"
#include "utils/ByteOrder.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "protocol/Tag.h"
#include "utils/SafeFile.h"

#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTest>

#include <cstring>

using namespace eMule;

class tst_ServerSocket : public QObject {
    Q_OBJECT

private slots:
    void constructionDefaults();
    void connectionStateSignal();
    void processServerMessage();
    void closeAtLogin_keepsServerReason_data();
    void closeAtLogin_keepsServerReason();
    void processIdChange();
    void processIdChangeExtended();
    void processIdChangeExtendedRejectsLowIDReport();
    void processServerStatus();
    void processServerIdent_keepsTheSessionAddress();
    void processServerIdent_learnsIPv6FromLegacyTag();
    void serverIdent_nattIPv6_data();
    void serverIdent_nattIPv6();
    void processServerIdent_specTagWinsOverLegacyTag_data();
    void processServerIdent_specTagWinsOverLegacyTag();
    void shortPacket_doesNotDesyncTheStream();
    void shortIdChange_disconnects();
    void processReject();
    void connectTo_literalInDynIPSkipsDns();
    void socketError_classification_data();
    void socketError_classification();
    void refusedConnect_reportedAsANetworkErrorStillCounts();
    void failure_namesPhaseAndReason_data();
    void failure_namesPhaseAndReason();
    void socketError_reportsOnceThroughBothEntryPoints_data();
    void socketError_reportsOnceThroughBothEntryPoints();
    void natRendezvous_idChangeLengthAndNotices();
    void natRendezvous_serverIdentNatPort();
    void serverIdent_ed3kTagNamesTheIndexNode();
    void serverIdent_offerFilesV1AllOrNothing();
    void serverIdent_offerFilesV1FirstAdvertisementBinds();
    void serverIdent_ipv6CallbackOfferOptsIn_data();
    void serverIdent_ipv6CallbackOfferOptsIn();
    void ipv6Callback_failAndRequestedForms();
};

/// Helper: write raw ED2K packet bytes to a socket.
static void writeRawPacket(QTcpSocket* sock, uint8 prot, uint8 opcode, const char* payload, uint32 payloadSize)
{
    HeaderStruct hdr;
    hdr.eDonkeyID = prot;
    hdr.packetLength = payloadSize + 1;
    hdr.command = opcode;

    sock->write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    if (payloadSize > 0)
        sock->write(payload, payloadSize);
    sock->flush();
}

/// Helper: OP_SERVERIDENT payload (hash16, ip, port, tagCount) with hash16 IPv6 tags.
static QByteArray identWithIPv6Tags(const QList<std::pair<uint8, Address>>& tags)
{
    SafeMemFile data;
    const uint8 hash[16] = {};
    data.writeHash16(hash);
    data.writeUInt32(htonl(0x0A010203));
    data.writeUInt16(4661);
    data.writeUInt32(static_cast<uint32>(tags.size()));
    for (const auto& [id, addr] : tags)
        Tag(id, addr.ipv6Bytes().data()).writeTagToFile(data);
    return data.takeBuffer();
}

// ---------------------------------------------------------------------------
// Test: construction defaults
// ---------------------------------------------------------------------------

void tst_ServerSocket::constructionDefaults()
{
    ServerSocket sock;
    QCOMPARE(sock.connectionState(), ServerConnState::NotConnected);
    QVERIFY(!sock.isManualSingleConnect());
    QVERIFY(sock.currentServer() == nullptr);
}

// ---------------------------------------------------------------------------
// Test: connection state change signal
// ---------------------------------------------------------------------------

void tst_ServerSocket::connectionStateSignal()
{
    ServerSocket sock;
    QSignalSpy spy(&sock, &ServerSocket::connectionStateChanged);
    QVERIFY(spy.isValid());

    // Connect to loopback to trigger state change
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    Server srv(htonl(0x7F000001), server.serverPort());
    sock.connectTo(srv);

    // Wait for connection
    QVERIFY(server.waitForNewConnection(5000));
    QTRY_VERIFY_WITH_TIMEOUT(!spy.isEmpty(), 5000);

    // First signal should be Connecting
    QCOMPARE(spy.first().at(0).value<ServerConnState>(), ServerConnState::Connecting);
}

// ---------------------------------------------------------------------------
// Test: OP_SERVERMESSAGE processing
// ---------------------------------------------------------------------------

void tst_ServerSocket::processServerMessage()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy msgSpy(&clientSocket, &ServerSocket::serverMessage);
    QVERIFY(msgSpy.isValid());

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // Build OP_SERVERMESSAGE: uint16 len + message
    const char msg[] = "Welcome to test server";
    uint16 msgLen = static_cast<uint16>(std::strlen(msg));
    char payload[256];
    std::memcpy(payload, &msgLen, 2);
    std::memcpy(payload + 2, msg, msgLen);

    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERMESSAGE, payload, 2 + msgLen);

    QTRY_COMPARE_WITH_TIMEOUT(msgSpy.count(), 1, 3000);
    QCOMPARE(msgSpy.first().at(0).toString(), QStringLiteral("Welcome to test server"));

    serverSide->close();
    clientSocket.close();
}

// A server that refuses a login says why, then closes: the reason must survive so
// the log shows it instead of "is full". No message → empty reason (still "full").
void tst_ServerSocket::closeAtLogin_keepsServerReason_data()
{
    QTest::addColumn<QByteArray>("message");
    QTest::addColumn<QString>("reason");
    QTest::newRow("banned") << QByteArray("ERROR : You are temporarily banned from this server.")
                            << QStringLiteral("You are temporarily banned from this server.");
    QTest::newRow("duplicate") << QByteArray("Already connected from another session.")
                               << QStringLiteral("Already connected from another session.");
    QTest::newRow("no message") << QByteArray() << QString();
}

void tst_ServerSocket::closeAtLogin_keepsServerReason()
{
    QFETCH(QByteArray, message);
    QFETCH(QString, reason);

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    ServerSocket clientSocket;
    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.connectionState(), ServerConnState::WaitForLogin, 3000);

    if (!message.isEmpty()) {
        QSignalSpy msgSpy(&clientSocket, &ServerSocket::serverMessage);
        QByteArray payload(2, '\0');
        const auto len = static_cast<uint16>(message.size());
        std::memcpy(payload.data(), &len, 2);
        payload += message;
        writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERMESSAGE, payload.constData(),
                       static_cast<uint32>(payload.size()));
        QTRY_COMPARE_WITH_TIMEOUT(msgSpy.count(), 1, 3000);
    }
    serverSide->close();

    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.connectionState(), ServerConnState::ServerFull, 3000);
    QCOMPARE(clientSocket.loginRejectReason(), reason);
}

// ---------------------------------------------------------------------------
// Test: OP_IDCHANGE processing
// ---------------------------------------------------------------------------

void tst_ServerSocket::processIdChange()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy loginSpy(&clientSocket, &ServerSocket::loginReceived);
    QVERIFY(loginSpy.isValid());

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // Build OP_IDCHANGE: uint32 clientID, uint32 tcpFlags
    char payload[8];
    uint32 clientID = 12345678;
    uint32 tcpFlags = SRVCAP_ZLIB | SRVCAP_NEWTAGS | SRVCAP_UNICODE;
    std::memcpy(payload, &clientID, 4);
    std::memcpy(payload + 4, &tcpFlags, 4);

    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_IDCHANGE, payload, 8);

    QTRY_COMPARE_WITH_TIMEOUT(loginSpy.count(), 1, 3000);
    QCOMPARE(loginSpy.first().at(0).toUInt(), clientID);
    QCOMPARE(loginSpy.first().at(1).toUInt(), tcpFlags);
    // Short form carries no server-reported IP; the field must stay 0 rather
    // than picking up whatever follows the packet in the buffer.
    QCOMPARE(loginSpy.first().at(2).toUInt(), uint32{0});

    QCOMPARE(clientSocket.connectionState(), ServerConnState::Connected);

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Test: extended OP_IDCHANGE — public IP extracted, no phantom obfuscation port (#8)
//
// MFC: CServerSocket::ProcessPacket() — ServerSocket.cpp:306-315. The extended form
// is the only way to learn our public IP on a LowID connection: the server-reported
// IP sits at offset 12 and is read once the packet is >= 16 bytes. There is NO
// obfuscation-TCP-port field in IDCHANGE — that port is derived from the TCP flags,
// not read from offset 16. The port previously required size >= 20 and mis-read
// offset 16 as an obfuscation port.
// Layout: clientID(4) [serverflags(4)] [auxPort(4)] [serverReportedIP(4)]
// ---------------------------------------------------------------------------

void tst_ServerSocket::processIdChangeExtended()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy loginSpy(&clientSocket, &ServerSocket::loginReceived);
    QVERIFY(loginSpy.isValid());

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // A 16-byte extended answer is enough to carry the public IP (the port used to
    // require 20). Bytes past offset 12 are NOT an obfuscation port.
    char payload[16];
    uint32 clientID = 0x00000042;          // LowID — the case the IP field exists for
    uint32 tcpFlags = SRVCAP_ZLIB;
    uint32 auxPort  = 4661;
    uint32 reportedIP = 0x0100007F;        // 127.0.0.1 in ED2K order, a HighID value
    std::memcpy(payload, &clientID, 4);
    std::memcpy(payload + 4, &tcpFlags, 4);
    std::memcpy(payload + 8, &auxPort, 4);
    std::memcpy(payload + 12, &reportedIP, 4);

    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_IDCHANGE, payload, 16);

    QTRY_COMPARE_WITH_TIMEOUT(loginSpy.count(), 1, 3000);
    QCOMPARE(loginSpy.first().at(0).toUInt(), clientID);
    QCOMPARE(loginSpy.first().at(2).toUInt(), reportedIP);

    // No obfuscation port is invented from stray bytes on a plain connection.
    QVERIFY(clientSocket.currentServer() != nullptr);
    QCOMPARE(clientSocket.currentServer()->obfuscationPortTCP(), uint16{0});

    serverSide->close();
    clientSocket.close();
}

void tst_ServerSocket::processIdChangeExtendedRejectsLowIDReport()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy loginSpy(&clientSocket, &ServerSocket::loginReceived);

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    char payload[20] = {};
    uint32 clientID = 0x00000042;
    uint32 reportedIP = 0x00000063;  // a LowID here is nonsense — MFC asserts and zeroes it
    std::memcpy(payload, &clientID, 4);
    std::memcpy(payload + 12, &reportedIP, 4);

    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_IDCHANGE, payload, 20);

    QTRY_COMPARE_WITH_TIMEOUT(loginSpy.count(), 1, 3000);
    // Dropped, not forwarded: the field is supposed to report a routable address,
    // and a LowID would be stored as our public IP and stamped onto UDP keys.
    QCOMPARE(loginSpy.first().at(2).toUInt(), uint32{0});

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// NAT rendezvous: Lugdunum's 24-byte OP_IDCHANGE is recorded, and the server
// notices 0x37 / 0x61 / 0x62 are handed on untouched.
// ---------------------------------------------------------------------------

void tst_ServerSocket::natRendezvous_idChangeLengthAndNotices()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy loginSpy(&clientSocket, &ServerSocket::loginReceived);
    QSignalSpy natSpy(&clientSocket, &ServerSocket::natPacketReceived);

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    char payload[24] = {};
    const uint32 clientID = 0x00000043;    // odd LowID, as eserver gives with the NAT bit
    const uint32 tcpFlags = 0x17F9;
    std::memcpy(payload, &clientID, 4);
    std::memcpy(payload + 4, &tcpFlags, 4);
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_IDCHANGE, payload, 24);
    QTRY_COMPARE_WITH_TIMEOUT(loginSpy.count(), 1, 3000);
    QVERIFY(clientSocket.currentServer());
    QCOMPARE(clientSocket.currentServer()->idChangeLength(), 24u);
    QVERIFY(clientSocket.currentServer()->supportsLugdunumNat());

    const char notice[11] = {8, 8, 4, 4, 0x10, 0x27, 7, 0, 0, 0, 1};
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_NAT_CALLBACKREQUESTED, notice, 11);
    const char info[29] = {};
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_LOWID_HOLEPUNCH_INFO, info, 29);
    const char fail[5] = {7, 0, 0, 0, 1};
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_LOWID_HOLEPUNCH_FAIL, fail, 5);

    QTRY_COMPARE_WITH_TIMEOUT(natSpy.count(), 3, 3000);
    QCOMPARE(natSpy.at(0).at(0).value<uint8>(), uint8{OP_NAT_CALLBACKREQUESTED});
    QCOMPARE(natSpy.at(0).at(1).toByteArray(), QByteArray(notice, 11));
    QCOMPARE(natSpy.at(1).at(0).value<uint8>(), uint8{OP_LOWID_HOLEPUNCH_INFO});
    QCOMPARE(natSpy.at(1).at(1).toByteArray().size(), 29);
    QCOMPARE(natSpy.at(2).at(0).value<uint8>(), uint8{OP_LOWID_HOLEPUNCH_FAIL});
    QCOMPARE(clientSocket.connectionState(), ServerConnState::Connected);

    serverSide->close();
    clientSocket.close();
}

void tst_ServerSocket::natRendezvous_serverIdentNatPort()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy identSpy(&clientSocket, &ServerSocket::serverIdentReceived);
    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    SafeMemFile data;
    const uint8 hash[16] = {};
    data.writeHash16(hash);
    data.writeUInt32(htonl(0x0A010203));
    data.writeUInt16(4661);
    data.writeUInt32(1);
    Tag(static_cast<uint8>(ST_NAT_PORT), uint32{2010}).writeTagToFile(data);
    const QByteArray payload = data.takeBuffer();
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERIDENT, payload.constData(),
                   static_cast<uint32>(payload.size()));

    QTRY_COMPARE_WITH_TIMEOUT(identSpy.count(), 1, 3000);
    QVERIFY(clientSocket.currentServer());
    QCOMPARE(clientSocket.currentServer()->natPort(), uint16{2010});

    serverSide->close();
    clientSocket.close();
}

// ST_NATT_IPV6 (0xA7, ed2k-server#69): only with the token's proof and the server's IPv6
void tst_ServerSocket::serverIdent_nattIPv6_data()
{
    QTest::addColumn<uint32>("bits");
    QTest::addColumn<bool>("proof");
    QTest::addColumn<bool>("address");
    QTest::addColumn<bool>("offered");
    QTest::newRow("offered") << uint32{0x03} << true << true << true;
    QTest::newRow("bit 0x01 clear") << uint32{0x02} << true << true << false;
    QTest::newRow("no proof") << uint32{0x01} << false << true << false;
    QTest::newRow("no address") << uint32{0x01} << true << false << false;
}

void tst_ServerSocket::serverIdent_nattIPv6()
{
    QFETCH(uint32, bits);
    QFETCH(bool, proof);
    QFETCH(bool, address);
    QFETCH(bool, offered);

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    ServerSocket clientSocket;
    QSignalSpy identSpy(&clientSocket, &ServerSocket::serverIdentReceived);
    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    const Address v6 = Address::fromString(QStringLiteral("2a00:1450:4001:801::53"));
    const uint8 hash[16] = {1, 2, 3};
    SafeMemFile data;
    data.writeHash16(hash);
    data.writeUInt32(htonl(0x0A010203));
    data.writeUInt16(4661);
    data.writeUInt32(2 + (proof ? 1 : 0) + (address ? 1 : 0));
    Tag(static_cast<uint8>(ST_NATT_TOKEN), hash).writeTagToFile(data);
    if (proof)
        Tag(static_cast<uint8>(ST_NATT_PROOF), uint32{1}).writeTagToFile(data);
    Tag(static_cast<uint8>(ST_NATT_IPV6), bits).writeTagToFile(data);
    if (address)
        Tag(static_cast<uint8>(CT_MOD_IP_V6), v6.ipv6Bytes().data()).writeTagToFile(data);
    const QByteArray payload = data.takeBuffer();
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERIDENT, payload.constData(),
                   static_cast<uint32>(payload.size()));

    QTRY_COMPARE_WITH_TIMEOUT(identSpy.count(), 1, 3000);
    QVERIFY(clientSocket.currentServer());
    QVERIFY(clientSocket.currentServer()->hasNatToken());
    QCOMPARE(clientSocket.currentServer()->nattIPv6(), offered ? v6 : Address());

    serverSide->close();
    clientSocket.close();
}

// ST_ED3K (0xE3, ed2k-signals.md §3): the server's index node link is kept on the socket's
// server; ServerConnect hands it to ed3k
void tst_ServerSocket::serverIdent_ed3kTagNamesTheIndexNode()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    ServerSocket clientSocket;
    QSignalSpy identSpy(&clientSocket, &ServerSocket::serverIdentReceived);
    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    const QString link = QStringLiteral("ed3k:node?id=00112233445566778899aabbccddeeff&ep=192.0.2.7:4672");
    SafeMemFile data;
    const uint8 hash[16] = {};
    data.writeHash16(hash);
    data.writeUInt32(htonl(0x0A010203));
    data.writeUInt16(4661);
    data.writeUInt32(1);
    Tag(static_cast<uint8>(ST_ED3K), link).writeTagToFile(data);
    const QByteArray payload = data.takeBuffer();
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERIDENT, payload.constData(),
                   static_cast<uint32>(payload.size()));

    QTRY_COMPARE_WITH_TIMEOUT(identSpy.count(), 1, 3000);
    QVERIFY(clientSocket.currentServer());
    QCOMPARE(clientSocket.currentServer()->ed3kLink(), link);
    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Test: OP_SERVERSTATUS processing
// ---------------------------------------------------------------------------

void tst_ServerSocket::processServerStatus()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy statusSpy(&clientSocket, &ServerSocket::serverStatusReceived);
    QVERIFY(statusSpy.isValid());

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // Build OP_SERVERSTATUS: uint32 users, uint32 files
    char payload[8];
    uint32 users = 1000;
    uint32 files = 50000;
    std::memcpy(payload, &users, 4);
    std::memcpy(payload + 4, &files, 4);

    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERSTATUS, payload, 8);

    QTRY_COMPARE_WITH_TIMEOUT(statusSpy.count(), 1, 3000);
    QCOMPARE(statusSpy.first().at(0).toUInt(), users);
    QCOMPARE(statusSpy.first().at(1).toUInt(), files);

    serverSide->close();
    clientSocket.close();
}

void tst_ServerSocket::processServerIdent_keepsTheSessionAddress()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy identSpy(&clientSocket, &ServerSocket::serverIdentReceived);
    QVERIFY(identSpy.isValid());

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // hash16, ip, port, tagCount 0 — the ident claims 10.1.2.3
    char payload[26] = {};
    const uint32 claimed = htonl(0x0A010203);
    std::memcpy(payload + 16, &claimed, 4);
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERIDENT, payload, 26);

    QTRY_COMPARE_WITH_TIMEOUT(identSpy.count(), 1, 3000);
    QVERIFY(clientSocket.currentServer());
    QCOMPARE(clientSocket.currentServer()->ipAddress().toString(), QStringLiteral("127.0.0.1"));

    serverSide->close();
    clientSocket.close();
}

// Non-spec servers send their own IPv6 under 0xAE (CT_MOD_IP_V6) instead of 0xAF
void tst_ServerSocket::processServerIdent_learnsIPv6FromLegacyTag()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy learnedSpy(&clientSocket, &ServerSocket::serverAddressLearned);
    QVERIFY(learnedSpy.isValid());

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    const Address v6 = Address::fromString(QStringLiteral("2001:db8:1:2:3:4:5:6"));
    const QByteArray payload = identWithIPv6Tags({{CT_MOD_IP_V6, v6}});
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERIDENT, payload.constData(),
                   static_cast<uint32>(payload.size()));

    QTRY_COMPARE_WITH_TIMEOUT(learnedSpy.count(), 1, 3000);
    QCOMPARE(learnedSpy.first().at(0).value<Address>(), v6);
    QVERIFY(clientSocket.currentServer());
    QCOMPARE(clientSocket.currentServer()->ipAddress().toString(), QStringLiteral("127.0.0.1"));

    serverSide->close();
    clientSocket.close();
}

void tst_ServerSocket::processServerIdent_specTagWinsOverLegacyTag_data()
{
    QTest::addColumn<bool>("legacyFirst");
    QTest::newRow("0xAE then 0xAF") << true;
    QTest::newRow("0xAF then 0xAE") << false;
}

void tst_ServerSocket::processServerIdent_specTagWinsOverLegacyTag()
{
    QFETCH(bool, legacyFirst);

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy learnedSpy(&clientSocket, &ServerSocket::serverAddressLearned);
    QVERIFY(learnedSpy.isValid());

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    const Address legacy = Address::fromString(QStringLiteral("2001:db8:a:b:c:d:e:f"));
    const Address spec = Address::fromString(QStringLiteral("2001:db8:1:2:3:4:5:6"));
    const QByteArray payload = legacyFirst
        ? identWithIPv6Tags({{CT_MOD_IP_V6, legacy}, {CT_MOD_SVR_IP_V6, spec}})
        : identWithIPv6Tags({{CT_MOD_SVR_IP_V6, spec}, {CT_MOD_IP_V6, legacy}});
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERIDENT, payload.constData(),
                   static_cast<uint32>(payload.size()));

    QTRY_COMPARE_WITH_TIMEOUT(learnedSpy.count(), 1, 3000);
    QCOMPARE(learnedSpy.first().at(0).value<Address>(), spec);

    serverSide->close();
    clientSocket.close();
}

void tst_ServerSocket::shortPacket_doesNotDesyncTheStream()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy statusSpy(&clientSocket, &ServerSocket::serverStatusReceived);
    QSignalSpy failSpy(&clientSocket, &ServerSocket::connectionFailed);

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // a 4-byte status packet (MFC ignores it), then a valid one, in one write
    char payload[8];
    const uint32 users = 7, files = 9;
    std::memcpy(payload, &users, 4);
    std::memcpy(payload + 4, &files, 4);
    QByteArray both;
    const auto append = [&](uint32 len) {
        const uint32 packetLen = len + 1;
        both.append(eMule::testing::byteChar(OP_EDONKEYPROT));
        both.append(reinterpret_cast<const char*>(&packetLen), 4);
        both.append(char(OP_SERVERSTATUS));
        both.append(payload, len);
    };
    append(4);
    append(8);
    serverSide->write(both);
    serverSide->flush();

    QTRY_COMPARE_WITH_TIMEOUT(statusSpy.count(), 1, 3000);
    QCOMPARE(statusSpy.first().at(0).toUInt(), users);
    QCOMPARE(failSpy.count(), 0);

    serverSide->close();
    clientSocket.close();
}

void tst_ServerSocket::shortIdChange_disconnects()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy failSpy(&clientSocket, &ServerSocket::connectionFailed);

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // MFC throws IDS_ERR_BADSERVERREPLY and ends in CS_DISCONNECTED
    const char payload[2] = {};
    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_IDCHANGE, payload, 2);

    QTRY_COMPARE_WITH_TIMEOUT(failSpy.count(), 1, 3000);
    QCOMPARE(clientSocket.connectionState(), ServerConnState::Disconnected);

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Test: OP_REJECT processing
// ---------------------------------------------------------------------------

void tst_ServerSocket::processReject()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket clientSocket;
    QSignalSpy rejectSpy(&clientSocket, &ServerSocket::rejectReceived);
    QVERIFY(rejectSpy.isValid());

    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    writeRawPacket(serverSide, OP_EDONKEYPROT, OP_REJECT, nullptr, 0);

    QTRY_COMPARE_WITH_TIMEOUT(rejectSpy.count(), 1, 3000);

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Test: a literal parked in the dynIP slot must not be resolved
// ---------------------------------------------------------------------------

void tst_ServerSocket::connectTo_literalInDynIPSkipsDns()
{
    // A legacy staticservers.dat line or an [emDynIP:] echo can leave a numeric address
    // in dynIP. Resolving it — QDnsLookup(A, "127.0.0.1") — NXDOMAINs and the server is
    // marked dead, so connectTo() must recognise the literal and dial it directly.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    ServerSocket sock;
    Server srv(uint32{0}, server.serverPort());
    srv.setDynIP(QStringLiteral("127.0.0.1"));

    sock.connectTo(srv);

    QVERIFY(server.waitForNewConnection(5000));
    QVERIFY(sock.connectionState() != ServerConnState::ServerDead);
    QVERIFY(sock.currentServer() != nullptr);
    QCOMPARE(sock.currentServer()->ipAddress(),
             Address::fromString(QStringLiteral("127.0.0.1")));

    sock.close();
}

// ---------------------------------------------------------------------------
// Test: only a failure of the server itself reads as "dead"
// ---------------------------------------------------------------------------

void tst_ServerSocket::socketError_classification_data()
{
    QTest::addColumn<ServerConnState>("current");
    QTest::addColumn<QAbstractSocket::SocketError>("error");
    QTest::addColumn<ServerConnState>("expected");

    using S = ServerConnState;
    using E = QAbstractSocket;
    QTest::newRow("refused") << S::Connecting << E::ConnectionRefusedError << S::ServerDead;
    QTest::newRow("timed out") << S::Connecting << E::SocketTimeoutError << S::ServerDead;
    QTest::newRow("closed while connecting") << S::Connecting << E::RemoteHostClosedError << S::ServerDead;
    QTest::newRow("closed at login") << S::WaitForLogin << E::RemoteHostClosedError << S::ServerFull;
    // The outage cases: none of them may count against the server.
    QTest::newRow("network down") << S::Connecting << E::NetworkError << S::FatalError;
    QTest::newRow("network down at login") << S::WaitForLogin << E::NetworkError << S::FatalError;
    QTest::newRow("bind refused") << S::Connecting << E::SocketAccessError << S::FatalError;
    QTest::newRow("address gone") << S::Connecting << E::SocketAddressNotAvailableError << S::FatalError;
    QTest::newRow("proxy down") << S::Connecting << E::ProxyConnectionRefusedError << S::FatalError;
    QTest::newRow("resolver") << S::Connecting << E::HostNotFoundError << S::Error;
    QTest::newRow("established") << S::Connected << E::NetworkError << S::Disconnected;
}

void tst_ServerSocket::socketError_classification()
{
    QFETCH(ServerConnState, current);
    QFETCH(QAbstractSocket::SocketError, error);
    QFETCH(ServerConnState, expected);
    QCOMPARE(ServerSocket::stateForSocketError(current, error), expected);
}

// Seen live on Darwin: a refused dial came back as NetworkError, text "Connection
// refused" — and was filed as our own network trouble.
void tst_ServerSocket::refusedConnect_reportedAsANetworkErrorStillCounts()
{
    using E = QAbstractSocket;
    const auto refined = [](E::SocketError error, const char* text, bool tcp) {
        return ServerSocket::refinedSocketError(error, QString::fromLatin1(text), tcp);
    };
    QCOMPARE(refined(E::NetworkError, "Connection refused", false), E::ConnectionRefusedError);
    QCOMPARE(ServerSocket::stateForSocketError(
                 ServerConnState::Connecting,
                 refined(E::NetworkError, "Connection refused", false)),
             ServerConnState::ServerDead);

    // Real trouble on our side stays what it is, and so does anything after the
    // TCP connect or under another code.
    QCOMPARE(refined(E::NetworkError, "No route to host", false), E::NetworkError);
    QCOMPARE(refined(E::NetworkError, "Network is unreachable", false), E::NetworkError);
    QCOMPARE(refined(E::NetworkError, "Connection refused", true), E::NetworkError);
    QCOMPARE(refined(E::SocketTimeoutError, "Connection refused", false), E::SocketTimeoutError);
}

void tst_ServerSocket::failure_namesPhaseAndReason_data()
{
    QTest::addColumn<ServerConnState>("current");
    QTest::addColumn<bool>("tcpConnected");
    QTest::addColumn<int>("error");          // kNoError = no socket error
    QTest::addColumn<QString>("phase");
    QTest::addColumn<QString>("reason");

    using S = ServerConnState;
    using E = QAbstractSocket;
    constexpr int kNoError = 1000;   // -1 is UnknownSocketError
    const auto row = [](const char* name, S state, bool tcp, int error,
                        const char* phase, const char* reason) {
        QTest::newRow(name) << state << tcp << error
                            << QString::fromLatin1(phase) << QString::fromLatin1(reason);
    };
    row("refused", S::Connecting, false, E::ConnectionRefusedError, "connect", "connection-refused");
    row("timed out", S::Connecting, false, E::SocketTimeoutError, "connect", "timeout-unreachable");
    row("closed in obfuscation", S::Connecting, true, E::RemoteHostClosedError,
        "handshake", "protocol-rejection");
    row("closed at login", S::WaitForLogin, true, E::RemoteHostClosedError,
        "handshake", "protocol-rejection");
    row("garbage at login", S::WaitForLogin, true, kNoError, "handshake", "protocol-rejection");
    row("bind refused", S::Connecting, false, E::SocketAccessError,
        "socket-setup", "local-bind-interface");
    row("network down", S::Connecting, false, E::NetworkError,
        "socket-setup", "local-bind-interface");
    row("network down at login", S::WaitForLogin, true, E::NetworkError,
        "handshake", "local-bind-interface");
    row("resolver", S::Connecting, false, E::HostNotFoundError, "resolve", "dns-resolution");
    row("unknown", S::Connecting, false, E::UnknownSocketError, "connect", "transport-other");
    row("lost session", S::Connected, true, E::RemoteHostClosedError,
        "established", "established-disconnect");
}

void tst_ServerSocket::failure_namesPhaseAndReason()
{
    QFETCH(ServerConnState, current);
    QFETCH(bool, tcpConnected);
    QFETCH(int, error);
    QFETCH(QString, phase);
    QFETCH(QString, reason);

    const std::optional<QAbstractSocket::SocketError> socketError =
        error == 1000 ? std::nullopt
                  : std::optional(static_cast<QAbstractSocket::SocketError>(error));
    const ServerFailure failure = ServerSocket::failureFor(current, tcpConnected, socketError);
    QCOMPARE(QString(failure.phaseName()), phase);
    QCOMPARE(QString(failure.reasonName()), reason);
}

void tst_ServerSocket::socketError_reportsOnceThroughBothEntryPoints_data()
{
    QTest::addColumn<QAbstractSocket::SocketError>("error");
    QTest::addColumn<ServerConnState>("expected");
    QTest::newRow("network down") << QAbstractSocket::NetworkError << ServerConnState::FatalError;
    QTest::newRow("refused") << QAbstractSocket::ConnectionRefusedError << ServerConnState::ServerDead;
}

void tst_ServerSocket::socketError_reportsOnceThroughBothEntryPoints()
{
    QFETCH(QAbstractSocket::SocketError, error);
    QFETCH(ServerConnState, expected);

    // A listener that never accepts keeps the socket in Connecting.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    server.pauseAccepting();

    ServerSocket sock;
    Server srv(uint32{0}, server.serverPort());
    srv.setDynIP(QStringLiteral("127.0.0.1"));
    sock.connectTo(srv);
    QCOMPARE(sock.connectionState(), ServerConnState::Connecting);

    QSignalSpy failed(&sock, &ServerSocket::connectionFailed);
    emit sock.errorOccurred(error);   // reaches EMSocket's slot, then ServerSocket's

    QCOMPARE(failed.count(), 1);
    QCOMPARE(failed.first().first().value<ServerConnState>(), expected);
    QCOMPARE(sock.connectionState(), expected);
    sock.abort();
}

QTEST_MAIN(tst_ServerSocket)
// ---------------------------------------------------------------------------
// OFFERFILES v1 (#185): the post-login OP_SERVERIDENT advertisement
// ---------------------------------------------------------------------------

namespace {

/// The five tags of a valid advertisement: soft 10000, hard 20000, batch 200, 500 ms.
QList<Tag> offerV1Tags(uint32 batch = 200, uint32 intervalMs = 500, uint32 hard = 20000)
{
    return {Tag(static_cast<uint8>(ST_SOFTFILES), uint32{10000}),
            Tag(static_cast<uint8>(ST_HARDFILES), hard),
            Tag(QByteArray(OFFERFILES_TAG_VERSION), OFFERFILES_V1_VERSION),
            Tag(QByteArray(OFFERFILES_TAG_BATCH_MAX), batch),
            Tag(QByteArray(OFFERFILES_TAG_MIN_INTERVAL), intervalMs)};
}

/// Feed one OP_SERVERIDENT per entry of @p idents to a fresh connection and return what
/// the session's copy of the server holds afterwards.
std::optional<Server::OfferFilesV1> offerV1AfterIdents(const QList<QList<Tag>>& idents)
{
    QTcpServer server;
    if (!server.listen(QHostAddress::LocalHost, 0))
        return std::nullopt;
    ServerSocket clientSocket;
    QSignalSpy identSpy(&clientSocket, &ServerSocket::serverIdentReceived);
    Server srv(htonl(0x7F000001), server.serverPort());
    clientSocket.connectTo(srv);
    if (!server.waitForNewConnection(5000))
        return std::nullopt;
    auto* serverSide = server.nextPendingConnection();
    if (!serverSide || !clientSocket.waitForConnected(5000))
        return std::nullopt;

    for (const QList<Tag>& tags : idents) {
        SafeMemFile data;
        const uint8 hash[16] = {};
        data.writeHash16(hash);
        data.writeUInt32(htonl(0x0A010203));
        data.writeUInt16(4661);
        data.writeUInt32(static_cast<uint32>(tags.size()));
        for (const Tag& t : tags)
            t.writeTagToFile(data);
        const QByteArray payload = data.takeBuffer();
        writeRawPacket(serverSide, OP_EDONKEYPROT, OP_SERVERIDENT, payload.constData(),
                       static_cast<uint32>(payload.size()));
    }
    for (int i = 0; i < 300 && identSpy.count() < idents.size(); ++i)
        QTest::qWait(10);
    if (identSpy.count() < idents.size())
        return std::nullopt;
    std::optional<Server::OfferFilesV1> out;
    if (clientSocket.currentServer())
        out = clientSocket.currentServer()->offerFilesV1();
    serverSide->close();
    clientSocket.close();
    return out;
}

} // namespace

void tst_ServerSocket::serverIdent_offerFilesV1AllOrNothing()
{
    const auto valid = offerV1AfterIdents({offerV1Tags()});
    QVERIFY(valid.has_value());
    QCOMPARE(valid->softFiles, 10000u);
    QCOMPARE(valid->hardFiles, 20000u);
    QCOMPARE(valid->batchMax, 200u);
    QCOMPARE(valid->minIntervalMs, 500u);

    // A legacy ident: nothing.
    QVERIFY(!offerV1AfterIdents({{Tag(static_cast<uint8>(ST_NAT_PORT), uint32{2010})}}).has_value());

    // Missing one field.
    QList<Tag> missing = offerV1Tags();
    missing.removeLast();
    QVERIFY(!offerV1AfterIdents({missing}).has_value());

    // A field twice.
    QList<Tag> duplicate = offerV1Tags();
    duplicate.append(Tag(QByteArray(OFFERFILES_TAG_BATCH_MAX), uint32{100}));
    QVERIFY(!offerV1AfterIdents({duplicate}).has_value());

    // Wrong type: the batch as a string.
    QList<Tag> wrongType = offerV1Tags();
    wrongType[3] = Tag(QByteArray(OFFERFILES_TAG_BATCH_MAX), QStringLiteral("200"));
    QVERIFY(!offerV1AfterIdents({wrongType}).has_value());

    // Inconsistent: hard not above the batch, interval 0, another version.
    QVERIFY(!offerV1AfterIdents({offerV1Tags(200, 500, 200)}).has_value());
    QVERIFY(!offerV1AfterIdents({offerV1Tags(200, 0)}).has_value());
    QList<Tag> v2 = offerV1Tags();
    v2[2] = Tag(QByteArray(OFFERFILES_TAG_VERSION), uint32{2});
    QVERIFY(!offerV1AfterIdents({v2}).has_value());
}

void tst_ServerSocket::serverIdent_offerFilesV1FirstAdvertisementBinds()
{
    // A later ident, without the tags (the OP_GETSERVERLIST answer) or with others,
    // changes nothing.
    const auto kept = offerV1AfterIdents({offerV1Tags(200, 500), {}, offerV1Tags(50, 2000)});
    QVERIFY(kept.has_value());
    QCOMPARE(kept->batchMax, 200u);
    QCOMPARE(kept->minIntervalMs, 500u);

    // A late advertisement still binds (aMule docs/ED2K_EXTENSIONS.md).
    const auto late = offerV1AfterIdents({{}, offerV1Tags(100, 750)});
    QVERIFY(late.has_value());
    QCOMPARE(late->batchMax, 100u);
}

// ---------------------------------------------------------------------------
// IPv6 LowID callback (ed2k-server#62, eNode-go#2)
// ---------------------------------------------------------------------------

namespace {
/// Connected client socket and the fake server's end of it.
struct IdentRig {
    QTcpServer server;
    ServerSocket client;
    QTcpSocket* serverSide = nullptr;

    bool open()
    {
        if (!server.listen(QHostAddress::LocalHost, 0))
            return false;
        Server srv(htonl(0x7F000001), server.serverPort());
        client.connectTo(srv);
        if (!server.waitForNewConnection(5000))
            return false;
        serverSide = server.nextPendingConnection();
        return serverSide && client.waitForConnected(5000);
    }
};
} // namespace

void tst_ServerSocket::serverIdent_ipv6CallbackOfferOptsIn_data()
{
    QTest::addColumn<int>("tagValue");   // -1: no ST_IPV6_CALLBACK tag
    QTest::addColumn<bool>("offered");
    QTest::newRow("bit 0 offers, opt in") << 1 << true;
    QTest::newRow("other bits only") << 2 << false;
    QTest::newRow("no tag") << -1 << false;
}

// ST_IPV6_CALLBACK bit 0 marks the server's copy and answers with OP_IPV6_CALLBACK_OPTIN
// <0x01>; without it nothing is sent and the copy says not offered.
void tst_ServerSocket::serverIdent_ipv6CallbackOfferOptsIn()
{
    QFETCH(int, tagValue);
    QFETCH(bool, offered);

    IdentRig rig;
    QVERIFY(rig.open());
    QSignalSpy identSpy(&rig.client, &ServerSocket::serverIdentReceived);

    SafeMemFile data;
    const uint8 hash[16] = {};
    data.writeHash16(hash);
    data.writeUInt32(htonl(0x0A010203));
    data.writeUInt16(4661);
    data.writeUInt32(tagValue < 0 ? 0 : 1);
    if (tagValue >= 0)
        Tag(static_cast<uint8>(ST_IPV6_CALLBACK), static_cast<uint32>(tagValue)).writeTagToFile(data);
    const QByteArray payload = data.takeBuffer();
    writeRawPacket(rig.serverSide, OP_EDONKEYPROT, OP_SERVERIDENT, payload.constData(),
                   static_cast<uint32>(payload.size()));

    QTRY_COMPARE_WITH_TIMEOUT(identSpy.count(), 1, 3000);
    QVERIFY(rig.client.currentServer());
    QCOMPARE(rig.client.currentServer()->ipv6CallbackOffered(), offered);

    // <prot E3><len 2 LE as uint32><opcode 0x65><features 0x01>
    const QByteArray optIn = QByteArray::fromHex("e3020000006501");
    QByteArray sent;
    QTest::qWait(300);
    while (rig.serverSide->bytesAvailable() > 0 || rig.serverSide->waitForReadyRead(100))
        sent += rig.serverSide->readAll();
    qDebug() << "input: ST_IPV6_CALLBACK" << tagValue << "output: offered"
             << rig.client.currentServer()->ipv6CallbackOffered() << "sent" << sent.toHex(' ');
    QCOMPARE(sent.contains(optIn), offered);

    rig.serverSide->close();
    rig.client.close();
}

// The 5-byte OP_CALLBACK_FAIL names the target and the reason; the empty one stays the
// classic failure. OP_CALLBACKREQUESTED_IPV6 hands the 17-byte crypt trailer on.
void tst_ServerSocket::ipv6Callback_failAndRequestedForms()
{
    IdentRig rig;
    QVERIFY(rig.open());

    int classic = 0;
    QList<std::pair<uint32, uint8>> refused;
    QList<std::pair<Endpoint, uint32>> requested;
    QByteArray trailer;
    connect(&rig.client, &ServerSocket::callbackFailed, this, [&] { ++classic; });
    connect(&rig.client, &ServerSocket::callbackRefused, this,
            [&](uint32 id, uint8 reason) { refused.append({id, reason}); });
    connect(&rig.client, &ServerSocket::callbackRequestedIPv6, this,
            [&](const Endpoint& ep, const uint8* crypt, uint32 size) {
                requested.append({ep, size});
                if (crypt)
                    trailer = QByteArray(reinterpret_cast<const char*>(crypt), static_cast<qsizetype>(size));
            });

    writeRawPacket(rig.serverSide, OP_EDONKEYPROT, OP_CALLBACK_FAIL, nullptr, 0);
    const char fail[5] = {0x56, 0x34, 0x12, 0x00, IPV6CB_REFUSED_NOT_OPTED_IN};
    writeRawPacket(rig.serverSide, OP_EDONKEYPROT, OP_CALLBACK_FAIL, fail, 5);

    // never dialled: loopback, LAN, port 0
    for (const auto& bad : {std::pair{"::1", "3612"}, {"fd00::1", "3612"}, {"fe80::1", "3612"}, {"2a01:4f8::1", "0000"}}) {
        const Address a = Address::fromString(QString::fromLatin1(bad.first));
        QByteArray p(reinterpret_cast<const char*>(a.ipv6Bytes().data()), 16);
        p += QByteArray::fromHex(bad.second);
        writeRawPacket(rig.serverSide, OP_EDONKEYPROT, OP_CALLBACKREQUESTED_IPV6, p.constData(), 18);
    }

    const Address v6 = Address::fromString(QStringLiteral("2a01:4f8::1234"));
    QByteArray cb(reinterpret_cast<const char*>(v6.ipv6Bytes().data()), 16);
    cb += QByteArray::fromHex("3612");                       // port 4662, LE
    writeRawPacket(rig.serverSide, OP_EDONKEYPROT, OP_CALLBACKREQUESTED_IPV6, cb.constData(), 18);
    const QByteArray crypt = QByteArray(1, '\x03') + QByteArray(16, '\xab');
    cb += crypt;                                              // crypt options + user hash
    writeRawPacket(rig.serverSide, OP_EDONKEYPROT, OP_CALLBACKREQUESTED_IPV6, cb.constData(), 35);

    QTRY_COMPARE_WITH_TIMEOUT(requested.size(), 2, 3000);
    qDebug() << "input: empty 0x36, 5-byte 0x36, 18- and 35-byte 0x26; output: classic" << classic
             << "refused" << refused.size() << "trailer" << trailer.toHex(' ');
    QCOMPARE(classic, 1);
    QCOMPARE(refused.size(), 1);
    QCOMPARE(refused.at(0).first, 0x123456u);
    QCOMPARE(refused.at(0).second, uint8{IPV6CB_REFUSED_NOT_OPTED_IN});
    QCOMPARE(requested.at(0).first, Endpoint(v6, 4662));
    QCOMPARE(requested.at(0).second, 0u);
    QCOMPARE(requested.at(1).second, 17u);
    QCOMPARE(trailer, crypt);

    rig.serverSide->close();
    rig.client.close();
}

#include "tst_ServerSocket.moc"

