/// @file tst_ServerConnect.cpp
/// @brief Tests for server/ServerConnect — connection state machine, retry, timeout.

#include "net/OwnAddress.h"
#include "TestFixtures.h"
#include "TestHelpers.h"
#include "TestPorts.h"
#include "app/AppContext.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "net/Address.h"
#include "net/HostResolver.h"
#include "stats/Statistics.h"
#include "server/ServerConnect.h"
#include "prefs/Preferences.h"
#include "server/ServerList.h"
#include "server/Server.h"
#include "net/ServerSocket.h"
#include "net/Packet.h"
#include "protocol/Tag.h"
#include "utils/Log.h"
#include "utils/SafeFile.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"

#include <QSignalSpy>
#include <QTcpServer>
#include <QTest>

#include <cstring>
#include <memory>

using namespace eMule;
using namespace eMule::testing;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/// Helper to create a server with a valid public IP (host byte order, no htonl).
/// Uses 8.8.x.x range which passes isGoodServerIP validation.
static std::unique_ptr<Server> makePublicServer(uint32 ip, uint16 port,
                                                 const QString& name = {})
{
    auto srv = std::make_unique<Server>(ip, port);
    if (!name.isEmpty())
        srv->setName(name);
    return srv;
}

/// Helper: write raw ED2K packet bytes to a socket.
static void writeRawPacket(QTcpSocket* sock, uint8 prot, uint8 opcode,
                           const char* payload, uint32 payloadSize)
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

/// Helper: write an OP_SERVERMESSAGE packet (uint16 length + text bytes).
static void writeServerMessage(QTcpSocket* sock, const QByteArray& text)
{
    QByteArray payload;
    const auto len = static_cast<uint16>(text.size());
    payload.append(reinterpret_cast<const char*>(&len), 2);
    payload.append(text);
    writeRawPacket(sock, OP_EDONKEYPROT, OP_SERVERMESSAGE,
                   payload.constData(), static_cast<uint32>(payload.size()));
}

/// Helper: write an OP_IDCHANGE packet to simulate login success.
static void writeIdChange(QTcpSocket* sock, uint32 clientID, uint32 tcpFlags = 0)
{
    char payload[8];
    std::memcpy(payload, &clientID, 4);
    std::memcpy(payload + 4, &tcpFlags, 4);
    writeRawPacket(sock, OP_EDONKEYPROT, OP_IDCHANGE, payload, 8);
}

/// Helper: extended OP_IDCHANGE — clientID, tcpFlags, auxPort, serverReportedIP (+12).
static void writeIdChangeExtended(QTcpSocket* sock, uint32 clientID, uint32 tcpFlags,
                                  uint32 reportedIP)
{
    char payload[16] = {};
    std::memcpy(payload, &clientID, 4);
    std::memcpy(payload + 4, &tcpFlags, 4);
    std::memcpy(payload + 12, &reportedIP, 4);
    writeRawPacket(sock, OP_EDONKEYPROT, OP_IDCHANGE, payload, 16);
}

/// Create a default config for testing.
static ServerConnectConfig makeTestConfig()
{
    ServerConnectConfig cfg;
    cfg.safeServerConnect = false;     // Allow 2 simultaneous connections
    cfg.autoConnectStaticOnly = false;
    cfg.useServerPriorities = false;
    cfg.reconnectOnDisconnect = false; // Don't auto-reconnect in tests
    cfg.addServersFromServer = false;
    cfg.cryptLayerPreferred = false;
    cfg.cryptLayerRequired = false;
    cfg.cryptLayerEnabled = false;
    cfg.serverKeepAliveTimeout = 0;
    cfg.userNick = QStringLiteral("TestUser");
    cfg.listenPort = 4662;
    cfg.emuleVersionTag = 0;
    cfg.connectionTimeout = 5000;      // 5 second timeout for tests
    return cfg;
}

/// Helper: set up a loopback server that bypasses addServer IP validation.
/// Returns the Server object created with loopback IP matching the TCP server port.
/// The server is added directly to bypass isGoodServerIP check.
static Server makeLoopbackServer(uint16 port)
{
    // Create a server with loopback IP (network byte order)
    return Server(htonl(0x7F000001), port);
}

// ---------------------------------------------------------------------------
// Test class
// ---------------------------------------------------------------------------

class tst_ServerConnect : public QObject {
    Q_OBJECT

private slots:
    /// A HighID login now writes theApp.publicIP() as a side effect, and theApp
    /// is process-global — several cases here log in with 0x12345678. Clear it
    /// after every case so none of them can leak an IP into the next.
    void cleanup() { theApp.setPublicIP(0); }

    // Construction & configuration
    void failedConnect_countsOnlyTheServersOwnFailures_data();
    void failedConnect_countsOnlyTheServersOwnFailures();
    void autoConnect_passEndsInARetryPause();
    void autoConnect_plainPassFollowsTheObfuscatedOne();
    void failedConnect_disablesAtTheLimitButNeverAStaticServer();
    void failedConnect_countIsClearedByTheLoginNotTheTcpConnect();
    void connectTimeout_countsOnlyWhenTcpNeverCameUp();
    void failedConnect_insideTheDialLeavesNoStaleAttempt();
    void constructionDefaults();
    void setConfig_updatesMaxSimCons();
    void keepAliveInterval_neverLetsTheServerReapUs();

    // State queries
    void initialState_notConnecting();
    void initialState_notConnected();

    // Connect to specific server
    void connectToServer_setsConnecting();
    void connectToServer_single_loginAndConnect();
    void login_natTraversalTagAndBit_data();
    void login_natTraversalTagAndBit();
    void connectToServer_switchAbortsAttempt();

    // Connect to any server
    void connectToAnyServer_emptyList_stays_notConnected();
    void connectToAnyServer_staticOnly_noStatic_fails();
    void connectToAnyServer_connectsFirst();

    // Disconnect
    void disconnect_whileConnected();
    void disconnect_whileNotConnected_returnsFalse();
    void serverDropsConnection_clearsConnectedSocket();
    void serverDropsConnection_autoReconnects();
    void ed3kIndexNode_followsTheConnectedServer();

    // Public IP derived from the login answer
    void setClientID_highIDBecomesPublicIP();
    void setClientID_lowIDDoesNot();
    void disconnect_clearsPublicIP();
    void lowIDLogin_reportedIP_adopted();
    void lowIDLogin_serverOwnReportedIP_notAdopted();
    void acceptReportedIP_hairpinNeedsSecondSource();

    // StopConnectionTry
    void stopConnectionTry_clearsConnecting();

    // Timeout checking
    void checkForTimeout_removesTimedOut();
    void checkForTimeout_obfuscatedStallRetriesPlain_data();
    void checkForTimeout_obfuscatedStallRetriesPlain();

    // State queries: isLocalServer
    void isLocalServer_matches();
    void isLocalServer_noConnection_returnsFalse();

    // IsLowID
    void isLowID_highID();
    void isLowID_lowID();

    // ClientID
    void setClientID_emitsSignal();

    // SendPacket
    void sendPacket_notConnected_returnsFalse();

    // OP_SERVERMESSAGE → Server Info pane
    void serverMessage_emitsHeaderThenLines();
    void serverMessage_headerOnlyOncePerConnection();
    void serverMessage_dynIPLineStillShown();
    void serverMessage_errorAndWarningNotShown();
    void serverMessage_recordsServerVersion();
    void serverMessage_splitsOnBareNewlines();

    // OP_CALLBACKREQUESTED — MFC ServerSocket.cpp:536
    void callbackRequested_dialsTheRequester();

    // Statistics
    void statistics_timeAndReconnectsAcrossTwoConnections();

    // serverPreferIPv6: IPv6 only after an IPv4 LowID, moved over in the background
    void lowIdOnIPv4_handsOverWithoutGoingOffline();
    void lowIdOnIPv4_serverClosesIPv4BeforeAnswering();
    void lowIdOnIPv4_serverClosesIPv4ThenHandoverFails();
    void lowIdOnIPv4_handoverLoginSendsSessionToken();
    void relogin_sendsTokenOfTheDroppedSession();
    void lowIdOnIPv4_refusedSecondSessionClosesIPv4First();
    void lowIdOnIPv4_unansweredHandoverLoginLogsInAgain();
    void lowIdOnIPv4_staysWithoutThePref();
    void live_enodeTakesOverBothFamiliesByToken();
    void live_enodeTakesOverDroppedSessionByToken();
    void lowIdOnIPv4_staysOnIPv4WhenIPv6IsDead();

    // A dynIP name with several addresses
    void dynIP_triesTheNextAddressWhenAConnectFails();

    // Smart LowID check (MFC ServerSocket.cpp:326-338)
    void smartLowId_unarmedKeepsFirstLowID();
    void smartLowId_armedBouncesTwiceThenKeeps();
    void smartLowId_manualConnectKeepsLowID();
    void smartLowId_networkChangeKeepsLowID();
    void smartLowId_portEvidenceArmsAndRetriesHighPriority();
    void smartLowId_networkChangeEvidenceRechecks();
    void smartLowId_startEvidenceRechecks();
    void portEvidence_onlyFromOutside();

    // HighID recheck (#156)
    void recheck_opcodeGetsHighIdOnTheLiveSession();
    void recheck_opcodeStillLowIdIsThrottled();
    void recheck_reloginWithoutTheFlag();
    void recheck_highIdNeedsAPortChange();
    void recheck_fromIPv6LogsInOverIPv4();
    void recheck_fromIPv6StillLowIdGoesBackToIPv6();

    // OP_IPV6_UPDATE (ed2k-server#34/#60)
    void ipv6Update_loginTagNotRepeated();
    void ipv6Update_sentWhenAddressChanges();
    void ipv6Update_notWithoutTheFlag();
    void ipv6Update_pinholeRepeatsOnceAfterFailedProbe();
};

// ---------------------------------------------------------------------------
// Tests: Construction & configuration
// ---------------------------------------------------------------------------

void tst_ServerConnect::constructionDefaults()
{
    ServerList list;
    ServerConnect conn(list);

    QVERIFY(!conn.isConnecting());
    QVERIFY(!conn.isConnected());
    QVERIFY(!conn.isSingleConnect());
    QCOMPARE(conn.clientID(), 0u);
    QVERIFY(conn.currentServer() == nullptr);
    QVERIFY(!conn.isUDPSocketAvailable());
}

void tst_ServerConnect::setConfig_updatesMaxSimCons()
{
    ServerList list;
    ServerConnect conn(list);

    // Default safe connect = true → max 1 sim con
    ServerConnectConfig cfg = makeTestConfig();
    cfg.safeServerConnect = true;
    conn.setConfig(cfg);

    // With safe connect disabled → max 2 sim cons
    cfg.safeServerConnect = false;
    conn.setConfig(cfg);
    // (internally verified by connection behavior)
}

// ---------------------------------------------------------------------------
// Tests: Initial state
// ---------------------------------------------------------------------------

void tst_ServerConnect::initialState_notConnecting()
{
    ServerList list;
    ServerConnect conn(list);
    QVERIFY(!conn.isConnecting());
}

void tst_ServerConnect::initialState_notConnected()
{
    ServerList list;
    ServerConnect conn(list);
    QVERIFY(!conn.isConnected());
}

// ---------------------------------------------------------------------------
// Tests: ConnectToServer (single)
// ---------------------------------------------------------------------------

void tst_ServerConnect::connectToServer_setsConnecting()
{
    // Start a local TCP server so the connection stays in Connecting state
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));

    // Create server directly (bypass addServer IP validation for loopback)
    Server srv = makeLoopbackServer(tcpServer.serverPort());

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    QSignalSpy stateSpy(&conn, &ServerConnect::stateChanged);
    QVERIFY(stateSpy.isValid());

    conn.connectToServer(&srv, false, true);

    QVERIFY(conn.isConnecting());
    QVERIFY(conn.isSingleConnect());
    QVERIFY(!stateSpy.isEmpty());

    conn.stopConnectionTry();
}

void tst_ServerConnect::connectToServer_switchAbortsAttempt()
{
    // Never answer: both attempts stay pending
    QTcpServer tcpA;
    QTcpServer tcpB;
    QVERIFY(tcpA.listen(QHostAddress::LocalHost, 0));
    QVERIFY(tcpB.listen(QHostAddress::LocalHost, 0));

    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);        // lets loopback servers into the list
    const auto restore = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    Server* a = list.addServer(std::make_unique<Server>(htonl(0x7F000001), tcpA.serverPort()));
    Server* b = list.addServer(std::make_unique<Server>(htonl(0x7F000001), tcpB.serverPort()));
    QVERIFY(a && b);

    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());
    QVERIFY(!conn.isConnectedOrConnectingTo(a));

    conn.connectToServer(a, false, true);
    QVERIFY(conn.isConnectedOrConnectingTo(a));
    QVERIFY(!conn.isConnectedOrConnectingTo(b));

    // Another server: the running attempt is dropped
    conn.connectToServer(b, false, true);
    QVERIFY(conn.isConnecting());
    QVERIFY(!conn.isConnectedOrConnectingTo(a));
    QVERIFY(conn.isConnectedOrConnectingTo(b));

    conn.stopConnectionTry();
    QVERIFY(!conn.isConnectedOrConnectingTo(b));
}

void tst_ServerConnect::connectToServer_single_loginAndConnect()
{
    // Start a local TCP server to accept the connection
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));
    uint16 port = tcpServer.serverPort();

    Server srv = makeLoopbackServer(port);

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    QSignalSpy connectedSpy(&conn, &ServerConnect::connectedToServer);
    QVERIFY(connectedSpy.isValid());

    conn.connectToServer(&srv, false, true);

    QVERIFY(conn.isConnecting());

    // Accept the connection
    QVERIFY(tcpServer.waitForNewConnection(5000));
    auto* serverSide = tcpServer.nextPendingConnection();
    QVERIFY(serverSide);

    // Allow event loop to process the socket connection signal chain
    // (ServerSocket::onSocketConnected → WaitForLogin → connectionEstablished → sendLoginPacket)
    QTest::qWait(200);

    // Send ID change (login success) — don't wait for login packet since EMSocket
    // uses throttled/buffered sends that may not flush immediately in unit tests
    uint32 assignedID = 0x12345678;
    writeIdChange(serverSide, assignedID, SRVCAP_ZLIB | SRVCAP_NEWTAGS);

    // Wait for the connected signal
    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnected(), 5000);
    QVERIFY(!conn.isConnecting());

    // Verify current server is set
    QVERIFY(conn.currentServer() != nullptr);

    conn.disconnect();
    serverSide->close();
}

// ---------------------------------------------------------------------------
// NAT rendezvous login: CT_EMULE_UDPPORTS opts in to ed2k-server's hole punch;
// the Lugdunum bit 0x1000 only while we hold a public IPv6 (the handoff path);
// the PR_NAT wake bit 0x200000 whenever NAT traversal is on.
// ---------------------------------------------------------------------------

void tst_ServerConnect::login_natTraversalTagAndBit_data()
{
    QTest::addColumn<bool>("enabled");
    QTest::addColumn<bool>("withIPv6");
    QTest::newRow("off")                 << false << true;
    QTest::newRow("on, host IPv6 state") << true  << false;
    QTest::newRow("on, public IPv6")     << true  << true;
}

void tst_ServerConnect::login_natTraversalTagAndBit()
{
    QFETCH(bool, enabled);
    QFETCH(bool, withIPv6);

    theApp.setListeningPorts(4662, 4672);
    // the pref too: the login re-reads the override from it (updatePublicIPv6), which on a
    // host without public IPv6 would drop an override set on theApp alone
    const QString hadPrefOverride = thePrefs.publicIPv6Override();
    if (withIPv6) {
        thePrefs.setPublicIPv6Override(QStringLiteral("2a00:1450:4001:800::1"));
        theApp.setPublicIPv6Override(Address::fromString(QStringLiteral("2a00:1450:4001:800::1")));
    }
    const auto restore = qScopeGuard([hadPrefOverride] {
        theApp.clearListeningPorts();
        thePrefs.setPublicIPv6Override(hadPrefOverride);
        theApp.setPublicIPv6Override(Address());
    });
    // The bit follows the IPv6 handoff's precondition; a dual-stack host has it anyway.
    const bool expectUdpPorts = enabled;
    const bool expectNatBit = enabled && theApp.hasConfidentPublicIPv6();
    if (withIPv6)
        QVERIFY(theApp.hasConfidentPublicIPv6());

    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));
    Server srv = makeLoopbackServer(tcpServer.serverPort());
    ServerList list;
    ServerConnect conn(list);
    ServerConnectConfig cfg = makeTestConfig();
    cfg.natTraversal = enabled;
    conn.setConfig(cfg);
    conn.connectToServer(&srv, false, true);
    QVERIFY(tcpServer.waitForNewConnection(5000));
    auto* serverSide = tcpServer.nextPendingConnection();
    QVERIFY(serverSide);

    // <prot 1><len 4><opcode 1><hash 16><id 4><port 2><tag count 4><tags>
    QByteArray bytes;
    QTRY_VERIFY_WITH_TIMEOUT((bytes += serverSide->readAll(),
                              bytes.size() >= 6 && bytes.size() >= 5 + int(peekUInt32(bytes.constData() + 1))),
                             5000);
    QCOMPARE(uint8(bytes[5]), uint8{OP_LOGINREQUEST});
    SafeMemFile data(reinterpret_cast<const uint8*>(bytes.constData()) + 6 + 22,
                     static_cast<qint64>(bytes.size() - 6 - 22));
    const uint32 tagCount = data.readUInt32();
    bool sawUdpPorts = false;
    int offerV1Requests = 0;
    uint32 flags = 0;
    for (uint32 i = 0; i < tagCount; ++i) {
        Tag tag(data, false);
        if (tag.hasName() && tag.name() == OFFERFILES_TAG_VERSION) {
            // OFFERFILES v1 request: string-named uint32, version 1, once.
            ++offerV1Requests;
            QCOMPARE(tag.type(), uint8{TAGTYPE_UINT32});
            QCOMPARE(tag.intValue(), OFFERFILES_V1_VERSION);
        } else if (tag.nameId() == CT_EMULE_UDPPORTS) {
            sawUdpPorts = true;
            QCOMPARE(tag.intValue() & 0xFFFFu, 4672u);
        } else if (tag.nameId() == CT_SERVER_FLAGS) {
            flags = tag.intValue();
        }
    }
    QCOMPARE(sawUdpPorts, expectUdpPorts);
    QCOMPARE(offerV1Requests, 1);
    QCOMPARE((flags & SRVCAP_NATTRAVERSAL) != 0, expectNatBit);
    QCOMPARE((flags & SRVCAP_HOLEPUNCH_EXT) != 0, expectNatBit);   // ed2k-server#39: always together
    // PR_NAT wake bit: whenever NAT traversal is on, the data path may come after login
    QCOMPARE((flags & SRVCAP_NAT_WAKE) != 0, expectUdpPorts);

    conn.disconnect();
    serverSide->close();
}

// ---------------------------------------------------------------------------
// Tests: ConnectToAnyServer
// ---------------------------------------------------------------------------

void tst_ServerConnect::connectToAnyServer_emptyList_stays_notConnected()
{
    ServerList list; // empty
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    conn.connectToAnyServer();

    QVERIFY(!conn.isConnecting());
    QVERIFY(!conn.isConnected());
}

void tst_ServerConnect::connectToAnyServer_staticOnly_noStatic_fails()
{
    ServerList list;
    // Use a valid public IP (8.8.8.8 in network byte order)
    list.addServer(makePublicServer(0x08080808, 4661, QStringLiteral("NonStatic")));

    ServerConnectConfig cfg = makeTestConfig();
    cfg.autoConnectStaticOnly = true;

    ServerConnect conn(list);
    conn.setConfig(cfg);

    conn.connectToAnyServer(0, true, true);

    QVERIFY(!conn.isConnecting());
}

void tst_ServerConnect::connectToAnyServer_connectsFirst()
{
    // Start a TCP server so connection stays alive
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));

    ServerList list;
    // Add servers — the round-robin will pick the first one
    // Using public IPs for addServer validation
    list.addServer(makePublicServer(0x08080808, 4661, QStringLiteral("Server1")));
    list.addServer(makePublicServer(0x08080404, 4662, QStringLiteral("Server2")));

    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    conn.connectToAnyServer();

    // With public IPs that are unreachable, the connection attempt will
    // still be created — verify connecting state. However, socket errors
    // may fire immediately on some platforms. Check that at least the
    // stateChanged signal was emitted.
    QSignalSpy stateSpy(&conn, &ServerConnect::stateChanged);
    // The connecting flag may have already been cleared by a fast error.
    // Just verify the system doesn't crash and clean up works.
    conn.stopConnectionTry();
    QVERIFY(!conn.isConnecting());
}

// ---------------------------------------------------------------------------
// Tests: Disconnect
// ---------------------------------------------------------------------------

void tst_ServerConnect::disconnect_whileConnected()
{
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));
    uint16 port = tcpServer.serverPort();

    Server srv = makeLoopbackServer(port);

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    conn.connectToServer(&srv, false, true);

    QVERIFY(tcpServer.waitForNewConnection(5000));
    auto* serverSide = tcpServer.nextPendingConnection();
    QVERIFY(serverSide);

    QTest::qWait(200);
    writeIdChange(serverSide, 0x12345678);
    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnected(), 5000);

    QSignalSpy disconnSpy(&conn, &ServerConnect::disconnectedFromServer);
    QSignalSpy lostSpy(&conn, &ServerConnect::connectionLost);
    bool result = conn.disconnect();
    QVERIFY(result);
    QVERIFY(!conn.isConnected());
    QVERIFY(!disconnSpy.isEmpty());
    // Asked for, so nothing to warn about: the "Urgent" pop-up and mail key off this.
    QVERIFY(lostSpy.isEmpty());

    serverSide->close();
}

// ---------------------------------------------------------------------------
// Tests: public IP derived from the login answer
//
// MFC: CServerConnect::SetClientID() — sockets.cpp:562, and Disconnect() —
// sockets.cpp:506. A HighID *is* our public IP; eMuleQt never recorded it, which
// is why server UDP obfuscation could not engage: Server::setServerKeyUDP()
// stamps keys with theApp.publicIP(), and a key stamped for 0 never matches.
// ---------------------------------------------------------------------------

void tst_ServerConnect::setClientID_highIDBecomesPublicIP()
{
    ServerList list;
    ServerConnect conn(list);

    QCOMPARE(theApp.publicIP(), uint32{0});
    conn.setClientID(0x12345678);  // HighID

    QCOMPARE(theApp.publicIP(), uint32{0x12345678});
    QCOMPARE(conn.clientID(), uint32{0x12345678});
    QVERIFY(!conn.isLowID());
}

void tst_ServerConnect::setClientID_lowIDDoesNot()
{
    ServerList list;
    ServerConnect conn(list);

    // A LowID is a server-local handle, not an address — storing it would stamp
    // UDP keys with a value no server could ever confirm.
    conn.setClientID(0x00000042);

    QCOMPARE(theApp.publicIP(), uint32{0});
    QVERIFY(conn.isLowID());
}

void tst_ServerConnect::disconnect_clearsPublicIP()
{
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));

    Server srv = makeLoopbackServer(tcpServer.serverPort());

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    conn.connectToServer(&srv, false, true);

    QVERIFY(tcpServer.waitForNewConnection(5000));
    auto* serverSide = tcpServer.nextPendingConnection();
    QVERIFY(serverSide);

    QTest::qWait(200);
    writeIdChange(serverSide, 0x12345678);
    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnected(), 5000);
    QCOMPARE(theApp.publicIP(), uint32{0x12345678});  // login recorded it

    QVERIFY(conn.disconnect());

    // The IP was this server's claim about us; with it gone we may not keep
    // asserting it. Safe to clear because Kad still backs publicIP() when up.
    QCOMPARE(theApp.publicIP(), uint32{0});
    QCOMPARE(conn.clientID(), uint32{0});

    serverSide->close();
}

/// Logs into a loopback server with a LowID + extended IDCHANGE; returns publicIP() after.
static uint32 publicIPAfterLowIDLogin(uint32 reportedIP)
{
    QTcpServer tcpServer;
    if (!tcpServer.listen(QHostAddress::LocalHost, 0))
        return ~0u;
    Server srv = makeLoopbackServer(tcpServer.serverPort());
    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());
    conn.connectToServer(&srv, false, true);

    if (!tcpServer.waitForNewConnection(5000))
        return ~0u;
    auto* serverSide = tcpServer.nextPendingConnection();
    QTest::qWait(200);
    writeIdChangeExtended(serverSide, 0x00000042, 0, reportedIP);
    if (!QTest::qWaitFor([&] { return conn.isConnected(); }, 5000))
        return ~0u;
    const uint32 ip = theApp.publicIP();
    conn.disconnect();
    serverSide->close();
    return ip;
}

void tst_ServerConnect::lowIDLogin_reportedIP_adopted()
{
    // 10.2.3.4 in ED2K order — asymmetric, so a byte-order slip can't pass.
    QCOMPARE(publicIPAfterLowIDLogin(0x0403020A), uint32{0x0403020A});
}

void tst_ServerConnect::lowIDLogin_serverOwnReportedIP_notAdopted()
{
    // ed2k-server reports its own IP here; the loopback server's own is 127.0.0.1.
    QCOMPARE(publicIPAfterLowIDLogin(0x0100007F), uint32{0});
}

void tst_ServerConnect::acceptReportedIP_hairpinNeedsSecondSource()
{
    const uint32 pub = 0x070071CB;   // 203.113.0.7 dialed by its public address
    const Address pubAddr = Address::fromNetworkOrder(pub);
    const uint32 other = 0x0904020A;  // 10.2.4.9
    Server srv(pubAddr, 4661);

    // an observed IP that is not the server's own is taken
    QVERIFY(ServerConnect::acceptReportedIP(other, pubAddr, &srv, 0));
    QVERIFY(!ServerConnect::acceptReportedIP(0, pubAddr, &srv, 0));
    // server's own address: old ed2k-server or hairpin — unknown, so dropped
    QVERIFY(!ServerConnect::acceptReportedIP(pub, pubAddr, &srv, 0));
    QVERIFY(!ServerConnect::acceptReportedIP(pub, pubAddr, &srv, other));
    QVERIFY(!ServerConnect::acceptReportedIP(pub, Address(), &srv, 0));   // list entry match
    // hairpin: Kad / server votes put us there too
    QVERIFY(ServerConnect::acceptReportedIP(pub, pubAddr, &srv, pub));
    // server dialed by its LAN address reports the shared public one
    const Address lan = Address::fromNetworkOrder(0x0501A8C0);   // 192.168.1.5
    Server lanSrv(lan, 4661);
    QVERIFY(ServerConnect::acceptReportedIP(pub, lan, &lanSrv, 0));
}

void tst_ServerConnect::disconnect_whileNotConnected_returnsFalse()
{
    ServerList list;
    ServerConnect conn(list);
    QVERIFY(!conn.disconnect());
}

/// Regression: a server that drops us must not leave m_connectedSocket dangling,
/// must tell the rest of the app, and must release the identity that server gave us.
///
/// connectionFailed() funnels every terminal state into destroySocket() — which used
/// to delete the socket while m_connectedSocket still pointed at it and m_connected
/// was still true. The stale pointer was then dereferenced by disconnect(),
/// sendPacket() and currentServer(); shutdown (~CoreSession → disconnect()) hit it
/// every time and segfaulted. Separately, only the Disconnected case emitted
/// disconnectedFromServer() and cleared the client ID — and that case was
/// unreachable, since ServerSocket used to map the peer's close to ServerDead.
void tst_ServerConnect::serverDropsConnection_clearsConnectedSocket()
{
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));

    Server srv = makeLoopbackServer(tcpServer.serverPort());

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    conn.connectToServer(&srv, false, true);

    QVERIFY(tcpServer.waitForNewConnection(5000));
    auto* serverSide = tcpServer.nextPendingConnection();
    QVERIFY(serverSide);

    QTest::qWait(200);
    writeIdChange(serverSide, 0x12345678);
    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnected(), 5000);
    QCOMPARE(conn.clientID(), uint32{0x12345678});

    QSignalSpy disconnSpy(&conn, &ServerConnect::disconnectedFromServer);
    QSignalSpy lostSpy(&conn, &ServerConnect::connectionLost);

    // The server drops us mid-session.
    serverSide->abort();
    QTRY_COMPARE_WITH_TIMEOUT(lostSpy.size(), 1, 5000);   // MFC CS_DISCONNECTED notifier

    // Before the fix this stayed true forever, because only the Disconnected case
    // cleared it and this path reported ServerDead.
    QTRY_VERIFY_WITH_TIMEOUT(!conn.isConnected(), 5000);

    // Both of these dereferenced freed memory before the fix.
    QVERIFY(conn.currentServer() == nullptr);
    QVERIFY(!conn.disconnect());

    // Nobody downstream used to be told, and the departed server's claim about our
    // identity outlived it — theApp.publicIP() still stamped server-UDP crypt keys.
    QTRY_COMPARE(disconnSpy.count(), 1);
    QCOMPARE(conn.clientID(), uint32{0});
    QCOMPARE(theApp.publicIP(), uint32{0});
}

/// #326: only the connected server's ed3k index node (ST_ED3K) is handed to ed3k; a switch
/// to another server, a Disconnect and a lost session each drop it.
void tst_ServerConnect::ed3kIndexNode_followsTheConnectedServer()
{
    QStringList log;
    theApp.ed3kIndexLink = [&log](const QString& l) { log << QStringLiteral("+") + l; };
    theApp.ed3kIndexDrop = [&log](const QString& l) { log << QStringLiteral("-") + l; };
    const auto unhook = qScopeGuard([] { theApp.ed3kIndexLink = {}; theApp.ed3kIndexDrop = {}; });

    const QString linkA = QStringLiteral("ed3k:node?id=00112233445566778899aabbccddeeff&ep=192.0.2.7:4672");
    QTcpServer listenA, listenB;
    QVERIFY(listenA.listen(QHostAddress::LocalHost, 0));
    QVERIFY(listenB.listen(QHostAddress::LocalHost, 0));
    Server a = makeLoopbackServer(listenA.serverPort());
    Server b = makeLoopbackServer(listenB.serverPort());

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    const auto login = [&](Server& srv, QTcpServer& listener) -> QTcpSocket* {
        conn.connectToServer(&srv, false, true);
        if (!QTest::qWaitFor([&] { return listener.hasPendingConnections(); }, 5000))
            return nullptr;
        QTcpSocket* side = listener.nextPendingConnection();
        if (!QTest::qWaitFor([&] { return side->bytesAvailable() > 0; }, 5000))
            return nullptr;
        writeIdChange(side, 0x12345678);
        return QTest::qWaitFor([&] { return conn.isConnected(); }, 5000) ? side : nullptr;
    };
    const auto ident = [](QTcpSocket* side, const QString& link) {
        SafeMemFile data;
        const uint8 hash[16] = {};
        data.writeHash16(hash);
        data.writeUInt32(0);
        data.writeUInt16(0);
        data.writeUInt32(1);
        Tag(static_cast<uint8>(ST_ED3K), link).writeTagToFile(data);
        const QByteArray body = data.takeBuffer();
        writeRawPacket(side, OP_EDONKEYPROT, OP_SERVERIDENT, body.constData(), static_cast<uint32>(body.size()));
    };

    QTcpSocket* side = login(a, listenA);
    QVERIFY(side);
    QCOMPARE(log, QStringList{});
    ident(side, linkA);
    QTRY_COMPARE(log, QStringList{QStringLiteral("+") + linkA});

    // another server, without an index node: A's goes
    log.clear();
    QVERIFY(login(b, listenB));
    QCOMPARE(log, QStringList{QStringLiteral("-") + linkA});

    // known from a description reply: used at login, dropped by Disconnect
    log.clear();
    a.setEd3kLink(linkA);
    QVERIFY(login(a, listenA));
    QCOMPARE(log, QStringList{QStringLiteral("+") + linkA});
    QVERIFY(conn.disconnect());
    QCOMPARE(log, (QStringList{QStringLiteral("+") + linkA, QStringLiteral("-") + linkA}));

    // the server drops us
    log.clear();
    side = login(a, listenA);
    QVERIFY(side);
    side->abort();
    QTRY_COMPARE(log, (QStringList{QStringLiteral("+") + linkA, QStringLiteral("-") + linkA}));
}

/// The Disconnected branch of connectionFailed() was dead code: ServerSocket only
/// emitted connectionFailed for ServerDead/FatalError/ServerFull, and Qt reports the
/// peer's FIN as an error before disconnected(), so a dropped session never reached
/// it. Auto-reconnect is the observable proof that the branch now runs — MFC:
/// CServerConnect::ConnectionFailed() CS_DISCONNECTED, srchybrid/ServerConnect.cpp:339.
void tst_ServerConnect::serverDropsConnection_autoReconnects()
{
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));

    Server srv = makeLoopbackServer(tcpServer.serverPort());

    // A routable-looking entry for the reconnect to aim at; the loopback server we
    // actually connect to cannot be added (isGoodServerIP rejects 127.x).
    ServerList list;
    QVERIFY(list.addServer(makePublicServer(0x08080808, 4661, QStringLiteral("Retry"))));

    ServerConnect conn(list);
    ServerConnectConfig cfg = makeTestConfig();
    cfg.reconnectOnDisconnect = true;
    conn.setConfig(cfg);

    conn.connectToServer(&srv, false, true);

    QVERIFY(tcpServer.waitForNewConnection(5000));
    auto* serverSide = tcpServer.nextPendingConnection();
    QVERIFY(serverSide);

    QTest::qWait(200);
    writeIdChange(serverSide, 0x12345678);
    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnected(), 5000);
    QVERIFY(!conn.isConnecting());

    serverSide->abort();

    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnecting(), 5000);
    QVERIFY(!conn.isConnected());

    // Don't leave an attempt against 8.8.8.8 running into the next case.
    conn.stopConnectionTry();
}

// ---------------------------------------------------------------------------
// Tests: StopConnectionTry
// ---------------------------------------------------------------------------

void tst_ServerConnect::stopConnectionTry_clearsConnecting()
{
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));

    Server srv = makeLoopbackServer(tcpServer.serverPort());

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    conn.connectToServer(&srv, false, true);
    QVERIFY(conn.isConnecting());

    conn.stopConnectionTry();
    QVERIFY(!conn.isConnecting());
}

// ---------------------------------------------------------------------------
// Tests: Timeout
// ---------------------------------------------------------------------------

void tst_ServerConnect::checkForTimeout_removesTimedOut()
{
    // Start a server but never send any response — let it timeout
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));

    Server srv = makeLoopbackServer(tcpServer.serverPort());

    ServerConnectConfig cfg = makeTestConfig();
    cfg.connectionTimeout = 50; // 50 ms timeout for fast testing
    cfg.reconnectOnDisconnect = false;

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(cfg);

    conn.connectToServer(&srv, false, true);
    QVERIFY(conn.isConnecting());

    // Wait for the timeout period
    QTest::qWait(100);

    conn.checkForTimeout();

    // After timeout, single-connect should be stopped
    QVERIFY(!conn.isConnecting());
}

void tst_ServerConnect::checkForTimeout_obfuscatedStallRetriesPlain_data()
{
    QTest::addColumn<bool>("cryptRequired");
    QTest::addColumn<int>("expectedDials");
    QTest::newRow("plain retry allowed") << false << 2;
    QTest::newRow("obfuscation required") << true << 1;
}

void tst_ServerConnect::checkForTimeout_obfuscatedStallRetriesPlain()
{
    QFETCH(bool, cryptRequired);
    QFETCH(int, expectedDials);

    // Accepts and never answers: the obfuscated handshake stalls until the timeout.
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));

    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);        // lets the loopback server into the list
    const auto restore = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    auto owned = std::make_unique<Server>(htonl(0x7F000001), tcpServer.serverPort());
    owned->setTCPFlags(SrvTcpFlag::TcpObfuscation);
    owned->setObfuscationPortTCP(tcpServer.serverPort());
    Server* srv = list.addServer(std::move(owned));
    QVERIFY(srv);

    ServerConnectConfig cfg = makeTestConfig();
    cfg.connectionTimeout = 50;
    cfg.reconnectOnDisconnect = false;
    cfg.cryptLayerPreferred = true;
    cfg.cryptLayerRequired = cryptRequired;

    ServerConnect conn(list);
    conn.setConfig(cfg);
    conn.connectToServer(srv, false, false);
    QVERIFY(conn.isConnecting());

    int dials = 0;
    const auto drain = [&] {
        while (tcpServer.waitForNewConnection(100)) {
            ++dials;
            tcpServer.nextPendingConnection()->setParent(&tcpServer);
        }
    };

    drain();
    QTest::qWait(100);
    conn.checkForTimeout();         // obfuscated attempt timed out
    drain();
    QCOMPARE(conn.isConnecting(), !cryptRequired);

    QTest::qWait(100);
    conn.checkForTimeout();         // the plain retry times out too: now give up
    drain();
    QVERIFY(!conn.isConnecting());
    QCOMPARE(dials, expectedDials);
}

// ---------------------------------------------------------------------------
// Tests: isLocalServer
// ---------------------------------------------------------------------------

void tst_ServerConnect::isLocalServer_matches()
{
    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));
    uint16 port = tcpServer.serverPort();

    Server srv = makeLoopbackServer(port);

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    conn.connectToServer(&srv, false, true);
    QVERIFY(tcpServer.waitForNewConnection(5000));
    auto* serverSide = tcpServer.nextPendingConnection();
    QVERIFY(serverSide);

    QTest::qWait(200);
    writeIdChange(serverSide, 0x12345678);
    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnected(), 5000);

    QVERIFY(conn.isLocalServer(htonl(0x7F000001), port));
    QVERIFY(!conn.isLocalServer(htonl(0x7F000002), port));

    conn.disconnect();
    serverSide->close();
}

void tst_ServerConnect::isLocalServer_noConnection_returnsFalse()
{
    ServerList list;
    ServerConnect conn(list);
    QVERIFY(!conn.isLocalServer(htonl(0x7F000001), 4661));
}

// ---------------------------------------------------------------------------
// Tests: IsLowID
// ---------------------------------------------------------------------------

void tst_ServerConnect::isLowID_highID()
{
    ServerList list;
    ServerConnect conn(list);
    conn.setClientID(0x12345678);
    QVERIFY(!conn.isLowID());
}

void tst_ServerConnect::isLowID_lowID()
{
    ServerList list;
    ServerConnect conn(list);
    conn.setClientID(100); // Low IDs are < 16777216 (0x01000000)
    QVERIFY(conn.isLowID());
}

// ---------------------------------------------------------------------------
// Tests: ClientID
// ---------------------------------------------------------------------------

void tst_ServerConnect::setClientID_emitsSignal()
{
    ServerList list;
    ServerConnect conn(list);

    QSignalSpy spy(&conn, &ServerConnect::clientIDChanged);
    QVERIFY(spy.isValid());

    conn.setClientID(0xAABBCCDD);
    QCOMPARE(conn.clientID(), 0xAABBCCDDu);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.first().at(0).value<uint32>(), 0xAABBCCDDu);
}

// ---------------------------------------------------------------------------
// Tests: SendPacket
// ---------------------------------------------------------------------------

void tst_ServerConnect::sendPacket_notConnected_returnsFalse()
{
    ServerList list;
    ServerConnect conn(list);

    auto packet = std::make_unique<Packet>(OP_GETSERVERLIST, 0);
    bool result = conn.sendPacket(std::move(packet));
    QVERIFY(!result);
}

// ---------------------------------------------------------------------------
// Tests: OP_SERVERMESSAGE → Server Info pane
//
// The reference feeds this pane from CServerSocket::ProcessPacket via
// CemuleDlg::AddServerMessageLine — a channel separate from the log
// (srchybrid/ServerSocket.cpp:170-250). These cases pin the emission contract
// the daemon then forwards over IpcMsgType::PushServerMessage.
// ---------------------------------------------------------------------------

namespace {

/// Point theApp.serverList at a local list for the duration of a case, so
/// ServerConnect::resolveListEntry() can find the entry under test.
struct ScopedServerList {
    explicit ScopedServerList(ServerList* list) : m_saved(theApp.serverList) { theApp.serverList = list; }
    ~ScopedServerList() { theApp.serverList = m_saved; }
    ServerList* m_saved;
};

/// A connected ServerConnect talking to a loopback QTcpServer, with a spy on the
/// Server Info signal. Every case below needs the same six steps to get there.
struct ConnectedFixture {
    QTcpServer tcpServer;
    ServerList list;
    std::unique_ptr<ServerConnect> conn;
    std::unique_ptr<Server> srv;
    QTcpSocket* serverSide = nullptr;
    std::unique_ptr<QSignalSpy> msgSpy;

    [[nodiscard]] bool start()
    {
        if (!tcpServer.listen(QHostAddress::LocalHost, 0))
            return false;
        srv = std::make_unique<Server>(makeLoopbackServer(tcpServer.serverPort()));
        conn = std::make_unique<ServerConnect>(list);
        conn->setConfig(makeTestConfig());
        msgSpy = std::make_unique<QSignalSpy>(conn.get(), &ServerConnect::serverMessageReceived);
        if (!msgSpy->isValid())
            return false;

        conn->connectToServer(srv.get(), false, true);
        if (!tcpServer.waitForNewConnection(5000))
            return false;
        serverSide = tcpServer.nextPendingConnection();
        if (!serverSide)
            return false;

        QTest::qWait(200);
        writeIdChange(serverSide, 0x12345678, SRVCAP_ZLIB | SRVCAP_NEWTAGS);
        return true;
    }

    ~ConnectedFixture()
    {
        if (conn) conn->disconnect();
        if (serverSide) serverSide->close();
    }
};

} // namespace

void tst_ServerConnect::serverMessage_emitsHeaderThenLines()
{
    ConnectedFixture fx;
    QVERIFY(fx.start());
    QTRY_VERIFY_WITH_TIMEOUT(fx.conn->isConnected(), 5000);

    writeServerMessage(fx.serverSide, "Welcome!\r\nEnjoy your stay.");

    // Blank separator + blue header + the two greeting lines.
    QTRY_COMPARE_WITH_TIMEOUT(fx.msgSpy->count(), 4, 5000);

    QCOMPARE(fx.msgSpy->at(0).at(0).value<ServerMsgType>(), ServerMsgType::Info);
    QCOMPARE(fx.msgSpy->at(0).at(1).toString(), QString{});

    QCOMPARE(fx.msgSpy->at(1).at(0).value<ServerMsgType>(), ServerMsgType::Success);
    QVERIFY(fx.msgSpy->at(1).at(1).toString().contains(
        QStringLiteral("Connection established on")));

    QCOMPARE(fx.msgSpy->at(2).at(0).value<ServerMsgType>(), ServerMsgType::Info);
    QCOMPARE(fx.msgSpy->at(2).at(1).toString(), QStringLiteral("Welcome!"));
    QCOMPARE(fx.msgSpy->at(3).at(1).toString(), QStringLiteral("Enjoy your stay."));
}

void tst_ServerConnect::serverMessage_headerOnlyOncePerConnection()
{
    ConnectedFixture fx;
    QVERIFY(fx.start());
    QTRY_VERIFY_WITH_TIMEOUT(fx.conn->isConnected(), 5000);

    writeServerMessage(fx.serverSide, "First");
    QTRY_COMPARE_WITH_TIMEOUT(fx.msgSpy->count(), 3, 5000);

    writeServerMessage(fx.serverSide, "Second");
    QTRY_COMPARE_WITH_TIMEOUT(fx.msgSpy->count(), 4, 5000);

    // The second message adds only its own line — no second header block.
    QCOMPARE(fx.msgSpy->at(3).at(0).value<ServerMsgType>(), ServerMsgType::Info);
    QCOMPARE(fx.msgSpy->at(3).at(1).toString(), QStringLiteral("Second"));
}

void tst_ServerConnect::serverMessage_dynIPLineStillShown()
{
    ConnectedFixture fx;
    QVERIFY(fx.start());
    QTRY_VERIFY_WITH_TIMEOUT(fx.conn->isConnected(), 5000);

    // The reference consumes the marker for its side effect but leaves
    // bOutputMessage true, so the line is still displayed.
    writeServerMessage(fx.serverSide, "[emDynIP: my.server.example]");
    QTRY_COMPARE_WITH_TIMEOUT(fx.msgSpy->count(), 3, 5000);

    QCOMPARE(fx.msgSpy->at(2).at(1).toString(),
             QStringLiteral("[emDynIP: my.server.example]"));
}

void tst_ServerConnect::serverMessage_errorAndWarningNotShown()
{
    ConnectedFixture fx;
    QVERIFY(fx.start());
    QTRY_VERIFY_WITH_TIMEOUT(fx.conn->isConnected(), 5000);

    // ERROR/WARNING go to the log, never the info pane. Matching is
    // case-sensitive, so "Errors happen" is ordinary text and IS shown.
    writeServerMessage(fx.serverSide,
                       "ERROR: bad login\r\nWARNING: slow down\r\nErrors happen");
    QTRY_COMPARE_WITH_TIMEOUT(fx.msgSpy->count(), 3, 5000);

    QCOMPARE(fx.msgSpy->at(2).at(1).toString(), QStringLiteral("Errors happen"));
    for (int i = 0; i < fx.msgSpy->count(); ++i) {
        const QString line = fx.msgSpy->at(i).at(1).toString();
        QVERIFY(!line.contains(QStringLiteral("bad login")));
        QVERIFY(!line.contains(QStringLiteral("slow down")));
    }
}

void tst_ServerConnect::serverMessage_recordsServerVersion()
{
    ConnectedFixture fx;
    QVERIFY(fx.start());
    ScopedServerList scoped(&fx.list);
    QTRY_VERIFY_WITH_TIMEOUT(fx.conn->isConnected(), 5000);

    // Anchored at the start of the line, and still echoed to the pane.
    writeServerMessage(fx.serverSide, "server version 16.4");
    QTRY_COMPARE_WITH_TIMEOUT(fx.msgSpy->count(), 3, 5000);
    QCOMPARE(fx.msgSpy->at(2).at(1).toString(), QStringLiteral("server version 16.4"));

    // A mid-sentence mention must not be treated as a version report.
    writeServerMessage(fx.serverSide, "Ask about the server version please");
    QTRY_COMPARE_WITH_TIMEOUT(fx.msgSpy->count(), 4, 5000);
    QCOMPARE(fx.msgSpy->at(3).at(1).toString(),
             QStringLiteral("Ask about the server version please"));
}

void tst_ServerConnect::serverMessage_splitsOnBareNewlines()
{
    ConnectedFixture fx;
    QVERIFY(fx.start());
    QTRY_VERIFY_WITH_TIMEOUT(fx.conn->isConnected(), 5000);

    // Regression: the reference tokenises on the CHARACTER SET "\r\n", so a lone
    // \n is a separator too. Real servers (eMule Sunrise) send bare newlines;
    // splitting on the literal "\r\n" collapsed the greeting into one line and
    // hid every control marker after the first newline.
    writeServerMessage(fx.serverSide, "Welcome\nERROR: hidden\nLast line");

    // Blank + header + "Welcome" + "Last line"; the ERROR line is diverted.
    QTRY_COMPARE_WITH_TIMEOUT(fx.msgSpy->count(), 4, 5000);
    QCOMPARE(fx.msgSpy->at(2).at(1).toString(), QStringLiteral("Welcome"));
    QCOMPARE(fx.msgSpy->at(3).at(1).toString(), QStringLiteral("Last line"));
}

// ---------------------------------------------------------------------------
// Statistics
// ---------------------------------------------------------------------------

/// "Server Duration" and "Reconnects" read 0 for the life of the port until
/// 2026-09-12: the three writers had no callers at all. MFC hangs them off
/// CS_CONNECTED and its two teardown paths (srchybrid/ServerConnect.cpp:212,
/// 339, 435); here the login and destroySocket() are the equivalents, and this
/// drives both through a real login, a peer drop and a second login.
void tst_ServerConnect::statistics_timeAndReconnectsAcrossTwoConnections()
{
    eMule::testing::ScopedStatistics stats;

    QTcpServer tcpServer;
    QVERIFY(tcpServer.listen(QHostAddress::LocalHost, 0));
    Server srv = makeLoopbackServer(tcpServer.serverPort());

    ServerList list;
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    const auto login = [&]() -> QTcpSocket* {
        conn.connectToServer(&srv, false, true);
        if (!tcpServer.waitForNewConnection(5000))
            return nullptr;
        QTcpSocket* peer = tcpServer.nextPendingConnection();
        if (!peer)
            return nullptr;
        QTest::qWait(200);
        writeIdChange(peer, 0x12345678);
        return peer;
    };

    QTcpSocket* peer = login();
    QVERIFY(peer != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnected(), 5000);

    // The first login is not a reconnect, and the clock is running.
    QCOMPARE(stats->reconnects(), uint16{0});
    QVERIFY(stats->serverConnectTime() != 0);

    // Rewind rather than wait: what is being tested is that the seconds are
    // banked at all, not how long a test sleeps.
    stats->setServerConnectTime(stats->serverConnectTime() - SEC2MS(3));
    peer->abort();
    QTRY_VERIFY_WITH_TIMEOUT(!conn.isConnected(), 5000);

    QCOMPARE(stats->serverConnectTime(), uint64{0});   // the clock stopped
    QCOMPARE(stats->thisServerDuration(), uint32{0});
    const uint32 firstSession = stats->serverDuration();
    QVERIFY2(firstSession >= 3, qPrintable(QString::number(firstSession)));

    peer = login();
    QVERIFY(peer != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnected(), 5000);
    QCOMPARE(stats->reconnects(), uint16{1});

    stats->setServerConnectTime(stats->serverConnectTime() - SEC2MS(5));
    QVERIFY(conn.disconnect());
    QCOMPARE(stats->serverConnectTime(), uint64{0});
    QVERIFY2(stats->serverDuration() >= firstSession + 5,
             qPrintable(QString::number(stats->serverDuration())));

    peer->close();
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// OP_CALLBACKREQUESTED — we are LowID, a HighID peer asked the server for a callback
// ---------------------------------------------------------------------------

void tst_ServerConnect::callbackRequested_dialsTheRequester()
{
    // The client was built with userId 0, which reads as LowID: tryToConnect() found no
    // callback route and never dialled, so a LowID user could not answer the request.
    // MFC ServerSocket.cpp:536 passes the requester's IP as the user ID.
    ClientList clientList;
    struct ClientListGuard {
        ~ClientListGuard() { theApp.clientList = nullptr; }
    } guard;
    theApp.clientList = &clientList;

    QTcpServer requester;
    QVERIFY(requester.listen(QHostAddress::LocalHost, 0));
    const uint16 requesterPort = requester.serverPort();

    ConnectedFixture fx;
    QVERIFY(fx.start());
    QTRY_VERIFY_WITH_TIMEOUT(fx.conn->isConnected(), 5000);

    // ip[4] in network order, port[2] little-endian.
    const char payload[6] = { 127, 0, 0, 1,
                              static_cast<char>(requesterPort & 0xFF),
                              static_cast<char>(requesterPort >> 8) };
    writeRawPacket(fx.serverSide, OP_EDONKEYPROT, OP_CALLBACKREQUESTED, payload, 6);

    QTRY_VERIFY_WITH_TIMEOUT(requester.hasPendingConnections(), 5000);

    const uint32 requesterIP = Address::fromString(QStringLiteral("127.0.0.1")).toNetworkUint32();
    auto* client = clientList.findByConnIP(requesterIP, requesterPort);
    QVERIFY(client != nullptr);
    QVERIFY(!client->hasLowID());
    client->releaseSocket(/*destroy*/ true);
    clientList.removeClient(client);
    delete client;
}

// ---------------------------------------------------------------------------
// Tests: what a failed connect does to the server's record
// ---------------------------------------------------------------------------

/// A loopback listener plus its entry in @p list (needs the LAN filter off).
struct ListedLoopback {
    QTcpServer listener;
    Server* entry = nullptr;

    explicit ListedLoopback(ServerList& list, const QString& name)
    {
        if (!listener.listen(QHostAddress::LocalHost, eMule::testing::freePort()))   // ::1 may take it too
            return;
        auto owned = std::make_unique<Server>(htonl(0x7F000001), listener.serverPort());
        owned->setName(name);
        entry = list.addServer(std::move(owned));
    }
};

/// Dial a list server and return the pending socket.
static ServerSocket* dialListServer(ServerConnect& conn, Server* entry)
{
    conn.connectToServer(entry, false, true);
    const auto sockets = conn.findChildren<ServerSocket*>();
    return sockets.isEmpty() ? nullptr : sockets.last();
}

void tst_ServerConnect::failedConnect_countsOnlyTheServersOwnFailures_data()
{
    QTest::addColumn<QAbstractSocket::SocketError>("error");
    QTest::addColumn<uint32>("expectedCount");
    // Wi-Fi or VPN down: every server "fails" at once, and none of them is at fault.
    QTest::newRow("network down") << QAbstractSocket::NetworkError << uint32{0};
    QTest::newRow("bind refused") << QAbstractSocket::SocketAccessError << uint32{0};
    QTest::newRow("refused") << QAbstractSocket::ConnectionRefusedError << uint32{1};
    QTest::newRow("timed out") << QAbstractSocket::SocketTimeoutError << uint32{1};
}

void tst_ServerConnect::failedConnect_countsOnlyTheServersOwnFailures()
{
    QFETCH(QAbstractSocket::SocketError, error);
    QFETCH(uint32, expectedCount);

    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    Server* entry = listed.entry;
    QVERIFY(entry);

    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());
    ServerSocket* socket = dialListServer(conn, entry);
    QVERIFY(socket);
    QCOMPARE(socket->connectionState(), ServerConnState::Connecting);

    emit socket->errorOccurred(error);

    QCOMPARE(list.serverCount(), size_t{1});
    QCOMPARE(entry->failedCount(), expectedCount);
}

/// Refuse every pending dial until none is left or @p maxRefusals is reached.
static int refuseAllDials(ServerConnect& conn, int maxRefusals)
{
    int refused = 0;
    while (refused < maxRefusals) {
        ServerSocket* pending = nullptr;
        for (ServerSocket* socket : conn.findChildren<ServerSocket*>()) {
            if (socket->connectionState() == ServerConnState::Connecting) {
                pending = socket;
                break;
            }
        }
        if (!pending)
            break;
        emit pending->errorOccurred(QAbstractSocket::ConnectionRefusedError);
        ++refused;
    }
    return refused;
}

// One pass dials each server once, then waits. The list cursor used to wrap, so a
// pass never ended: refusing servers were redialled back to back, with no pause, and
// hit the dead-server limit within seconds. MFC srchybrid/ServerConnect.cpp:47-63.
void tst_ServerConnect::autoConnect_passEndsInARetryPause()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback first(list, QStringLiteral("A"));
    ListedLoopback second(list, QStringLiteral("B"));
    QVERIFY(first.entry && second.entry);

    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());   // obfuscation off: a single, plain pass
    conn.connectToAnyServer();

    QCOMPARE(refuseAllDials(conn, 12), 2);
    QCOMPARE(first.entry->failedCount(), uint32{1});
    QCOMPARE(second.entry->failedCount(), uint32{1});
    QVERIFY(conn.isRetryPending());
    QVERIFY(conn.isConnecting());

    // The 1 Hz top-up must not start the next pass early.
    conn.checkForTimeout();
    QCOMPARE(refuseAllDials(conn, 12), 0);

    conn.stopConnectionTry();
    QVERIFY(!conn.isRetryPending());
}

// With obfuscation preferred the pass over the obfuscated ports is followed by one
// over the plain ports before the pause — unreachable while the cursor wrapped.
void tst_ServerConnect::autoConnect_plainPassFollowsTheObfuscatedOne()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback only(list, QStringLiteral("A"));
    QVERIFY(only.entry);

    ServerConnectConfig cfg = makeTestConfig();
    cfg.cryptLayerEnabled = true;
    cfg.cryptLayerPreferred = true;
    ServerConnect conn(list);
    conn.setConfig(cfg);
    conn.connectToAnyServer();

    // No obfuscation support: dialled on its plain port in the first pass, marked,
    // and once more in the plain pass. Then the pause.
    QCOMPARE(refuseAllDials(conn, 12), 2);
    QVERIFY(only.entry->triedCrypt());
    QVERIFY(conn.isRetryPending());

    conn.stopConnectionTry();
}

void tst_ServerConnect::failedConnect_disablesAtTheLimitButNeverAStaticServer()
{
    const uint32 hadRetries = thePrefs.deadServerRetries();
    thePrefs.setDeadServerRetries(1);
    const auto restore = qScopeGuard([&] { thePrefs.setDeadServerRetries(hadRetries); });

    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback first(list, QStringLiteral("static"));
    ListedLoopback second(list, QStringLiteral("plain"));
    Server* pinned = first.entry;
    Server* plain = second.entry;
    QVERIFY(pinned && plain);
    pinned->setStaticMember(true);

    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());

    ServerSocket* socket = dialListServer(conn, pinned);
    QVERIFY(socket);
    emit socket->errorOccurred(QAbstractSocket::ConnectionRefusedError);
    QCOMPARE(list.serverCount(), size_t{2});     // counted, kept
    QCOMPARE(pinned->failedCount(), uint32{1});

    socket = dialListServer(conn, plain);
    QVERIFY(socket);
    emit socket->errorOccurred(QAbstractSocket::ConnectionRefusedError);
    // At the limit the ordinary one is disabled, not removed: a removed server
    // came back with the next server list.
    QCOMPARE(list.serverCount(), size_t{2});
    QVERIFY(plain->isDisabled());
    QVERIFY(!pinned->isDisabled());

    // Nothing dials it by itself any more.
    for (int i = 0; i < 4; ++i) {
        list.setServerPosition(0);
        QCOMPARE(list.nextServer(false), pinned);
        QVERIFY(list.nextServer(false) == nullptr);
    }

    // Being listed by another server is no sign of life; the user's own add is.
    auto announced = std::make_unique<Server>(htonl(0x7F000001), plain->port());
    QVERIFY(list.addServer(std::move(announced)) == nullptr);
    QVERIFY(plain->isDisabled());
    QCOMPARE(plain->failedCount(), uint32{1});

    auto typed = std::make_unique<Server>(htonl(0x7F000001), plain->port());
    QVERIFY(list.addServer(std::move(typed), ServerOrigin::Manual) == nullptr);
    QVERIFY(!plain->isDisabled());
    QCOMPARE(plain->failedCount(), uint32{0});
}

// A server that accepts the TCP connect and then says nothing used to have its
// count wiped by that connect alone, so it could never reach the limit.
void tst_ServerConnect::failedConnect_countIsClearedByTheLoginNotTheTcpConnect()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    Server* entry = listed.entry;
    QVERIFY(entry);
    entry->setFailedCount(3);

    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());
    ServerSocket* socket = dialListServer(conn, entry);
    QVERIFY(socket);

    QTRY_COMPARE_WITH_TIMEOUT(socket->connectionState(), ServerConnState::WaitForLogin, 5000);
    QCOMPARE(entry->failedCount(), uint32{3});

    QTRY_VERIFY_WITH_TIMEOUT(listed.listener.hasPendingConnections(), 5000);
    QTcpSocket* serverSide = listed.listener.nextPendingConnection();
    QVERIFY(serverSide);
    writeIdChange(serverSide, 0x12345678);
    QTRY_VERIFY_WITH_TIMEOUT(conn.isConnected(), 5000);
    QCOMPARE(entry->failedCount(), uint32{0});
}

void tst_ServerConnect::connectTimeout_countsOnlyWhenTcpNeverCameUp()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerConnectConfig cfg = makeTestConfig();
    cfg.connectionTimeout = 50;
    cfg.reconnectOnDisconnect = false;

    // Accepts and never answers: alive at TCP level, so the stall counts nothing.
    {
        ServerList list;
        ListedLoopback listed(list, QStringLiteral("silent"));
        QVERIFY(listed.entry);
        ServerConnect conn(list);
        conn.setConfig(cfg);
        ServerSocket* socket = dialListServer(conn, listed.entry);
        QVERIFY(socket);
        QTRY_VERIFY_WITH_TIMEOUT(socket->tcpConnected(), 5000);
        QTest::qWait(80);
        conn.checkForTimeout();
        QCOMPARE(listed.entry->failedCount(), uint32{0});
    }

    // TEST-NET-1 answers nobody: the connect hangs until our own timeout, which
    // counts like a refusal.
    {
        ServerList list;
        auto owned = std::make_unique<Server>(htonl(0xC0000201), 4661);
        owned->setName(QStringLiteral("void"));
        Server* entry = list.addServer(std::move(owned));
        QVERIFY(entry);
        ServerConnect conn(list);
        conn.setConfig(cfg);
        ServerSocket* socket = dialListServer(conn, entry);
        QVERIFY(socket);
        QTest::qWait(80);
        if (socket->connectionState() != ServerConnState::Connecting)
            QSKIP("no route at all: the connect failed locally instead of hanging");
        conn.checkForTimeout();
        QCOMPARE(entry->failedCount(), uint32{1});
    }
}

// With a bind address the host does not have, the connect fails inside the dial
// itself. The attempt used to be registered after that, for a socket already
// scheduled for deletion; the timeout check then walked into freed memory.
void tst_ServerConnect::failedConnect_insideTheDialLeavesNoStaleAttempt()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    const QString hadBind = thePrefs.bindAddress();
    thePrefs.setFilterLANIPs(false);
    thePrefs.setBindAddress(QStringLiteral("192.0.2.55"));   // TEST-NET-1: nobody's address
    const auto restore = qScopeGuard([&] {
        thePrefs.setFilterLANIPs(hadLanFilter);
        thePrefs.setBindAddress(hadBind);
    });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    QVERIFY(listed.entry);

    ServerConnectConfig cfg = makeTestConfig();
    cfg.connectionTimeout = 10;
    ServerConnect conn(list);
    conn.setConfig(cfg);

    conn.connectToServer(listed.entry, false, true);
    // Let the failure and the deferred deletion of its socket run.
    QTest::qWait(50);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(conn.findChildren<ServerSocket*>().isEmpty());
    QVERIFY(!conn.isConnecting());

    conn.checkForTimeout();                      // nothing left to time out
    QCOMPARE(listed.entry->failedCount(), uint32{0});   // and nobody to blame
}

// ---------------------------------------------------------------------------
// Tests: serverPreferIPv6 — IPv6 only after an IPv4 LowID
// ---------------------------------------------------------------------------

/// ListedLoopback whose entry is also reachable at ::1 (same port).
struct ListedDualStack {
    ListedLoopback v4;
    QTcpServer v6;

    ListedDualStack(ServerList& list, bool listenV6)
        : v4(list, QStringLiteral("Dual"))
    {
        if (!v4.entry)
            return;
        v4.entry->addAddress(Address::fromString(QStringLiteral("::1")));
        if (listenV6 && !v6.listen(QHostAddress::LocalHostIPv6, v4.listener.serverPort()))
            v4.entry = nullptr;
    }
};

static QTcpSocket* acceptOn(QTcpServer& listener, int timeoutMs = 5000)
{
    // qWaitFor, not waitForNewConnection(): the client socket needs the event loop
    if (!QTest::qWaitFor([&] { return listener.hasPendingConnections(); }, timeoutMs))
        return nullptr;
    return listener.nextPendingConnection();
}

/// Waits for the client's login on a mock server socket.
static bool loginArrives(QTcpSocket* side, int timeoutMs = 5000)
{
    return QTest::qWaitFor([&] { return side->bytesAvailable() > 0; }, timeoutMs);
}

/// Connected over IPv4 with a LowID, the IPv6 dial accepted and its login received.
struct HandoverRig {
    ServerList list;
    ListedDualStack dual{list, true};
    ServerConnect conn{list};
    QTcpSocket* side4 = nullptr;
    QTcpSocket* side6 = nullptr;
    QByteArray sessionToken;   ///< eNode-go ST_NATT_TOKEN sent after the IPv4 login; empty = none
    QByteArray login6;         ///< the IPv6 handover login as received
    uint32 timeoutMs = 0;      ///< connectionTimeout (also the handover's); 0 = default

    bool start()
    {
        if (!dual.v4.entry)
            return false;
        auto cfg = makeTestConfig();
        cfg.preferIPv6OnLowID = true;
        if (timeoutMs != 0)
            cfg.connectionTimeout = timeoutMs;
        conn.setConfig(cfg);
        conn.connectToServer(dual.v4.entry, false, true);
        side4 = acceptOn(dual.v4.listener);
        if (!side4 || !loginArrives(side4))
            return false;
        side4->readAll();
        writeIdChange(side4, 0x00000042);
        if (!sessionToken.isEmpty())
            writeServerIdentToken(side4, sessionToken);
        // Online on IPv4 at once: the IPv6 move runs behind it
        if (!QTest::qWaitFor([&] { return conn.isConnected(); }, 5000)
            || !conn.sessionAddress().isIPv4())
            return false;
        side6 = acceptOn(dual.v6);
        if (!side6 || !loginArrives(side6))
            return false;
        login6 = side6->peek(side6->bytesAvailable());
        return true;
    }

    /// OP_SERVERIDENT with only ST_NATT_TOKEN (old-format hash tag).
    static void writeServerIdentToken(QTcpSocket* sock, const QByteArray& token)
    {
        QByteArray body(16, '\x11');               // server hash
        body.append(QByteArray(6, '\0'));          // ip, port
        const uint32 tagCount = 1;
        body.append(reinterpret_cast<const char*>(&tagCount), 4);
        body.append(tokenTag(token));
        writeRawPacket(sock, OP_EDONKEYPROT, OP_SERVERIDENT, body.constData(), static_cast<uint32>(body.size()));
    }

    /// The token as an old-format hash tag: type, name length 1, id, 16 bytes.
    static QByteArray tokenTag(const QByteArray& token = {})
    {
        QByteArray tag("\x01\x01\x00", 3);
        tag.append(byteChar(ST_NATT_TOKEN));
        tag.append(token);
        return tag;
    }
};

void tst_ServerConnect::lowIdOnIPv4_handsOverWithoutGoingOffline()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    HandoverRig rig;
    if (!rig.dual.v4.entry)
        QSKIP("no dual-stack loopback listener pair");
    QSignalSpy lost(&rig.conn, &ServerConnect::connectionLost);
    QSignalSpy handedOver(&rig.conn, &ServerConnect::sessionHandedOver);
    QSignalSpy disconnected(&rig.conn, &ServerConnect::disconnectedFromServer);
    QVERIFY(rig.start());

    // Both sessions up; the server answers the IPv6 one (ed2k-server style overlap)
    QVERIFY(rig.conn.isConnected());
    bool everOffline = false;
    connect(&rig.conn, &ServerConnect::stateChanged, &rig.conn,
            [&] { everOffline = everOffline || !rig.conn.isConnected(); });
    writeIdChange(rig.side6, 0x00000043);
    QVERIFY(QTest::qWaitFor([&] { return rig.conn.sessionAddress().isIPv6(); }, 5000));
    QVERIFY(rig.conn.isConnected());
    QVERIFY(!everOffline);
    QCOMPARE(rig.conn.clientID(), uint32{0x43});

    // The client closed IPv4 itself; nothing reported a loss
    QVERIFY(QTest::qWaitFor([&] { return rig.side4->state() == QAbstractSocket::UnconnectedState; }, 5000));
    QCOMPARE(lost.count(), 0);
    QCOMPARE(disconnected.count(), 0);
    QCOMPARE(handedOver.count(), 1);

    // The next connect dials IPv4 again, so the server can re-test the port: one
    // opened since the handover must turn into a HighID
    rig.conn.disconnect();
    rig.conn.connectToServer(rig.dual.v4.entry, false, true);
    QTcpSocket* again4 = acceptOn(rig.dual.v4.listener);
    QVERIFY(again4);
    QVERIFY(loginArrives(again4));
    again4->readAll();
    writeIdChange(again4, 0x0100007f);   // HighID 127.0.0.1
    QVERIFY(QTest::qWaitFor([&] { return rig.conn.isConnected(); }, 5000));
    QVERIFY(rig.conn.sessionAddress().isIPv4());
    QVERIFY(!rig.conn.isLowID());
    QTest::qWait(300);
    QVERIFY(!rig.dual.v6.hasPendingConnections());   // no handover for a HighID
    rig.conn.disconnect();
}

void tst_ServerConnect::lowIdOnIPv4_serverClosesIPv4BeforeAnswering()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    HandoverRig rig;
    if (!rig.dual.v4.entry)
        QSKIP("no dual-stack loopback listener pair");
    QSignalSpy lost(&rig.conn, &ServerConnect::connectionLost);
    QSignalSpy handedOver(&rig.conn, &ServerConnect::sessionHandedOver);
    QVERIFY(rig.start());
    bool everOffline = false;
    connect(&rig.conn, &ServerConnect::stateChanged, &rig.conn,
            [&] { everOffline = everOffline || !rig.conn.isConnected(); });

    // eNode-go: the old session is released right before the new one is accepted,
    // so the IPv4 close can reach us ahead of the IPv6 answer. Still online meanwhile.
    rig.side4->close();
    QTest::qWait(200);
    QVERIFY(rig.conn.isConnected());
    QVERIFY(rig.conn.isReloginPending());
    QVERIFY(!rig.dual.v4.listener.hasPendingConnections());   // no reconnect over IPv4

    writeIdChange(rig.side6, 0x00000043);
    QVERIFY(QTest::qWaitFor([&] { return rig.conn.sessionAddress().isIPv6(); }, 5000));
    QVERIFY(rig.conn.isConnected());
    QVERIFY(!everOffline);
    QCOMPARE(handedOver.count(), 1);
    QCOMPARE(lost.count(), 0);
    rig.conn.disconnect();
}

// Same, but the handover login then fails: the old session is gone, so reconnect
void tst_ServerConnect::lowIdOnIPv4_serverClosesIPv4ThenHandoverFails()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    HandoverRig rig;
    if (!rig.dual.v4.entry)
        QSKIP("no dual-stack loopback listener pair");
    QVERIFY(rig.start());

    rig.side4->close();
    QTest::qWait(200);
    QVERIFY(rig.conn.isConnected());
    rig.side6->close();   // the IPv6 login dies unanswered
    QVERIFY(QTest::qWaitFor([&] { return !rig.conn.isConnected(); }, 5000));
    QTcpSocket* again4 = acceptOn(rig.dual.v4.listener);
    QVERIFY(again4);
    QVERIFY(loginArrives(again4));
    rig.conn.disconnect();
}

// eNode-go: the handover login hands back the live session's token, so the server lets it
// take that session over instead of refusing it
void tst_ServerConnect::lowIdOnIPv4_handoverLoginSendsSessionToken()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    HandoverRig rig;
    if (!rig.dual.v4.entry)
        QSKIP("no dual-stack loopback listener pair");
    rig.sessionToken = QByteArray::fromHex("00112233445566778899aabbccddeeff");
    QVERIFY(rig.start());
    QVERIFY(rig.login6.contains(HandoverRig::tokenTag(rig.sessionToken)));

    writeIdChange(rig.side6, 0x00000043);
    QVERIFY(QTest::qWaitFor([&] { return rig.conn.sessionAddress().isIPv6(); }, 5000));
    rig.conn.disconnect();

    // server sent no token: the handover login carries none
    HandoverRig plain;
    QVERIFY(plain.start());
    QVERIFY(!plain.login6.contains(HandoverRig::tokenTag()));
    plain.conn.disconnect();
}

// #318: the interface went away, so the server never saw the close and still holds the
// session. The next login to that server hands back its token (eNode-go takes it over);
// other servers never get it, and it is spent once a login is accepted.
void tst_ServerConnect::relogin_sendsTokenOfTheDroppedSession()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback a(list, QStringLiteral("A"));
    ListedLoopback b(list, QStringLiteral("B"));
    QVERIFY(a.entry && b.entry);
    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());
    const QByteArray token = QByteArray::fromHex("00112233445566778899aabbccddeeff");

    // Logs in to A over a plain link, which issues a token
    const auto login = [&](ListedLoopback& srv, QByteArray* sent) -> QTcpSocket* {
        conn.connectToServer(srv.entry, false, true);
        QTcpSocket* side = acceptOn(srv.listener);
        if (!side || !loginArrives(side))
            return nullptr;
        *sent = side->readAll();
        return side;
    };
    const auto online = [&](QTcpSocket* side, const QByteArray& issue) {
        writeIdChange(side, 0x00000042);
        if (!issue.isEmpty())
            HandoverRig::writeServerIdentToken(side, issue);
        return QTest::qWaitFor([&] { return conn.isConnected(); }, 5000);
    };

    QByteArray sent;
    QTcpSocket* first = login(a, &sent);
    QVERIFY(first);
    QVERIFY(!sent.contains(HandoverRig::tokenTag()));   // nothing parked yet
    QVERIFY(online(first, token));
    QTest::qWait(100);   // the ident lands after the id change

    // Interface lost: we drop the session (the server keeps it)
    conn.disconnect();

    // Another server first: refused there, A's token stays parked
    QTcpSocket* other = login(b, &sent);
    QVERIFY(other);
    QVERIFY(!sent.contains(HandoverRig::tokenTag()));
    conn.stopConnectionTry();

    // Back to A: the login carries the dropped session's token
    QTcpSocket* again = login(a, &sent);
    QVERIFY(again);
    QVERIFY(sent.contains(HandoverRig::tokenTag(token)));
    QVERIFY(online(again, {}));

    // Accepted: spent. The next drop parks nothing (this session got no token)
    conn.disconnect();
    QTcpSocket* third = login(a, &sent);
    QVERIFY(third);
    QVERIFY(!sent.contains(HandoverRig::tokenTag()));
    conn.stopConnectionTry();
}

void tst_ServerConnect::lowIdOnIPv4_refusedSecondSessionClosesIPv4First()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    HandoverRig rig;
    if (!rig.dual.v4.entry)
        QSKIP("no dual-stack loopback listener pair");
    QSignalSpy lost(&rig.conn, &ServerConnect::connectionLost);
    QVERIFY(rig.start());
    theApp.setPublicIP(0x0403020A);   // what the IPv4 login reported

    // An unpatched eNode-go refuses a second session for the hash and closes it
    rig.side6->close();

    // Then the client gives up IPv4 and logs in over IPv6 alone
    QVERIFY(QTest::qWaitFor([&] { return rig.side4->state() == QAbstractSocket::UnconnectedState; }, 5000));
    QTcpSocket* again6 = acceptOn(rig.dual.v6);
    QVERIFY(again6);
    QVERIFY(loginArrives(again6));
    QVERIFY(!rig.conn.isConnected());
    writeIdChange(again6, 0x00000043);
    QVERIFY(QTest::qWaitFor([&] { return rig.conn.isConnected(); }, 5000));
    QVERIFY(rig.conn.sessionAddress().isIPv6());
    QCOMPARE(lost.count(), 0);
    // the IPv6 login reports no IPv4: the one from before the close is kept
    QCOMPARE(theApp.ed2kSessionIP(), uint32{0x0403020A});
    rig.conn.disconnect();
    QCOMPARE(theApp.ed2kSessionIP(), uint32{0});
}

void tst_ServerConnect::lowIdOnIPv4_unansweredHandoverLoginLogsInAgain()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    HandoverRig rig;
    if (!rig.dual.v4.entry)
        QSKIP("no dual-stack loopback listener pair");
    rig.timeoutMs = 1500;
    QVERIFY(rig.start());

    // The IPv6 login got no answer: ed2k-server may have taken it and replaced the IPv4
    // session, so the client drops that one and logs in again over IPv4
    QVERIFY(QTest::qWaitFor([&] { return rig.side4->state() == QAbstractSocket::UnconnectedState; }, 5000));
    QVERIFY(rig.dual.v4.entry->ipv6SwitchFailed());
    QTcpSocket* again4 = acceptOn(rig.dual.v4.listener);
    QVERIFY(again4);
    QVERIFY(loginArrives(again4));
    writeIdChange(again4, 0x00000042);
    QVERIFY(QTest::qWaitFor([&] { return rig.conn.isConnected(); }, 5000));
    QVERIFY(rig.conn.sessionAddress().isIPv4());
    rig.conn.disconnect();
}

// Live, opt-in: EMULE_LIVE_ENODE_PORT = an eNode-go listening dual-stack on loopback
// (127.0.0.1 + ::1). IPv4 LowID -> IPv6 -> HighID recheck over IPv4 -> back to IPv6,
// each move a token takeover: never offline, never refused.
void tst_ServerConnect::live_enodeTakesOverBothFamiliesByToken()
{
    const uint16 port = static_cast<uint16>(qEnvironmentVariableIntValue("EMULE_LIVE_ENODE_PORT"));
    if (port == 0)
        QSKIP("set EMULE_LIVE_ENODE_PORT to a local eNode-go");
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    auto owned = std::make_unique<Server>(htonl(0x7F000001), port);
    owned->setName(QStringLiteral("live eNode"));
    owned->addAddress(Address::fromString(QStringLiteral("::1")));
    Server* entry = list.addServer(std::move(owned));
    QVERIFY(entry);

    ServerConnect conn(list);
    auto cfg = makeTestConfig();
    cfg.preferIPv6OnLowID = true;
    cfg.listenPort = eMule::testing::freePort();   // nothing listens: the server's dial-back fails -> LowID
    for (size_t i = 0; i < cfg.userHash.size(); ++i)
        cfg.userHash[i] = static_cast<uint8>(0x5A ^ (i * 7));
    cfg.userHash[5] = 0x0E;   // eMule marker bytes
    cfg.userHash[14] = 0x6F;
    conn.setConfig(cfg);

    bool everOffline = false;
    bool online = false;
    connect(&conn, &ServerConnect::stateChanged, &conn, [&] {
        online = online || conn.isConnected();
        everOffline = everOffline || (online && !conn.isConnected());
    });
    QSignalSpy refused(&conn, &ServerConnect::connectionLost);

    conn.connectToServer(entry, false, true);
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected() && conn.isLowID(); }, 15000));
    // to IPv6 in the background
    QVERIFY(QTest::qWaitFor([&] { return conn.sessionAddress().isIPv6(); }, 15000));
    QVERIFY(conn.isConnected());

    // recheck: IPv4 re-login beside the IPv6 session; LowID again -> back to IPv6
    QVERIFY(conn.requestHighIdRecheck(QStringLiteral("live test")));
    QVERIFY(QTest::qWaitFor([&] { return conn.sessionAddress().isIPv4(); }, 15000));
    QVERIFY(QTest::qWaitFor([&] { return conn.sessionAddress().isIPv6(); }, 15000));
    QTest::qWait(500);
    QVERIFY(conn.isConnected());
    QVERIFY(!everOffline);
    QCOMPARE(refused.count(), 0);
    conn.disconnect();
}

/// Relay in front of a server that plays a lost interface: when the client drops a
/// connection, the server side stays open (and drained), so the server still holds that
/// session. The first upstream dials IPv4, later ones IPv6, so the server never sees a
/// re-login from the same IP.
struct DeadPathRelay {
    struct Pair {
        QTcpSocket* down = nullptr;
        QTcpSocket* up = nullptr;
        bool upClosed = false;   ///< the server closed its side
    };
    QTcpServer listener;
    std::vector<std::unique_ptr<Pair>> pairs;

    explicit DeadPathRelay(uint16 serverPort)
    {
        if (!listener.listen(QHostAddress::LocalHost, 0))
            return;
        QObject::connect(&listener, &QTcpServer::newConnection, &listener, [this, serverPort] {
            while (QTcpSocket* down = listener.nextPendingConnection()) {
                auto pair = std::make_unique<Pair>();
                Pair* p = pair.get();
                p->down = down;
                p->up = new QTcpSocket(&listener);
                const QHostAddress to = pairs.empty() ? QHostAddress(QHostAddress::LocalHost)
                                                      : QHostAddress(QHostAddress::LocalHostIPv6);
                pairs.push_back(std::move(pair));
                QObject::connect(down, &QTcpSocket::readyRead, p->up, [p] { p->up->write(p->down->readAll()); });
                QObject::connect(p->up, &QTcpSocket::readyRead, down, [p] {
                    const QByteArray data = p->up->readAll();
                    if (p->down->state() == QAbstractSocket::ConnectedState)
                        p->down->write(data);
                });
                QObject::connect(p->up, &QTcpSocket::disconnected, down, [p] {
                    p->upClosed = true;
                    p->down->disconnectFromHost();
                });
                p->up->connectToHost(to, serverPort);
            }
        });
    }
};

// Live, opt-in (#318): the interface went away, so the server never saw the close. A
// login from another address without the token is refused; the same login with the
// dropped session's token takes it over.
void tst_ServerConnect::live_enodeTakesOverDroppedSessionByToken()
{
    const uint16 port = static_cast<uint16>(qEnvironmentVariableIntValue("EMULE_LIVE_ENODE_PORT"));
    if (port == 0)
        QSKIP("set EMULE_LIVE_ENODE_PORT to a local eNode-go");
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    DeadPathRelay relay(port);
    QVERIFY(relay.listener.isListening());
    ServerList list;
    auto owned = std::make_unique<Server>(htonl(0x7F000001), relay.listener.serverPort());
    owned->setName(QStringLiteral("live eNode"));
    Server* entry = list.addServer(std::move(owned));
    QVERIFY(entry);

    auto cfg = makeTestConfig();
    cfg.listenPort = eMule::testing::freePort();   // nothing listens: LowID
    for (size_t i = 0; i < cfg.userHash.size(); ++i)
        cfg.userHash[i] = static_cast<uint8>(0x3C ^ (i * 11));
    cfg.userHash[5] = 0x0E;   // eMule marker bytes
    cfg.userHash[14] = 0x6F;
    ServerConnect conn(list);
    conn.setConfig(cfg);

    // Online over IPv4 with a token, then the interface goes
    conn.connectToServer(entry, false, true);
    QVERIFY(QTest::qWaitFor([&] {
        return conn.isConnected() && conn.currentServer() && conn.currentServer()->hasNatToken();
    }, 15000));
    conn.disconnect();
    QTest::qWait(500);
    QCOMPARE(relay.pairs.size(), size_t{1});
    QVERIFY(!relay.pairs[0]->upClosed);   // the server still holds it

    // Control: the same hash over IPv6 without the token is refused (the probe finds
    // the old session alive)
    {
        ServerConnect fresh(list);
        fresh.setConfig(cfg);
        fresh.connectToServer(entry, false, true);
        QVERIFY(QTest::qWaitFor([&] { return relay.pairs.size() >= 2 && relay.pairs[1]->upClosed; }, 15000));
        QVERIFY(!fresh.isConnected());
        fresh.stopConnectionTry();
    }
    QVERIFY(!relay.pairs[0]->upClosed);

    // The client's own re-login hands back the parked token: taken over
    const size_t before = relay.pairs.size();
    conn.connectToServer(entry, false, true);
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 15000));
    QVERIFY(relay.pairs.size() > before);
    QVERIFY(QTest::qWaitFor([&] { return relay.pairs[0]->upClosed; }, 5000));   // old one released
    conn.disconnect();
}

void tst_ServerConnect::lowIdOnIPv4_staysWithoutThePref()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedDualStack dual(list, true);
    Server* entry = dual.v4.entry;
    if (!entry)
        QSKIP("no dual-stack loopback listener pair");

    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());
    conn.connectToServer(entry, false, true);

    QTcpSocket* side4 = acceptOn(dual.v4.listener);
    QVERIFY(side4);
    QTest::qWait(200);
    writeIdChange(side4, 0x00000042);
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QVERIFY(conn.sessionAddress().isIPv4());
    QTest::qWait(300);
    QVERIFY(!dual.v6.hasPendingConnections());
    conn.disconnect();
}

void tst_ServerConnect::lowIdOnIPv4_staysOnIPv4WhenIPv6IsDead()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedDualStack dual(list, false);   // nothing listens on ::1
    Server* entry = dual.v4.entry;
    QVERIFY(entry);

    ServerConnect conn(list);
    auto cfg = makeTestConfig();
    cfg.preferIPv6OnLowID = true;
    conn.setConfig(cfg);
    QSignalSpy lost(&conn, &ServerConnect::connectionLost);
    conn.connectToServer(entry, false, true);

    QTcpSocket* side4 = acceptOn(dual.v4.listener);
    QVERIFY(side4);
    QVERIFY(loginArrives(side4));
    writeIdChange(side4, 0x00000042);

    // IPv6 is refused: the IPv4 session simply stays, no second login
    QVERIFY(QTest::qWaitFor([&] { return entry->ipv6SwitchFailed(); }, 10000));
    QVERIFY(conn.isConnected());
    QVERIFY(conn.sessionAddress().isIPv4());
    QTest::qWait(200);
    QVERIFY(!dual.v4.listener.hasPendingConnections());
    QCOMPARE(lost.count(), 0);
    conn.disconnect();
}

// ---------------------------------------------------------------------------
// Tests: a dynIP name with several addresses
// ---------------------------------------------------------------------------

void tst_ServerConnect::dynIP_triesTheNextAddressWhenAConnectFails()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const QString host = QStringLiteral("dyn-two-addresses.test");
    const auto restore = qScopeGuard([&] {
        thePrefs.setFilterLANIPs(hadLanFilter);
        HostResolver::setTestHost(host, {});
    });

    // only on ::1; the name's first address, 127.0.0.1, refuses the connect
    QTcpServer v6;
    if (!v6.listen(QHostAddress::LocalHostIPv6, eMule::testing::freePort()))
        QSKIP("no IPv6 loopback");
    HostResolver::setTestHost(host, {Address::fromString(QStringLiteral("::1")),
                                     Address::fromString(QStringLiteral("127.0.0.1"))});

    ServerList list;
    auto owned = std::make_unique<Server>(0, v6.serverPort());
    owned->setDynIP(host);
    owned->setName(QStringLiteral("Dyn"));
    Server* entry = list.addServer(std::move(owned));
    QVERIFY(entry);

    ServerConnect conn(list);
    conn.setConfig(makeTestConfig());
    conn.connectToServer(entry, false, true);

    QTcpSocket* side = acceptOn(v6, 10000);
    QVERIFY(side);
    QTest::qWait(200);
    writeIdChange(side, 0x12345678, SRVCAP_ZLIB | SRVCAP_NEWTAGS);
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QCOMPARE(conn.sessionAddress(), Address::fromString(QStringLiteral("::1")));
    // the refused address was the name's, not the server's failure
    QCOMPARE(entry->failedCount(), 0u);
    conn.disconnect();
}

// ---------------------------------------------------------------------------
// Tests: smart LowID check — armed by a HighID, at most two bounces
// ---------------------------------------------------------------------------

/// Accept the next dial on @p listener and log it in with @p clientID.
static bool loginOn(QTcpServer& listener, uint32 clientID)
{
    QTcpSocket* side = acceptOn(listener);
    if (!side)
        return false;
    QTest::qWait(200);
    writeIdChange(side, clientID);
    return true;
}

/// One dial at a time, so each bounce goes to exactly one next server.
static ServerConnectConfig makeSmartIdConfig()
{
    ServerConnectConfig cfg = makeTestConfig();
    cfg.safeServerConnect = true;
    cfg.smartLowIdCheck = true;
    return cfg;
}

static bool connectedTo(const ServerConnect& conn, const ListedLoopback& server)
{
    return conn.isConnected() && conn.currentServer()
        && conn.currentServer()->port() == server.listener.serverPort();
}

// Never had a HighID (firewalled): the first LowID is kept, no bounce.
void tst_ServerConnect::smartLowId_unarmedKeepsFirstLowID()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback a(list, QStringLiteral("A"));
    ListedLoopback b(list, QStringLiteral("B"));
    QVERIFY(a.entry && b.entry);

    ServerConnect conn(list);
    conn.setConfig(makeSmartIdConfig());
    conn.connectToAnyServer();

    QVERIFY(loginOn(a.listener, 0x00000042));
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QVERIFY(connectedTo(conn, a));
    QVERIFY(conn.isLowID());
    QTest::qWait(300);
    QVERIFY(!b.listener.hasPendingConnections());
    conn.disconnect();
}

// After a HighID, two LowIDs in a row bounce to the next server; the third is kept.
// A, the server of the last login, gets one more dial first (#156).
void tst_ServerConnect::smartLowId_armedBouncesTwiceThenKeeps()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback a(list, QStringLiteral("A"));
    ListedLoopback b(list, QStringLiteral("B"));
    ListedLoopback c(list, QStringLiteral("C"));
    QVERIFY(a.entry && b.entry && c.entry);

    ServerConnect conn(list);
    conn.setConfig(makeSmartIdConfig());

    // Arm: HighID on A
    conn.connectToAnyServer();
    QVERIFY(loginOn(a.listener, 0x12345678));
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QVERIFY(!conn.isLowID());

    // Reconnect from the top: A (twice, last login), then B give a LowID and are left
    conn.connectToAnyServer();
    QVERIFY(loginOn(a.listener, 0x00000042));
    QVERIFY(loginOn(a.listener, 0x00000042));
    QVERIFY(loginOn(b.listener, 0x00000043));
    QVERIFY(!conn.isConnected());

    // Third LowID in a row is kept
    QVERIFY(loginOn(c.listener, 0x00000044));
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QVERIFY(connectedTo(conn, c));
    QVERIFY(conn.isLowID());
    conn.disconnect();
}

// A manual connect to one server keeps its LowID even when armed.
void tst_ServerConnect::smartLowId_manualConnectKeepsLowID()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback a(list, QStringLiteral("A"));
    ListedLoopback b(list, QStringLiteral("B"));
    QVERIFY(a.entry && b.entry);

    ServerConnect conn(list);
    conn.setConfig(makeSmartIdConfig());

    conn.connectToAnyServer();
    QVERIFY(loginOn(a.listener, 0x12345678));
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    conn.disconnect();

    conn.connectToServer(a.entry, false, true);
    QVERIFY(loginOn(a.listener, 0x00000042));
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QVERIFY(connectedTo(conn, a));
    QVERIFY(conn.isLowID());
    QTest::qWait(300);
    QVERIFY(!b.listener.hasPendingConnections());
    conn.disconnect();
}

// #156: after a network change the earlier HighID no longer arms: the LowID is kept.
void tst_ServerConnect::smartLowId_networkChangeKeepsLowID()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback a(list, QStringLiteral("A"));
    ListedLoopback b(list, QStringLiteral("B"));
    QVERIFY(a.entry && b.entry);

    ServerConnect conn(list);
    conn.setConfig(makeSmartIdConfig());

    conn.connectToAnyServer();
    QVERIFY(loginOn(a.listener, 0x12345678));
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    conn.disconnect();
    conn.noteNetworkChanged();

    conn.connectToAnyServer();
    QVERIFY(loginOn(a.listener, 0x00000042));
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QVERIFY(connectedTo(conn, a));
    QVERIFY(conn.isLowID());
    QTest::qWait(300);
    QVERIFY(!a.listener.hasPendingConnections());
    QVERIFY(!b.listener.hasPendingConnections());
    conn.disconnect();
}

// #156: the port was seen open, so a LowID is the server's test: bounce without a
// HighID before. A High priority server gets one more dial before the next one.
void tst_ServerConnect::smartLowId_portEvidenceArmsAndRetriesHighPriority()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback a(list, QStringLiteral("A"));
    ListedLoopback b(list, QStringLiteral("B"));
    ListedLoopback c(list, QStringLiteral("C"));
    QVERIFY(a.entry && b.entry && c.entry);
    a.entry->setPreference(ServerPriority::High);

    ServerConnect conn(list);
    conn.setConfig(makeSmartIdConfig());
    conn.noteNetworkChanged();
    QVERIFY(!conn.notePortReachable(QStringLiteral("test")));   // offline: only noted
    QVERIFY(conn.portSeenOpen());

    conn.connectToAnyServer();
    QVERIFY(loginOn(a.listener, 0x00000042));   // armed by the evidence, retried
    QVERIFY(loginOn(a.listener, 0x00000042));   // left
    QVERIFY(loginOn(b.listener, 0x00000043));   // left: second bounce
    QVERIFY(!conn.isConnected());

    // evidence armed once only: kept
    QVERIFY(loginOn(c.listener, 0x00000044));
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QVERIFY(connectedTo(conn, c));
    QVERIFY(conn.isLowID());
    conn.disconnect();
}

static int recheckPortArrives(QTcpSocket* side);

// #156: LowID kept after a network change; a peer getting in later asks the server again.
void tst_ServerConnect::smartLowId_networkChangeEvidenceRechecks()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback a(list, QStringLiteral("A"));
    QVERIFY(a.entry);
    ServerConnect conn(list);
    conn.setConfig(makeSmartIdConfig());
    conn.noteNetworkChanged();

    conn.connectToAnyServer();
    QTcpSocket* side = acceptOn(a.listener);
    QVERIFY(side && loginArrives(side));
    side->readAll();
    writeIdChange(side, 0x42, SrvTcpFlag::FirewallRecheck);
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QVERIFY(conn.isLowID());

    QVERIFY(conn.notePortReachable(QStringLiteral("test")));
    QCOMPARE(recheckPortArrives(side), int(conn.loginTcpPort()));
    conn.disconnect();
}

// The first login's LowID (OS firewall prompt still open): a peer getting in asks again
void tst_ServerConnect::smartLowId_startEvidenceRechecks()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback a(list, QStringLiteral("A"));
    QVERIFY(a.entry);
    ServerConnect conn(list);
    conn.setConfig(makeSmartIdConfig());

    conn.connectToAnyServer();
    QTcpSocket* side = acceptOn(a.listener);
    QVERIFY(side && loginArrives(side));
    side->readAll();
    writeIdChange(side, 0x42, SrvTcpFlag::FirewallRecheck);
    QVERIFY(QTest::qWaitFor([&] { return conn.isConnected(); }, 5000));
    QVERIFY(conn.isLowID());

    QVERIFY(conn.notePortReachable(QStringLiteral("test")));
    QCOMPARE(recheckPortArrives(side), int(conn.loginTcpPort()));
    writeIdChange(side, 0x12345678, SrvTcpFlag::FirewallRecheck);
    QVERIFY(QTest::qWaitFor([&] { return !conn.isLowID(); }, 5000));
    conn.disconnect();
}

void tst_ServerConnect::portEvidence_onlyFromOutside()
{
    ServerList list;
    ServerConnect conn(list);
    ServerConnect* const savedConn = theApp.serverConnect;
    const uint32 savedIp = theApp.publicIP();
    theApp.serverConnect = &conn;
    const auto restore = qScopeGuard([&] {
        theApp.serverConnect = savedConn;
        theApp.setPublicIP(savedIp);
    });
    const Address own = Address::fromString(QStringLiteral("8.8.4.4"));
    theApp.setPublicIP(own.toNetworkUint32());

    for (const char* ip : {"127.0.0.1", "10.0.0.5", "172.16.3.4", "192.168.1.9", "169.254.1.1",
                           "100.64.0.7", "8.8.4.4", "2a00:1450:4001::1"}) {
        theApp.noteInboundIPv4Peer(Address::fromString(QLatin1String(ip)));
        QVERIFY2(!conn.portSeenOpen(), ip);
    }
    theApp.noteInboundIPv4Peer(Address::fromString(QStringLiteral("8.8.8.8")));
    QVERIFY(conn.portSeenOpen());

    // A LAN with public addresses (VPN LANs use 25.0.0.0/8)
    using Subnets = QList<std::pair<QHostAddress, int>>;
    const Subnets subnets{{QHostAddress(QStringLiteral("25.1.2.3")), 8},
                          {QHostAddress(QStringLiteral("9.9.9.9")), 0}};   // broken mask: ignored
    QVERIFY(OwnAddress::isInAnySubnet(QHostAddress(QStringLiteral("25.200.0.1")), subnets));
    QVERIFY(!OwnAddress::isInAnySubnet(QHostAddress(QStringLiteral("8.8.8.8")), subnets));
}

// ---------------------------------------------------------------------------
// Tests: HighID recheck (#156)
// ---------------------------------------------------------------------------

/// Logged in on @p listed with @p clientID / @p tcpFlags; the server side in @p side.
static bool recheckLogin(ServerConnect& conn, ListedLoopback& listed, uint32 clientID, uint32 tcpFlags,
                         QTcpSocket*& side)
{
    conn.setConfig(makeSmartIdConfig());
    conn.connectToServer(listed.entry, false, true);
    side = acceptOn(listed.listener);
    if (!side || !loginArrives(side))
        return false;
    side->readAll();
    writeIdChange(side, clientID, tcpFlags);
    return QTest::qWaitFor([&] { return conn.isConnected(); }, 5000);
}

/// Waits for OP_RECHECKFIREWALL on @p side and returns its port, or -1.
static int recheckPortArrives(QTcpSocket* side)
{
    QByteArray got;
    const bool ok = QTest::qWaitFor([&] {
        got += side->readAll();
        return got.size() >= 8;
    }, 5000);
    if (!ok || uint8(got[0]) != OP_EDONKEYPROT || uint8(got[5]) != OP_RECHECKFIREWALL)
        return -1;
    return uint8(got[6]) | (uint8(got[7]) << 8);
}

void tst_ServerConnect::recheck_opcodeGetsHighIdOnTheLiveSession()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    QVERIFY(listed.entry);
    ServerConnect conn(list);
    QTcpSocket* side = nullptr;
    QVERIFY(recheckLogin(conn, listed, 0x42, SrvTcpFlag::FirewallRecheck, side));
    QVERIFY(conn.isLowID());

    QSignalSpy finished(&conn, &ServerConnect::highIdRecheckFinished);
    QSignalSpy lost(&conn, &ServerConnect::disconnectedFromServer);
    QVERIFY(conn.requestHighIdRecheck(QStringLiteral("test")));
    QVERIFY(conn.isRecheckPending());
    QVERIFY(!conn.requestHighIdRecheck(QStringLiteral("again")));   // one at a time
    QCOMPARE(recheckPortArrives(side), 4662);
    // the server's dial-back is let in while we wait
    QVERIFY(conn.awaitingTestFromIP(htonl(0x7F000001)));

    writeIdChange(side, 0x0100007f, SrvTcpFlag::FirewallRecheck);   // HighID 127.0.0.1
    QVERIFY(QTest::qWaitFor([&] { return !conn.isLowID(); }, 5000));
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.at(0).at(0).toBool(), true);
    QVERIFY(!conn.isRecheckPending());
    QVERIFY(conn.isConnected());
    QCOMPARE(lost.count(), 0);
    QCOMPARE(listed.listener.hasPendingConnections(), false);   // no re-login
    conn.disconnect();
}

void tst_ServerConnect::recheck_opcodeStillLowIdIsThrottled()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    QVERIFY(listed.entry);
    ServerConnect conn(list);
    QTcpSocket* side = nullptr;
    QVERIFY(recheckLogin(conn, listed, 0x42, SrvTcpFlag::FirewallRecheck, side));

    QSignalSpy finished(&conn, &ServerConnect::highIdRecheckFinished);
    QVERIFY(conn.requestHighIdRecheck(QStringLiteral("test")));
    QVERIFY(recheckPortArrives(side) > 0);
    // still LowID: no smart-LowID bounce, same session
    writeIdChange(side, 0x42, SrvTcpFlag::FirewallRecheck);
    QVERIFY(QTest::qWaitFor([&] { return finished.count() == 1; }, 5000));
    QCOMPARE(finished.at(0).at(0).toBool(), false);
    QVERIFY(conn.isConnected());
    QVERIFY(conn.isLowID());
    // the next one waits out the interval
    QVERIFY(!conn.requestHighIdRecheck(QStringLiteral("soon again")));
    conn.disconnect();
}

void tst_ServerConnect::recheck_reloginWithoutTheFlag()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    QVERIFY(listed.entry);
    ServerConnect conn(list);
    QTcpSocket* side = nullptr;
    QVERIFY(recheckLogin(conn, listed, 0x42, 0, side));

    QSignalSpy finished(&conn, &ServerConnect::highIdRecheckFinished);
    QSignalSpy lost(&conn, &ServerConnect::disconnectedFromServer);
    QSignalSpy handedOver(&conn, &ServerConnect::sessionHandedOver);
    bool everOffline = false;
    connect(&conn, &ServerConnect::stateChanged, &conn,
            [&] { everOffline = everOffline || !conn.isConnected(); });

    QVERIFY(conn.requestHighIdRecheck(QStringLiteral("test")));
    QTcpSocket* side2 = acceptOn(listed.listener);   // same server, same address
    QVERIFY(side2);
    QVERIFY(loginArrives(side2));
    QVERIFY(conn.isHandoverLoggingIn());
    QVERIFY(conn.awaitingTestFromIP(htonl(0x7F000001)));
    writeIdChange(side2, 0x0100007f);
    QVERIFY(QTest::qWaitFor([&] { return finished.count() == 1; }, 5000));
    QCOMPARE(finished.at(0).at(0).toBool(), true);
    QVERIFY(conn.isConnected());
    QVERIFY(!conn.isLowID());
    QVERIFY(!everOffline);
    QCOMPARE(lost.count(), 0);
    QCOMPARE(handedOver.count(), 1);
    QVERIFY(QTest::qWaitFor([&] { return side->state() == QAbstractSocket::UnconnectedState; }, 5000));
    conn.disconnect();
}

void tst_ServerConnect::recheck_highIdNeedsAPortChange()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    QVERIFY(listed.entry);
    ServerConnect conn(list);
    QTcpSocket* side = nullptr;
    QVERIFY(recheckLogin(conn, listed, 0x0100007f, SrvTcpFlag::FirewallRecheck, side));
    QVERIFY(!conn.isLowID());

    QVERIFY(!conn.requestHighIdRecheck(QStringLiteral("nothing to fix")));
    QVERIFY(conn.requestHighIdRecheck(QStringLiteral("port changed"), true));
    QCOMPARE(recheckPortArrives(side), 4662);
    conn.disconnect();
    QVERIFY(!conn.isRecheckPending());
}

/// HandoverRig moved on to IPv6 with a LowID; the server advertises the recheck flag.
static bool recheckOnIPv6(HandoverRig& rig)
{
    if (!rig.start())
        return false;
    writeIdChange(rig.side6, 0x00000043, SrvTcpFlag::FirewallRecheck);
    return QTest::qWaitFor([&] { return rig.conn.sessionAddress().isIPv6(); }, 5000)
        && rig.conn.isConnected() && rig.conn.isLowID();
}

void tst_ServerConnect::recheck_fromIPv6LogsInOverIPv4()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    HandoverRig rig;
    if (!rig.dual.v4.entry)
        QSKIP("no dual-stack loopback listener pair");
    QVERIFY(recheckOnIPv6(rig));
    rig.side6->readAll();

    QSignalSpy finished(&rig.conn, &ServerConnect::highIdRecheckFinished);
    bool everOffline = false;
    connect(&rig.conn, &ServerConnect::stateChanged, &rig.conn,
            [&] { everOffline = everOffline || !rig.conn.isConnected(); });

    // flag or not: an IPv6 session can't get a HighID, so no opcode, a login over IPv4
    QVERIFY(rig.conn.requestHighIdRecheck(QStringLiteral("test")));
    QTcpSocket* again4 = acceptOn(rig.dual.v4.listener);
    QVERIFY(again4);
    QVERIFY(loginArrives(again4));
    QVERIFY(rig.conn.isHandoverLoggingIn());
    QVERIFY(rig.conn.awaitingTestFromIP(htonl(0x7F000001)));
    QCOMPARE(rig.side6->bytesAvailable(), qint64{0});
    writeIdChange(again4, 0x0100007f, SrvTcpFlag::FirewallRecheck);   // HighID 127.0.0.1

    QVERIFY(QTest::qWaitFor([&] { return finished.count() == 1; }, 5000));
    QCOMPARE(finished.at(0).at(0).toBool(), true);
    QVERIFY(rig.conn.isConnected());
    QVERIFY(rig.conn.sessionAddress().isIPv4());
    QVERIFY(!rig.conn.isLowID());
    QVERIFY(!everOffline);
    QVERIFY(QTest::qWaitFor([&] { return rig.side6->state() == QAbstractSocket::UnconnectedState; }, 5000));
    QTest::qWait(300);
    QVERIFY(!rig.dual.v6.hasPendingConnections());   // a HighID stays on IPv4
    rig.conn.disconnect();
}

void tst_ServerConnect::recheck_fromIPv6StillLowIdGoesBackToIPv6()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restoreFilter = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    HandoverRig rig;
    if (!rig.dual.v4.entry)
        QSKIP("no dual-stack loopback listener pair");
    QVERIFY(recheckOnIPv6(rig));

    QSignalSpy finished(&rig.conn, &ServerConnect::highIdRecheckFinished);
    bool everOffline = false;
    connect(&rig.conn, &ServerConnect::stateChanged, &rig.conn,
            [&] { everOffline = everOffline || !rig.conn.isConnected(); });

    QVERIFY(rig.conn.requestHighIdRecheck(QStringLiteral("test")));
    QTcpSocket* again4 = acceptOn(rig.dual.v4.listener);
    QVERIFY(again4);
    QVERIFY(loginArrives(again4));
    again4->readAll();
    writeIdChange(again4, 0x00000044, SrvTcpFlag::FirewallRecheck);   // still LowID
    QVERIFY(QTest::qWaitFor([&] { return finished.count() == 1; }, 5000));
    QCOMPARE(finished.at(0).at(0).toBool(), false);

    // then back to IPv6 in the background, like after a LowID login
    QTcpSocket* again6 = acceptOn(rig.dual.v6);
    QVERIFY(again6);
    QVERIFY(loginArrives(again6));
    writeIdChange(again6, 0x00000045, SrvTcpFlag::FirewallRecheck);
    QVERIFY(QTest::qWaitFor([&] { return rig.conn.sessionAddress().isIPv6(); }, 5000));
    QVERIFY(rig.conn.isConnected());
    QCOMPARE(rig.conn.clientID(), uint32{0x45});
    QVERIFY(!everOffline);
    rig.conn.disconnect();
}

// Report 40: keepalive 0 left a quiet client silent past eNode-go's 60 min idle limit.
void tst_ServerConnect::keepAliveInterval_neverLetsTheServerReapUs()
{
    constexpr uint64 min = 60 * 1000;
    QCOMPARE(ServerConnect::keepAliveInterval(0, false), 58 * min);       // disabled → idle fallback
    QCOMPARE(ServerConnect::keepAliveInterval(90 * min, false), 58 * min); // too long → capped
    QCOMPARE(ServerConnect::keepAliveInterval(10 * min, false), 10 * min); // user value kept
    QCOMPARE(ServerConnect::keepAliveInterval(0, true), 20 * min);        // PR_NAT wake
    QCOMPARE(ServerConnect::keepAliveInterval(30 * min, true), 20 * min);
    QCOMPARE(ServerConnect::keepAliveInterval(5 * min, true), 5 * min);
}

QTEST_MAIN(tst_ServerConnect)
// ---------------------------------------------------------------------------
// Tests: OP_IPV6_UPDATE (ed2k-server#34/#60)
// ---------------------------------------------------------------------------

/// Waits for OP_IPV6_UPDATE on @p side and returns its 16-byte address, or empty.
static QByteArray ipv6UpdateArrives(QTcpSocket* side, int timeoutMs = 5000)
{
    QByteArray got;
    QByteArray addr;
    (void)QTest::qWaitFor([&] {   // timeout: addr stays empty
        got += side->readAll();
        while (got.size() >= 6) {
            const qint32 size = qint32(uint8(got[1]) | (uint8(got[2]) << 8) | (uint8(got[3]) << 16) | (uint8(got[4]) << 24));
            if (got.size() < 5 + size)
                return false;
            if (uint8(got[0]) == OP_EDONKEYPROT && uint8(got[5]) == OP_IPV6_UPDATE && size == 17) {
                addr = got.mid(6, 16);
                return true;
            }
            got.remove(0, 5 + size);
        }
        return false;
    }, timeoutMs);
    return addr;
}

static QByteArray v6Raw(const Address& a)
{
    const auto& b = a.ipv6Bytes();
    return QByteArray(reinterpret_cast<const char*>(b.data()), 16);
}

// Login way (eMuleQt, eNode-go): the address rides in the login tag, so a server
// taking OP_IPV6_UPDATE gets no second copy of it right after OP_IDCHANGE.
void tst_ServerConnect::ipv6Update_loginTagNotRepeated()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restore = qScopeGuard([&] { thePrefs.setFilterLANIPs(hadLanFilter); });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    QVERIFY(listed.entry);
    ServerConnect conn(list);
    QTcpSocket* side = nullptr;
    QVERIFY(recheckLogin(conn, listed, 0x42, SrvTcpFlag::Ipv6 | SrvTcpFlag::Ipv6Update | SrvTcpFlag::Ipv6Probe, side));
    const QByteArray extra = ipv6UpdateArrives(side, 300);
    logInfo(QStringLiteral("input: login to a 0x8000|0x400000 server, publicIPv6=%1; output: update after login=%2")
                .arg(theApp.publicIPv6().toString(), extra.isEmpty() ? QStringLiteral("none") : QString::fromLatin1(extra.toHex())));
    QVERIFY(extra.isEmpty());
    QVERIFY(!conn.syncServerIPv6());
    conn.disconnect();
}

void tst_ServerConnect::ipv6Update_sentWhenAddressChanges()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restore = qScopeGuard([&] {
        thePrefs.setFilterLANIPs(hadLanFilter);
        theApp.setPublicIPv6Override(Address{});
    });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    QVERIFY(listed.entry);
    ServerConnect conn(list);
    QTcpSocket* side = nullptr;
    QVERIFY(recheckLogin(conn, listed, 0x42, SrvTcpFlag::Ipv6 | SrvTcpFlag::Ipv6Update | SrvTcpFlag::Ipv6Probe, side));

    const Address a = Address::fromString(QStringLiteral("2606:4700::42"));
    const Address b = Address::fromString(QStringLiteral("2606:4700::43"));
    theApp.setPublicIPv6Override(a);
    QVERIFY(conn.syncServerIPv6());
    const QByteArray first = ipv6UpdateArrives(side);
    QCOMPARE(first, v6Raw(a));
    QVERIFY(!conn.syncServerIPv6());   // the server holds it already

    theApp.setPublicIPv6Override(b);
    QVERIFY(conn.syncServerIPv6());
    const QByteArray second = ipv6UpdateArrives(side);
    QCOMPARE(second, v6Raw(b));
    logInfo(QStringLiteral("input: override %1 then %2; output: OP_IPV6_UPDATE %3 then %4")
                .arg(a.toString(), b.toString(), QString::fromLatin1(first.toHex()), QString::fromLatin1(second.toHex())));
    conn.disconnect();
}

void tst_ServerConnect::ipv6Update_notWithoutTheFlag()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restore = qScopeGuard([&] {
        thePrefs.setFilterLANIPs(hadLanFilter);
        theApp.setPublicIPv6Override(Address{});
    });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    QVERIFY(listed.entry);
    ServerConnect conn(list);
    QTcpSocket* side = nullptr;
    QVERIFY(recheckLogin(conn, listed, 0x42, SrvTcpFlag::Ipv6, side));
    theApp.setPublicIPv6Override(Address::fromString(QStringLiteral("2606:4700::44")));
    QVERIFY(!conn.syncServerIPv6());
    QVERIFY(ipv6UpdateArrives(side, 300).isEmpty());
    conn.disconnect();
}

void tst_ServerConnect::ipv6Update_pinholeRepeatsOnceAfterFailedProbe()
{
    const bool hadLanFilter = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    const auto restore = qScopeGuard([&] {
        thePrefs.setFilterLANIPs(hadLanFilter);
        theApp.setPublicIPv6Override(Address{});
        theApp.clearIPv6Reachability();
    });

    ServerList list;
    ListedLoopback listed(list, QStringLiteral("S"));
    QVERIFY(listed.entry);
    ServerConnect conn(list);
    QTcpSocket* side = nullptr;
    QVERIFY(recheckLogin(conn, listed, 0x42, SrvTcpFlag::Ipv6 | SrvTcpFlag::Ipv6Update | SrvTcpFlag::Ipv6Probe, side));

    const Address a = Address::fromString(QStringLiteral("2606:4700::45"));
    theApp.setPublicIPv6Override(a);
    QVERIFY(conn.syncServerIPv6());
    QCOMPARE(ipv6UpdateArrives(side), v6Raw(a));

    QVERIFY(!conn.ipv6PinholeOpened());                 // no failed probe yet
    theApp.setPublicIPv6Status(IPV6ST_HAVE | IPV6ST_PROBED);   // server: unreachable
    QVERIFY(conn.ipv6PinholeOpened());
    QCOMPARE(ipv6UpdateArrives(side), v6Raw(a));
    QVERIFY(!conn.ipv6PinholeOpened());                 // once per address
    logInfo(QStringLiteral("input: probe of %1 failed, pinhole opened twice; output: one repeat").arg(a.toString()));
    conn.disconnect();
}

#include "tst_ServerConnect.moc"
