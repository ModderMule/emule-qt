/// @file tst_EMSocket.cpp
/// @brief Tests for EMSocket — packet framing over loopback TCP.

#include "FakeProxyServer.h"
#include "TestHelpers.h"
#include "net/EMSocket.h"
#include "net/SendBufferSizer.h"
#include "net/StreamTransport.h"
#include "app/AppContext.h"
#include "net/Packet.h"
#include "net/ProxySettings.h"
#include "prefs/Preferences.h"
#include "transfer/UploadBandwidthThrottler.h"
#include "utils/Opcodes.h"

#include <QEventLoop>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QTest>
#include <QTimer>

#ifdef Q_OS_WIN
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

#include <array>
#include <cstring>
#include <limits>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace eMule;

// ---------------------------------------------------------------------------
// Test subclass that records received packets
// ---------------------------------------------------------------------------

class TestEMSocket : public EMSocket {
    Q_OBJECT

public:
    using EMSocket::EMSocket;

    struct ReceivedPacket {
        uint8 opcode;
        uint8 prot;
        std::vector<char> data;
    };

    std::vector<ReceivedPacket> receivedPackets;
    int lastErrorCode = 0;
    int receiveProgress = 0;

    /// Emulate a real socket tearing itself down on error (ClientReqSocket sets
    /// m_deleteThis and drops the connection). With this on, nothing deferred can
    /// run after onError, so only a synchronous drain can deliver buffered bytes.
    bool disconnectOnError = false;

    /// Re-enter the read path from inside the first packet's handler, the way
    /// ClientReqSocket::disconnect()'s flush() can when the write fails synchronously.
    /// disableDownloadLimit() is the reachable lever: it calls onReadyRead() directly
    /// whenever pendingOnReceive() is set.
    bool reenterOnFirstPacket = false;

protected:
    bool packetReceived(Packet* packet) override
    {
        if (reenterOnFirstPacket) {
            reenterOnFirstPacket = false;   // once, or it recurses
            disableDownloadLimit();
        }

        ReceivedPacket rp;
        rp.opcode = packet->opcode;
        rp.prot = packet->prot;
        if (packet->pBuffer && packet->size > 0)
            rp.data.assign(packet->pBuffer, packet->pBuffer + packet->size);
        receivedPackets.push_back(std::move(rp));
        return true;
    }

    void onReceiveProgress() override { ++receiveProgress; }

    void onError(int errorCode) override
    {
        lastErrorCode = errorCode;
        if (disconnectOnError)
            setConState(EMSState::Disconnected);
    }
};

// ---------------------------------------------------------------------------
// Test class
// ---------------------------------------------------------------------------

class tst_EMSocket : public QObject {
    Q_OBJECT

private slots:
    void singlePacketFraming();
    void proxiedIPv6Dial_provesTheProxyHasIPv6();
    void multiplePacketsInOneRead();
    void partialPacketReassembly();
    void partialPacket_reportsReceiveProgress();
    void wrongHeaderRejection();
    void oversizedPacketRejection();
    void downloadRateLimiting();
    void drainsBufferWhenPeerGoesQuiet();
    void drainsBufferWhenPeerCloses();
    void readBuffer_boundedWhileThrottled();
    void readBuffer_largePacketAssembledUnderCap();
    void readBuffer_clearDownloadLimitResumesCappedRead();
    void retryChainQuiescesWhenEncryptionNotReady();
    void sharedReadBuffer_twoSocketsInterleave();
    void nestedPassDoesNotCorruptOuterBuffer();
    void sendQueue_overflowClosesTheSocket();
    void sendQueue_oneLargePacketIsKept();
    void neededBytes_stretchedByThePace();
    void fullReceive_falseOnShortRead();
    void fullReceive_trueWhenBufferFilled();
    void fullReceive_trueUnderAThrottleThatCapsTheRead();
    void rawSend_waitsForBytesInTheQtBuffer();
    void rawSend_wouldBlockMarksTheSocketBusy();
    void bigSendBuffer_isReadBack();
    void bigSendBuffer_growsWithTheSlotRate();
    void bigSendBuffer_neverShrinks();
    void sendBufferSizer_wantForRates();
    void sendBufferSizer_growsUdpSocket();
    void ownerThreadSend_isReportedToTheThrottler();
    void transport_carriesPacketsBothWays();
    void transport_backpressureMarksBusy();
    void transport_lossReachesTheSocket();
    void requireObfuscation_plainHello_data();
    void requireObfuscation_plainHello();
    void requireObfuscation_obfuscatedInsideTransport();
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

// ---------------------------------------------------------------------------
// Shared setup for the two buffer-draining cases
//
// Both need more than kMaxReadBuffer (2 MB) sitting in Qt's read buffer before
// the socket is allowed to touch it, so that one read/parse pass provably cannot
// finish the job. setDownloadLimit(0) is the lever: onReadyRead() returns without
// reading while the limit is zero, so Qt goes on buffering everything the peer
// sends and the socket consumes none of it.
// ---------------------------------------------------------------------------

namespace {

constexpr uint32 kBurstPayload = 65536;                    ///< per packet
constexpr std::size_t kBurstPackets = 80;                  ///< ~5.2 MB total, ~3 read passes

/// Fill the peer's buffer with kBurstPackets framed packets while @p sock reads none.
/// Returns false if the data never arrived, so a caller can fail rather than assert
/// on an empty socket.
[[nodiscard]] bool sendBurstWithoutReading(TestEMSocket& sock, QTcpSocket* peer)
{
    // These cases need > 2 MB in Qt's buffer: lift the read buffer cap
    sock.setReadBufferSize(0);
    sock.setDownloadLimit(0);

    const std::vector<char> payload(kBurstPayload, '\xAB');
    for (std::size_t i = 0; i < kBurstPackets; ++i)
        writeRawPacket(peer, OP_EDONKEYPROT, 0x01, payload.data(), kBurstPayload);

    constexpr qint64 expected =
        static_cast<qint64>(kBurstPackets) * (kBurstPayload + sizeof(HeaderStruct));

    // The socket must be holding more than one pass can consume — otherwise these
    // cases would pass without the fix and prove nothing.
    return QTest::qWaitFor([&sock] { return sock.bytesAvailable() >= expected; }, 15000)
        && sock.bytesAvailable() > 2'000'000;
}

} // namespace

// ---------------------------------------------------------------------------
// In-memory stream transport pair (stands in for a QUIC NAT-T link)
// ---------------------------------------------------------------------------

namespace {

class PipeTransport final : public StreamTransport {
public:
    PipeTransport(Endpoint self, Endpoint peer) : m_self(self), m_peerEp(peer) {}
    PipeTransport* peer = nullptr;
    QObject context;
    qint64 limit = 256 * 1024;

    void setSink(StreamTransportSink* sink) override { m_sink = sink; }
    [[nodiscard]] qint64 bytesAvailable() const override
    {
        std::lock_guard lock(m_mx);
        return m_in.size();
    }
    qint64 read(char* data, qint64 maxLen) override
    {
        qint64 n;
        {
            std::lock_guard lock(m_mx);
            if (m_in.isEmpty())
                return m_closed ? -1 : 0;
            n = std::min<qint64>(maxLen, m_in.size());
            std::memcpy(data, m_in.constData(), static_cast<size_t>(n));
            m_in.remove(0, n);
        }
        // the writer's bytes are "acked"
        PipeTransport* w = peer;
        QMetaObject::invokeMethod(&w->context, [w, n] {
            if (w->m_sink)
                w->m_sink->transportWritten(n);
        }, Qt::QueuedConnection);
        return n;
    }
    void close() override
    {
        m_sink = nullptr;
        if (peer && !m_closed) {
            m_closed = true;
            PipeTransport* p = peer;
            QMetaObject::invokeMethod(&p->context, [p] {
                p->m_closed = true;
                if (auto* s = std::exchange(p->m_sink, nullptr))
                    s->transportLost(QAbstractSocket::RemoteHostClosedError, QStringLiteral("closed"));
            }, Qt::QueuedConnection);
        }
    }
    [[nodiscard]] Endpoint peerEndpoint() const override { return m_peerEp; }
    [[nodiscard]] Endpoint localEndpoint() const override { return m_self; }
    qint64 setSendBufferLimit(qint64 bytes) override { limit = std::max(limit, bytes); return limit; }
    qint64 write(const char* data, qint64 len) override
    {
        if (m_closed)
            return -1;
        qint64 take;
        {
            std::lock_guard lock(peer->m_mx);
            const qint64 room = limit - peer->m_in.size();
            if (room <= 0)
                return 0;
            take = std::min(room, len);
            peer->m_in.append(data, take);
        }
        PipeTransport* p = peer;
        QMetaObject::invokeMethod(&p->context, [p] {
            if (p->m_sink)
                p->m_sink->transportReadable();
        }, Qt::QueuedConnection);
        return take;
    }
    [[nodiscard]] qint64 pendingSend() const override
    {
        std::lock_guard lock(peer->m_mx);
        return peer->m_in.size();
    }
    [[nodiscard]] bool blocksWrite() const override { return pendingSend() >= limit; }

private:
    Endpoint m_self, m_peerEp;
    StreamTransportSink* m_sink = nullptr;
    mutable std::mutex m_mx;
    QByteArray m_in;
    std::atomic<bool> m_closed{false};
};

struct TransportPair {
    Endpoint epA{Address::fromString(QStringLiteral("198.51.100.7")), 4672};
    Endpoint epB{Address::fromString(QStringLiteral("203.0.113.40")), 5672};
    std::shared_ptr<PipeTransport> a = std::make_shared<PipeTransport>(epA, epB);
    std::shared_ptr<PipeTransport> b = std::make_shared<PipeTransport>(epB, epA);
    TransportPair() { a->peer = b.get(); b->peer = a.get(); }
};

} // namespace

// ---------------------------------------------------------------------------
// Single packet framing
// ---------------------------------------------------------------------------

void tst_EMSocket::singlePacketFraming()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // Send a simple packet from server → client
    const char payload[] = "Hello";
    writeRawPacket(serverSide, OP_EDONKEYPROT, 0x01, payload, 5);

    // Wait for the client to receive and process
    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), static_cast<std::size_t>(1), 3000);

    QCOMPARE(clientSocket.receivedPackets[0].opcode, static_cast<uint8>(0x01));
    QCOMPARE(clientSocket.receivedPackets[0].prot, static_cast<uint8>(OP_EDONKEYPROT));
    QCOMPARE(clientSocket.receivedPackets[0].data.size(), static_cast<std::size_t>(5));
    QVERIFY(std::memcmp(clientSocket.receivedPackets[0].data.data(), "Hello", 5) == 0);

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// MFC CClientReqSocket::OnReceive resets the timeout on every read: a big packet
// (a shared files list) trickling in must not time the link out before it completes.
// ---------------------------------------------------------------------------

void tst_EMSocket::partialPacket_reportsReceiveProgress()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // header announcing 64 KiB, then only the first 1 KiB of it
    HeaderStruct hdr;
    hdr.eDonkeyID = OP_EDONKEYPROT;
    hdr.packetLength = 65536 + 1;
    hdr.command = 0x01;
    serverSide->write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    serverSide->write(QByteArray(1024, 'x'));
    serverSide->flush();

    QTRY_VERIFY_WITH_TIMEOUT(clientSocket.receiveProgress > 0, 3000);
    QVERIFY2(clientSocket.receivedPackets.empty(), "the packet is not complete yet");

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Multiple packets in one read
// ---------------------------------------------------------------------------

void tst_EMSocket::multiplePacketsInOneRead()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // Send 3 packets back-to-back
    writeRawPacket(serverSide, OP_EDONKEYPROT, 0x01, "AAA", 3);
    writeRawPacket(serverSide, OP_EMULEPROT, 0x02, "BB", 2);
    writeRawPacket(serverSide, OP_EDONKEYPROT, 0x03, "C", 1);

    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), static_cast<std::size_t>(3), 3000);

    QCOMPARE(clientSocket.receivedPackets[0].opcode, static_cast<uint8>(0x01));
    QCOMPARE(clientSocket.receivedPackets[1].opcode, static_cast<uint8>(0x02));
    QCOMPARE(clientSocket.receivedPackets[2].opcode, static_cast<uint8>(0x03));

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Partial packet reassembly
// ---------------------------------------------------------------------------

void tst_EMSocket::partialPacketReassembly()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // Build a packet with 100 bytes payload
    std::vector<char> payload(100, 'X');
    HeaderStruct hdr;
    hdr.eDonkeyID = OP_EDONKEYPROT;
    hdr.packetLength = 100 + 1;
    hdr.command = 0x46;

    // Send header + first 30 bytes
    serverSide->write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    serverSide->write(payload.data(), 30);
    serverSide->flush();
    QTest::qWait(100);

    // Packet should not be complete yet
    QCOMPARE(clientSocket.receivedPackets.size(), static_cast<std::size_t>(0));

    // Send remaining 70 bytes
    serverSide->write(payload.data() + 30, 70);
    serverSide->flush();

    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), static_cast<std::size_t>(1), 3000);
    QCOMPARE(clientSocket.receivedPackets[0].data.size(), static_cast<std::size_t>(100));
    QCOMPARE(clientSocket.receivedPackets[0].opcode, static_cast<uint8>(0x46));

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Wrong header rejection
// ---------------------------------------------------------------------------

void tst_EMSocket::wrongHeaderRejection()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // Send a packet with invalid protocol byte
    writeRawPacket(serverSide, 0xFF, 0x01, "Bad", 3);

    QTRY_VERIFY_WITH_TIMEOUT(clientSocket.lastErrorCode != 0, 3000);
    QCOMPARE(clientSocket.lastErrorCode, kErrWrongHeader);

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Oversized packet rejection
// ---------------------------------------------------------------------------

void tst_EMSocket::oversizedPacketRejection()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // Send a header claiming a huge payload
    HeaderStruct hdr;
    hdr.eDonkeyID = OP_EDONKEYPROT;
    hdr.packetLength = 3'000'001; // > 2MB
    hdr.command = 0x01;

    serverSide->write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    serverSide->flush();

    QTRY_VERIFY_WITH_TIMEOUT(clientSocket.lastErrorCode != 0, 3000);
    QCOMPARE(clientSocket.lastErrorCode, kErrTooBig);

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Download rate limiting
// ---------------------------------------------------------------------------

void tst_EMSocket::downloadRateLimiting()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // Set download limit to 0 — should block receiving
    clientSocket.setDownloadLimit(0);

    writeRawPacket(serverSide, OP_EDONKEYPROT, 0x01, "Data", 4);
    QTest::qWait(200);

    // Should not have received the packet yet
    QCOMPARE(clientSocket.receivedPackets.size(), static_cast<std::size_t>(0));

    // Now increase the limit
    clientSocket.setDownloadLimit(1000);

    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), static_cast<std::size_t>(1), 3000);

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// A read pass that leaves bytes behind must come back for them
//
// onReadyRead() consumes at most kMaxReadBuffer (2 MB) per pass, and Qt re-emits
// readyRead only when *new* data arrives. A peer that has finished sending never
// sends again, so without a re-arm the remainder is stranded until the connection
// closes — a stall of exactly the peer's keep-alive timeout, which reads as a slow
// server rather than a stuck client.
// ---------------------------------------------------------------------------

void tst_EMSocket::drainsBufferWhenPeerGoesQuiet()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    QVERIFY2(sendBurstWithoutReading(clientSocket, serverSide),
             "peer never buffered past kMaxReadBuffer — the case would prove nothing");
    QCOMPARE(clientSocket.receivedPackets.size(), std::size_t(0));

    // One full pass: 2 MB consumed, the rest left in Qt's buffer. The peer stays
    // connected and silent from here on, so nothing else can wake the socket.
    clientSocket.disableDownloadLimit();

    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), kBurstPackets, 10000);
    QCOMPARE(clientSocket.bytesAvailable(), qint64(0));

    // Proves the close-path drain is not what rescued it.
    QCOMPARE(clientSocket.state(), QAbstractSocket::ConnectedState);
    QCOMPARE(clientSocket.receivedPackets.back().data.size(), std::size_t(kBurstPayload));

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// ...and a socket that dies on close must drain before it goes
//
// onSocketError() is the last chance to read what the peer sent: onError() can
// destroy the socket, so a deferred pass would never run. MFC drains here too, and
// ignores the download rate limit while doing it (CEMSocket::OnReceive's
// `nErrorCode != WSAESHUTDOWN` checks) — there is nothing left to pace once the
// peer is gone, and a throttle that will never be lifted would strand the data.
// ---------------------------------------------------------------------------

void tst_EMSocket::drainsBufferWhenPeerCloses()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.disconnectOnError = true;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    QVERIFY2(sendBurstWithoutReading(clientSocket, serverSide),
             "peer never buffered past kMaxReadBuffer — the case would prove nothing");
    QCOMPARE(clientSocket.receivedPackets.size(), std::size_t(0));

    // The rate limit is still zero and is never lifted. Only the close drain can
    // deliver these packets, and it gets one shot before onError() disconnects us.
    serverSide->close();

    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), kBurstPackets, 10000);
    QCOMPARE(clientSocket.lastErrorCode, int(QAbstractSocket::RemoteHostClosedError));

    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Qt read buffer is capped: a throttled or unsolicited sender cannot grow it
// past kReadBufferCap (the TCP window closes instead), and once the budget
// frees the socket still reads everything — readyRead re-fires.
// ---------------------------------------------------------------------------

namespace {

/// Writes @p packets framed packets of @p payloadSize to @p peer.
void writeBurst(QTcpSocket* peer, std::size_t packets, uint32 payloadSize)
{
    const std::vector<char> payload(payloadSize, '\x5A');
    for (std::size_t i = 0; i < packets; ++i)
        writeRawPacket(peer, OP_EDONKEYPROT, 0x01, payload.data(), payloadSize);
}

} // namespace

void tst_EMSocket::readBuffer_boundedWhileThrottled()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));
    QCOMPARE(clientSocket.readBufferSize(), EMSocket::kReadBufferCap);

    clientSocket.setDownloadLimit(0);
    constexpr std::size_t kPackets = 128;               // 8 MiB, far past cap + kernel
    constexpr uint32 kPayload = 65536;
    writeBurst(serverSide, kPackets, kPayload);
    QTest::qWait(500);

    // Qt stopped reading at the cap; the rest waits in the kernel / at the peer
    QVERIFY(clientSocket.bytesAvailable() > 0);
    QVERIFY2(clientSocket.bytesAvailable() <= EMSocket::kReadBufferCap,
             qPrintable(QString::number(clientSocket.bytesAvailable())));
    QVERIFY(clientSocket.receivedPackets.empty());
    QVERIFY(serverSide->bytesToWrite() > 0);            // window closed on the sender

    // Budget granted in slices, as PartFile does per tick
    QTimer refill;
    connect(&refill, &QTimer::timeout, &clientSocket, [&] { clientSocket.setDownloadLimit(400 * 1024); });
    refill.start(20);
    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), kPackets, 20000);
    refill.stop();
    QVERIFY(clientSocket.bytesAvailable() <= EMSocket::kReadBufferCap);
    QCOMPARE(clientSocket.receivedPackets.back().data.size(), std::size_t(kPayload));

    serverSide->close();
    clientSocket.close();
}

void tst_EMSocket::readBuffer_largePacketAssembledUnderCap()
{
    // A packet near the 2 MB limit is ~4x the cap: assembled across passes
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    constexpr uint32 kBig = 1'999'000;
    std::vector<char> payload(kBig);
    for (uint32 i = 0; i < kBig; ++i)
        payload[i] = static_cast<char>(i * 7 + 3);
    writeRawPacket(serverSide, OP_EDONKEYPROT, 0x02, payload.data(), kBig);
    writeRawPacket(serverSide, OP_EDONKEYPROT, 0x03, "end", 3);

    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), std::size_t(2), 10000);
    QCOMPARE(clientSocket.receivedPackets[0].opcode, uint8(0x02));
    QVERIFY(clientSocket.receivedPackets[0].data == payload);
    QCOMPARE(clientSocket.receivedPackets[1].opcode, uint8(0x03));

    serverSide->close();
    clientSocket.close();
}

void tst_EMSocket::readBuffer_clearDownloadLimitResumesCappedRead()
{
    // UpDownClient lifts the limit with clearDownloadLimit() when leaving
    // Downloading. With Qt's buffer at the cap no new readyRead comes, so the
    // held-back pass must be re-armed by the call itself.
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    clientSocket.setDownloadLimit(0);
    constexpr std::size_t kPackets = 48;                 // 3 MiB
    writeBurst(serverSide, kPackets, 65536);
    QVERIFY(QTest::qWaitFor([&] { return clientSocket.bytesAvailable() >= EMSocket::kReadBufferCap / 2; }, 5000));
    QTest::qWait(200);
    QVERIFY(clientSocket.pendingOnReceive());

    clientSocket.clearDownloadLimit();
    QVERIFY(clientSocket.receivedPackets.empty());       // deferred, not re-entrant
    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), kPackets, 10000);

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// Send-retry chain must not poll while the encryption layer is not ready
// ---------------------------------------------------------------------------

void tst_EMSocket::retryChainQuiescesWhenEncryptionNotReady()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;

    // Outgoing obfuscation: the state parks in Negotiating until the peer answers
    // the handshake, and this server never will. send() therefore early-returns
    // without draining, which used to make scheduleRetryIfNeeded() re-arm its 10 ms
    // timer forever — 100 Hz per socket, indefinitely.
    const std::array<uint8, 16> peerHash{};
    clientSocket.setConnectionEncryption(true, peerHash.data(), false);
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());

    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));
    QVERIFY(!clientSocket.isEncryptionLayerReady());

    QCOMPARE(clientSocket.sendRetryCount(), uint64(0));

    // Queue a control packet — this starts the retry chain.
    clientSocket.sendPacket(std::make_unique<Packet>(OP_EDONKEYPROT, 4), true);

    // A plain nested event loop, not QTest::qWait — qWait polls the event loop and
    // would perturb timer delivery.
    QEventLoop loop;
    QTimer::singleShot(500, &loop, &QEventLoop::quit);
    loop.exec();

    // The chain must have started (otherwise the test proves nothing) but must have
    // backed off: retries land at 10/30/70/150/310 ms, so 5 in a 500 ms window.
    // A flat 10 ms re-arm gives 18+ here and 100/s in the field.
    const uint64 retries = clientSocket.sendRetryCount();
    QVERIFY2(retries > 0, "retry chain never started — the test would prove nothing");
    QVERIFY2(retries < 10,
             qPrintable(QStringLiteral("retry chain fired %1 times in 500ms").arg(retries)));

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// One read buffer, many sockets
//
// The 2 MB buffer is shared (MFC's GlobalReadBuffer). What must stay per-socket is
// the partial-header tail, so two sockets each holding one across a pass may not
// bleed into each other.
// ---------------------------------------------------------------------------

void tst_EMSocket::sharedReadBuffer_twoSocketsInterleave()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket a;
    TestEMSocket b;
    a.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* peerA = server.nextPendingConnection();
    b.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* peerB = server.nextPendingConnection();
    QVERIFY(peerA && peerB);
    QVERIFY(a.waitForConnected(5000));
    QVERIFY(b.waitForConnected(5000));

    // Header plus two payload bytes, so each socket parks a partial packet.
    const auto writeHead = [](QTcpSocket* peer, uint8 opcode, const char* first2) {
        HeaderStruct hdr;
        hdr.eDonkeyID = OP_EDONKEYPROT;
        hdr.packetLength = 6 + 1;   // 6 payload bytes
        hdr.command = opcode;
        peer->write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        peer->write(first2, 2);
        peer->flush();
    };

    writeHead(peerA, 0x11, "AA");
    writeHead(peerB, 0x22, "BB");
    QTest::qWait(150);           // both passes run and save their tail

    peerA->write("AAAA", 4);
    peerA->flush();
    peerB->write("BBBB", 4);
    peerB->flush();

    QTRY_COMPARE_WITH_TIMEOUT(a.receivedPackets.size(), static_cast<std::size_t>(1), 3000);
    QTRY_COMPARE_WITH_TIMEOUT(b.receivedPackets.size(), static_cast<std::size_t>(1), 3000);

    QCOMPARE(a.receivedPackets[0].opcode, static_cast<uint8>(0x11));
    QCOMPARE(b.receivedPackets[0].opcode, static_cast<uint8>(0x22));
    QCOMPARE(QByteArray(a.receivedPackets[0].data.data(), 6), QByteArray("AAAAAA", 6));
    QCOMPARE(QByteArray(b.receivedPackets[0].data.data(), 6), QByteArray("BBBBBB", 6));

    peerA->close();
    peerB->close();
    a.close();
    b.close();
}

// ---------------------------------------------------------------------------
// A nested pass must not eat the outer pass's bytes
//
// The outer pass is mid-parse with pointers into the shared buffer when the nested
// one reads over it. The lease hands the nested pass a buffer of its own; without it
// the outer's remaining packets come back as whatever the nested read overwrote them
// with.
// ---------------------------------------------------------------------------

void tst_EMSocket::nestedPassDoesNotCorruptOuterBuffer()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    // 8 packets of 16 bytes each. Each payload is its own index, so a packet that came
    // out of clobbered memory is recognisable.
    constexpr int kPackets = 8;
    constexpr uint32 kPayload = 10;
    constexpr qint64 kPacketBytes = kPayload + sizeof(HeaderStruct);

    clientSocket.setDownloadLimit(0);
    for (int i = 0; i < kPackets; ++i) {
        const std::vector<char> payload(kPayload, static_cast<char>('0' + i));
        writeRawPacket(serverSide, OP_EDONKEYPROT, static_cast<uint8>(0x40 + i),
                       payload.data(), kPayload);
    }
    QVERIFY(QTest::qWaitFor([&] { return clientSocket.bytesAvailable() >= kPackets * kPacketBytes; },
                            5000));

    // A limit of exactly four packets: the first pass fills its whole request (so
    // pendingOnReceive is set) and leaves the other four buffered for the nested pass.
    clientSocket.reenterOnFirstPacket = true;
    clientSocket.setDownloadLimit(4 * kPacketBytes);

    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(),
                              static_cast<std::size_t>(kPackets), 3000);

    // Order is interleaved by the nesting; what matters is that every packet arrived
    // once and carries its own bytes.
    std::vector<bool> seen(kPackets, false);
    for (const auto& rp : clientSocket.receivedPackets) {
        const int idx = rp.opcode - 0x40;
        QVERIFY2(idx >= 0 && idx < kPackets, "packet with an opcode we never sent");
        QVERIFY2(!seen[static_cast<size_t>(idx)], "the same packet arrived twice");
        seen[static_cast<size_t>(idx)] = true;
        QCOMPARE(rp.data.size(), static_cast<std::size_t>(kPayload));
        QCOMPARE(QByteArray(rp.data.data(), kPayload),
                 QByteArray(kPayload, static_cast<char>('0' + idx)));
    }

    serverSide->close();
    clientSocket.close();
}

// ---------------------------------------------------------------------------
// m_fullReceive — MFC's "did the read fill the ask?" (EncryptedStreamSocket.cpp:230)
// ---------------------------------------------------------------------------

void tst_EMSocket::fullReceive_falseOnShortRead()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    writeRawPacket(serverSide, OP_EDONKEYPROT, 0x01, "Hello", 5);
    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), static_cast<std::size_t>(1), 3000);

    // 11 bytes against a 2 MB request: there is plainly nothing more to fetch, so
    // lifting the rate limit must not fire a re-entrant read.
    QVERIFY(!clientSocket.pendingOnReceive());

    serverSide->close();
    clientSocket.close();
}

void tst_EMSocket::fullReceive_trueWhenBufferFilled()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    QVERIFY2(sendBurstWithoutReading(clientSocket, serverSide),
             "peer data never arrived — the case would prove nothing");

    // Synchronous: one pass that consumes the whole 2 MB request runs inside this call.
    clientSocket.disableDownloadLimit();
    QVERIFY(clientSocket.pendingOnReceive());

    serverSide->close();
    clientSocket.close();
}

void tst_EMSocket::fullReceive_trueUnderAThrottleThatCapsTheRead()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket clientSocket;
    clientSocket.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* serverSide = server.nextPendingConnection();
    QVERIFY(serverSide != nullptr);
    QVERIFY(clientSocket.waitForConnected(5000));

    clientSocket.setDownloadLimit(0);
    const std::vector<char> payload(1000, '\xCD');
    writeRawPacket(serverSide, OP_EDONKEYPROT, 0x01, payload.data(), 1000);
    QVERIFY(QTest::qWaitFor([&] { return clientSocket.bytesAvailable() >= 1006; }, 5000));

    // The throttle, not the peer, is what ends this read — more is waiting, so the
    // next limit change must re-read immediately. This is the pacing MFC relies on.
    clientSocket.setDownloadLimit(64);
    QVERIFY(clientSocket.pendingOnReceive());
    QCOMPARE(clientSocket.receivedPackets.size(), static_cast<std::size_t>(0));

    clientSocket.setDownloadLimit(4000);
    QTRY_COMPARE_WITH_TIMEOUT(clientSocket.receivedPackets.size(), static_cast<std::size_t>(1), 3000);
    QCOMPARE(clientSocket.receivedPackets[0].data.size(), static_cast<std::size_t>(1000));

    serverSide->close();
    clientSocket.close();
}

void tst_EMSocket::sendQueue_overflowClosesTheSocket()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket sock;
    sock.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    QVERIFY(sock.waitForConnected(5000));

    // Queued in one go, so nothing can drain in between: 3000 x 16 KiB = 48 MiB asked for.
    for (int i = 0; i < 3000; ++i)
        sock.sendPacket(std::make_unique<Packet>(OP_HASHSETANSWER, 16 * 1024, OP_EDONKEYPROT), true);

    QTRY_COMPARE_WITH_TIMEOUT(sock.lastErrorCode, kErrSendQueueOverflow, 3000);
}

void tst_EMSocket::sendQueue_oneLargePacketIsKept()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    TestEMSocket sock;
    sock.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    QVERIFY(sock.waitForConnected(5000));

    // Bigger than the byte cap, but the queue is empty: a browse reply for a huge share.
    sock.sendPacket(std::make_unique<Packet>(OP_ASKSHAREDFILESANSWER, 9 * 1024 * 1024, OP_EDONKEYPROT), true);
    QTest::qWait(100);
    QCOMPARE(sock.lastErrorCode, 0);
}

// Report 25: a 32 KB packet over 3 s / 5 s is 6.5+ KB/s per slot, whatever the limit.
// With a pace the deadline stretches to size / pace, at most MFC's 45 s / 90 s.
void tst_EMSocket::neededBytes_stretchedByThePace()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    TestEMSocket sock;
    sock.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    QVERIFY(sock.waitForConnected(5000));

    constexpr uint32 kPayload = 32 * 1024;
    sock.sendPacket(std::make_unique<Packet>(OP_SENDINGPART, kPayload, OP_EDONKEYPROT), false, kPayload);
    QTest::qWait(1100);   // the first standard packet stamps the deadline's start

    // ~1 s into a 3 s deadline: about a third of the packet is due
    const uint32 unpaced = sock.getNeededBytes(0);
    // 1228 B/s: 12 KB/s line, 5 slots, half of it -> ~27 s deadline, ~1.3 KB due
    const uint32 paced = sock.getNeededBytes(12 * 1024 / 2 / 5);
    // a pace that would ask for hours: MFC's 45 s bound, ~0.8 KB due
    const uint32 floored = sock.getNeededBytes(1);
    qInfo("needed: unpaced %u, paced %u, floored %u", unpaced, paced, floored);
    QVERIFY(unpaced > 8 * 1024);
    QVERIFY(paced > 0 && paced < 2 * 1024);
    QVERIFY(floored > 0 && floored < paced);
}

// C75: the throttler thread sends straight to the kernel, the owner thread into
// Qt's buffer. Bytes the owner queued must leave first, or the stream is cut up —
// and an obfuscated one never recovers.
void tst_EMSocket::rawSend_waitsForBytesInTheQtBuffer()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    TestEMSocket sock;
    sock.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* peer = server.nextPendingConnection();
    QVERIFY(peer != nullptr);
    QVERIFY(sock.waitForConnected(5000));

    constexpr uint32 kPayload = 3000;
    auto packet = std::make_unique<Packet>(OP_HASHSETANSWER, kPayload, OP_EDONKEYPROT);
    std::memset(packet->pBuffer, 'A', kPayload);
    // forced: the owner thread writes the first 1024 bytes at once, into Qt's buffer
    sock.sendPacket(std::move(packet), true, 0, true);
    QCOMPARE(sock.bytesToWrite(), qint64{1024});

    // the throttler comes by before the event loop has flushed them
    std::thread throttler([&sock] { (void)sock.sendFileAndControlData(65536, 1); });
    throttler.join();

    const qint64 expected = kPayload + qint64{sizeof(HeaderStruct)};
    QTRY_VERIFY_WITH_TIMEOUT(peer->bytesAvailable() >= expected, 5000);
    const QByteArray wire = peer->readAll();
    QCOMPARE(wire.size(), expected);
    QCOMPARE(uint8(wire.at(0)), uint8{OP_EDONKEYPROT});
    QCOMPARE(wire.mid(sizeof(HeaderStruct)), QByteArray(kPayload, 'A'));
}

// C74: a send that would block has to show as "busy" — the throttler's slot logic
// reads nothing else (MFC EMSocket.cpp:648-655) — and stop showing once it clears.
void tst_EMSocket::rawSend_wouldBlockMarksTheSocketBusy()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    TestEMSocket sock;
    sock.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    auto* peer = server.nextPendingConnection();
    QVERIFY(peer != nullptr);
    QVERIFY(sock.waitForConnected(5000));
    QVERIFY(!sock.isBusyQuickCheck());

    // ~12 MiB of file data; nobody runs the peer's event loop, so nothing is read
    constexpr int kPackets = 190;
    constexpr uint32 kPayload = 64 * 1024;
    for (int i = 0; i < kPackets; ++i)
        sock.sendPacket(std::make_unique<Packet>(OP_SENDINGPART, kPayload, OP_EDONKEYPROT), false, kPayload);

    // Asked on the spot: the kernel's receive buffer grows by itself after a while,
    // and the socket then is writable again without anyone reading.
    bool blocked = false;
    bool busyWhenBlocked = false;
    // The first EAGAIN is only the send buffer filling: the kernel still moves data
    // to the peer and the socket is writable again at once. Go on until it stays blocked.
    std::thread throttler([&] {
        for (int i = 0; i < 1000 && !busyWhenBlocked; ++i) {
            const SocketSentBytes sent = sock.sendFileAndControlData(1 << 20, 1);
            if (!sent.success)
                return;
            if (sent.sentBytesStandardPackets == 0) {
                blocked = true;
                busyWhenBlocked = sock.isBusyQuickCheck();
            }
        }
    });
    throttler.join();
    QVERIFY2(blocked, "the kernel took everything; the test needs more data");
    QVERIFY(busyWhenBlocked);

    // the peer reads: writable again, and the check notices by itself
    QTRY_VERIFY_WITH_TIMEOUT(peer->bytesAvailable() > 0, 5000);
    peer->readAll();
    QTRY_VERIFY_WITH_TIMEOUT((peer->readAll(), !sock.isBusyExtensiveCheck()), 5000);
    QVERIFY(!sock.isBusyQuickCheck());
}

// C88: the size asked for is not always the size got; MFC reads it back
// (EMSocket.cpp:1112-1116). The value itself (1 MiB) is the port's own.
void tst_EMSocket::bigSendBuffer_isReadBack()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    TestEMSocket sock;
    sock.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    QVERIFY(sock.waitForConnected(5000));

    // winsock: SOCKET handle, char* value, int length
#ifdef Q_OS_WIN
    using OptLen = int;
    const auto fd = static_cast<SOCKET>(sock.socketDescriptor());
#else
    using OptLen = socklen_t;
    const auto fd = static_cast<int>(sock.socketDescriptor());
#endif
    int before = 0;
    OptLen len = sizeof(before);
    QCOMPARE(getsockopt(fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&before), &len), 0);

    const bool big = sock.useBigSendBuffer();
    int after = 0;
    len = sizeof(after);
    QCOMPARE(getsockopt(fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&after), &len), 0);
    QVERIFY(after >= before);
    // "big" only when the kernel really gave (at least) what MFC asks for
    QCOMPARE(big, after >= 128 * 1024);
}

// Send buffer: 1 MiB floor, 2 s of the slot's rate in MiB steps, 8 MiB cap
void tst_EMSocket::bigSendBuffer_growsWithTheSlotRate()
{
    constexpr qint64 MiB = 1024 * 1024;
    TransportPair p;
    TestEMSocket a, b;
    a.attachTransport(p.a, true);
    b.attachTransport(p.b, false);

    QVERIFY(a.useBigSendBuffer(0));
    QCOMPARE(p.a->limit, 1 * MiB);
    QVERIFY(a.useBigSendBuffer(400 * 1024));     // 800 KiB -> floor
    QCOMPARE(p.a->limit, 1 * MiB);
    QVERIFY(a.useBigSendBuffer(1536 * 1024));    // 3 MiB
    QCOMPARE(p.a->limit, 3 * MiB);
    QVERIFY(a.useBigSendBuffer(100 * 1024));     // slower: kept
    QCOMPARE(p.a->limit, 3 * MiB);
    QVERIFY(a.useBigSendBuffer(50 * MiB));       // capped
    QCOMPARE(p.a->limit, 8 * MiB);
}

void tst_EMSocket::bigSendBuffer_neverShrinks()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    TestEMSocket sock;
    sock.connectToHost(QHostAddress::LocalHost, server.serverPort());
    QVERIFY(server.waitForNewConnection(5000));
    QVERIFY(sock.waitForConnected(5000));
#ifdef Q_OS_WIN
    using OptLen = int;
    const auto fd = static_cast<SOCKET>(sock.socketDescriptor());
#else
    using OptLen = socklen_t;
    const auto fd = static_cast<int>(sock.socketDescriptor());
#endif
    const auto sndbuf = [fd] {
        int v = 0;
        OptLen len = sizeof(v);
        return getsockopt(fd, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char*>(&v), &len) == 0 ? v : -1;
    };
    sock.useBigSendBuffer(0);
    const int floor = sndbuf();
    sock.useBigSendBuffer(2 * 1024 * 1024);       // asks 4 MiB; kernel may cap it
    const int grown = sndbuf();
    QVERIFY(grown >= floor);
    sock.useBigSendBuffer(0);
    QCOMPARE(sndbuf(), grown);
}

void tst_EMSocket::sendBufferSizer_wantForRates()
{
    constexpr qint64 MiB = 1024 * 1024;
    QCOMPARE(SendBufferSizer::wantFor(0), MiB);
    QCOMPARE(SendBufferSizer::wantFor(400 * 1024), MiB);
    QCOMPARE(SendBufferSizer::wantFor(1536 * 1024), 3 * MiB);
    QCOMPARE(SendBufferSizer::wantFor(50 * MiB), 8 * MiB);
    QCOMPARE(SendBufferSizer::wantFor(std::numeric_limits<uint64>::max()), 8 * MiB);
}

// ed3k's one UDP socket: grows, never shrinks, stops once the system caps it
void tst_EMSocket::sendBufferSizer_growsUdpSocket()
{
    QUdpSocket udp;
    QVERIFY(udp.bind(QHostAddress::LocalHost, 0));
    SendBufferSizer sizer;
    QCOMPARE(sizer.grow(-1, SendBufferSizer::kStep), qint64{0});
    QVERIFY(sizer.needs(SendBufferSizer::kStep));
    const qint64 first = sizer.grow(udp.socketDescriptor(), SendBufferSizer::kStep);
    QVERIFY(first > 0);
    QVERIFY(!sizer.needs(SendBufferSizer::kStep));
    if (sizer.done())
        return;   // capped below 1 MiB (Linux wmem_max): no more asks
    const qint64 grown = sizer.grow(udp.socketDescriptor(), 4 * SendBufferSizer::kStep);
    QVERIFY(grown >= first);
    QVERIFY(!sizer.needs(2 * SendBufferSizer::kStep));
}

// C77: a control packet sent on the socket's thread is charged like any upload.
void tst_EMSocket::ownerThreadSend_isReportedToTheThrottler()
{
    UploadBandwidthThrottler throttler;
    theApp.uploadBandwidthThrottler = &throttler;
    const auto unpublish = qScopeGuard([&] {
        theApp.uploadBandwidthThrottler = nullptr;
        throttler.endThread();
    });

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    {
        TestEMSocket sock;
        sock.connectToHost(QHostAddress::LocalHost, server.serverPort());
        QVERIFY(server.waitForNewConnection(5000));
        QVERIFY(sock.waitForConnected(5000));
        (void)throttler.getSentBytesSinceLastCallAndReset();

        constexpr uint32 kPayload = 500;
        sock.sendPacket(std::make_unique<Packet>(OP_HASHSETANSWER, kPayload, OP_EDONKEYPROT), true, 0, true);
        QCOMPARE(throttler.getSentBytesSinceLastCallAndReset(), uint64{kPayload + sizeof(HeaderStruct)});
        QCOMPARE(throttler.getSentBytesOverheadSinceLastCallAndReset(), uint64{kPayload + sizeof(HeaderStruct)});
    }   // the socket goes before the throttler does
}

void tst_EMSocket::transport_carriesPacketsBothWays()
{
    TransportPair p;
    TestEMSocket a, b;
    QSignalSpy connected(&a, &QAbstractSocket::connected);
    a.attachTransport(p.a, /*announce*/ true);
    b.attachTransport(p.b, /*announce*/ false);
    QCOMPARE(a.state(), QAbstractSocket::ConnectedState);
    QCOMPARE(Address::fromQHostAddress(a.peerAddress()), p.epB.address());
    QCOMPARE(a.peerPort(), p.epB.port());
    QCOMPARE(a.socketDescriptor(), qintptr(-1));
    QTRY_COMPARE(connected.count(), 1);
    QTRY_VERIFY(a.isConnected());

    const char hello[] = "hello over the stream";
    auto pkt = std::make_unique<Packet>(OP_HELLO, uint32(sizeof(hello)), OP_EDONKEYPROT);
    std::memcpy(pkt->pBuffer, hello, sizeof(hello));
    a.sendPacket(std::move(pkt), true, 0, true);
    QTRY_COMPARE_WITH_TIMEOUT(b.receivedPackets.size(), std::size_t(1), 3000);
    QCOMPARE(b.receivedPackets[0].opcode, uint8(OP_HELLO));
    QVERIFY(std::memcmp(b.receivedPackets[0].data.data(), hello, sizeof(hello)) == 0);

    // file data from the throttler's thread
    b.setConState(EMSState::Connected);   // an accepted socket is Connected once it reads
    constexpr int kPackets = 32;
    constexpr uint32 kPayload = 32 * 1024;
    for (int i = 0; i < kPackets; ++i) {
        auto part = std::make_unique<Packet>(OP_SENDINGPART, kPayload, OP_EDONKEYPROT);
        std::memset(part->pBuffer, i, kPayload);
        b.sendPacket(std::move(part), false, kPayload);
    }
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
        std::thread t([&] { (void)b.sendFileAndControlData(1 << 20, 1); });
        t.join();
        return a.receivedPackets.size() == std::size_t(kPackets);
    }()), 10000);
    QCOMPARE(uint8(a.receivedPackets.back().data[0]), uint8(kPackets - 1));
}

void tst_EMSocket::transport_backpressureMarksBusy()
{
    TransportPair p;
    TestEMSocket a, b;
    a.attachTransport(p.a, true);
    b.attachTransport(p.b, false);
    QTRY_VERIFY(a.isConnected());
    a.setDownloadLimit(0);   // a reads nothing: b's queue fills
    for (int i = 0; i < 40; ++i)
        b.sendPacket(std::make_unique<Packet>(OP_SENDINGPART, 32 * 1024, OP_EDONKEYPROT), false, 32 * 1024);
    b.setConState(EMSState::Connected);   // an accepted socket is Connected once it reads
    bool blocked = false;
    std::thread t([&] {
        for (int i = 0; i < 50 && !blocked; ++i) {
            const SocketSentBytes s = b.sendFileAndControlData(1 << 20, 1);
            if (s.sentBytesStandardPackets == 0)
                blocked = b.isBusyQuickCheck();
        }
    });
    t.join();
    QVERIFY(blocked);
    QVERIFY(b.bytesToWrite() >= 256 * 1024);
    a.disableDownloadLimit();
    QTRY_VERIFY_WITH_TIMEOUT(!b.isBusyExtensiveCheck(), 5000);
}

void tst_EMSocket::transport_lossReachesTheSocket()
{
    TransportPair p;
    TestEMSocket a, b;
    a.attachTransport(p.a, true);
    b.attachTransport(p.b, false);
    QSignalSpy err(&b, &QAbstractSocket::errorOccurred);
    QSignalSpy gone(&b, &QAbstractSocket::disconnected);
    a.close();
    QTRY_COMPARE(err.count(), 1);
    QTRY_COMPARE(gone.count(), 1);
    QCOMPARE(b.state(), QAbstractSocket::UnconnectedState);
    QCOMPARE(b.lastErrorCode, int(QAbstractSocket::RemoteHostClosedError));
}

// #351: aMule sends its hello plain inside QUIC, which already encrypts it.
void tst_EMSocket::requireObfuscation_plainHello_data()
{
    QTest::addColumn<bool>("overTransport");
    QTest::addColumn<bool>("strict");
    QTest::newRow("QUIC") << true << false;
    QTest::newRow("QUIC, strict") << true << true;
    QTest::newRow("TCP") << false << false;
    QTest::newRow("TCP, strict") << false << true;
}

void tst_EMSocket::requireObfuscation_plainHello()
{
    QFETCH(bool, overTransport);
    QFETCH(bool, strict);

    ObfuscationConfig config;
    config.cryptLayerEnabled = true;
    config.cryptLayerRequired = true;
    config.cryptLayerRequiredStrict = strict;

    // hands the accepted descriptor to an EMSocket
    struct AcceptInto final : QTcpServer {
        TestEMSocket* target = nullptr;
        void incomingConnection(qintptr handle) override { target->setSocketDescriptor(handle); }
    };

    TransportPair p;
    TestEMSocket a, b;
    AcceptInto server;
    server.target = &b;
    if (overTransport) {
        a.attachTransport(p.a, true);
        b.attachTransport(p.b, false);
    } else {
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        a.connectToHost(QHostAddress::LocalHost, server.serverPort());
        QTRY_COMPARE(b.state(), QAbstractSocket::ConnectedState);
    }
    b.setObfuscationConfig(config);
    QTRY_VERIFY(a.isConnected());

    a.sendPacket(std::make_unique<Packet>(OP_HELLO, 16, OP_EDONKEYPROT), true, 0, true);
    if (overTransport) {
        QTRY_COMPARE(b.receivedPackets.size(), std::size_t(1));
        QCOMPARE(b.receivedPackets[0].opcode, uint8(OP_HELLO));
        QCOMPARE(b.lastErrorCode, 0);
    } else {
        QTRY_COMPARE(b.lastErrorCode, kErrEncryptionNotAllowed);
        QVERIFY(b.receivedPackets.empty());
    }
}

void tst_EMSocket::requireObfuscation_obfuscatedInsideTransport()
{
    ObfuscationConfig config;
    config.cryptLayerEnabled = true;
    config.cryptLayerRequired = true;
    config.userHash.fill(0x5A);

    TransportPair p;
    TestEMSocket a, b;
    a.setObfuscationConfig(config);
    a.setConnectionEncryption(true, config.userHash.data(), false);
    a.attachTransport(p.a, true);
    b.attachTransport(p.b, false);
    b.setObfuscationConfig(config);
    QTRY_VERIFY(a.isObfuscating());

    a.sendPacket(std::make_unique<Packet>(OP_HELLO, 16, OP_EDONKEYPROT), true, 0, true);
    QTRY_COMPARE(b.receivedPackets.size(), std::size_t(1));
    QVERIFY(b.isObfuscating());
    QCOMPARE(b.lastErrorCode, 0);
}

void tst_EMSocket::proxiedIPv6Dial_provesTheProxyHasIPv6()
{
    using eMule::testing::FakeProxyServer;
    const int oldType = thePrefs.proxyType();
    const QString oldHost = thePrefs.proxyHost();
    const uint16 oldPort = thePrefs.proxyPort();
    const auto restore = qScopeGuard([&] {
        thePrefs.setProxyType(oldType);
        thePrefs.setProxyHost(oldHost);
        thePrefs.setProxyPort(oldPort);
    });
    QTcpServer peer;
    QVERIFY(peer.listen(QHostAddress::LocalHost, 0));
    for (const auto kind : {FakeProxyServer::Kind::Socks5, FakeProxyServer::Kind::HttpConnect}) {
        FakeProxyServer proxy(kind);
        proxy.setUpstreamPort(peer.serverPort());
        thePrefs.setProxyType(kind == FakeProxyServer::Kind::Socks5 ? PROXYTYPE_SOCKS5 : PROXYTYPE_HTTP11);
        thePrefs.setProxyHost(QStringLiteral("127.0.0.1"));
        thePrefs.setProxyPort(proxy.start());
        const ProxySettings route = thePrefs.proxySettings();

        const auto dial = [&](const char* to) {
            TestEMSocket socket;
            socket.initProxySupport(route);
            QSignalSpy up(&socket, &QTcpSocket::connected);
            socket.connectToPeer(Address::fromString(QString::fromLatin1(to)), 4662);
            return up.wait(5000);
        };
        QVERIFY(dial("8.8.8.8"));
        QVERIFY(!proxyReachesIPv6(route));   // IPv4 proves nothing
        QVERIFY(dial("2a00:1450:4001:800::1"));
        QVERIFY(proxyReachesIPv6(route));

        ProxySettings other = route;
        other.host = QStringLiteral("192.0.2.1");
        QVERIFY(!proxyReachesIPv6(other));
        other = route;
        other.useProxy = false;
        QVERIFY(!proxyReachesIPv6(other));
    }
}

QTEST_MAIN(tst_EMSocket)
#include "tst_EMSocket.moc"
