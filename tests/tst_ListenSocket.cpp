/// @file tst_ListenSocket.cpp
/// @brief Tests for ListenSocket + ClientReqSocket.

#include "TestHelpers.h"
#include "TestPorts.h"
#include "app/AppContext.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "ipfilter/IPFilter.h"
#include "net/Address.h"
#include "net/ClientReqSocket.h"
#include "net/EMSocket.h"
#include "net/ListenConflict.h"
#include "net/ListenSocket.h"
#include "net/Packet.h"
#include "prefs/Preferences.h"
#include "stats/Statistics.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"

#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QTest>

#include <cstring>
#include <utility>
#include <vector>

#ifdef Q_OS_UNIX
#include <sys/resource.h>
#include <unistd.h>
#endif

using namespace eMule;

namespace {

// ---------------------------------------------------------------------------
// A ClientReqSocket that can be handed a packet without a wire
//
// packetReceived() is protected, so a subclass is the way in. deliver() frames the payload
// exactly the way EMSocket::onReadyRead does — the Packet(const char* header) ctor plus a
// standalone `new char[size + 1]` pBuffer — because that is the ownership shape
// unPackPacket() then frees (EMSocket.cpp:265-268 vs Packet.cpp:179-185). Building the
// Packet any other way would exercise a buffer arrangement production never sees.
// ---------------------------------------------------------------------------

class PacketProbeSocket : public ClientReqSocket {
    Q_OBJECT

public:
    /// Which dispatch a packet came out of, plus what it carried.
    struct Received {
        QByteArray payload;
        uint8 opcode = 0;
        uint8 protocol = 0;      ///< only packetForClient reports one; else 0
        QByteArray via;          ///< "ext" | "client" | "hello" | "fileRequest"
    };

    std::vector<Received> received;

    PacketProbeSocket()
    {
        const auto record = [this](const QByteArray& via) {
            return [this, via](const uint8* data, uint32 size, uint8 opcode) {
                received.push_back({ QByteArray(reinterpret_cast<const char*>(data),
                                                static_cast<int>(size)),
                                     opcode, 0, via });
            };
        };
        connect(this, &ClientReqSocket::extPacketReceived, this, record("ext"));
        connect(this, &ClientReqSocket::helloReceived, this, record("hello"));
        connect(this, &ClientReqSocket::fileRequestReceived, this, record("fileRequest"));
        connect(this, &ClientReqSocket::packetForClient, this,
                [this](const uint8* data, uint32 size, uint8 opcode, uint8 protocol) {
                    received.push_back({ QByteArray(reinterpret_cast<const char*>(data),
                                                    static_cast<int>(size)),
                                         opcode, protocol, "client" });
                });
    }

    /// Run one framed packet through the real dispatch. Returns packetReceived()'s verdict,
    /// which is what EMSocket uses to decide whether to keep draining the read buffer.
    bool deliver(uint8 protocol, uint8 opcode, const QByteArray& payload)
    {
        char header[kPacketHeaderSize];
        auto* h = reinterpret_cast<HeaderStruct*>(header);
        h->eDonkeyID = protocol;
        h->packetLength = static_cast<uint32>(payload.size()) + 1;
        h->command = opcode;

        Packet packet(header);
        packet.pBuffer = new char[packet.size + 1];
        std::memcpy(packet.pBuffer, payload.constData(), packet.size);
        return packetReceived(&packet);
    }

    [[nodiscard]] bool isTornDown() const { return m_deleteThis; }
};

/// Payload with a realistic compression ratio. Deliberately not a run of zeros: those
/// compress ~1000:1 and land the inflate ladder somewhere no real packet reaches (see
/// packedPacket_underCapButOver50kSucceeds for why the ratio decides the outcome).
QByteArray compressibleBody(int bytes)
{
    QByteArray out;
    out.reserve(bytes + 8);
    quint32 x = 0x12345678u;
    while (out.size() < bytes) {
        x = x * 1664525u + 1013904223u;      // deterministic — no seeded RNG in tests
        out.append(static_cast<char>(x >> 24));
        out.append(static_cast<char>(x >> 16));
        out.append("\x00\x01\x02\x03", 4);   // structure, so zlib has something to find
    }
    out.truncate(bytes);
    return out;
}

/// The wire bytes a peer sends after zlib-packing `body`, produced by the very same
/// Packet::packPacket() our own emitter uses for source answers over 354 bytes
/// (KnownFile.cpp:915-917). Returns an empty array when the body did not compress.
QByteArray packBody(const QByteArray& body, uint8 opcode)
{
    Packet packet(opcode, static_cast<uint32>(body.size()), OP_EMULEPROT);
    std::memcpy(packet.pBuffer, body.constData(), static_cast<std::size_t>(body.size()));
    packet.packPacket();
    if (packet.prot != OP_PACKEDPROT)
        return {};
    return QByteArray(packet.pBuffer, static_cast<int>(packet.size));
}

} // namespace

class tst_ListenSocket : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();

    void constructionDefaults();
    void startAndStopListening();
    void portHeldOnIPv4WildcardIsRefused();
    void bindAddress_narrowsListenerAndOutgoing();
    void bindAddress_unusableLiteralFailsClosed();
    void acceptIncomingConnection();
    void clientReqSocketDefaults();
    void clientReqSocketTimeout();

    // Timeout extensions — MFC srchybrid/ListenSocket.cpp:139-147
    void clientReqSocketTimeout_extendedForBuddy();
    void clientReqSocketTimeout_silentBuddyDroppedDespiteOwnPings();
    void clientReqSocketTimeout_legacyBuddyKeepsIdleRule();
    void clientReqSocketTimeout_extendedForUploadingClient();
    void clientReqSocketTimeout_extendedForChattingClient();
    void clientReqSocketTimeout_notExtendedWhileDownloadingFromPeer();
    void tooManySockets();
    void statisticsUpdate();
    void maxConnectionReached_pausesAccepting();
    void acceptError_doesNotStopAcceptingForGood();
    void halfOpenSocketsLimitDialling();
    void dialsCountAgainstThePerFiveSecondLimit();

    // Accept-path guards — MFC CListenSocket::OnAccept / AcceptConnectionCond
    void incomingConnection_rejectsFilteredIP();
    void incomingConnection_rejectsBannedClient();
    void incomingConnection_acceptsCleanIP();
    void incomingConnection_dropsBeforeHelloEndInABan();

    // OP_PACKEDPROT decompression — MFC CClientReqSocket::PacketReceived
    // (srchybrid/ListenSocket.cpp:1804-1809)
    void packedPacket_isDecompressedBeforeDispatch();
    void packedPacket_reportsWireSizeToStatistics();
    void uncompressedEmulePacket_dispatchIsUnchanged();
    void edonkeyPacket_dispatchIsUnchanged();
    void corruptPackedPayload_isDroppedWithoutDisconnect();
    void packedPacket_underCapButOver50kSucceeds();
    void packedPacket_overCapIsDroppedGracefully();
    void packedPacket_alwaysRoutesToExtDispatch();

    // A packet that fails to parse ends the connection — MFC ListenSocket.cpp:1830-1865
    void malformedPacket_disconnectsPeer();
    void nonStdException_isCaughtAndDisconnects();

    // Nothing before the hello — MFC ListenSocket.cpp:1793-1819
    void inboundSocket_nonHelloEd2kPacketIsRejected();
    void inboundSocket_helloOpensTheGate();
    void inboundSocket_portTestIsExemptBeforeHello();
    void inboundSocket_packedNonHelloIsRejectedAfterUnpack();
    void outboundSocket_isNotGated();
    void unknownProtocol_disconnectsAndChargesOverhead();

private:
    /// Open a connection to `listener` and give it a chance to be accepted or rejected.
    /// Returns how many newClientConnection signals fired.
    static qsizetype probeConnection(ListenSocket& listener);

    std::unique_ptr<IPFilter> m_ipFilter;
    std::unique_ptr<ClientList> m_clientList;
    std::unique_ptr<Statistics> m_statistics;
};

// ---------------------------------------------------------------------------
// Fixture — the accept path now consults theApp.ipFilter / clientList / statistics
// ---------------------------------------------------------------------------

void tst_ListenSocket::init()
{
    m_ipFilter = std::make_unique<IPFilter>();
    m_clientList = std::make_unique<ClientList>();
    m_statistics = std::make_unique<Statistics>();

    theApp.ipFilter = m_ipFilter.get();
    theApp.clientList = m_clientList.get();
    theApp.statistics = m_statistics.get();
}

void tst_ListenSocket::cleanup()
{
    theApp.ipFilter = nullptr;
    theApp.clientList = nullptr;
    theApp.statistics = nullptr;

    m_statistics.reset();
    m_clientList.reset();
    m_ipFilter.reset();
}

qsizetype tst_ListenSocket::probeConnection(ListenSocket& listener)
{
    QSignalSpy spy(&listener, &ListenSocket::newClientConnection);

    QTcpSocket client;
    client.connectToHost(QHostAddress::LocalHost, listener.serverPort());
    if (!client.waitForConnected(5000))
        return -1;

    // A rejection produces no signal, so we cannot QTRY_ on a count going up. Pump the
    // event loop long enough for incomingConnection() to have run either way.
    QTest::qWait(300);
    client.close();
    return spy.count();
}

// ---------------------------------------------------------------------------
// Test: construction defaults
// ---------------------------------------------------------------------------

void tst_ListenSocket::constructionDefaults()
{
    ListenSocket listener;
    QCOMPARE(listener.openSockets(), 0u);
    QCOMPARE(listener.connectedPort(), static_cast<uint16>(0));
    QCOMPARE(listener.peakConnections(), 0u);
}

// ---------------------------------------------------------------------------
// Test: start and stop listening
// ---------------------------------------------------------------------------

void tst_ListenSocket::startAndStopListening()
{
    ListenSocket listener;
    QVERIFY(listener.startListening(eMule::testing::freePort()));
    QVERIFY(listener.connectedPort() != 0 || listener.isListening());

    listener.stopListening();
    QVERIFY(!listener.isListening());
}

// Windows binds a dual-stack listener next to another program's 0.0.0.0 socket
// and then gets no IPv4: the conflict has to be found by asking.
void tst_ListenSocket::portHeldOnIPv4WildcardIsRefused()
{
    QTcpServer holder;
    QVERIFY(holder.listen(QHostAddress(QHostAddress::AnyIPv4), eMule::testing::freePort()));
    const quint16 port = holder.serverPort();
    QVERIFY(ipv4WildcardHeld(port, QAbstractSocket::TcpSocket));
    QVERIFY(!ipv4WildcardHeld(0, QAbstractSocket::TcpSocket));

    ListenSocket listener;
    QVERIFY(!listener.startListening(port));
    QVERIFY(!listener.isListening());

    holder.close();
    QVERIFY(!ipv4WildcardHeld(port, QAbstractSocket::TcpSocket));
    QVERIFY(listener.startListening(port));
    listener.stopListening();

    QUdpSocket udpHolder;
    QVERIFY(udpHolder.bind(QHostAddress(QHostAddress::AnyIPv4), eMule::testing::freePort()));
    const quint16 udpPort = udpHolder.localPort();
    QVERIFY(ipv4WildcardHeld(udpPort, QAbstractSocket::UdpSocket));
    udpHolder.close();
    QVERIFY(!ipv4WildcardHeld(udpPort, QAbstractSocket::UdpSocket));
}

// ---------------------------------------------------------------------------
// Test: accept incoming connection
// ---------------------------------------------------------------------------

void tst_ListenSocket::acceptIncomingConnection()
{
    ListenSocket listener;
    QVERIFY(listener.startListening(eMule::testing::freePort()));

    QSignalSpy spy(&listener, &ListenSocket::newClientConnection);
    QVERIFY(spy.isValid());

    // Connect from external socket
    QTcpSocket client;
    client.connectToHost(QHostAddress::LocalHost, listener.serverPort());
    QVERIFY(client.waitForConnected(5000));

    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 3000);

    // Verify socket was added to pool
    QCOMPARE(listener.openSockets(), 1u);

    client.close();
    listener.killAllSockets();
    listener.stopListening();
}

// ---------------------------------------------------------------------------
// Test: ClientReqSocket defaults
// ---------------------------------------------------------------------------

void tst_ListenSocket::clientReqSocketDefaults()
{
    ClientReqSocket reqSocket;
    QVERIFY(reqSocket.getClient() == nullptr);
    QVERIFY(!reqSocket.isPortTestConnection());
    QVERIFY(!reqSocket.isConnected());
}

// ---------------------------------------------------------------------------
// Test: ClientReqSocket timeout check
// ---------------------------------------------------------------------------

void tst_ListenSocket::clientReqSocketTimeout()
{
    ClientReqSocket reqSocket;
    reqSocket.resetTimeOutTimer();

    // Immediately after reset, should not be timed out
    QVERIFY(!reqSocket.checkTimeOut());
}

// ---------------------------------------------------------------------------
// Timeout extensions — MFC CClientReqSocket::CheckTimeOut, ListenSocket.cpp:139-147
//
// An else-if chain over the associated client: buddy, then upload slow-start, then chat.
// Each test drops the base timeout to zero so a few milliseconds of idling is already over
// it, leaving the extension as the only thing that can keep the socket alive.
// ---------------------------------------------------------------------------

void tst_ListenSocket::clientReqSocketTimeout_extendedForBuddy()
{
    UpDownClient client;
    ClientReqSocket reqSocket(&client);
    reqSocket.setTimeOut(0);
    reqSocket.resetTimeOutTimer();
    QTest::qWait(20);

    QVERIFY2(reqSocket.checkTimeOut(), "a client in no special state gets no extension");

    client.setKadState(KadState::ConnectedBuddy);
    QVERIFY(!reqSocket.checkTimeOut());
}

// Not MFC: our own 10-min pings reset the idle timer, so they kept a dead buddy forever.
void tst_ListenSocket::clientReqSocketTimeout_silentBuddyDroppedDespiteOwnPings()
{
    UpDownClient client;
    client.setKadVersion(KADEMLIA_VERSION);
    client.setKadState(KadState::ConnectedBuddy);
    ClientReqSocket reqSocket(&client);

    reqSocket.setLastReceivedAgo(ClientReqSocket::kBuddySilenceLimitMs - 60'000);
    reqSocket.resetTimeOutTimer();   // what each of our sends does
    QVERIFY2(!reqSocket.checkTimeOut(), "a pong every ~20 min is inside the window");

    reqSocket.setLastReceivedAgo(ClientReqSocket::kBuddySilenceLimitMs + 1000);
    reqSocket.resetTimeOutTimer();
    QVERIFY2(reqSocket.checkTimeOut(), "sending alone does not keep a buddy");
}

// Kad v0 peers do not answer pings: silence is normal, the plain idle rule applies.
void tst_ListenSocket::clientReqSocketTimeout_legacyBuddyKeepsIdleRule()
{
    UpDownClient client;
    client.setKadVersion(0);
    client.setKadState(KadState::ConnectedBuddy);
    ClientReqSocket reqSocket(&client);

    reqSocket.setLastReceivedAgo(ClientReqSocket::kBuddySilenceLimitMs + 1000);
    reqSocket.resetTimeOutTimer();
    QVERIFY(!reqSocket.checkTimeOut());
}

void tst_ListenSocket::clientReqSocketTimeout_extendedForUploadingClient()
{
    UpDownClient client;
    ClientReqSocket reqSocket(&client);
    reqSocket.setTimeOut(0);
    reqSocket.resetTimeOutTimer();
    QTest::qWait(20);

    QVERIFY(reqSocket.checkTimeOut());

    // MFC's guard is IsDownloading() — the upload state — because it is our send side that
    // may sit silent while TCP flow control finds the peer's rate.
    client.setUploadState(UploadState::Uploading);
    QVERIFY(!reqSocket.checkTimeOut());
}

void tst_ListenSocket::clientReqSocketTimeout_extendedForChattingClient()
{
    UpDownClient client;
    ClientReqSocket reqSocket(&client);
    reqSocket.setTimeOut(0);
    reqSocket.resetTimeOutTimer();
    QTest::qWait(20);

    QVERIFY(reqSocket.checkTimeOut());

    client.setChatState(ChatState::Chatting);
    QVERIFY(!reqSocket.checkTimeOut());
}

void tst_ListenSocket::clientReqSocketTimeout_notExtendedWhileDownloadingFromPeer()
{
    UpDownClient client;
    ClientReqSocket reqSocket(&client);
    reqSocket.setTimeOut(0);
    reqSocket.resetTimeOutTimer();
    QTest::qWait(20);

    // This port used to extend the timeout here, having read MFC's IsDownloading() as the
    // download direction. It is not, and MFC covers that direction elsewhere: entering
    // DS_DOWNLOADING raises the socket's base timeout to CONNECTION_TIMEOUT * 4
    // (srchybrid/DownloadClient.cpp:653, ported in UpDownClient::setDownloadState). A branch
    // here as well stacked a second extension on top of that one.
    client.setDownloadState(DownloadState::Downloading);
    QVERIFY(client.isDownloadingFromPeer());
    QVERIFY(reqSocket.checkTimeOut());
}

// ---------------------------------------------------------------------------
// Test: tooManySockets rate limiting
// ---------------------------------------------------------------------------

void tst_ListenSocket::tooManySockets()
{
    ListenSocket listener;
    // With no sockets, should not be too many
    QVERIFY(!listener.tooManySockets());
}

// ---------------------------------------------------------------------------
// Test: statistics update
// ---------------------------------------------------------------------------

void tst_ListenSocket::maxConnectionReached_pausesAccepting()
{
    // MFC StopListening / ReStartListening: at the hard limit nothing more is accepted,
    // callers wait in the backlog, and the counter counts the stops.
    const uint16 savedMax = thePrefs.maxConnections();
    ListenSocket listener;
    QVERIFY(listener.startListening(eMule::testing::freePort()));
    ClientReqSocket a, b;
    listener.addSocket(&a);
    listener.addSocket(&b);
    listener.updateConnectionsStatus();
    QCOMPARE(listener.peakConnections(), 2u);
    QCOMPARE(listener.maxConnectionReached(), 0u);

    thePrefs.setMaxConnections(1);
    QTcpSocket first;
    first.connectToHost(QHostAddress::LocalHost, listener.serverPort());
    QTRY_COMPARE_WITH_TIMEOUT(listener.maxConnectionReached(), 1u, 3000);
    QVERIFY(listener.isAcceptPaused());
    QCOMPARE(listener.openSockets(), 3u);   // the one that hit the limit is kept

    // The next caller connects (backlog) but is not accepted, and is not counted again.
    QTcpSocket second;
    second.connectToHost(QHostAddress::LocalHost, listener.serverPort());
    QVERIFY(second.waitForConnected(3000));
    QTest::qWait(200);
    QCOMPARE(listener.openSockets(), 3u);
    QCOMPARE(listener.maxConnectionReached(), 1u);
    QCOMPARE(second.state(), QAbstractSocket::ConnectedState);

    // Still at the limit: process() does not resume.
    listener.process();
    QVERIFY(listener.isAcceptPaused());

    // Room again (five to spare): the waiting caller is taken.
    thePrefs.setMaxConnections(20);
    listener.process();
    QVERIFY(!listener.isAcceptPaused());
    QTRY_COMPARE_WITH_TIMEOUT(listener.openSockets(), 4u, 3000);
    QCOMPARE(listener.maxConnectionReached(), 1u);

    thePrefs.setMaxConnections(savedMax);
    listener.removeSocket(&a);
    listener.removeSocket(&b);
}

void tst_ListenSocket::acceptError_doesNotStopAcceptingForGood()
{
#ifndef Q_OS_UNIX
    QSKIP("needs RLIMIT_NOFILE");
#else
    // Out of descriptors for a moment: QTcpServer pauses itself, and keeps the old error
    // after resumeAccepting(). Peers then saw a dead port, Kad said "firewalled".
    ListenSocket listener;
    // a closing peer leaves the list through theApp
    auto* const savedListener = std::exchange(theApp.listenSocket, &listener);
    const auto restore = qScopeGuard([&] { theApp.listenSocket = savedListener; });
    QVERIFY(listener.startListening(eMule::testing::freePort()));
    QSignalSpy errors(&listener, &QTcpServer::acceptError);
    QSignalSpy accepted(&listener, &ListenSocket::newClientConnection);

    QTcpSocket first;
    first.connectToHost(QHostAddress::LocalHost, listener.serverPort());
    QVERIFY(first.waitForConnected(3000));

    rlimit saved{};
    QCOMPARE(::getrlimit(RLIMIT_NOFILE, &saved), 0);
    const int nextFd = ::dup(0);
    QVERIFY(nextFd >= 0);
    ::close(nextFd);
    rlimit none = saved;
    none.rlim_cur = rlim_t(nextFd);
    QCOMPARE(::setrlimit(RLIMIT_NOFILE, &none), 0);
    const bool failed = QTest::qWaitFor([&] { return errors.count() > 0; }, 3000);
    const auto acceptedAtLimit = accepted.count();
    const auto errorsAtLimit = errors.count();
    ::setrlimit(RLIMIT_NOFILE, &saved);   // before any check can return
    QVERIFY(failed);
    QCOMPARE(acceptedAtLimit, 0);
    QCOMPARE(errorsAtLimit, 1);   // waits for process(), no busy loop

    listener.process();
    // several bursts: one resume alone takes only the first
    for (int i = 0; i < 3; ++i) {
        const auto before = accepted.count();
        QTcpSocket peer;
        peer.connectToHost(QHostAddress::LocalHost, listener.serverPort());
        QVERIFY(peer.waitForConnected(3000));
        QTRY_VERIFY_WITH_TIMEOUT(accepted.count() > before, 3000);
        QTest::qWait(50);
    }
    QVERIFY(!listener.isAcceptPaused());
#endif
}

void tst_ListenSocket::statisticsUpdate()
{
    ListenSocket listener;
    ClientReqSocket a, b;
    listener.addSocket(&a);
    listener.addSocket(&b);

    listener.updateConnectionsStatus();
    QCOMPARE(listener.activeConnections(), 2u);
    QCOMPARE(listener.peakConnections(), 2u);

    listener.removeSocket(&a);
    listener.removeSocket(&b);
    listener.updateConnectionsStatus();
    QCOMPARE(listener.activeConnections(), 0u);
    QCOMPARE(listener.peakConnections(), 2u);
}

// N1: sockets still connecting count as half-open, and that count limits new dials
// (MFC CClientReqSocket::SetConState, srchybrid/ListenSocket.cpp:68-91).
void tst_ListenSocket::halfOpenSocketsLimitDialling()
{
    const uint16 oldHalf = thePrefs.maxHalfConnections();
    thePrefs.setMaxHalfConnections(2);
    ListenSocket listener;
    theApp.listenSocket = &listener;
    const auto restore = qScopeGuard([oldHalf] {
        theApp.listenSocket = nullptr;
        thePrefs.setMaxHalfConnections(oldHalf);
    });
    QVERIFY(listener.startListening(eMule::testing::freePort()));

    struct StateSocket : ClientReqSocket {
        using ClientReqSocket::setPeerSocketState;
    };
    auto a = std::make_unique<StateSocket>();
    auto b = std::make_unique<ClientReqSocket>();
    listener.addSocket(a.get());
    listener.addSocket(b.get());
    a->waitForOnConnect();
    QVERIFY(!listener.tooManySockets());
    b->waitForOnConnect();
    QCOMPARE(listener.totalHalfOpen(), 2u);
    QVERIFY(listener.tooManySockets());

    // N2: dialling at the limit must not shut inbound peers out
    QVERIFY(!listener.tooManySockets(/*ignoreInterval*/ true));
    QSignalSpy accepted(&listener, &ListenSocket::newClientConnection);
    QTcpSocket inbound;
    inbound.connectToHost(QHostAddress::LocalHost, listener.connectedPort());
    QTRY_COMPARE_WITH_TIMEOUT(accepted.count(), 1, 5000);

    // A socket that connected, or went away, gives its place back
    a->setPeerSocketState(PeerSocketState::Complete);
    QCOMPARE(listener.totalHalfOpen(), 1u);
    QCOMPARE(listener.totalComplete(), 1u);
    QVERIFY(!listener.tooManySockets());
    listener.removeSocket(b.get());
    b.reset();
    QCOMPARE(listener.totalHalfOpen(), 0u);
    listener.removeSocket(a.get());
    a.reset();
    QCOMPARE(listener.totalComplete(), 0u);

    listener.killAllSockets();
}

// N1: outbound dials count against the per-5-second limit too.
void tst_ListenSocket::dialsCountAgainstThePerFiveSecondLimit()
{
    const uint16 oldPerFive = thePrefs.maxConsPerFive();
    thePrefs.setMaxConsPerFive(3);
    const auto restore = qScopeGuard([oldPerFive] { thePrefs.setMaxConsPerFive(oldPerFive); });

    ListenSocket listener;
    for (int i = 0; i < 3; ++i)
        listener.addConnection();
    QVERIFY(listener.tooManySockets());
    QVERIFY(!listener.tooManySockets(/*ignoreInterval*/ true));

    for (int i = 0; i < 5; ++i)   // the window ends on the fifth one-second pass
        listener.process();
    QVERIFY(!listener.tooManySockets());
}

// ---------------------------------------------------------------------------
// Test: a filtered IP is rejected before it enters the socket pool
// ---------------------------------------------------------------------------

void tst_ListenSocket::incomingConnection_rejectsFilteredIP()
{
    // addIPRange takes host order; level 0 is below the default filter level of 100.
    m_ipFilter->addIPRange(0x7F000001, 0x7F000001, 0, "loopback under test");
    QCOMPARE(m_ipFilter->entryCount(), 1);

    const uint32 filteredBefore = m_statistics->filteredClients();

    ListenSocket listener;
    QVERIFY(listener.startListening(eMule::testing::freePort()));

    QCOMPARE(probeConnection(listener), qsizetype(0));          // no client was handed out
    QCOMPARE(listener.openSockets(), 0u);            // and none entered the pool
    QCOMPARE(m_statistics->filteredClients(), filteredBefore + 1);

    listener.stopListening();
}

// ---------------------------------------------------------------------------
// Test: a banned client is rejected, but does NOT count as a filtered client
// ---------------------------------------------------------------------------

void tst_ListenSocket::incomingConnection_rejectsBannedClient()
{
    m_clientList->addBannedClient(Address::fromHostOrder(0x7F000001));
    QVERIFY(m_clientList->isBannedClient(Address::fromHostOrder(0x7F000001)));

    const uint32 filteredBefore = m_statistics->filteredClients();

    ListenSocket listener;
    QVERIFY(listener.startListening(eMule::testing::freePort()));

    QCOMPARE(probeConnection(listener), qsizetype(0));
    QCOMPARE(listener.openSockets(), 0u);
    // MFC increments theStats.filteredclients only on the IP-filter branch, never on the
    // ban branch. Pin that so the statistic keeps meaning "blocked by the IP filter".
    QCOMPARE(m_statistics->filteredClients(), filteredBefore);

    listener.stopListening();
}

// ---------------------------------------------------------------------------
// Test: control — a clean IP is still accepted
// ---------------------------------------------------------------------------

void tst_ListenSocket::incomingConnection_acceptsCleanIP()
{
    const uint32 filteredBefore = m_statistics->filteredClients();

    ListenSocket listener;
    QVERIFY(listener.startListening(eMule::testing::freePort()));

    QCOMPARE(probeConnection(listener), qsizetype(1));
    QCOMPARE(listener.openSockets(), 1u);
    QCOMPARE(m_statistics->filteredClients(), filteredBefore);

    listener.killAllSockets();
    listener.stopListening();
}

void tst_ListenSocket::incomingConnection_dropsBeforeHelloEndInABan()
{
    const Address loopback = Address::fromHostOrder(0x7F000001);

    ListenSocket listener;
    QVERIFY(listener.startListening(eMule::testing::freePort()));
    // A dropped socket takes itself off the listener through the global.
    theApp.listenSocket = &listener;
    const auto restore = qScopeGuard([] { theApp.listenSocket = nullptr; });

    // Ten connections that open and close without ever saying hello.
    for (int i = 0; i < HANDSHAKEFAIL_BAN_COUNT; ++i) {
        QVERIFY2(!m_clientList->isBannedClient(loopback), qPrintable(QString::number(i)));
        QCOMPARE(probeConnection(listener), qsizetype(1));
        QTRY_COMPARE(listener.openSockets(), 0u);
    }

    QVERIFY(m_clientList->isBannedClient(loopback));
    QCOMPARE(probeConnection(listener), qsizetype(0));

    listener.stopListening();
}

// ---------------------------------------------------------------------------
// OP_PACKEDPROT
//
// Any answer our own emitter compresses (source answers over 354 bytes,
// KnownFile.cpp:915-917) comes back at us from every peer running the same code. Before
// the unPackPacket() call in packetReceived those arrived as zlib bytes parsed as protocol,
// misparsed, and were dropped — so peer source exchange did not work at all.
// ---------------------------------------------------------------------------

void tst_ListenSocket::packedPacket_isDecompressedBeforeDispatch()
{
    const QByteArray body = compressibleBody(2000);
    const QByteArray wire = packBody(body, OP_ANSWERSOURCES2);
    QVERIFY(!wire.isEmpty());
    QVERIFY(wire.size() < body.size());

    PacketProbeSocket socket;
    QVERIFY(socket.deliver(OP_PACKEDPROT, OP_ANSWERSOURCES2, wire));

    QCOMPARE(socket.received.size(), std::size_t(1));
    QCOMPARE(socket.received[0].via, QByteArray("ext"));
    QCOMPARE(socket.received[0].opcode, uint8(OP_ANSWERSOURCES2));
    // The whole point: the parsers see the inflated bytes, not what came off the wire.
    QCOMPARE(socket.received[0].payload, body);
}

void tst_ListenSocket::packedPacket_reportsWireSizeToStatistics()
{
    const QByteArray body = compressibleBody(2000);
    const QByteArray wire = packBody(body, OP_ANSWERSOURCES2);
    QVERIFY(!wire.isEmpty());

    const uint64 before = m_statistics->downDataOverheadSourceExchange();

    PacketProbeSocket socket;
    QVERIFY(socket.deliver(OP_PACKEDPROT, OP_ANSWERSOURCES2, wire));

    // Overhead means bytes off the wire. Charging the inflated size would overstate our
    // download overhead by exactly what zlib saved — MFC meters uRawSize for the same
    // reason (srchybrid/ListenSocket.cpp:1790, :1820).
    const uint64 charged = m_statistics->downDataOverheadSourceExchange() - before;
    QCOMPARE(charged, uint64(wire.size()));
    QVERIFY(charged < uint64(body.size()));
}

void tst_ListenSocket::uncompressedEmulePacket_dispatchIsUnchanged()
{
    const QByteArray body = compressibleBody(64);

    PacketProbeSocket socket;
    QVERIFY(socket.deliver(OP_EMULEPROT, OP_ANSWERSOURCES2, body));

    QCOMPARE(socket.received.size(), std::size_t(1));
    QCOMPARE(socket.received[0].via, QByteArray("ext"));
    QCOMPARE(socket.received[0].payload, body);
}

void tst_ListenSocket::edonkeyPacket_dispatchIsUnchanged()
{
    const QByteArray body = compressibleBody(48);

    PacketProbeSocket socket;
    QVERIFY(socket.deliver(OP_EDONKEYPROT, OP_MESSAGE, body));

    QCOMPARE(socket.received.size(), std::size_t(1));
    QCOMPARE(socket.received[0].via, QByteArray("client"));
    QCOMPARE(socket.received[0].protocol, uint8(OP_EDONKEYPROT));
    QCOMPARE(socket.received[0].payload, body);
}

void tst_ListenSocket::corruptPackedPayload_isDroppedWithoutDisconnect()
{
    // Not a zlib stream at all.
    QByteArray garbage(120, '\x7f');
    garbage[0] = '\x00';

    PacketProbeSocket socket;
    // MFC breaks out of the switch and returns true: the packet is dropped, the connection
    // lives. Returning false would make EMSocket::onReadyRead abandon the rest of the read
    // buffer along with any partial header in it, desyncing the stream over one bad packet.
    QVERIFY(socket.deliver(OP_PACKEDPROT, OP_ANSWERSOURCES2, garbage));

    QVERIFY(socket.received.empty());
    QVERIFY(!socket.isTornDown());
}

void tst_ListenSocket::packedPacket_underCapButOver50kSucceeds()
{
    const QByteArray body = compressibleBody(200000);
    const QByteArray wire = packBody(body, OP_ANSWERSOURCES2);
    QVERIFY(!wire.isEmpty());

    QVERIFY(wire.size() < 250000);

    PacketProbeSocket socket;
    QVERIFY(socket.deliver(OP_PACKEDPROT, OP_ANSWERSOURCES2, wire));

    QCOMPARE(socket.received.size(), std::size_t(1));
    QCOMPARE(socket.received[0].payload, body);
}

void tst_ListenSocket::packedPacket_overCapIsDroppedGracefully()
{
    const QByteArray body = compressibleBody(400000);
    const QByteArray wire = packBody(body, OP_ANSWERSOURCES2);
    QVERIFY(!wire.isEmpty());
    QVERIFY(body.size() > 250000);

    PacketProbeSocket socket;
    QVERIFY(socket.deliver(OP_PACKEDPROT, OP_ANSWERSOURCES2, wire));

    QVERIFY(socket.received.empty());
    QVERIFY(!socket.isTornDown());
}

void tst_ListenSocket::packedPacket_alwaysRoutesToExtDispatch()
{
    // unPackPacket rewrites prot to OP_EMULEPROT unconditionally (Packet.cpp:186), so a
    // packed packet lands in the extended dispatch even when its opcode also exists on the
    // eDonkey side. OP_CHANGE_CLIENT_IP is handled in both switches, which is what makes
    // the two routes distinguishable here. MFC behaves identically — its OP_PACKEDPROT
    // case falls through to OP_EMULEPROT, never to ProcessPacket.
    const QByteArray body = compressibleBody(600);
    const QByteArray wire = packBody(body, OP_CHANGE_CLIENT_IP);
    QVERIFY(!wire.isEmpty());

    PacketProbeSocket socket;
    QVERIFY(socket.deliver(OP_PACKEDPROT, OP_CHANGE_CLIENT_IP, wire));

    QCOMPARE(socket.received.size(), std::size_t(1));
    QCOMPARE(socket.received[0].via, QByteArray("ext"));

    // Control: the same opcode unpacked goes the other way.
    PacketProbeSocket plain;
    QVERIFY(plain.deliver(OP_EDONKEYPROT, OP_CHANGE_CLIENT_IP, body));
    QCOMPARE(plain.received.size(), std::size_t(1));
    QCOMPARE(plain.received[0].via, QByteArray("client"));
}

// ---------------------------------------------------------------------------
// A packet that fails to parse ends the connection — MFC ListenSocket.cpp:1830-1865
//
// Returning false alone dropped the rest of the read buffer yet kept the peer connected, on
// a stream we could no longer trust. The throwing slot stands in for any handler whose
// SafeMemFile read runs off the end of a short payload.
// ---------------------------------------------------------------------------

void tst_ListenSocket::malformedPacket_disconnectsPeer()
{
    PacketProbeSocket socket;
    QSignalSpy disconnected(&socket, &ClientReqSocket::clientDisconnected);
    connect(&socket, &ClientReqSocket::extPacketReceived, &socket,
            [](const uint8*, uint32, uint8) { throw FileException("short packet"); });

    QVERIFY(!socket.deliver(OP_EMULEPROT, OP_ANSWERSOURCES2, QByteArray(8, '\x01')));
    QVERIFY2(socket.isTornDown(), "a peer that sent a malformed packet must be disconnected");
    QCOMPARE(disconnected.count(), 1);
}

void tst_ListenSocket::nonStdException_isCaughtAndDisconnects()
{
    // MFC ListenSocket.cpp:1836. Without the catch-all a non-std throw reached the Qt event
    // loop and terminated the daemon.
    PacketProbeSocket socket;
    QSignalSpy disconnected(&socket, &ClientReqSocket::clientDisconnected);
    connect(&socket, &ClientReqSocket::extPacketReceived, &socket,
            [](const uint8*, uint32, uint8) { throw 42; });

    QVERIFY(!socket.deliver(OP_EMULEPROT, OP_ANSWERSOURCES2, QByteArray(8, '\x01')));
    QVERIFY(socket.isTornDown());
    QCOMPARE(disconnected.count(), 1);
}

// ---------------------------------------------------------------------------
// The hello gate — MFC ListenSocket.cpp:1793-1819
//
// MFC keys this on "is there a CUpDownClient yet", because it only builds one in the
// OP_HELLO case. This port attaches a blank client when the connection is accepted, so
// the socket carries the state and ListenSocket marks the direction.
// ---------------------------------------------------------------------------

void tst_ListenSocket::inboundSocket_nonHelloEd2kPacketIsRejected()
{
    PacketProbeSocket socket;
    socket.setIncoming(true);
    QSignalSpy disconnected(&socket, &ClientReqSocket::clientDisconnected);

    const QByteArray body(16, '\x07');
    QVERIFY(!socket.deliver(OP_EDONKEYPROT, OP_REQUESTFILENAME, body));

    QVERIFY(socket.received.empty());
    QVERIFY2(socket.isTornDown(), "a peer that asks for a file before saying hello is dropped");
    QCOMPARE(disconnected.count(), 1);
    // MFC charges the packet as overhead before it throws (uRawSize, i.e. the payload).
    QCOMPARE(m_statistics->downDataOverheadOther(), static_cast<uint64>(body.size()));
}

void tst_ListenSocket::inboundSocket_helloOpensTheGate()
{
    PacketProbeSocket socket;
    socket.setIncoming(true);

    QVERIFY(socket.deliver(OP_EDONKEYPROT, OP_HELLO, QByteArray(20, '\x01')));
    QVERIFY(socket.deliver(OP_EDONKEYPROT, OP_REQUESTFILENAME, QByteArray(16, '\x07')));
    QVERIFY(socket.deliver(OP_EMULEPROT, OP_REQUESTSOURCES2, QByteArray(17, '\x02')));

    QCOMPARE(socket.received.size(), static_cast<std::size_t>(3));
    QCOMPARE(socket.received[0].via, QByteArray("hello"));
    QCOMPARE(socket.received[1].via, QByteArray("fileRequest"));
    QCOMPARE(socket.received[2].via, QByteArray("ext"));
    QVERIFY(!socket.isTornDown());
}

void tst_ListenSocket::inboundSocket_portTestIsExemptBeforeHello()
{
    // The port-test probe never says hello, and MFC exempts exactly this opcode
    // (ListenSocket.cpp:1810).
    PacketProbeSocket socket;
    socket.setIncoming(true);

    QVERIFY(socket.deliver(OP_EMULEPROT, OP_PORTTEST, QByteArray(1, '\x12')));

    QVERIFY(!socket.isTornDown());
    QVERIFY2(socket.isPortTestConnection(), "the probe must still be recognised");
}

void tst_ListenSocket::inboundSocket_packedNonHelloIsRejectedAfterUnpack()
{
    // The gate has to sit after the unpack, or a packed packet walks straight past it:
    // unPackPacket() is what rewrites prot to OP_EMULEPROT.
    const QByteArray body = compressibleBody(4096);
    const QByteArray packed = packBody(body, OP_ANSWERSOURCES2);
    QVERIFY2(!packed.isEmpty(), "body did not compress — the case would prove nothing");

    PacketProbeSocket socket;
    socket.setIncoming(true);
    QSignalSpy disconnected(&socket, &ClientReqSocket::clientDisconnected);

    QVERIFY(!socket.deliver(OP_PACKEDPROT, OP_ANSWERSOURCES2, packed));

    QVERIFY(socket.received.empty());
    QVERIFY(socket.isTornDown());
    QCOMPARE(disconnected.count(), 1);
}

void tst_ListenSocket::outboundSocket_isNotGated()
{
    // We dialled this one and said hello ourselves; MFC's gate only ever fires on a
    // socket with no client, which an outgoing connection never is.
    PacketProbeSocket socket;

    QVERIFY(socket.deliver(OP_EDONKEYPROT, OP_REQFILENAMEANSWER, QByteArray(16, '\x07')));

    QCOMPARE(socket.received.size(), static_cast<std::size_t>(1));
    QVERIFY(!socket.isTornDown());
}

void tst_ListenSocket::unknownProtocol_disconnectsAndChargesOverhead()
{
    // MFC ListenSocket.cpp:1822-1829. We used to log and abandon the read buffer,
    // leaving the peer connected.
    PacketProbeSocket socket;
    QSignalSpy disconnected(&socket, &ClientReqSocket::clientDisconnected);

    const QByteArray body(12, '\x09');
    QVERIFY(!socket.deliver(0x77, 0x01, body));

    QVERIFY(socket.received.empty());
    QVERIFY(socket.isTornDown());
    QCOMPARE(disconnected.count(), 1);
    QCOMPARE(m_statistics->downDataOverheadOther(), static_cast<uint64>(body.size()));
}

// The bind address is honoured by every P2P socket: MFC passes it to each Create()
// (srchybrid/ListenSocket.cpp:1877,1963). Here it also pins the address family.
void tst_ListenSocket::bindAddress_narrowsListenerAndOutgoing()
{
    const QString before = thePrefs.bindAddress();
    thePrefs.setBindAddress(QStringLiteral("127.0.0.1"));

    ListenSocket listener;
    QVERIFY(listener.startListening(eMule::testing::freePort()));
    QCOMPARE(listener.serverAddress(), QHostAddress(QHostAddress::LocalHost));

    // Same family: leaves from the bind address.
    ClientReqSocket v4;
    QSignalSpy v4Connected(&v4, &QAbstractSocket::connected);
    v4.connectToPeer(Address::fromQHostAddress(QHostAddress(QHostAddress::LocalHost)),
                     listener.serverPort());
    QVERIFY(v4Connected.wait(3000));
    QCOMPARE(v4.localAddress(), QHostAddress(QHostAddress::LocalHost));

    // Other family: never dialled, reported as a failed connect.
    ClientReqSocket v6;
    QSignalSpy v6Connected(&v6, &QAbstractSocket::connected);
    QSignalSpy v6Error(&v6, &QAbstractSocket::errorOccurred);
    v6.connectToPeer(Address::fromQHostAddress(QHostAddress(QHostAddress::LocalHostIPv6)),
                     listener.serverPort());
    QVERIFY(v6Error.wait(3000));
    QCOMPARE(v6Connected.count(), 0);
    QCOMPARE(v6.state(), QAbstractSocket::UnconnectedState);

    listener.stopListening();
    thePrefs.setBindAddress(before);
}

void tst_ListenSocket::bindAddress_unusableLiteralFailsClosed()
{
    const QString before = thePrefs.bindAddress();
    thePrefs.setBindAddress(QStringLiteral("not-an-address"));

    // Falling back to "any" would be exactly the leak the setting exists to prevent.
    ListenSocket listener;
    QVERIFY(!listener.startListening(eMule::testing::freePort()));
    QVERIFY(!listener.isListening());

    ClientReqSocket out;
    QSignalSpy error(&out, &QAbstractSocket::errorOccurred);
    out.connectToPeer(Address::fromQHostAddress(QHostAddress(QHostAddress::LocalHost)), 9);
    QVERIFY(error.wait(3000));
    QCOMPARE(out.state(), QAbstractSocket::UnconnectedState);

    thePrefs.setBindAddress(before);
}

QTEST_MAIN(tst_ListenSocket)
#include "tst_ListenSocket.moc"
