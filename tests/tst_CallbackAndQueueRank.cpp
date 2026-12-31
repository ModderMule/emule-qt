#include "pch.h"
/// @file tst_CallbackAndQueueRank.cpp
/// @brief Tests for callback mechanisms and queue rank reception.
///
/// Covers the 6 bugs fixed in the callback/queue rank system.
/// Uses real TCP (with and without encryption) and real UDP packets on
/// localhost.  Simulates 3+ nodes per test where appropriate.

#include "NatTestEnv.h"
#include "TestFixtures.h"
#include "TestHelpers.h"
#include "TestPorts.h"

#include "app/AppContext.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/KnownFileList.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "kademlia/KadIO.h"
#include "kademlia/KadUDPKey.h"
#include "kademlia/KadUDPListener.h"
#include "kademlia/Kademlia.h"
#include "net/ClientReqSocket.h"
#include "net/Address.h"
#include "net/ClientUDPSocket.h"
#include "net/EMSocket.h"
#include "net/IPv6SourcePin.h"
#include "net/ListenSocket.h"
#include "net/Packet.h"
#include "prefs/Preferences.h"
#include "protocol/Tag.h"
#include "search/SearchList.h"
#include "server/Server.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadQueue.h"
#include "utils/OtherFunctions.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"
#include "utils/TimeUtils.h"

#include <QNetworkDatagram>
#include <QSignalSpy>
#include <QPointer>
#include <QTcpServer>
#include <QUdpSocket>
#include <QTest>
#include <QTimer>

using namespace eMule;
using namespace eMule::testing;

// ===========================================================================
// MockSourceSocket — speaks just enough ED2K to test queue rank reception.
// Sends OP_QUEUERANKING after OP_STARTUPLOADREQ.
// ===========================================================================

class MockSourceSocket : public EMSocket {
    Q_OBJECT

public:
    explicit MockSourceSocket(const std::array<uint8, 16>& userHash,
                              const std::array<uint8, 16>& fileHash,
                              uint16 queueRank,
                              QObject* parent = nullptr)
        : EMSocket(parent)
        , m_userHash(userHash)
        , m_fileHash(fileHash)
        , m_queueRank(queueRank)
    {}

    bool receivedStartUpload() const { return m_receivedStartUpload; }
    bool receivedReaskcallbackTcp() const { return m_receivedReaskcallbackTcp; }
    int callbacksReceived() const { return m_callbacksReceived; }
    std::vector<uint8> lastCallbackData() const { return m_lastCallbackData; }
    bool receivedBuddyPong() const { return m_receivedBuddyPong; }
    std::vector<uint8> lastReaskcallbackData() const { return m_lastReaskcallbackData; }

protected:
    void onError(int /*errorCode*/) override {}

    bool packetReceived(Packet* packet) override
    {
        if (packet->prot == OP_EDONKEYPROT) {
            switch (packet->opcode) {
            case OP_HELLO:           handleHello(); break;
            case OP_REQUESTFILENAME: handleRequestFileName(); break;
            case OP_SETREQFILEID:    break;
            case OP_STARTUPLOADREQ:  handleStartUploadReq(); break;
            case OP_REQUESTSOURCES:
            case OP_REQUESTSOURCES2: break;
            default: break;
            }
        } else if (packet->prot == OP_EMULEPROT) {
            switch (packet->opcode) {
            case OP_EMULEINFO:        handleEmuleInfo(); break;
            case OP_MULTIPACKET_EXT2: handleRequestFileName(); break;
            case OP_REASKCALLBACKTCP:
                m_receivedReaskcallbackTcp = true;
                if (packet->pBuffer && packet->size > 0)
                    m_lastReaskcallbackData.assign(
                        reinterpret_cast<uint8*>(packet->pBuffer),
                        reinterpret_cast<uint8*>(packet->pBuffer) + packet->size);
                break;
            case OP_CALLBACK:
                ++m_callbacksReceived;
                m_lastCallbackData.assign(
                    reinterpret_cast<uint8*>(packet->pBuffer),
                    reinterpret_cast<uint8*>(packet->pBuffer) + packet->size);
                break;
            case OP_BUDDYPONG: m_receivedBuddyPong = true; break;
            default: break;
            }
        }
        return true;
    }

private:
    void handleHello()
    {
        // OP_HELLOANSWER has NO 0x10 hash-size prefix (unlike OP_HELLO)
        SafeMemFile data;
        data.writeHash16(m_userHash.data());
        data.writeUInt32(htonl(0x7F000001));
        data.writeUInt16(4662);

        data.writeUInt32(6);
        Tag(CT_NAME, QStringLiteral("MockSource")).writeTagToFile(data);
        Tag(CT_VERSION, static_cast<uint32>(EDONKEYVERSION)).writeTagToFile(data);

        const uint32 udpPorts = (static_cast<uint32>(4672) << 16) | 4672;
        Tag(CT_EMULE_UDPPORTS, udpPorts).writeTagToFile(data);

        const uint32 miscOpts1 =
            (1u << 29) | (1u << 28) | (4u << 24) | (1u << 20) |
            (static_cast<uint32>(SOURCEEXCHANGE2_VERSION) << 12) |
            (2u << 8) | (1u << 4) | (1u << 2) | (1u << 1);
        Tag(CT_EMULE_MISCOPTIONS1, miscOpts1).writeTagToFile(data);

        const uint32 miscOpts2 =
            (static_cast<uint32>(KADEMLIA_VERSION) << 0) |
            (1u << 4) | (1u << 5) | (1u << 7) | (1u << 8) | (1u << 13);
        Tag(CT_EMULE_MISCOPTIONS2, miscOpts2).writeTagToFile(data);

        const uint32 emuleVer =
            (static_cast<uint32>(SEND_EMULE_VERSION_MJR) << 17) |
            (static_cast<uint32>(SEND_EMULE_VERSION_MIN) << 10) |
            (static_cast<uint32>(SEND_EMULE_VERSION_UPD) << 7);
        Tag(CT_EMULE_VERSION, emuleVer).writeTagToFile(data);

        data.writeUInt32(0); // server IP
        data.writeUInt16(0); // server port

        auto pkt = std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_HELLOANSWER);
        sendPacket(std::move(pkt));
    }

    void handleEmuleInfo()
    {
        SafeMemFile data;
        data.writeUInt8((SEND_EMULE_VERSION_MJR << 4) | (SEND_EMULE_VERSION_MIN / 10));
        data.writeUInt8(EMULE_PROTOCOL);
        data.writeUInt32(4);
        Tag(static_cast<uint8>(ET_COMPRESSION), static_cast<uint32>(1)).writeTagToFile(data);
        Tag(static_cast<uint8>(ET_UDPVER), static_cast<uint32>(4)).writeTagToFile(data);
        Tag(static_cast<uint8>(ET_SOURCEEXCHANGE), static_cast<uint32>(SOURCEEXCHANGE2_VERSION)).writeTagToFile(data);
        Tag(static_cast<uint8>(ET_EXTENDEDREQUEST), static_cast<uint32>(2)).writeTagToFile(data);

        auto pkt = std::make_unique<Packet>(data, OP_EMULEPROT, OP_EMULEINFOANSWER);
        sendPacket(std::move(pkt));
    }

    void handleRequestFileName()
    {
        SafeMemFile data;
        data.writeHash16(m_fileHash.data());
        data.writeString(QStringLiteral("testfile.bin"), UTF8Mode::None);
        auto pkt = std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_REQFILENAMEANSWER);
        sendPacket(std::move(pkt));

        SafeMemFile status;
        status.writeHash16(m_fileHash.data());
        status.writeUInt16(0); // 0 = complete source
        auto pkt2 = std::make_unique<Packet>(status, OP_EDONKEYPROT, OP_FILESTATUS);
        sendPacket(std::move(pkt2));
    }

    void handleStartUploadReq()
    {
        m_receivedStartUpload = true;
        // Send OP_QUEUERANKING first — key thing being tested
        auto qrPkt = std::make_unique<Packet>(OP_QUEUERANKING, 12, OP_EMULEPROT);
        pokeUInt16(reinterpret_cast<uint8*>(qrPkt->pBuffer), m_queueRank);
        std::memset(qrPkt->pBuffer + 2, 0, 10);
        sendPacket(std::move(qrPkt));
    }

    std::array<uint8, 16> m_userHash;
    std::array<uint8, 16> m_fileHash;
    uint16 m_queueRank;
    bool m_receivedStartUpload = false;
    bool m_receivedReaskcallbackTcp = false;
    std::vector<uint8> m_lastReaskcallbackData;
    int m_callbacksReceived = 0;
    std::vector<uint8> m_lastCallbackData;
    bool m_receivedBuddyPong = false;
};

// ===========================================================================
// MockCallbackPeer — dials US and opens with OP_HELLO.
//
// This is the LowID-callback direction: we asked the peer (via server or Kad) to call
// back, so the peer is the one connecting and the one sending the first hello. It records
// whether we answer with a file request, which is the observable proof that the inbound
// socket was attached to the source that was waiting for it.
// ===========================================================================

class MockCallbackPeer : public EMSocket {
    Q_OBJECT

public:
    /// `muleTags` controls whether the opening hello carries CT_EMULE_VERSION and
    /// CT_EMULE_MISCOPTIONS1. Without them the hello is a plain eD2K one and
    /// processHelloTypePacket() reports isMule == false — which is the input the
    /// inbound OP_EMULEINFO branch keys off (MFC ListenSocket.cpp:274-275).
    /// `allowBrowse` clears the "no view shared files" bit of CT_EMULE_MISCOPTIONS1.
    /// It defaults to false because that is what the original mock advertised and the
    /// other tests in this class are written against it.
    MockCallbackPeer(const std::array<uint8, 16>& userHash, uint16 advertisedPort,
                     QObject* parent = nullptr, bool muleTags = true,
                     bool allowBrowse = false)
        : EMSocket(parent)
        , m_userHash(userHash)
        , m_advertisedPort(advertisedPort)
        , m_muleTags(muleTags)
        , m_allowBrowse(allowBrowse)
    {}

    /// Send the opening OP_HELLO, exactly as a callback source would.
    void sendOpeningHello()
    {
        SafeMemFile data;
        data.writeUInt8(16);                    // hash-size prefix — OP_HELLO only
        data.writeHash16(m_userHash.data());
        data.writeUInt32(htonl(0x7F000001));
        data.writeUInt16(m_advertisedPort);

        data.writeUInt32(m_muleTags ? 4 : 2);
        Tag(CT_NAME, QStringLiteral("MockCallbackPeer")).writeTagToFile(data);
        Tag(CT_VERSION, static_cast<uint32>(EDONKEYVERSION)).writeTagToFile(data);

        // Deliberately no CT_EMULE_UDPPORTS: a zero Kad port keeps UpDownClient::compare()
        // out of its kadPort branch, so this peer can only match the source under test and
        // never some leftover 127.0.0.1 client from an earlier test in this class.
        if (m_muleTags) {
            // Bit 2 is "no view shared files" — the peer refusing to be browsed.
            const uint32 miscOpts1 =
                (1u << 29) | (1u << 28) | (4u << 24) | (1u << 20) |
                (static_cast<uint32>(SOURCEEXCHANGE2_VERSION) << 12) |
                (2u << 8) | (1u << 4) | (m_allowBrowse ? 0u : (1u << 2)) | (1u << 1);
            Tag(CT_EMULE_MISCOPTIONS1, miscOpts1).writeTagToFile(data);

            const uint32 emuleVer =
                (static_cast<uint32>(SEND_EMULE_VERSION_MJR) << 17) |
                (static_cast<uint32>(SEND_EMULE_VERSION_MIN) << 10) |
                (static_cast<uint32>(SEND_EMULE_VERSION_UPD) << 7);
            Tag(CT_EMULE_VERSION, emuleVer).writeTagToFile(data);
        }

        data.writeUInt32(0); // server IP
        data.writeUInt16(0); // server port

        sendPacket(std::make_unique<Packet>(data, OP_EDONKEYPROT, OP_HELLO));
    }

    bool receivedHelloAnswer() const { return m_receivedHelloAnswer; }
    bool receivedFileRequest() const { return m_receivedFileRequest; }
    bool receivedEmuleInfo() const { return m_receivedEmuleInfo; }
    bool receivedAskSharedFiles() const { return m_receivedAskSharedFiles; }
    bool receivedAskSharedDirs() const { return m_receivedAskSharedDirs; }
    void clearSharedFileListFlags()
    {
        m_receivedAskSharedFiles = false;
        m_receivedAskSharedDirs = false;
    }

protected:
    void onError(int /*errorCode*/) override {}

    bool packetReceived(Packet* packet) override
    {
        if (packet->prot == OP_EDONKEYPROT) {
            switch (packet->opcode) {
            case OP_HELLOANSWER:  m_receivedHelloAnswer = true; break;
            // Either shape counts — which one we send depends on the extended-request
            // version negotiated from the hello.
            case OP_REQUESTFILENAME:
            case OP_SETREQFILEID: m_receivedFileRequest = true; break;
            case OP_ASKSHAREDFILES: m_receivedAskSharedFiles = true; break;
            case OP_ASKSHAREDDIRS:  m_receivedAskSharedDirs = true; break;
            default: break;
            }
        } else if (packet->prot == OP_EMULEPROT) {
            switch (packet->opcode) {
            case OP_MULTIPACKET:
            case OP_MULTIPACKET_EXT:
            case OP_MULTIPACKET_EXT2: m_receivedFileRequest = true; break;
            case OP_EMULEINFO: m_receivedEmuleInfo = true; break;
            default: break;
            }
        }
        return true;
    }

private:
    std::array<uint8, 16> m_userHash;
    uint16 m_advertisedPort;
    bool m_muleTags = true;
    bool m_allowBrowse = false;
    bool m_receivedHelloAnswer = false;
    bool m_receivedFileRequest = false;
    bool m_receivedEmuleInfo = false;
    bool m_receivedAskSharedFiles = false;
    bool m_receivedAskSharedDirs = false;
};

// ===========================================================================
// MockSourceServer — QTcpServer wrapper, optionally with encryption
// ===========================================================================

class MockSourceServer : public QTcpServer {
    Q_OBJECT

public:
    MockSourceServer(const std::array<uint8, 16>& userHash,
                     const std::array<uint8, 16>& fileHash,
                     uint16 queueRank,
                     bool enableEncryption,
                     QObject* parent = nullptr)
        : QTcpServer(parent)
        , m_userHash(userHash)
        , m_fileHash(fileHash)
        , m_queueRank(queueRank)
        , m_enableEncryption(enableEncryption)
    {}

    bool startListening() { return listen(QHostAddress::LocalHost, 0); }
    MockSourceSocket* socket() const { return m_socket; }
    bool hasConnection() const { return m_socket != nullptr; }

protected:
    void incomingConnection(qintptr desc) override
    {
        m_socket = new MockSourceSocket(m_userHash, m_fileHash, m_queueRank, this);
        m_socket->setSocketDescriptor(desc);
        if (m_enableEncryption) {
            ObfuscationConfig config;
            config.cryptLayerEnabled = true;
            config.cryptLayerRequired = false;
            config.cryptLayerRequiredStrict = false;
            config.userHash = m_userHash;
            m_socket->setObfuscationConfig(config);
        }
    }

private:
    std::array<uint8, 16> m_userHash;
    std::array<uint8, 16> m_fileHash;
    uint16 m_queueRank;
    bool m_enableEncryption;
    MockSourceSocket* m_socket = nullptr;
};

// ===========================================================================
// Helper: build mule info buffer to set m_udpVer/m_udpPort
// ===========================================================================

static QByteArray buildMinimalMuleInfo()
{
    std::vector<Tag> tags;
    tags.emplace_back(ET_COMPRESSION, static_cast<uint32>(1));
    tags.emplace_back(ET_UDPVER, static_cast<uint32>(4));
    tags.emplace_back(ET_UDPPORT, static_cast<uint32>(4672));

    SafeMemFile data;
    data.writeUInt8(0x01);
    data.writeUInt8(EMULE_PROTOCOL);
    data.writeUInt32(static_cast<uint32>(tags.size()));
    for (const auto& tag : tags)
        tag.writeTagToFile(data);
    return data.buffer();
}

// ===========================================================================
// Helper: flush a ClientUDPSocket without throttler
// ===========================================================================

static void flushUDPSocket(ClientUDPSocket* udp)
{
    // sendControlData processes m_controlQueue → m_sendReadyQueue
    udp->sendControlData(UINT32_MAX, 0);
    // flushSendQueue is a private slot invoked via QueuedConnection — process events to trigger it
    QCoreApplication::processEvents();
}

// ===========================================================================
// Test class
// ===========================================================================

class tst_CallbackAndQueueRank : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();

    // TCP queue rank — encrypted and plaintext
    void queueRank_receivedViaTcp_encrypted();
    void queueRank_receivedViaTcp_plaintext();
    // UDP reask ACK — encrypted and plaintext
    void queueRank_updatedViaUdpReask_encrypted();
    void queueRank_updatedViaUdpReask_plaintext();
    // Kad callback relay (3 nodes, real TCP)
    void kadCallbackRelay_relaysToBuddy();
    // Connecting client timeout
    void connectingTimeout_cleansUpStuckClient();
    // Direct callback state
    void directCallback_setsCorrectState();
    // Direct callback — the OP_DIRECTCALLBACKREQ datagram itself
    void directCallback_sendsRequestPayload();
    // UDP reask via buddy — real UDP packet (3 nodes)
    void udpReaskViaCallback_sendsRealPacket();
    void udpReaskViaCallback_heldBackOverTheRelayLimit();
    // A4AF swap between two files
    void swapToAnotherFile_swapsSourceAndTracksA4AF();
    // Multipacket answer whose status swaps the source: later sub-answers stay on the old file
    void multiPacketAnswer_swapMidPacketKeepsAichOffNewFile();
    // LowID callback completion — inbound socket attaches to the waiting source
    void lowIdCallback_attachesInboundSocketToWaitingSource();
    void natRendezvous_startsWhenBothFirewalled();
    void natRendezvous_followsFailedIPv6Dial();
    // Kad buddy callback, whole chain: source result -> request to the buddy -> dial back
    void kadCallback_requestReachesBuddyAndDialBackAttaches();
    // OP_CALLBACK_FAIL -> Kad buddy fallback (LowID moved servers; not MFC)
    void serverCallbackFail_fallsBackToKadBuddy();
    void kadCallback_requiredCryptSendsTheReaskFirst();
    void directCallbackTimeout_uploadSlotTriesTheNextRoute();
    void ipv6CallbackFail_movesOnlyTheNamedSourceOn();
    void classicCallbackRefusal_movesOnlyTheNamedSourceOn();
    void callbackRefusal_sameLowIdOtherServer_untouched();
    void incomingHello_unknownPeer_staysSeparateClient();
    // Inbound OP_EMULEINFO — MFC ListenSocket.cpp:274-275
    void incomingHello_legacyEmulePeer_receivesEmuleInfo();
    void incomingHello_muleHelloPeer_getsNoEmuleInfo();
    // Deferred shared-file-list request — MFC BaseClient.cpp:1567-1573, :1783-1791
    void requestSharedFileList_sendsAfterHandshakeAndRefusesDuplicate();
    // Browse outcome is visible: denial on the status log, answer in its own tab
    void requestSharedFileList_deniedAndAnsweredAreReported();
    // Peer that closes a plain hello gets one obfuscated browse dial
    void requestSharedFileList_retriesObfuscatedOnce();
    // OP_REASKCALLBACKTCP — the IPv6 sentinel relay form & LAN/rendezvous filtering
    void reaskCallbackTcp_parsesIPv6SentinelForm();
    void reaskCallbackTcp_filtersLanDestWhenFilterLanEnabled();
    void reaskCallbackTcp_lanOuterRendezvousStillReachesNatHub();
    // OP_QUEUEFULL threshold — MFC srchybrid/ClientUDPSocket.cpp:299
    void reaskFilePing_queueFullThresholdFollowsQueueSizePref();
    void reaskFilePing_answersOnlyAWaitingClient();
    void reaskFilePing_fileMismatchIsNotAnswered();
    // UDP re-ask accounting — MFC DownloadQueue.h:114-117, DownloadClient.cpp:179-183
    void udpReask_countsSentAndUnansweredReasks();
    void udpReask_notBlockedByADelayedTcpReask();
    // OP_REASKFILEPING payload + abort threshold — MFC DownloadClient.cpp:1344, :1361-1369
    void udpReask_payloadFollowsPeerUdpVersion_data();
    void udpReask_payloadFollowsPeerUdpVersion();
    void udpReask_abortsAboveThirtyPercentOfFourSends();
    // #348: IPv4-firewalled, source last connected over IPv6
    void udpReask_firewalledOnlyOverIPv6Session_data();
    void udpReask_firewalledOnlyOverIPv6Session();
    void udpReask_lowIdSourceAtItsHelloIPv6_data();
    void udpReask_lowIdSourceAtItsHelloIPv6();
    void udpReask_unansweredFallsBackToTcp_data();
    void udpReask_unansweredFallsBackToTcp();

private:
    // Shared helper for TCP QR tests
    void doTcpQueueRankTest(bool encrypted);
    // Shared helper for UDP reask tests
    void doUdpReaskTest(bool encrypted);

    TempDir* m_tmpDir = nullptr;
    ClientList* m_clientList = nullptr;
    ListenSocket* m_listenSocket = nullptr;
    KnownFileList* m_knownFiles = nullptr;
    SharedFileList* m_sharedFiles = nullptr;
    DownloadQueue* m_downloadQueue = nullptr;
    ClientUDPSocket* m_senderUDP = nullptr;
    ClientUDPSocket* m_receiverUDP = nullptr;
    QTimer m_processTimer;

    std::array<uint8, 16> m_fileHash{};
};

// ===========================================================================
// Setup / Teardown
// ===========================================================================

void tst_CallbackAndQueueRank::initTestCase()
{
    m_tmpDir = new TempDir();

    thePrefs.load(m_tmpDir->filePath(QStringLiteral("prefs.yaml")));
    thePrefs.setConfigDir(m_tmpDir->path());
    thePrefs.setCryptLayerSupported(true);
    thePrefs.setCryptLayerRequested(true);
    thePrefs.setCryptLayerRequired(false);
    thePrefs.setUdpPort(4672);
    // publicIP must match localhost so UDP encryption key derivation works.
    // Sender encrypts with MD5(targetHash + publicIP + ...), receiver decrypts
    // with MD5(userHash + senderIP + ...).  Both must be 127.0.0.1 as on the wire.
    // Network order, as every production writer stores it. The host-order constant
    // this used to be only worked while the UDP receive key had the IP reversed too.
    theApp.setPublicIP(htonl(0x7F000001));

    const QString incomingDir = m_tmpDir->filePath(QStringLiteral("incoming"));
    const QString tempDir = m_tmpDir->filePath(QStringLiteral("temp"));
    QDir().mkpath(incomingDir);
    QDir().mkpath(tempDir);
    thePrefs.setIncomingDir(incomingDir);
    thePrefs.setTempDirs({tempDir});

    auto* credits = new ClientCreditsList();
    theApp.clientCredits = credits;

    m_clientList = new ClientList(this);
    theApp.clientList = m_clientList;

    m_listenSocket = new ListenSocket(this);
    QVERIFY2(m_listenSocket->startListening(eMule::testing::freePort()), "Failed to start TCP listener");
    theApp.listenSocket = m_listenSocket;
    thePrefs.setPort(m_listenSocket->connectedPort());

    connect(m_listenSocket, &ListenSocket::newClientConnection,
            m_clientList, &ClientList::handleIncomingConnection);

    m_knownFiles = new KnownFileList();
    theApp.knownFileList = m_knownFiles;

    m_sharedFiles = new SharedFileList(m_knownFiles, this);
    theApp.sharedFileList = m_sharedFiles;

    m_downloadQueue = new DownloadQueue(this);
    m_downloadQueue->setClientList(m_clientList);
    m_downloadQueue->setSharedFileList(m_sharedFiles);
    m_downloadQueue->setKnownFileList(m_knownFiles);
    theApp.downloadQueue = m_downloadQueue;

    // Two real UDP sockets for packet tests
    m_receiverUDP = new ClientUDPSocket(this);
    QVERIFY(m_receiverUDP->rebind(eMule::testing::freePort()));
    theApp.clientUDP = m_receiverUDP;

    m_senderUDP = new ClientUDPSocket(this);
    QVERIFY(m_senderUDP->rebind(eMule::testing::freePort()));

    // Wire the receiver's reaskAckReceived signal (same as CoreSession)
    connect(m_receiverUDP, &ClientUDPSocket::reaskAckReceived,
        this, [](const Endpoint& senderEP, const uint8* data, uint32 size) {
            if (!theApp.downloadQueue)
                return;
            auto* sender = theApp.downloadQueue->downloadClientByIP_UDP(
                senderEP.address(), senderEP.port(), true);
            if (!sender || !sender->udpPacketPending())
                return;
            SafeMemFile io(data, size);
            if (sender->udpVer() > 3 && sender->reqFile())
                sender->processFileStatus(true, io, sender->reqFile());
            uint16 rank = io.readUInt16();
            sender->setRemoteQueueFull(false);
            sender->udpReaskACK(rank);
            sender->incDownAskedCount();
        });

    std::memset(m_fileHash.data(), 0xAB, 16);

    connect(&m_processTimer, &QTimer::timeout, this, [this] {
        m_downloadQueue->process();
        m_listenSocket->process();
        m_clientList->process();
    });
    m_processTimer.start(100);
}

void tst_CallbackAndQueueRank::cleanupTestCase()
{
    m_processTimer.stop();

    if (m_listenSocket)
        m_listenSocket->stopListening();

    if (m_downloadQueue && m_knownFiles) {
        for (auto* f : m_downloadQueue->files())
            m_knownFiles->remove(f);
    }

    delete m_downloadQueue;  m_downloadQueue = nullptr;
    delete m_sharedFiles;    m_sharedFiles = nullptr;
    delete m_clientList;     m_clientList = nullptr;
    delete m_listenSocket;   m_listenSocket = nullptr;

    theApp.downloadQueue = nullptr;
    theApp.sharedFileList = nullptr;
    theApp.knownFileList = nullptr;
    theApp.clientList = nullptr;
    theApp.listenSocket = nullptr;
    theApp.clientUDP = nullptr;

    delete m_senderUDP;   m_senderUDP = nullptr;
    delete m_receiverUDP; m_receiverUDP = nullptr;

    delete theApp.clientCredits;
    theApp.clientCredits = nullptr;

    delete m_knownFiles;
    m_knownFiles = nullptr;

    delete m_tmpDir;
    m_tmpDir = nullptr;
}

// ===========================================================================
// TCP queue rank — shared implementation for encrypted/plaintext
// ===========================================================================

void tst_CallbackAndQueueRank::doTcpQueueRankTest(bool encrypted)
{
    std::array<uint8, 16> mockHash;
    std::memset(mockHash.data(), 0x11, 16);

    MockSourceServer mockServer(mockHash, m_fileHash, 42, encrypted, this);
    QVERIFY(mockServer.startListening());

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("testfile.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    partFile->setFileHash(m_fileHash.data());
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);

    auto* client = new UpDownClient(
        mockServer.serverPort(),
        htonl(0x7F000001), 0, 0,
        partFile, true);
    client->setUserHash(mockHash.data());
    if (encrypted)
        client->setConnectOptions(0x03, true, false); // supports + requests crypto
    else
        client->setConnectOptions(0x00, false, false);
    partFile->addSource(client);
    m_clientList->addClient(client);

    QVERIFY(client->askForDownload());

    QTRY_VERIFY_WITH_TIMEOUT(mockServer.hasConnection(), 5000);

    if (encrypted)
        QTRY_VERIFY_WITH_TIMEOUT(mockServer.socket()->isEncryptionLayerReady(), 5000);

    auto flushTimer = std::make_unique<QTimer>(this);
    connect(flushTimer.get(), &QTimer::timeout, this, [&mockServer, client] {
        if (mockServer.socket())
            mockServer.socket()->sendFileAndControlData(UINT32_MAX, 1);
        if (client->socket())
            client->socket()->sendFileAndControlData(UINT32_MAX, 1);
    });
    flushTimer->start(50);

    QTRY_VERIFY_WITH_TIMEOUT(mockServer.socket()->receivedStartUpload(), 10000);
    QTRY_COMPARE_WITH_TIMEOUT(client->remoteQueueRank(), 42u, 5000);
    QCOMPARE(client->downloadState(), DownloadState::OnQueue);

    flushTimer->stop();
    m_downloadQueue->removeSource(client);
    m_downloadQueue->removeFile(partFile);
}

void tst_CallbackAndQueueRank::queueRank_receivedViaTcp_encrypted()
{
    doTcpQueueRankTest(true);
}

void tst_CallbackAndQueueRank::queueRank_receivedViaTcp_plaintext()
{
    doTcpQueueRankTest(false);
}

// ===========================================================================
// UDP reask ACK — shared implementation for encrypted/plaintext
// Real UDP packets on localhost.
// ===========================================================================

void tst_CallbackAndQueueRank::doUdpReaskTest(bool encrypted)
{
    // Create a client that's already OnQueue.  The sender UDP socket pretends
    // to be this remote source sending OP_REASKACK back to our receiver.
    auto* client = new UpDownClient();
    // IP matches what the UDP datagram source will be. Build it from the string form:
    // feeding a host-order constant into fromNetworkOrder() used to cancel out against
    // the inverted byte order in the lookup, so this test passed for the wrong reason.
    const Address loopback = Address::fromString(QStringLiteral("127.0.0.1"));
    client->setUserAddress(loopback);
    client->setConnectAddress(loopback);
    client->setUserIDHybrid(loopback.toUint32()); // high ID (> 16M)
    client->setUserPort(4662);
    client->setDownloadState(DownloadState::OnQueue);
    // MFC will not UDP re-ask while our own UDP is off or we are firewalled.
    UdpReaskReadyGuard udpReady;

    // Set the receiver's user hash on the client (for encryption key derivation)
    auto ourHash = thePrefs.userHash();
    client->setUserHash(ourHash.data());

    // processMuleInfoPacket to set m_udpVer (needed for udpPacketPending checks)
    auto miBuf = buildMinimalMuleInfo();
    client->processMuleInfoPacket(reinterpret_cast<const uint8*>(miBuf.constData()),
                                  static_cast<uint32>(miBuf.size()));

    QCOMPARE(client->udpVer(), uint8{4});
    // UDP port must match the sender socket's port so findByIP_UDP can locate
    // the client when the OP_REASKACK response arrives.  Set AFTER
    // processMuleInfoPacket which overwrites m_udpPort from the ET_UDPPORT tag.
    QVERIFY(m_senderUDP->connectedPort() != 0);
    client->setUDPPort(m_senderUDP->connectedPort());
    QVERIFY(client->supportsUDP());

    m_clientList->addClient(client);

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("testfile.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    partFile->setFileHash(m_fileHash.data());
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);
    client->setReqFile(partFile);
    partFile->addSource(client);
    // Stamp the per-(client, file) re-ask clock. This fixture's 100 ms timer drives
    // DownloadQueue::process(), and a source whose clock reads zero is due for a *TCP*
    // re-ask — PartFile::process() would call askForDownload(), whose head consumes the
    // in-flight UDP flag as a failed re-ask and leaves the ACK below with nothing to
    // apply. MFC's schedule keeps the two apart; here we hand-drive the UDP path out of
    // schedule, so the clock has to be set for the test to mean what it says.
    client->setLastAskedTime();

    // udpReaskForDownload sends OP_REASKFILEPING (real UDP) and sets m_udpPending
    client->udpReaskForDownload();
    QVERIFY(client->udpPacketPending());

    // Now build the OP_REASKACK response from the "remote source" and send it
    // back to our receiver via real UDP.
    // Format for UDPv4+: part status (uint16 partCount=0 for complete) + uint16 rank
    const uint16 expectedRank = encrypted ? 77 : 55;
    SafeMemFile ackData;
    ackData.writeUInt16(0); // partCount=0 means complete source (no bitmap)
    ackData.writeUInt16(expectedRank);
    auto ackPkt = std::make_unique<Packet>(ackData, OP_EMULEPROT, OP_REASKACK);

    // Send from m_senderUDP to m_receiverUDP on localhost
    m_senderUDP->sendPacket(std::move(ackPkt),
                            0x7F000001,                      // dest IP (host order)
                            m_receiverUDP->connectedPort(),  // dest port
                            encrypted,                       // encrypt?
                            encrypted ? ourHash.data() : nullptr, // target hash for key
                            false, 0);

    // Flush sender: sendControlData + processEvents triggers flushSendQueue + onReadyRead
    flushUDPSocket(m_senderUDP);
    // Give event loop time for receiver's onReadyRead to fire
    QTest::qWait(200);
    QCoreApplication::processEvents();

    // Verify the queue rank arrived via the real UDP path
    QTRY_COMPARE_WITH_TIMEOUT(client->remoteQueueRank(), static_cast<uint32>(expectedRank), 3000);
    QVERIFY(!client->udpPacketPending());

    // Cleanup
    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(partFile);
}

void tst_CallbackAndQueueRank::queueRank_updatedViaUdpReask_encrypted()
{
    doUdpReaskTest(true);
}

void tst_CallbackAndQueueRank::queueRank_updatedViaUdpReask_plaintext()
{
    doUdpReaskTest(false);
}

// ===========================================================================
// Kad callback relay — 3 nodes, real TCP
// ===========================================================================

void tst_CallbackAndQueueRank::kadCallbackRelay_relaysToBuddy()
{
    // We are open and relay for two firewalled nodes; the BuddyID in a packet picks one.
    KadFixture kad{KadMode::Connected};
    kad::Kademlia::setClientList(m_clientList);
    const auto resetList = qScopeGuard([] { kad::Kademlia::setClientList(nullptr); });

    // Not a byte palindrome: the Kad wire form swaps each 32-bit word.
    const std::array<uint8, 16> buddyHash = {0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
                                             0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F};

    MockSourceServer buddyServer(buddyHash, m_fileHash, 0, false, this);
    QVERIFY(buddyServer.startListening());

    auto* buddyClient = new UpDownClient(
        buddyServer.serverPort(),
        htonl(0x7F000001),
        0, 0, nullptr, true);
    buddyClient->setUserHash(buddyHash.data());
    buddyClient->setBuddyID(buddyHash.data());
    buddyClient->setConnectOptions(0x00, false, false);
    m_clientList->addClient(buddyClient);

    QVERIFY(buddyClient->tryToConnect());
    QTRY_VERIFY_WITH_TIMEOUT(buddyServer.hasConnection(), 5000);

    auto flushTimer = std::make_unique<QTimer>(this);
    connect(flushTimer.get(), &QTimer::timeout, this, [&buddyServer, buddyClient] {
        if (buddyServer.socket())
            buddyServer.socket()->sendFileAndControlData(UINT32_MAX, 1);
        if (buddyClient->socket())
            buddyClient->socket()->sendFileAndControlData(UINT32_MAX, 1);
    });
    flushTimer->start(50);

    QTRY_VERIFY_WITH_TIMEOUT(buddyClient->socket() != nullptr, 5000);

    QTRY_VERIFY_WITH_TIMEOUT(buddyClient->checkHandshakeFinished(), 5000);
    // A firewalled node is LowID; one that reads as open is dropped by the Kad list pass.
    buddyClient->setUserIDHybrid(1);
    buddyClient->setServedBuddy(true);
    buddyClient->setKadState(KadState::ConnectedBuddy);

    // A second served node; it has no socket, so nothing can be relayed to it.
    std::array<uint8, 16> otherID = buddyHash;
    otherID[0] = 0x70;
    auto* otherBuddy = new UpDownClient();
    otherBuddy->setConnectAddress(Address::fromHostOrder(0x4D0A0B0C));
    otherBuddy->setBuddyID(otherID.data());
    otherBuddy->setServedBuddy(true);
    otherBuddy->setKadState(KadState::ConnectedBuddy);
    m_clientList->addClient(otherBuddy);

    QCOMPARE(m_clientList->servedBuddyCount(), 2);
    QVERIFY(m_clientList->getBuddy() == nullptr);
    QCOMPARE(m_clientList->findServedBuddy(buddyHash.data()), buddyClient);
    QVERIFY(m_clientList->findServedBuddy(otherID.data()) == nullptr);
    std::array<uint8, 16> unknownID = buddyHash;
    unknownID[15] = 0x00;
    QVERIFY(m_clientList->findServedBuddy(unknownID.data()) == nullptr);

    // KADEMLIA_CALLBACK_REQ: <BuddyID 16><fileID 16><tcpPort 2>. One per minute per IP,
    // so each request comes from its own address.
    const auto callbackReq = [this](const std::array<uint8, 16>& id, uint32 fromIP,
                                    const std::vector<uint8>& extra = {}) {
        SafeMemFile io;
        io.writeUInt8(KADEMLIA_CALLBACK_REQ);
        kad::io::writeUInt128(io, kad::UInt128(id.data()));
        kad::io::writeUInt128(io, kad::UInt128(m_fileHash.data()));
        io.writeUInt16(4662);
        if (!extra.empty())
            io.write(extra.data(), static_cast<qint64>(extra.size()));
        const QByteArray raw = io.buffer();
        kad::Kademlia::getInstanceUDPListener()->processPacket(
            reinterpret_cast<const uint8*>(raw.constData()), static_cast<uint32>(raw.size()),
            fromIP, 4672, false, kad::KadUDPKey(0));
    };
    callbackReq(unknownID, 0x4D010101);   // nobody we serve
    callbackReq(otherID, 0x4D010102);     // served, not connected
    callbackReq(buddyHash, 0x4D010103);   // the connected one
    QTRY_COMPARE_WITH_TIMEOUT(buddyServer.socket()->callbacksReceived(), 1, 5000);
    QTest::qWait(300);
    QCOMPARE(buddyServer.socket()->callbacksReceived(), 1);
    {
        // OP_CALLBACK: <BuddyID 16><fileID 16><caller IP 4><caller TCP port 2>
        const auto relayed = buddyServer.socket()->lastCallbackData();
        QCOMPARE(relayed.size(), size_t{38});
        SafeMemFile in(relayed.data(), static_cast<uint32>(relayed.size()));
        uint8 relayedID[16];
        kad::io::readUInt128(in).toByteArray(relayedID);
        QVERIFY(md4equ(relayedID, buddyHash.data()));
        kad::io::readUInt128(in);
        QCOMPARE(in.readUInt32(), uint32{0x4D010103});
        QCOMPARE(in.readUInt16(), uint16{4662});
    }

    // amule#2922: <zero 4><crypt options 1><user hash 16><tail> after the 34 bytes. The
    // buddy skips the hint slot, relays the fields and copies a tail of up to 256 bytes.
    {
        std::vector<uint8> ext(4, 0);
        ext.push_back(0x07);
        for (uint8 i = 0; i < 16; ++i)
            ext.push_back(static_cast<uint8>(0xB0 + i));
        std::vector<uint8> relayed;
        const auto relayedFor = [&](uint32 fromIP, const std::vector<uint8>& extra, int nth) {
            callbackReq(buddyHash, fromIP, extra);
            if (QTest::qWaitFor([&] { return buddyServer.socket()->callbacksReceived() == nth; }, 5000))
                return buddyServer.socket()->lastCallbackData();
            return std::vector<uint8>{};
        };
        relayed = relayedFor(0x4D010104, ext, 2);
        QCOMPARE(relayed.size(), size_t{55});
        QVERIFY(std::equal(ext.begin() + 4, ext.end(), relayed.begin() + 38));

        auto withTail = ext;
        withTail.insert(withTail.end(), {0x7F, 0x01, 0x42});
        relayed = relayedFor(0x4D010105, withTail, 3);
        QCOMPARE(relayed.size(), size_t{58});
        QVERIFY(std::equal(withTail.begin() + 4, withTail.end(), relayed.begin() + 38));

        auto overCap = ext;
        overCap.resize(ext.size() + 257, 0x01);
        relayed = relayedFor(0x4D010106, overCap, 4);
        QCOMPARE(relayed.size(), size_t{55});   // tail dropped, fields kept

        const std::vector<uint8> partial(ext.begin(), ext.begin() + 10);
        relayed = relayedFor(0x4D010107, partial, 5);
        QCOMPARE(relayed.size(), size_t{38});   // a partial extension is not relayed
    }

    // The firewalled side keeps the link alive; any served buddy gets its pong.
    // (set here: the hello answer that arrived meanwhile carries no Kad version)
    buddyClient->setKadVersion(KADEMLIA_VERSION);
    buddyClient->processBuddyPing();                       // too early after connecting
    buddyClient->setLastIncomingBuddyPingTime(getTickCount() - MIN2MS(3));
    buddyClient->processBuddyPing();
    QTRY_VERIFY_WITH_TIMEOUT(buddyServer.socket()->receivedBuddyPong(), 5000);

    // Build relay payload: buddyID(16) + fileHash(16) + padding
    std::vector<uint8> reaskcallbackData(36, 0);
    std::memcpy(reaskcallbackData.data(), buddyHash.data(), 16);
    std::memcpy(reaskcallbackData.data() + 16, m_fileHash.data(), 16);

    auto* buddy = m_clientList->findServedBuddy(reaskcallbackData.data());
    QCOMPARE(buddy, buddyClient);

    const uint32 remoteIP = htonl(0x0A000001);
    const uint16 remotePort = 5555;

    pokeUInt32(reaskcallbackData.data() + 10, remoteIP);
    pokeUInt16(reaskcallbackData.data() + 14, remotePort);
    uint32 relaySize = static_cast<uint32>(reaskcallbackData.size()) - 10;
    auto packet = std::make_unique<Packet>(OP_REASKCALLBACKTCP, relaySize, OP_EMULEPROT);
    std::memcpy(packet->pBuffer, reaskcallbackData.data() + 10, relaySize);
    buddy->sendPacket(std::move(packet));

    QTRY_VERIFY_WITH_TIMEOUT(buddyServer.socket()->receivedReaskcallbackTcp(), 5000);

    const auto& relayedData = buddyServer.socket()->lastReaskcallbackData();
    QVERIFY(relayedData.size() >= 22);
    QCOMPARE(peekUInt32(relayedData.data()), remoteIP);
    QCOMPARE(peekUInt16(relayedData.data() + 4), remotePort);
    QVERIFY(md4equ(relayedData.data() + 6, m_fileHash.data()));

    flushTimer->stop();
    m_clientList->removeClient(otherBuddy);
    delete otherBuddy;
    m_clientList->removeClient(buddyClient);
    delete buddyClient;
}

// ===========================================================================
// Connecting client timeout
// ===========================================================================

void tst_CallbackAndQueueRank::connectingTimeout_cleansUpStuckClient()
{
    auto* client = new UpDownClient();
    client->setConnectingState(ConnectingState::KadCallback);
    client->setDownloadState(DownloadState::WaitCallbackKad);

    m_clientList->addClient(client);
    m_clientList->addConnectingClient(client);

    m_clientList->processConnectingClients();
    QCOMPARE(client->downloadState(), DownloadState::WaitCallbackKad);
    QCOMPARE(client->connectingState(), ConnectingState::KadCallback);

    m_clientList->removeConnectingClient(client);
    m_clientList->processConnectingClients();
    QCOMPARE(client->downloadState(), DownloadState::WaitCallbackKad);

    client->disconnected(QStringLiteral("Connection try timeout"));
    QCOMPARE(client->connectingState(), ConnectingState::None);
    QCOMPARE(client->downloadState(), DownloadState::None);

    client->setConnectingState(ConnectingState::KadCallback);
    client->setDownloadState(DownloadState::WaitCallbackKad);
    m_clientList->addConnectingClient(client);
    m_clientList->addConnectingClient(client); // duplicate — ignored
    m_clientList->removeConnectingClient(client);
    m_clientList->processConnectingClients();
    QCOMPARE(client->downloadState(), DownloadState::WaitCallbackKad);

    m_clientList->removeClient(client);
    delete client;
}

// ===========================================================================
// Direct callback state
// ===========================================================================

void tst_CallbackAndQueueRank::directCallback_setsCorrectState()
{
    auto* client = new UpDownClient();
    client->setUserIDHybrid(200);
    client->setConnectAddress(Address::fromNetworkOrder(htonl(0x7F000001)));
    client->setUserPort(4662);
    client->setKadPort(4672);

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("testfile.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    partFile->setFileHash(m_fileHash.data());
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    client->setReqFile(partFile);

    // Process HELLO to set supportsDirectUDPCallback (bit 12 of CT_EMULE_MISCOPTIONS2)
    SafeMemFile helloData;
    helloData.writeUInt8(0x10);
    uint8 fakeHash[16];
    std::memset(fakeHash, 0x44, 16);
    helloData.writeHash16(fakeHash);
    helloData.writeUInt32(200);
    helloData.writeUInt16(4662);
    helloData.writeUInt32(3);

    Tag(CT_NAME, QStringLiteral("FWClient")).writeTagToFile(helloData);
    const uint32 miscOpts2 =
        (static_cast<uint32>(KADEMLIA_VERSION) << 0) |
        (1u << 4) | (1u << 5) | (1u << 7) | (1u << 8) |
        (1u << 12) | (1u << 13);
    Tag(CT_EMULE_MISCOPTIONS2, miscOpts2).writeTagToFile(helloData);
    Tag(CT_EMULE_VERSION,
        (static_cast<uint32>(SEND_EMULE_VERSION_MJR) << 17) |
        (static_cast<uint32>(SEND_EMULE_VERSION_MIN) << 10) |
        (static_cast<uint32>(SEND_EMULE_VERSION_UPD) << 7)).writeTagToFile(helloData);
    helloData.writeUInt32(0);
    helloData.writeUInt16(0);

    const auto& buf = helloData.buffer();
    client->processHelloPacket(reinterpret_cast<const uint8*>(buf.constData()),
                               static_cast<uint32>(buf.size()));

    // A direct UDP callback is delivered to the peer's Kad endpoint, so the client
    // needs one before it can be considered reachable that way.
    client->setKadPort(4672);
    QVERIFY(client->supportsDirectUDPCallback());
    QVERIFY(client->hasLowID());

    m_clientList->addClient(client);

    bool connected = client->tryToConnect();
    QVERIFY(connected);
    QCOMPARE(client->connectingState(), ConnectingState::DirectCallback);

    m_clientList->removeClient(client);
    // Never added as a source, so ~PartFile cannot clear this for us
    client->setReqFile(nullptr);
    delete partFile;
    delete client;
}

// ===========================================================================
// Direct callback — the request datagram, byte for byte
//
// The state assertion above says we chose path 4 of tryToConnect(); this one says
// what actually left the socket. Two things it pins that the state cannot: the
// request goes to the peer's *Kad* port (not its client UDP port — the old
// toNetworkUint32() form sent it to a wrong address entirely, and collapsed an IPv6
// target to 0), and bit 3 of the connect-options byte is clear, because
// GetMyConnectOptions(true, false) never offers direct callback on an outgoing
// request. MFC BaseClient.cpp:1399-1413.
// ===========================================================================

void tst_CallbackAndQueueRank::directCallback_sendsRequestPayload()
{
    // ClientList::process() deletes any client with no socket, no reqFile, no up/download
    // state and no Kad state (ClientList.cpp:434-461) — which is exactly what this client is
    // between tryToConnect() taking the direct-callback path and the datagram arriving. The
    // fixture drives that reaper from a 100 ms timer, and under load it fires inside the
    // qWaitFor below, deleteLater()s the client, and leaves the rest of this test reading
    // freed memory. Pause it for the duration.
    struct ProcessTimerPause {
        QTimer& timer;
        explicit ProcessTimerPause(QTimer& t) : timer(t) { timer.stop(); }
        ~ProcessTimerPause() { timer.start(100); }
    } timerPause(m_processTimer);

    // Both endpoints of the peer, so "went to the right port" is a real assertion.
    QUdpSocket kadReceiver;
    QVERIFY(kadReceiver.bind(QHostAddress::LocalHost, 0));
    QUdpSocket clientUdpReceiver;
    QVERIFY(clientUdpReceiver.bind(QHostAddress::LocalHost, 0));

    // An asymmetric crypt pattern: 0b101 cannot be confused with its own bit-reversal,
    // so a swapped supported/required pair fails instead of passing by symmetry.
    const bool savedSupported = thePrefs.cryptLayerSupported();
    const bool savedRequested = thePrefs.cryptLayerRequested();
    const bool savedRequired = thePrefs.cryptLayerRequired();
    thePrefs.setCryptLayerSupported(true);
    thePrefs.setCryptLayerRequested(false);
    thePrefs.setCryptLayerRequired(true);

    auto* client = new UpDownClient();
    client->setUserIDHybrid(200);                       // LowID → skips the direct-TCP path
    client->setConnectAddress(Address::fromNetworkOrder(htonl(0x7F000001)));
    client->setUserPort(4662);
    client->setKadPort(kadReceiver.localPort());
    client->setUDPPort(clientUdpReceiver.localPort());

    uint8 peerHash[16];
    std::memset(peerHash, 0x5C, sizeof(peerHash));
    client->setUserHash(peerHash);

    // Bit 3 only — the peer accepts direct callbacks, and its own crypt bits stay clear so
    // shouldReceiveCryptUDPPackets() is false and the datagram goes out in the clear.
    client->setConnectOptions(0x08, true, true);
    QVERIFY(client->supportsDirectUDPCallback());
    QVERIFY(!client->shouldReceiveCryptUDPPackets());

    m_clientList->addClient(client);
    QVERIFY(client->tryToConnect());
    QCOMPARE(client->connectingState(), ConnectingState::DirectCallback);

    flushUDPSocket(m_receiverUDP);                      // theApp.clientUDP in this fixture
    QVERIFY(QTest::qWaitFor([&kadReceiver] { return kadReceiver.hasPendingDatagrams(); }, 2000));

    const QByteArray dg = kadReceiver.receiveDatagram().data();
    QCOMPARE(dg.size(), 21);                            // 2-byte UDP header + 19-byte body
    const auto* raw = reinterpret_cast<const uint8*>(dg.constData());
    QCOMPARE(raw[0], static_cast<uint8>(OP_EMULEPROT));
    QCOMPARE(raw[1], static_cast<uint8>(OP_DIRECTCALLBACKREQ));
    QCOMPARE(qFromLittleEndian<quint16>(raw + 2), thePrefs.port());
    QVERIFY2(md4equ(raw + 4, thePrefs.userHash().data()),
             "the peer dials back on our hash — it must be ours, not the target's");
    QCOMPARE(raw[20], static_cast<uint8>(0x05));        // supported | required, not requested
    QVERIFY2((raw[20] & 0x08) == 0,
             "bit 3 (direct UDP callback) must be clear on an outgoing request");

    QVERIFY2(!clientUdpReceiver.hasPendingDatagrams(),
             "a direct callback goes to the peer's Kad port, not its client UDP port");

    m_clientList->removeClient(client);
    delete client;

    thePrefs.setCryptLayerSupported(savedSupported);
    thePrefs.setCryptLayerRequested(savedRequested);
    thePrefs.setCryptLayerRequired(savedRequired);
}

// ===========================================================================
// UDP reask via buddy — real unencrypted UDP packet to QUdpSocket (3 nodes)
// ===========================================================================

void tst_CallbackAndQueueRank::udpReaskViaCallback_sendsRealPacket()
{
    // MFC will not UDP re-ask while our own UDP is off or we are firewalled.
    UdpReaskReadyGuard udpReady;

    // --- Node 3: buddy's UDP receiver ---
    QUdpSocket buddyReceiver;
    QVERIFY(buddyReceiver.bind(QHostAddress::LocalHost, 0));
    uint16 buddyPort = buddyReceiver.localPort();

    // --- Node 2: firewalled source with buddy ---
    auto* client = new UpDownClient();
    client->setUserIDHybrid(100);
    client->setConnectAddress(Address());
    client->setUserPort(4662);
    client->setUDPPort(4672);

    uint8 hash[16];
    std::memset(hash, 0x55, 16);
    client->setUserHash(hash);

    uint8 buddyId[16];
    std::memset(buddyId, 0x66, 16);
    client->setBuddyID(buddyId);
    client->setBuddyAddress(Address::fromHostOrder(0x7F000001)); // host byte order for 127.0.0.1
    client->setBuddyPort(buddyPort);

    auto miBuf = buildMinimalMuleInfo();
    client->processMuleInfoPacket(reinterpret_cast<const uint8*>(miBuf.constData()),
                                  static_cast<uint32>(miBuf.size()));
    QVERIFY(client->supportsUDP());
    QVERIFY(client->hasLowID());
    QVERIFY(client->hasValidBuddyID());

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("testfile.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    partFile->setFileHash(m_fileHash.data());
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    client->setReqFile(partFile);
    client->setDownloadState(DownloadState::OnQueue);

    m_clientList->addClient(client);

    // Call udpReaskForDownload — should queue OP_REASKCALLBACKUDP to buddy
    client->udpReaskForDownload();
    QVERIFY(client->udpPacketPending());

    // Flush the sender (theApp.clientUDP = m_receiverUDP in this test)
    flushUDPSocket(m_receiverUDP);

    // Read the datagram from the buddy receiver
    QTRY_VERIFY_WITH_TIMEOUT(buddyReceiver.hasPendingDatagrams(), 3000);

    QByteArray dgram = buddyReceiver.receiveDatagram().data();
    QVERIFY(dgram.size() >= 2);

    // OP_REASKCALLBACKUDP is sent UNENCRYPTED (matching MFC behavior).
    // Wire format: [OP_EMULEPROT(0xC5)][OP_REASKCALLBACKUDP(0x94)][payload]
    const auto* raw = reinterpret_cast<const uint8*>(dgram.constData());
    QCOMPARE(raw[0], static_cast<uint8>(OP_EMULEPROT));
    QCOMPARE(raw[1], static_cast<uint8>(OP_REASKCALLBACKUDP));

    // Payload: buddyID(16) + fileHash(16) [+ optional part status + sources count]
    QVERIFY(dgram.size() >= 2 + 32); // header + buddyID + fileHash
    QVERIFY(md4equ(raw + 2, buddyId));       // buddyID matches
    QVERIFY(md4equ(raw + 2 + 16, m_fileHash.data())); // fileHash matches

    // Cleanup
    client->setReqFile(nullptr);
    m_clientList->removeClient(client);
    delete partFile;
    delete client;
}

// The relay drops what exceeds 64 KiB per minute for one buddy, without an answer.
// The reask is then not sent and not left pending, or it would be booked as failed.
void tst_CallbackAndQueueRank::udpReaskViaCallback_heldBackOverTheRelayLimit()
{
    UdpReaskReadyGuard udpReady;

    QUdpSocket buddyReceiver;
    QVERIFY(buddyReceiver.bind(QHostAddress::LocalHost, 0));
    const Address buddyAddr = Address::fromHostOrder(0x7F000001);

    auto* client = new UpDownClient();
    client->setUserIDHybrid(100);
    client->setConnectAddress(Address());
    client->setUserPort(4662);
    client->setUDPPort(4672);

    uint8 hash[16];
    std::memset(hash, 0x57, 16);
    client->setUserHash(hash);

    uint8 buddyId[16];
    std::memset(buddyId, 0x68, 16);   // an ID no other test counts against
    client->setBuddyID(buddyId);
    client->setBuddyAddress(buddyAddr);
    client->setBuddyPort(buddyReceiver.localPort());

    auto miBuf = buildMinimalMuleInfo();
    client->processMuleInfoPacket(reinterpret_cast<const uint8*>(miBuf.constData()),
                                  static_cast<uint32>(miBuf.size()));

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("testfile.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    partFile->setFileHash(m_fileHash.data());
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    client->setReqFile(partFile);
    client->setDownloadState(DownloadState::OnQueue);
    m_clientList->addClient(client);

    // Budget almost used up, the reask still fits and goes out
    for (int i = 0; i < 7; ++i)
        QVERIFY(m_clientList->allowRelayRequest(buddyAddr, buddyId, RelayRequest::ReaskCallback,
                                                kMaxReaskCallbackUdpSize));
    client->udpReaskForDownload();
    QVERIFY(client->udpPacketPending());
    flushUDPSocket(m_receiverUDP);
    QTRY_VERIFY_WITH_TIMEOUT(buddyReceiver.hasPendingDatagrams(), 3000);
    buddyReceiver.receiveDatagram();

    // Fill the rest: not even the smallest reask fits
    while (m_clientList->allowRelayRequest(buddyAddr, buddyId, RelayRequest::ReaskCallback, 17)) {}

    // Limit used up: nothing pending, nothing on the wire
    client->udpReaskACK(0);
    QVERIFY(!client->udpPacketPending());
    client->udpReaskForDownload();
    QVERIFY(!client->udpPacketPending());
    flushUDPSocket(m_receiverUDP);
    QTest::qWait(200);
    QVERIFY(!buddyReceiver.hasPendingDatagrams());

    client->setReqFile(nullptr);
    m_clientList->removeClient(client);
    delete partFile;
    delete client;
}

// ===========================================================================
// A4AF swap — swap source between two files, verify tracking
// ===========================================================================

void tst_CallbackAndQueueRank::swapToAnotherFile_swapsSourceAndTracksA4AF()
{
    // --- Two PartFiles ---
    std::array<uint8, 16> hashA{};
    std::memset(hashA.data(), 0xAA, 16);
    std::array<uint8, 16> hashB{};
    std::memset(hashB.data(), 0xBB, 16);

    auto* fileA = new PartFile();
    fileA->setFileName(QStringLiteral("fileA.bin"));
    fileA->setFileSize(EMFileSize(1024 * 1024));
    fileA->setFileHash(hashA.data());
    QVERIFY(fileA->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(fileA);

    auto* fileB = new PartFile();
    fileB->setFileName(QStringLiteral("fileB.bin"));
    fileB->setFileSize(EMFileSize(2 * 1024 * 1024));
    fileB->setFileHash(hashB.data());
    QVERIFY(fileB->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(fileB);

    // --- Source client assigned to fileA, with fileB as A4AF ---
    auto* client = new UpDownClient();
    client->setUserIDHybrid(htonl(0x7F000001));
    client->setConnectAddress(Address::fromNetworkOrder(0x7F000001));
    client->setUserPort(4662);
    client->setReqFile(fileA);
    fileA->addSource(client);
    // addRequestForAnotherFile() now registers both sides, as MFC does
    // (srchybrid/DownloadClient.cpp:589), so the file's A4AF list needs no manual push.
    client->addRequestForAnotherFile(fileB);
    client->setDownloadState(DownloadState::OnQueue);
    client->setRemoteQueueRank(42);
    m_clientList->addClient(client);

    // Pre-swap state
    QCOMPARE(fileA->sourceCount(), 1);
    QCOMPARE(fileB->sourceCount(), 0);
    QCOMPARE(fileB->a4afSourceCount(), 1);
    QCOMPARE(fileA->a4afSourceCount(), 0);
    QCOMPARE(client->reqFile(), fileA);

    // --- Swap fileA → fileB (directed) ---
    bool swapped = client->swapToAnotherFile(
        QStringLiteral("test swap"), false, false, false, fileB);
    QVERIFY(swapped);

    // Client now on fileB
    QCOMPARE(client->reqFile(), fileB);
    QCOMPARE(fileB->sourceCount(), 1);
    QCOMPARE(fileA->sourceCount(), 0);
    // fileA tracks client as A4AF
    QCOMPARE(fileA->a4afSourceCount(), 1);
    QCOMPARE(fileA->a4afSrcList()[0], client);
    // fileB no longer has client as A4AF
    QCOMPARE(fileB->a4afSourceCount(), 0);
    // The rank was fileA's queue position (MFC ResetFileStatusInfo, BaseClient.cpp:2044)
    QCOMPARE(client->remoteQueueRank(), 0u);
    // The state belonged to fileA (MFC DoSwap: SetDownloadState(DS_NONE))
    QCOMPARE(client->downloadState(), DownloadState::None);

    // A source in no state cannot be swapped: nothing says it is idle.
    QVERIFY(!client->swapToAnotherFile(
        QStringLiteral("not idle"), false, false, false, fileA));
    QCOMPARE(client->reqFile(), fileB);

    // --- Swap back fileB → fileA ---
    client->setDownloadState(DownloadState::OnQueue);
    bool swappedBack = client->swapToAnotherFile(
        QStringLiteral("swap back"), false, false, false, fileA);
    QVERIFY(swappedBack);

    QCOMPARE(client->reqFile(), fileA);
    QCOMPARE(fileA->sourceCount(), 1);
    QCOMPARE(fileB->sourceCount(), 0);
    QCOMPARE(fileB->a4afSourceCount(), 1);
    QCOMPARE(fileB->a4afSrcList()[0], client);
    QCOMPARE(fileA->a4afSourceCount(), 0);
    QCOMPARE(client->remoteQueueRank(), 0u);

    // Cleanup
    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(fileA);
    m_downloadQueue->removeFile(fileB);
}

// ===========================================================================
// OP_MULTIPACKETANSWER: the OP_FILESTATUS sub-answer finds no needed part and swaps the
// source to its A4AF file; the AICH sub-answer after it is still about the first file.
// MFC snapshots reqfile before the loop (ListenSocket.cpp:1060-1108). Reading m_reqFile
// voted file A's AICH root into file B.
// ===========================================================================

void tst_CallbackAndQueueRank::multiPacketAnswer_swapMidPacketKeepsAichOffNewFile()
{
    std::array<uint8, 16> hashA{};
    std::memset(hashA.data(), 0xA3, 16);
    std::array<uint8, 16> hashB{};
    std::memset(hashB.data(), 0xB3, 16);

    auto* fileA = new PartFile();
    fileA->setFileName(QStringLiteral("mpA.bin"));
    fileA->setFileSize(EMFileSize(1024 * 1024));
    fileA->setFileHash(hashA.data());
    QVERIFY(fileA->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(fileA);

    auto* fileB = new PartFile();
    fileB->setFileName(QStringLiteral("mpB.bin"));
    fileB->setFileSize(EMFileSize(2 * 1024 * 1024));
    fileB->setFileHash(hashB.data());
    QVERIFY(fileB->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(fileB);

    auto* client = new UpDownClient();
    client->setUserIDHybrid(htonl(0x7F000001));
    client->setConnectAddress(Address::fromNetworkOrder(0x7F000001));
    client->setUserPort(4663);
    client->setReqFile(fileA);
    fileA->addSource(client);
    client->addRequestForAnotherFile(fileB);
    client->setDownloadState(DownloadState::Connected);
    m_clientList->addClient(client);

    // hash A, OP_FILESTATUS (no part), OP_AICHFILEHASHANS
    SafeMemFile data;
    data.writeHash16(hashA.data());
    data.writeUInt8(OP_FILESTATUS);
    data.writeUInt16(fileA->ed2kPartCount());
    for (int i = 0; i < (fileA->ed2kPartCount() + 7) / 8; ++i)
        data.writeUInt8(0);
    data.writeUInt8(OP_AICHFILEHASHANS);
    for (int i = 0; i < 20; ++i)
        data.writeUInt8(static_cast<uint8>(0x51 + i));
    const QByteArray packet = data.buffer();

    QVERIFY(QMetaObject::invokeMethod(client, "onExtPacketReceived", Qt::DirectConnection,
                                      Q_ARG(const uint8*, reinterpret_cast<const uint8*>(packet.constData())),
                                      Q_ARG(uint32, static_cast<uint32>(packet.size())),
                                      Q_ARG(uint8, OP_MULTIPACKETANSWER)));

    // The status swapped it (the scenario)...
    QCOMPARE(client->reqFile(), fileB);
    // ...and file A's AICH root did not land on file B's source
    QVERIFY2(client->reqFileAICHHash() == nullptr,
             "AICH sub-answer for file A was applied after the swap to file B");

    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(fileA);
    m_downloadQueue->removeFile(fileB);
}

// ===========================================================================
// LowID callback completion (real TCP, 2 nodes)
//
// The whole point of the callback dance: we cannot dial a firewalled source, so we ask it
// to dial us. Before the attach fix the inbound socket landed on a brand-new, empty client
// while the real source sat in WaitCallback until the 45 s watchdog filed it as dead.
// ===========================================================================

void tst_CallbackAndQueueRank::lowIdCallback_attachesInboundSocketToWaitingSource()
{
    std::array<uint8, 16> peerHash{};
    peerHash.fill(0x5A);
    constexpr uint16 kPeerPort = 4999;   // unique in this class — see MockCallbackPeer

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("callbackfile.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    std::array<uint8, 16> fileHash{};
    fileHash.fill(0x5B);
    partFile->setFileHash(fileHash.data());
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));

    // The source we asked to call back: firewalled, so it has no socket of its own and
    // sits in WaitCallback with the file it owes us already attached.
    auto* source = new UpDownClient();
    source->setUserHash(peerHash.data());
    source->setUserAddress(Address::fromNetworkOrder(htonl(0x7F000001)));
    source->setUserPort(kPeerPort);
    source->setReqFile(partFile);
    source->setDownloadState(DownloadState::WaitCallback);
    m_clientList->addClient(source);

    const int clientsBefore = m_clientList->clientCount();
    QCOMPARE(source->socket(), nullptr);

    // The peer dials us and speaks first, exactly as a callback source does.
    auto* peer = new MockCallbackPeer(peerHash, kPeerPort, this);
    peer->connectToHost(QHostAddress::LocalHost, m_listenSocket->connectedPort());
    QVERIFY2(peer->waitForConnected(5000), "callback peer could not reach the listen socket");
    peer->sendOpeningHello();

    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedHelloAnswer(), 5000);

    // The inbound socket must have been re-homed onto the waiting source...
    QTRY_VERIFY_WITH_TIMEOUT(source->socket() != nullptr, 5000);
    // ...which then leaves WaitCallback...
    QCOMPARE(source->downloadState(), DownloadState::Connected);
    // ...and asks for the file. This is what never happened before the fix: the deferred
    // request waited on an OP_HELLOANSWER that an inbound peer never sends.
    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedFileRequest(), 5000);

    // The throwaway client created for the accepted socket is gone again.
    QCOMPARE(m_clientList->clientCount(), clientsBefore);

    peer->close();
    peer->deleteLater();
    QCoreApplication::processEvents();

    source->setDownloadState(DownloadState::None);
    source->setReqFile(nullptr);
    m_clientList->removeClient(source);
    delete source;
    delete partFile;
}

// ===========================================================================
// Kad buddy callback, end to end (3 nodes: us, the source's buddy on UDP, the source on TCP)
//
// A firewalled Kad source is only reachable through its buddy: we send the buddy a
// KADEMLIA_CALLBACK_REQ, it relays OP_CALLBACK, and the source dials us. Starts at the
// Kad search result, as the live path does. MFC BaseClient.cpp:1435-1449.
// ===========================================================================

void tst_CallbackAndQueueRank::kadCallback_requestReachesBuddyAndDialBackAttaches()
{
    KadFixture kad{KadMode::Connected};

    QUdpSocket buddyReceiver;
    QVERIFY(buddyReceiver.bind(QHostAddress::LocalHost, 0));

    std::array<uint8, 16> peerHash{};
    peerHash.fill(0x5C);
    constexpr uint16 kPeerPort = 4998;   // unique in this class — see MockCallbackPeer

    // Not byte palindromes: the wire form swaps each 32-bit word (CUInt128 memory).
    const uint8 fileHash[16] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                                0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F};
    const uint8 fileOnWire[16] = {0x13, 0x12, 0x11, 0x10, 0x17, 0x16, 0x15, 0x14,
                                  0x1B, 0x1A, 0x19, 0x18, 0x1F, 0x1E, 0x1D, 0x1C};
    // FT_BUDDYHASH "3322110077665544BBAA9988FFEEDDCC" as Search::buddyHashFromTagString
    // hands it on; the buddy's client compares the text's bytes (MFC ListenSocket.cpp:1375).
    const uint8 buddyId[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                               0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    const uint8 buddyOnWire[16] = {0x33, 0x22, 0x11, 0x00, 0x77, 0x66, 0x55, 0x44,
                                   0xBB, 0xAA, 0x99, 0x88, 0xFF, 0xEE, 0xDD, 0xCC};

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("kadcallback.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    partFile->setFileHash(fileHash);
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);

    // Source type 3: firewalled, reachable through its buddy only.
    kad::Kademlia::KadSourceResult result;
    result.fileHash   = fileHash;
    result.ip         = 0x0A000063;                 // 10.0.0.99, never dialled
    result.tcpPort    = kPeerPort;
    result.udpPort    = 4997;
    result.buddyIP    = htonl(0x7F000001);          // network order
    result.buddyPort  = buddyReceiver.localPort();
    result.sourceType = 3;
    result.buddyHash  = buddyId;
    result.clientHash = peerHash.data();
    m_downloadQueue->addKadSourceResult(result);

    QCOMPARE(partFile->sourceCount(), 1);
    UpDownClient* source = partFile->srcList().front();
    QVERIFY(source->hasLowID());
    QVERIFY(source->hasValidBuddyID());

    // The request leaves on the first attempt, by UDP, to the buddy.
    QVERIFY(QTest::qWaitFor([&] {
        flushUDPSocket(m_receiverUDP);              // theApp.clientUDP in this fixture
        return buddyReceiver.hasPendingDatagrams();
    }, 5000));
    QCOMPARE(source->downloadState(), DownloadState::WaitCallbackKad);
    QCOMPARE(source->connectingState(), ConnectingState::KadCallback);

    // <buddy id 16><file id 16><our tcp port 2>, unencrypted (MFC BaseClient.cpp:1437-1448),
    // then <zero 4><crypt options 1><user hash 16> (amule#2922)
    const QByteArray dg = buddyReceiver.receiveDatagram().data();
    QCOMPARE(dg.size(), 2 + 55);
    const auto* raw = reinterpret_cast<const uint8*>(dg.constData());
    QCOMPARE(raw[0], static_cast<uint8>(OP_KADEMLIAHEADER));
    QCOMPARE(raw[1], static_cast<uint8>(KADEMLIA_CALLBACK_REQ));
    QVERIFY2(std::memcmp(raw + 2, buddyOnWire, 16) == 0, "buddy id not in stock byte order");
    QVERIFY2(std::memcmp(raw + 18, fileOnWire, 16) == 0, "file id not in stock byte order");
    QCOMPARE(qFromLittleEndian<quint16>(raw + 34), thePrefs.port());
    QCOMPARE(qFromLittleEndian<quint32>(raw + 36), 0u);   // eMuleAI's hint slot
    QVERIFY2(std::memcmp(raw + 41, thePrefs.userHash().data(), 16) == 0, "user hash not raw");
    QVERIFY2(!buddyReceiver.hasPendingDatagrams(), "0xAD sent though nobody requires obfuscation");

    // The buddy relayed it; the source dials us and speaks first.
    auto* peer = new MockCallbackPeer(peerHash, kPeerPort, this);
    peer->connectToHost(QHostAddress::LocalHost, m_listenSocket->connectedPort());
    QVERIFY2(peer->waitForConnected(5000), "callback peer could not reach the listen socket");
    peer->sendOpeningHello();

    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedHelloAnswer(), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(source->socket() != nullptr, 5000);
    QCOMPARE(source->connectingState(), ConnectingState::None);
    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedFileRequest(), 5000);
    QVERIFY(partFile->hasSource(source));

    peer->close();
    peer->deleteLater();
    QCoreApplication::processEvents();

    m_downloadQueue->removeSource(source);
    m_clientList->removeClient(source);
    m_downloadQueue->removeFile(partFile);
}

// ===========================================================================
// Server callback failed -> Kad buddy (not MFC: MFC stays on the dead server path)
// ===========================================================================

void tst_CallbackAndQueueRank::serverCallbackFail_fallsBackToKadBuddy()
{
    KadFixture kad{KadMode::Connected};

    QUdpSocket buddyReceiver;
    QVERIFY(buddyReceiver.bind(QHostAddress::LocalHost, 0));

    const uint8 fileHash[16] = {0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
                                0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F};
    const uint8 buddyId[16] = {0x01, 0x12, 0x23, 0x34, 0x45, 0x56, 0x67, 0x78,
                               0x89, 0x9A, 0xAB, 0xBC, 0xCD, 0xDE, 0xEF, 0xF0};
    PartFile partFile;
    partFile.setFileSize(EMFileSize(1024 * 1024));
    partFile.setFileHash(fileHash);

    // A LowID source waiting on a server callback, with a known buddy
    auto makeSource = [&](uint32 lowId) {
        auto* c = new UpDownClient();
        c->setUserIDHybrid(lowId);
        c->setReqFile(&partFile);
        c->setBuddyID(buddyId);
        c->setBuddyAddress(Address::fromHostOrder(0x7F000001));
        c->setBuddyPort(buddyReceiver.localPort());
        c->setConnectingState(ConnectingState::ServerCallback);
        c->setDownloadState(DownloadState::WaitCallback);
        m_clientList->addClient(c);
        m_clientList->addConnectingClient(c);
        return c;
    };
    auto drain = [&] {
        QTest::qWait(200);
        flushUDPSocket(m_receiverUDP);              // theApp.clientUDP in this fixture
        return buddyReceiver.hasPendingDatagrams();
    };

    // Two pending: the fail names no ID, so neither is touched
    auto* a = makeSource(1111);
    auto* b = makeSource(2222);
    m_clientList->serverCallbackFailed();
    QVERIFY(!drain());
    QCOMPARE(a->connectingState(), ConnectingState::ServerCallback);
    QCOMPARE(b->connectingState(), ConnectingState::ServerCallback);

    // One pending: it is retried through the buddy
    m_clientList->removeConnectingClient(b);
    b->setConnectingState(ConnectingState::None);
    m_clientList->serverCallbackFailed();
    QVERIFY(QTest::qWaitFor([&] {
        flushUDPSocket(m_receiverUDP);
        return buddyReceiver.hasPendingDatagrams();
    }, 5000));
    const QByteArray dg = buddyReceiver.receiveDatagram().data();
    QCOMPARE(dg.size(), 2 + 55);
    QCOMPARE(static_cast<uint8>(dg[1]), static_cast<uint8>(KADEMLIA_CALLBACK_REQ));
    QCOMPARE(a->connectingState(), ConnectingState::KadCallback);
    QCOMPARE(a->downloadState(), DownloadState::WaitCallbackKad);

    // Only a server callback falls back
    QVERIFY(!a->fallBackToKadCallback());

    for (auto* c : {a, b}) {
        m_clientList->removeConnectingClient(c);
        c->setReqFile(nullptr);
        m_clientList->removeClient(c);
        delete c;
    }
}

// amule#2922: a side requires obfuscation, so the 0xAD reask with our crypt fields goes to
// the buddy first (a legacy buddy drops them from the 0x52), then the 55-byte request.
void tst_CallbackAndQueueRank::kadCallback_requiredCryptSendsTheReaskFirst()
{
    KadFixture kad{KadMode::Connected};
    const bool oldRequired = thePrefs.cryptLayerRequired();
    const auto restoreCrypt = qScopeGuard([&] { thePrefs.setCryptLayerRequired(oldRequired); });
    thePrefs.setCryptLayerRequired(true);

    QUdpSocket buddyReceiver;
    QVERIFY(buddyReceiver.bind(QHostAddress::LocalHost, 0));
    const uint8 fileHash[16] = {0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67,
                                0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6E, 0x6F};
    const uint8 buddyId[16] = {0x05, 0x16, 0x27, 0x38, 0x49, 0x5A, 0x6B, 0x7C,
                               0x8D, 0x9E, 0xAF, 0xB0, 0xC1, 0xD2, 0xE3, 0xF4};
    PartFile partFile;
    partFile.setFileSize(EMFileSize(1024 * 1024));
    partFile.setFileHash(fileHash);

    UpDownClient peer;
    std::array<uint8, 16> peerHash{};
    peerHash.fill(0x6E);
    peer.setUserHash(peerHash.data());
    peer.setConnectOptions(0x03, true, false);   // supports + requests; we are the one requiring
    peer.setUserIDHybrid(3333);
    peer.setReqFile(&partFile);
    peer.setConnectAddress(Address::fromHostOrder(0x0A000063));
    peer.setBuddyID(buddyId);
    peer.setBuddyAddress(Address::fromHostOrder(0x7F000001));
    peer.setBuddyPort(buddyReceiver.localPort());
    m_clientList->addClient(&peer);
    const auto cleanup = qScopeGuard([&] {
        m_clientList->removeConnectingClient(&peer);
        peer.setReqFile(nullptr);
        m_clientList->removeClient(&peer);
    });

    QVERIFY(peer.tryToConnect(true));
    QCOMPARE(peer.connectingState(), ConnectingState::KadCallback);
    std::vector<QByteArray> got;
    QVERIFY(QTest::qWaitFor([&] {
        flushUDPSocket(m_receiverUDP);
        while (buddyReceiver.hasPendingDatagrams())
            got.push_back(buddyReceiver.receiveDatagram().data());
        return got.size() >= 2;
    }, 5000));

    // <OP_EMULEPROT><0x94><BuddyID 16><zero 16><0xAD><UserHash 16><opts 1><file 16><zero 4><port 2>
    const auto* reask = reinterpret_cast<const uint8*>(got[0].constData());
    QCOMPARE(got[0].size(), 2 + 16 + 16 + 40);
    QCOMPARE(reask[0], static_cast<uint8>(OP_EMULEPROT));
    QCOMPARE(reask[1], static_cast<uint8>(OP_REASKCALLBACKUDP));
    QVERIFY(std::memcmp(reask + 2, buddyId, 16) == 0);
    QCOMPARE(reask[2 + 32], static_cast<uint8>(OP_KADCALLBACK_CRYPT));
    QVERIFY(std::memcmp(reask + 2 + 33, thePrefs.userHash().data(), 16) == 0);
    QVERIFY(std::memcmp(reask + 2 + 50, fileHash, 16) == 0);
    QCOMPARE(qFromLittleEndian<quint16>(reask + 2 + 70), theApp.advertisedTcpPort());

    QCOMPARE(got[1].size(), 2 + 55);
    QCOMPARE(static_cast<uint8>(got[1][1]), static_cast<uint8>(KADEMLIA_CALLBACK_REQ));

    // The target's OP_FILENOTFOUND for it keeps the source
    QVERIFY(m_clientList->kadCallbackSent().takeNotFound(0x0A000063, getTickCount()));
}

// An upload slot asked for by direct UDP callback, no answer: the Kad buddy is asked next
// instead of giving the peer up for an hour (as aMule's upload queue does).
void tst_CallbackAndQueueRank::directCallbackTimeout_uploadSlotTriesTheNextRoute()
{
    KadFixture kad{KadMode::Connected};
    const uint16 oldUdp = thePrefs.udpPort();
    const auto restoreUdp = qScopeGuard([&] { thePrefs.setUdpPort(oldUdp); });
    thePrefs.setUdpPort(4672);

    QUdpSocket buddyReceiver;
    QVERIFY(buddyReceiver.bind(QHostAddress::LocalHost, 0));
    const uint8 fileHash[16] = {0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57,
                                0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F};
    // a buddy of its own: Kad callbacks to one buddy are paced
    const uint8 buddyId[16] = {0x04, 0x15, 0x26, 0x37, 0x48, 0x59, 0x6A, 0x7B,
                               0x8C, 0x9D, 0xAE, 0xBF, 0xC0, 0xD1, 0xE2, 0xF3};
    PartFile partFile;
    partFile.setFileSize(EMFileSize(1024 * 1024));
    partFile.setFileHash(fileHash);

    UpDownClient peer;
    peer.setUserHash(fileHash);   // direct callbacks need a hash; any will do
    peer.setUserIDHybrid(1111);
    peer.setReqFile(&partFile);
    peer.setConnectAddress(Address::fromHostOrder(0x7F000001));
    peer.setKadPort(1);
    peer.setDirectUDPCallbackSupport(true);
    m_clientList->addClient(&peer);
    const auto cleanup = qScopeGuard([&] {
        m_clientList->removeConnectingClient(&peer);
        peer.setReqFile(nullptr);
        m_clientList->removeClient(&peer);
    });

    peer.setUploadState(UploadState::Connecting);
    QVERIFY(peer.tryToConnect(true));
    QCOMPARE(peer.connectingState(), ConnectingState::DirectCallback);
    QVERIFY2(!peer.fallBackFromDirectCallback(), "no callback slot: the download side is unchanged");
    peer.setCallbackSlotSince(getTickCount());
    QVERIFY2(!peer.fallBackFromDirectCallback(), "no other route");
    QCOMPARE(peer.connectingState(), ConnectingState::DirectCallback);

    peer.setBuddyID(buddyId);
    peer.setBuddyAddress(Address::fromHostOrder(0x7F000001));
    peer.setBuddyPort(buddyReceiver.localPort());
    QVERIFY(peer.fallBackFromDirectCallback());
    QCOMPARE(peer.connectingState(), ConnectingState::KadCallback);
    QCOMPARE(peer.uploadState(), UploadState::Connecting);   // the slot goes on waiting
    QVERIFY(peer.callbackSlotSince() != 0);
    QVERIFY(QTest::qWaitFor([&] {
        flushUDPSocket(m_receiverUDP);
        return buddyReceiver.hasPendingDatagrams();
    }, 5000));
    QCOMPARE(static_cast<uint8>(buddyReceiver.receiveDatagram().data()[1]),
             static_cast<uint8>(KADEMLIA_CALLBACK_REQ));

    QVERIFY(peer.directUdpCallbackAvailable());      // skipped for that one dial only
    QVERIFY(!peer.fallBackFromDirectCallback());     // each route once
}

// The 5-byte OP_CALLBACK_FAIL names the target (ed2k-server#62): only that source leaves
// the IPv6 callback, at once and for the next route (here its Kad buddy), and it is not
// asked for again by the retry. A refusal for an unknown ID touches nothing.
void tst_CallbackAndQueueRank::ipv6CallbackFail_movesOnlyTheNamedSourceOn()
{
    KadFixture kad{KadMode::Connected};

    QUdpSocket buddyReceiver;
    QVERIFY(buddyReceiver.bind(QHostAddress::LocalHost, 0));
    const uint8 fileHash[16] = {0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
                                0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F};
    // not the buddy of serverCallbackFail_fallsBackToKadBuddy: Kad callbacks to one buddy are paced
    const uint8 buddyId[16] = {0x02, 0x13, 0x24, 0x35, 0x46, 0x57, 0x68, 0x79,
                               0x8A, 0x9B, 0xAC, 0xBD, 0xCE, 0xDF, 0xE0, 0xF1};
    PartFile partFile;
    partFile.setFileSize(EMFileSize(1024 * 1024));
    partFile.setFileHash(fileHash);

    auto makeSource = [&](uint32 lowId) {
        auto* c = new UpDownClient();
        c->setUserIDHybrid(lowId);
        c->setReqFile(&partFile);
        c->setBuddyID(buddyId);
        c->setBuddyAddress(Address::fromHostOrder(0x7F000001));
        c->setBuddyPort(buddyReceiver.localPort());
        c->setConnectingState(ConnectingState::ServerIPv6Callback);
        c->setDownloadState(DownloadState::WaitCallback);
        m_clientList->addClient(c);
        m_clientList->addConnectingClient(c);
        return c;
    };
    auto* a = makeSource(1111);
    auto* b = makeSource(2222);

    m_clientList->serverCallbackRefused(3333, IPV6CB_REFUSED_TARGET_GONE);
    QCOMPARE(a->connectingState(), ConnectingState::ServerIPv6Callback);
    QCOMPARE(b->connectingState(), ConnectingState::ServerIPv6Callback);

    m_clientList->serverCallbackRefused(1111, IPV6CB_REFUSED_NOT_OPTED_IN);
    qDebug() << "input: refusal 6 for 1111, output: a state" << static_cast<int>(a->connectingState())
             << "b state" << static_cast<int>(b->connectingState());
    QVERIFY(a->connectingState() != ConnectingState::ServerIPv6Callback);
    QCOMPARE(b->connectingState(), ConnectingState::ServerIPv6Callback);
    QVERIFY(QTest::qWaitFor([&] {
        flushUDPSocket(m_receiverUDP);
        return buddyReceiver.hasPendingDatagrams();
    }, 5000));
    QCOMPARE(a->connectingState(), ConnectingState::KadCallback);
    // No longer waiting on an IPv6 callback: a second refusal is not its business
    QVERIFY(!a->ipv6CallbackFailed(IPV6CB_REFUSED_NOT_OPTED_IN));

    for (auto* c : {a, b}) {
        m_clientList->removeConnectingClient(c);
        c->setReqFile(nullptr);
        m_clientList->removeClient(c);
        delete c;
    }
}

// The 5-byte OP_CALLBACK_FAIL also answers OP_CALLBACKREQUEST (ed2k-server#63): with
// several server callbacks out, only the named source ends, at once: its Kad buddy, or
// without one the attempt itself. Not MFC (it ignores OP_CALLBACK_FAIL).
void tst_CallbackAndQueueRank::classicCallbackRefusal_movesOnlyTheNamedSourceOn()
{
    KadFixture kad{KadMode::Connected};

    QUdpSocket buddyReceiver;
    QVERIFY(buddyReceiver.bind(QHostAddress::LocalHost, 0));
    const uint8 fileHash[16] = {0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
                                0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F};
    // a buddy of its own: Kad callbacks to one buddy are paced
    const uint8 buddyId[16] = {0x03, 0x14, 0x25, 0x36, 0x47, 0x58, 0x69, 0x7A,
                               0x8B, 0x9C, 0xAD, 0xBE, 0xCF, 0xD0, 0xE1, 0xF2};
    PartFile partFile;
    partFile.setFileSize(EMFileSize(1024 * 1024));
    partFile.setFileHash(fileHash);

    auto makeSource = [&](uint32 lowId, bool withBuddy) {
        auto* c = new UpDownClient();
        c->setUserIDHybrid(lowId);
        c->setReqFile(&partFile);
        if (withBuddy) {
            c->setBuddyID(buddyId);
            c->setBuddyAddress(Address::fromHostOrder(0x7F000001));
            c->setBuddyPort(buddyReceiver.localPort());
        }
        c->setConnectingState(ConnectingState::ServerCallback);
        c->setDownloadState(DownloadState::WaitCallback);
        m_clientList->addClient(c);
        m_clientList->addConnectingClient(c);
        return c;
    };
    auto* a = makeSource(1111, true);
    auto* b = makeSource(2222, true);
    auto* c = makeSource(4444, false);

    m_clientList->serverCallbackRefused(3333, IPV6CB_REFUSED_TARGET_GONE);
    QCOMPARE(a->connectingState(), ConnectingState::ServerCallback);
    QCOMPARE(b->connectingState(), ConnectingState::ServerCallback);
    QCOMPARE(c->connectingState(), ConnectingState::ServerCallback);

    m_clientList->serverCallbackRefused(1111, IPV6CB_REFUSED_TARGET_GONE);
    QVERIFY(QTest::qWaitFor([&] {
        flushUDPSocket(m_receiverUDP);
        return buddyReceiver.hasPendingDatagrams();
    }, 5000));
    qDebug() << "input: refusal 5 for 1111, output: a state" << static_cast<int>(a->connectingState())
             << "b state" << static_cast<int>(b->connectingState());
    QCOMPARE(a->connectingState(), ConnectingState::KadCallback);
    QCOMPARE(b->connectingState(), ConnectingState::ServerCallback);

    // No buddy: the attempt ends now, not at the 45-second timeout
    m_clientList->serverCallbackRefused(4444, IPV6CB_REFUSED_UNREACHABLE);
    qDebug() << "input: refusal 7 for 4444 (no buddy), output: c state" << static_cast<int>(c->connectingState());
    QCOMPARE(c->connectingState(), ConnectingState::None);
    QCOMPARE(b->connectingState(), ConnectingState::ServerCallback);

    for (auto* x : {a, b, c}) {
        m_clientList->removeConnectingClient(x);
        x->setReqFile(nullptr);
        m_clientList->removeClient(x);
        delete x;
    }
}

// A LowID is only unique per server: with two server sessions the same number names two
// peers. A refusal from one server must leave the other server's source alone.
void tst_CallbackAndQueueRank::callbackRefusal_sameLowIdOtherServer_untouched()
{
    const uint8 fileHash[16] = {0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57,
                                0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F};
    PartFile partFile;
    partFile.setFileSize(EMFileSize(1024 * 1024));
    partFile.setFileHash(fileHash);

    const Server serverA(Address::fromHostOrder(0x0A000001).toNetworkUint32(), 4661);
    const Server serverB(Address::fromHostOrder(0x0A000002).toNetworkUint32(), 4242);
    // Same IP, other port: a second server on one host is a different ID space too.
    const Server serverA2(Address::fromHostOrder(0x0A000001).toNetworkUint32(), 4662);

    auto makeSource = [&](const Server& server) {
        auto* c = new UpDownClient();
        c->setUserIDHybrid(4445);
        c->setServerAddress(server.ipAddress());
        c->setServerPort(server.port());
        c->setReqFile(&partFile);
        c->setConnectingState(ConnectingState::ServerCallback);
        c->setDownloadState(DownloadState::WaitCallback);
        m_clientList->addClient(c);
        m_clientList->addConnectingClient(c);
        return c;
    };
    auto* a = makeSource(serverA);
    auto* b = makeSource(serverB);
    auto* a2 = makeSource(serverA2);

    m_clientList->serverCallbackRefused(4445, IPV6CB_REFUSED_UNREACHABLE, &serverA);
    qDebug() << "input: refusal 7 for 4445 from server A, output: a" << static_cast<int>(a->connectingState())
             << "b" << static_cast<int>(b->connectingState())
             << "a2" << static_cast<int>(a2->connectingState());
    QCOMPARE(a->connectingState(), ConnectingState::None);
    QCOMPARE(b->connectingState(), ConnectingState::ServerCallback);
    QCOMPARE(a2->connectingState(), ConnectingState::ServerCallback);

    m_clientList->serverCallbackRefused(4445, IPV6CB_REFUSED_UNREACHABLE, &serverB);
    qDebug() << "input: refusal 7 for 4445 from server B, output: b" << static_cast<int>(b->connectingState())
             << "a2" << static_cast<int>(a2->connectingState());
    QCOMPARE(b->connectingState(), ConnectingState::None);
    QCOMPARE(a2->connectingState(), ConnectingState::ServerCallback);

    for (auto* x : {a, b, a2}) {
        m_clientList->removeConnectingClient(x);
        x->setReqFile(nullptr);
        m_clientList->removeClient(x);
        delete x;
    }
}

// ===========================================================================
// Negative control — an unrelated peer must NOT be merged into anything
// ===========================================================================

void tst_CallbackAndQueueRank::incomingHello_unknownPeer_staysSeparateClient()
{
    std::array<uint8, 16> waitingHash{};
    waitingHash.fill(0x6A);
    std::array<uint8, 16> strangerHash{};
    strangerHash.fill(0x6B);
    constexpr uint16 kWaitingPort = 4998;
    constexpr uint16 kStrangerPort = 4997;

    auto* waiting = new UpDownClient();
    waiting->setUserHash(waitingHash.data());
    waiting->setUserAddress(Address::fromNetworkOrder(htonl(0x7F000001)));
    waiting->setUserPort(kWaitingPort);
    waiting->setDownloadState(DownloadState::WaitCallback);
    m_clientList->addClient(waiting);

    const int clientsBefore = m_clientList->clientCount();

    auto* peer = new MockCallbackPeer(strangerHash, kStrangerPort, this);
    peer->connectToHost(QHostAddress::LocalHost, m_listenSocket->connectedPort());
    QVERIFY(peer->waitForConnected(5000));
    peer->sendOpeningHello();

    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedHelloAnswer(), 5000);

    // The stranger keeps its own client object and leaves the waiting source alone.
    QCOMPARE(m_clientList->clientCount(), clientsBefore + 1);
    QCOMPARE(waiting->socket(), nullptr);
    QCOMPARE(waiting->downloadState(), DownloadState::WaitCallback);

    peer->close();
    peer->deleteLater();
    QCoreApplication::processEvents();

    waiting->setDownloadState(DownloadState::None);
    m_clientList->removeClient(waiting);
    delete waiting;
}

void tst_CallbackAndQueueRank::incomingHello_legacyEmulePeer_receivesEmuleInfo()
{
    // A pre-0.42 eMule opens with a plain eD2K hello — its user hash is the only thing
    // that identifies it as an eMule. MFC answers such a peer with an unsolicited
    // OP_EMULEINFO so it learns our capabilities (ListenSocket.cpp:274-275); this port
    // never did, so those peers saw us as a bare eDonkey client.
    std::array<uint8, 16> legacyHash{};
    legacyHash.fill(0x71);
    legacyHash[5] = 14;         // the eMule user-hash marker that hashType() reads
    legacyHash[14] = 111;
    constexpr uint16 kLegacyPort = 4996;

    auto* peer = new MockCallbackPeer(legacyHash, kLegacyPort, this, /*muleTags*/ false);
    peer->connectToHost(QHostAddress::LocalHost, m_listenSocket->connectedPort());
    QVERIFY(peer->waitForConnected(5000));
    peer->sendOpeningHello();

    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedHelloAnswer(), 5000);
    QVERIFY2(peer->receivedEmuleInfo(),
             "an eMule-hashed peer that sent a plain eD2K hello must get OP_EMULEINFO");

    auto* created = m_clientList->findByUserHash(legacyHash.data());
    QVERIFY(created != nullptr);

    peer->close();
    peer->deleteLater();
    QCoreApplication::processEvents();

    m_clientList->removeClient(created);
    delete created;
}

void tst_CallbackAndQueueRank::incomingHello_muleHelloPeer_getsNoEmuleInfo()
{
    // The negative control that makes the test above meaningful. A peer that already
    // sent CT_EMULE_VERSION told us everything in the hello; sending OP_EMULEINFO back
    // would overwrite its "version came from hello" marker with our legacy version byte,
    // which anti-leech modules read as a forged version and ban us for.
    std::array<uint8, 16> muleHash{};
    muleHash.fill(0x72);
    muleHash[5] = 14;           // eMule-shaped hash too, so ONLY isMule differs
    muleHash[14] = 111;
    constexpr uint16 kMulePort = 4995;

    auto* peer = new MockCallbackPeer(muleHash, kMulePort, this, /*muleTags*/ true);
    peer->connectToHost(QHostAddress::LocalHost, m_listenSocket->connectedPort());
    QVERIFY(peer->waitForConnected(5000));
    peer->sendOpeningHello();

    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedHelloAnswer(), 5000);
    QVERIFY2(!peer->receivedEmuleInfo(),
             "a peer that sent an extended (mule) hello must NOT be sent OP_EMULEINFO");

    auto* created = m_clientList->findByUserHash(muleHash.data());
    QVERIFY(created != nullptr);

    peer->close();
    peer->deleteLater();
    QCoreApplication::processEvents();

    m_clientList->removeClient(created);
    delete created;
}

void tst_CallbackAndQueueRank::requestSharedFileList_sendsAfterHandshakeAndRefusesDuplicate()
{
    // requestSharedFileList() used to send inline and bail entirely when there was no
    // socket, so the counter could never be 1 at connect time — which is the value the
    // whole OP_ASKSHAREDDIRS answer chain keys off. It now arms the counter and lets
    // onHandshakeCompleted() do the sending.
    std::array<uint8, 16> browseHash{};
    browseHash.fill(0x73);
    constexpr uint16 kBrowsePort = 4994;

    auto* peer = new MockCallbackPeer(browseHash, kBrowsePort, this,
                                      /*muleTags*/ true, /*allowBrowse*/ true);
    peer->connectToHost(QHostAddress::LocalHost, m_listenSocket->connectedPort());
    QVERIFY(peer->waitForConnected(5000));
    peer->sendOpeningHello();
    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedHelloAnswer(), 5000);

    auto* client = m_clientList->findByUserHash(browseHash.data());
    QVERIFY(client != nullptr);
    QVERIFY(client->checkHandshakeFinished());

    // Already connected, so tryToConnect() reaches onHandshakeCompleted() synchronously.
    const bool expectDirs = client->supportsSharedDirectories();
    client->requestSharedFileList();
    QCOMPARE(client->fileListRequested(), 1);

    if (expectDirs)
        QTRY_VERIFY_WITH_TIMEOUT(peer->receivedAskSharedDirs(), 5000);
    else
        QTRY_VERIFY_WITH_TIMEOUT(peer->receivedAskSharedFiles(), 5000);

    // A second request while one is in flight is refused outright (MFC :1789-1790) —
    // nothing new goes on the wire and the counter is untouched.
    peer->clearSharedFileListFlags();
    client->requestSharedFileList();
    QCOMPARE(client->fileListRequested(), 1);
    QTest::qWait(300);
    QVERIFY2(!peer->receivedAskSharedDirs() && !peer->receivedAskSharedFiles(),
             "a duplicate browse request must not re-send");

    // ...and the counter is released on disconnect, or the refusal would latch forever.
    client->disconnected(QStringLiteral("test teardown"));
    QCOMPARE(client->fileListRequested(), 0);

    peer->close();
    peer->deleteLater();
    QCoreApplication::processEvents();

    m_clientList->removeClient(client);
    delete client;

    // A peer that advertised "no view shared files" is refused before the counter is
    // ever armed — otherwise it would latch at 1 with nothing on the wire to clear it.
    std::array<uint8, 16> privateHash{};
    privateHash.fill(0x74);
    constexpr uint16 kPrivatePort = 4993;

    auto* shy = new MockCallbackPeer(privateHash, kPrivatePort, this,
                                     /*muleTags*/ true, /*allowBrowse*/ false);
    shy->connectToHost(QHostAddress::LocalHost, m_listenSocket->connectedPort());
    QVERIFY(shy->waitForConnected(5000));
    shy->sendOpeningHello();
    QTRY_VERIFY_WITH_TIMEOUT(shy->receivedHelloAnswer(), 5000);

    auto* shyClient = m_clientList->findByUserHash(privateHash.data());
    QVERIFY(shyClient != nullptr);
    shyClient->requestSharedFileList();
    QCOMPARE(shyClient->fileListRequested(), 0);
    QTest::qWait(300);
    QVERIFY(!shy->receivedAskSharedDirs() && !shy->receivedAskSharedFiles());

    shy->close();
    shy->deleteLater();
    QCoreApplication::processEvents();

    m_clientList->removeClient(shyClient);
    delete shyClient;
}

void tst_CallbackAndQueueRank::requestSharedFileList_retriesObfuscatedOnce()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    QList<uint8> firstBytes;
    connect(&server, &QTcpServer::newConnection, this, [&] {
        QTcpSocket* s = server.nextPendingConnection();
        connect(s, &QTcpSocket::readyRead, s, [&firstBytes, s] {
            firstBytes << static_cast<uint8>(s->readAll().at(0));
            s->disconnectFromHost();    // what a crypt-required peer does
        });
        connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
    });

    std::array<uint8, 16> hash{};
    hash.fill(0x75);
    auto* client = new UpDownClient();
    client->setUserHash(hash.data());
    client->setConnectAddress(Address::fromHostOrder(0x7F000001));
    client->setUserPort(server.serverPort());
    client->setUserIDHybrid(0x7F000001);
    m_clientList->addClient(client);
    // the list reaps a client nothing needs once both dials failed
    const QPointer<UpDownClient> alive(client);

    client->requestSharedFileList();
    QTRY_COMPARE_WITH_TIMEOUT(firstBytes.size(), 2, 5000);
    QCOMPARE(firstBytes[0], static_cast<uint8>(OP_EDONKEYPROT));
    QVERIFY(firstBytes[1] != OP_EDONKEYPROT);

    // Both failed: reported, released, no third dial
    QTRY_VERIFY_WITH_TIMEOUT(!alive || alive->fileListRequested() == 0, 5000);
    QTest::qWait(300);
    QCOMPARE(firstBytes.size(), 2);

    if (alive) {
        m_clientList->removeClient(alive);
        delete alive.data();
    }
}

namespace {

// emule.status lines — what the GUI puts in the Log tab and status bar
QStringList g_statusLines;
QtMessageHandler g_prevHandler = nullptr;

void captureStatusLines(QtMsgType type, const QMessageLogContext& ctx, const QString& msg)
{
    if (ctx.category && std::strcmp(ctx.category, "emule.status") == 0)
        g_statusLines << msg;
    if (g_prevHandler)
        g_prevHandler(type, ctx, msg);
}

} // namespace

void tst_CallbackAndQueueRank::requestSharedFileList_deniedAndAnsweredAreReported()
{
    // Both outcomes used to be silent: a denial was a debug line and an answer went
    // into whatever ED2K search happened to be current.
    g_statusLines.clear();
    g_prevHandler = qInstallMessageHandler(captureStatusLines);
    struct HandlerReset {
        ~HandlerReset() { qInstallMessageHandler(g_prevHandler); }
    } handlerReset;

    SearchList searchList;
    theApp.searchList = &searchList;
    struct SearchListReset {
        ~SearchListReset() { theApp.searchList = nullptr; }
    } searchListReset;

    std::array<uint8, 16> browseHash{};
    browseHash.fill(0x75);
    constexpr uint16 kBrowsePort = 4992;

    auto* peer = new MockCallbackPeer(browseHash, kBrowsePort, this,
                                      /*muleTags*/ true, /*allowBrowse*/ true);
    peer->connectToHost(QHostAddress::LocalHost, m_listenSocket->connectedPort());
    QVERIFY(peer->waitForConnected(5000));
    peer->sendOpeningHello();
    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedHelloAnswer(), 5000);

    auto* client = m_clientList->findByUserHash(browseHash.data());
    QVERIFY(client != nullptr);
    QSignalSpy answerSpy(client, &UpDownClient::sharedFileListReceived);

    // 1. Answer: a flat list lands in the peer's own tab and is announced
    client->requestSharedFileList();
    QVERIFY(g_statusLines.join(u'\n').contains(QStringLiteral("Requesting shared files")));
    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedAskSharedDirs() || peer->receivedAskSharedFiles(), 5000);

    SafeMemFile list;
    list.writeUInt32(1);
    std::array<uint8, 16> fileHash{};
    fileHash.fill(0x42);
    list.write(fileHash.data(), 16);
    list.writeUInt32(0);
    list.writeUInt16(0);
    list.writeUInt32(2);
    Tag(FT_FILENAME, QStringLiteral("shared.avi")).writeNewEd2kTag(list, UTF8Mode::Raw);
    Tag(FT_FILESIZE, uint32{123456}).writeNewEd2kTag(list);
    peer->sendPacket(std::make_unique<Packet>(list, OP_EDONKEYPROT, OP_ASKSHAREDFILESANSWER));

    QTRY_COMPARE_WITH_TIMEOUT(answerSpy.count(), 1, 5000);
    const auto searchID = answerSpy.at(0).at(2).value<uint32>();
    QVERIFY(searchID != 0);
    QVERIFY(answerSpy.at(0).at(3).toBool());   // the GUI brings the tab up
    QCOMPARE(client->searchID(), searchID);
    QCOMPARE(searchList.resultCount(searchID), uint32{1});
    QCOMPARE(client->fileListRequested(), 0);

    // 2. Denial (friends-only peer): reported, counter released
    g_statusLines.clear();
    peer->clearSharedFileListFlags();
    client->requestSharedFileList();
    QCOMPARE(client->fileListRequested(), 1);
    peer->sendPacket(std::make_unique<Packet>(OP_ASKSHAREDDENIEDANS, 0));
    QTRY_COMPARE_WITH_TIMEOUT(client->fileListRequested(), 0, 5000);
    QVERIFY2(g_statusLines.join(u'\n').contains(QStringLiteral("denied access")),
             qPrintable(g_statusLines.join(u'\n')));

    // A denial ends that request only (MFC ListenSocket.cpp:833-839): the peer may
    // allow it later, so the next click asks again.
    QVERIFY(client->viewSharedFilesSupport());
    g_statusLines.clear();
    peer->clearSharedFileListFlags();
    client->requestSharedFileList();
    QCOMPARE(client->fileListRequested(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(peer->receivedAskSharedDirs() || peer->receivedAskSharedFiles(), 5000);

    // 3. Directories, one of them with an empty name: every answer counts once
    // (C81 — the empty name used to drive the counter to -1 and block the rest).
    SafeMemFile dirList;
    dirList.writeUInt32(2);
    dirList.writeString(QString(), UTF8Mode::Raw);
    dirList.writeString(QStringLiteral("films"), UTF8Mode::Raw);
    peer->sendPacket(std::make_unique<Packet>(dirList, OP_EDONKEYPROT, OP_ASKSHAREDDIRSANS));
    QTRY_COMPARE_WITH_TIMEOUT(client->fileListRequested(), 2, 5000);

    const auto dirAnswer = [&](const QString& name) {
        SafeMemFile answer;
        answer.writeString(name, UTF8Mode::Raw);
        answer.writeUInt32(0);
        peer->sendPacket(std::make_unique<Packet>(answer, OP_EDONKEYPROT, OP_ASKSHAREDFILESDIRANS));
    };
    dirAnswer(QString());
    QTRY_COMPARE_WITH_TIMEOUT(client->fileListRequested(), 1, 5000);
    dirAnswer(QStringLiteral("films"));
    QTRY_COMPARE_WITH_TIMEOUT(client->fileListRequested(), 0, 5000);

    // One announcement per answer, only the first of a request asks for the focus (#328)
    QCOMPARE(answerSpy.count(), 3);
    QVERIFY(answerSpy.at(1).at(3).toBool());
    QVERIFY(!answerSpy.at(2).at(3).toBool());

    peer->close();
    peer->deleteLater();
    QCoreApplication::processEvents();

    m_clientList->removeClient(client);
    delete client;
}

void tst_CallbackAndQueueRank::reaskCallbackTcp_parsesIPv6SentinelForm()
{
    // A buddy relaying an IPv6 requester writes
    //     <0xFFFFFFFF 4><ipv6 16><port 2><filehash 16>[...]
    // instead of the classic <ip 4><port 2><filehash 16>. Before the sentinel branch
    // existed we read 0xFFFFFFFF as the address and the first 16 address bytes as the file
    // hash — silent corruption rather than a clean miss. Asking for a file we do not share
    // proves both halves: a correct parse answers OP_FILENOTFOUND *at the v6 endpoint*,
    // which a corrupt parse could not even address.
    QUdpSocket requester;
    if (!requester.bind(QHostAddress::LocalHostIPv6, 0))
        QSKIP("IPv6 loopback is not available on this host");
    const uint16 requesterPort = requester.localPort();

    // Deliberately NOT added to m_clientList. processReaskCallbackTCP only checks
    // getBuddy() == this, which setBuddy() satisfies on its own, and a socketless client
    // sitting in the list is reaped by ClientList::process(): processKadList() finds nobody
    // carrying a buddy kad state, clears m_buddy, and the reaper's `client == m_buddy` guard
    // stops covering it. The deleteLater() then lands during the QTRY_VERIFY below and the
    // `delete buddy` at the end of this test double-frees — but only when the machine is
    // loaded enough for the wait to span a process tick, which is why it survived light runs.
    auto* buddy = new UpDownClient();
    m_clientList->setBuddy(buddy, BuddyStatus::Connected);

    // The relayed re-ask is answered through the upload queue now, exactly like a direct
    // OP_REASKFILEPING — the rank in the ACK can only come from there.
    UploadQueue uploadQueue;
    theApp.uploadQueue = &uploadQueue;
    struct UploadQueueReset {
        ~UploadQueueReset() { theApp.uploadQueue = nullptr; }
    } uploadQueueReset;

    const Address requesterV6 = Address::fromString(QStringLiteral("::1"));
    const bool prevFilterLan = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(false);
    struct FilterLanReset {
        bool prev;
        ~FilterLanReset() { thePrefs.setFilterLANIPs(prev); }
    } filterLanReset{prevFilterLan};

    std::array<uint8, 16> unknownHash{};
    unknownHash.fill(0xEE);   // deliberately not in m_sharedFiles

    std::vector<uint8> payload;
    payload.resize(4 + 16 + 2 + 16);
    pokeUInt32(payload.data(), IPV6_SOURCE_SENTINEL);
    std::memcpy(payload.data() + 4, requesterV6.ipv6Bytes().data(), 16);
    pokeUInt16(payload.data() + 20, requesterPort);
    std::memcpy(payload.data() + 22, unknownHash.data(), 16);

    buddy->processReaskCallbackTCP(payload.data(), static_cast<uint32>(payload.size()));

    // Flush the UDP send queue (theApp.clientUDP is m_receiverUDP here).
    flushUDPSocket(m_receiverUDP);
    QTRY_VERIFY_WITH_TIMEOUT(requester.hasPendingDatagrams(), 3000);

    const QByteArray data = requester.receiveDatagram().data();
    QVERIFY(data.size() >= 2);
    const auto* raw = reinterpret_cast<const uint8*>(data.constData());
    QCOMPARE(raw[0], static_cast<uint8>(OP_EMULEPROT));
    QCOMPARE(raw[1], static_cast<uint8>(OP_FILENOTFOUND));

    m_clientList->setBuddy(nullptr, BuddyStatus::None);
    delete buddy;
}

void tst_CallbackAndQueueRank::reaskCallbackTcp_filtersLanDestWhenFilterLanEnabled()
{
    QUdpSocket requester;
    QVERIFY(requester.bind(QHostAddress::LocalHost, 0));
    const uint16 requesterPort = requester.localPort();

    auto* buddy = new UpDownClient();
    m_clientList->setBuddy(buddy, BuddyStatus::Connected);
    const auto buddyGuard = qScopeGuard([&] {
        m_clientList->setBuddy(nullptr, BuddyStatus::None);
        delete buddy;
    });

    UploadQueue uploadQueue;
    theApp.uploadQueue = &uploadQueue;
    const auto queueGuard = qScopeGuard([] { theApp.uploadQueue = nullptr; });

    const bool prevFilterLan = thePrefs.filterLANIPs();
    const auto filterGuard = qScopeGuard([prevFilterLan] { thePrefs.setFilterLANIPs(prevFilterLan); });

    const Address loopback = Address::fromString(QStringLiteral("127.0.0.1"));
    std::array<uint8, 16> unknownHash{};
    unknownHash.fill(0xED);

    std::vector<uint8> payload(4 + 2 + 16);
    pokeUInt32(payload.data(), loopback.toNetworkUint32());
    pokeUInt16(payload.data() + 4, requesterPort);
    std::memcpy(payload.data() + 6, unknownHash.data(), 16);

    // With filterLANIPs == true, a normal reask callback targeting loopback/LAN must be dropped.
    thePrefs.setFilterLANIPs(true);
    buddy->processReaskCallbackTCP(payload.data(), static_cast<uint32>(payload.size()));
    flushUDPSocket(m_receiverUDP);
    QTest::qWait(200);
    QCoreApplication::processEvents();
    QVERIFY2(!requester.hasPendingDatagrams(),
             "reask callback to loopback must be dropped when filterLANIPs is enabled");

    // Sanity check: the exact same payload succeeds once filterLANIPs is disabled.
    // Re-attach buddy in case ClientList::process() cleared it during the qWait(200) above.
    m_clientList->setBuddy(buddy, BuddyStatus::Connected);
    thePrefs.setFilterLANIPs(false);
    buddy->processReaskCallbackTCP(payload.data(), static_cast<uint32>(payload.size()));
    flushUDPSocket(m_receiverUDP);
    QTRY_VERIFY_WITH_TIMEOUT(requester.hasPendingDatagrams(), 3000);
    const QByteArray reply = requester.receiveDatagram().data();
    QVERIFY(reply.size() >= 2);
    const auto* raw = reinterpret_cast<const uint8*>(reply.constData());
    QCOMPARE(raw[0], static_cast<uint8>(OP_EMULEPROT));
    QCOMPARE(raw[1], static_cast<uint8>(OP_FILENOTFOUND));
}

void tst_CallbackAndQueueRank::reaskCallbackTcp_lanOuterRendezvousStillReachesNatHub()
{
    const bool prevFilterLan = thePrefs.filterLANIPs();
    thePrefs.setFilterLANIPs(true);
    const auto filterGuard = qScopeGuard([prevFilterLan] { thePrefs.setFilterLANIPs(prevFilterLan); });

    natt::test::HubFixture f;
    f.env->quic = true;
    theApp.natRendezvous = f.hub.get();
    const auto hubGuard = qScopeGuard([] { theApp.natRendezvous = nullptr; });

    auto* buddy = new UpDownClient();
    m_clientList->setBuddy(buddy, BuddyStatus::Connected);
    const auto buddyGuard = qScopeGuard([&] {
        m_clientList->setBuddy(nullptr, BuddyStatus::None);
        delete buddy;
    });

    // Outer IPv4 is RFC1918 LAN (filtered when filterLANIPs == true), while the embedded
    // OP_RENDEZVOUS tail carries a public IPv4 endpoint. Dispatch must inspect reqFileHash
    // first and forward to handleRendezvousFromBuddy so KadBuddyNatPath can use the tail.
    const Address lanOuter = Address::fromString(QStringLiteral("10.0.0.5"));
    const Address publicTail = Address::fromString(QStringLiteral("93.184.216.34"));
    constexpr uint16 kTailPort = 7777;

    std::vector<uint8> payload(4 + 2 + 16 + 1 + 40, 0);
    pokeUInt32(payload.data(), lanOuter.toNetworkUint32());
    pokeUInt16(payload.data() + 4, 6000);
    // bytes 6..21: all-zero reqFileHash -> embedded opcode
    payload[22] = OP_RENDEZVOUS;
    uint8* body = payload.data() + 23;
    std::memset(body, 0x42, 16);                                            // requester hash
    body[16] = CONNECT_OPT_NATT_ENDPOINT_HINT | CONNECT_OPT_NATT_QUIC;
    std::memset(body + 17, 0xF0, 16);                                       // file hash
    pokeUInt32(body + 33, publicTail.toNetworkUint32());                    // public IPv4 tail
    pokeUInt16(body + 37, kTailPort);

    buddy->processReaskCallbackTCP(payload.data(), static_cast<uint32>(payload.size()));

    const auto attempts = f.hub->attempts();
    QCOMPARE(attempts.size(), size_t{1});
    QCOMPARE(attempts[0]->role, natt::Role::Target);
    QCOMPARE(attempts[0]->path, natt::PathKind::KadBuddy);
    QCOMPARE(attempts[0]->peerUdp, Endpoint(publicTail, kTailPort));
}

// ===========================================================================
// OP_QUEUEFULL threshold
//
// A reask from a peer we have no client object for is answered with OP_QUEUEFULL only when
// the queue is nearly full. MFC gates that on thePrefs.GetQueueSize()
// (srchybrid/ClientUDPSocket.cpp:299); this port used to hardcode 200, which meant we
// claimed to be full at 151 waiting clients no matter what the user had configured.
// ===========================================================================

void tst_CallbackAndQueueRank::reaskFilePing_queueFullThresholdFollowsQueueSizePref()
{
    struct QueueSizeGuard {
        uint32 prev = thePrefs.queueSize();
        ~QueueSizeGuard() { thePrefs.setQueueSize(prev); }
    } guard;

    // A shared file, so the handler gets past the OP_FILENOTFOUND branch and reaches the
    // unknown-sender case we actually want to exercise.
    uint8 sharedHash[16];
    std::memset(sharedHash, 0x6C, sizeof(sharedHash));
    auto* shared = new KnownFile();
    shared->setFileHash(sharedHash);
    shared->setFileName(QStringLiteral("queuefull.bin"));
    QVERIFY(m_sharedFiles->safeAddKFile(shared));

    UploadQueue queue;
    queue.setSharedFileList(m_sharedFiles);

    // 60 waiting peers. Keep the queue limit far away while filling, or the soft limit
    // would start refusing them and the count under test would be wrong.
    thePrefs.setQueueSize(5000);
    // Every one of these is Low-ID with no socket and no callback route, so none can be
    // promoted into a slot — addUpNextClient() declines the dial and addClientToQueue()
    // falls back to the waiting list. All 60 therefore wait, where this used to lose the
    // first MIN_UP_CLIENTS_ALLOWED of them to the empty-queue fast path.
    std::vector<std::unique_ptr<UpDownClient>> waiting;
    for (int i = 0; i < 60; ++i) {
        auto c = std::make_unique<UpDownClient>();
        c->setUserAddress(Address::fromString(QStringLiteral("10.80.%1.1").arg(i)));
        c->setUserPort(static_cast<uint16>(5000 + i));
        uint8 hash[16]{};
        hash[0] = static_cast<uint8>(i);
        hash[1] = 0x9E;
        c->setUserHash(hash);
        queue.addClientToQueue(c.get());
        waiting.push_back(std::move(c));
    }
    QCOMPARE(queue.waitingUserCount(), 60);

    // theApp.clientUDP is m_receiverUDP here, so the reply lands on m_senderUDP.
    const Endpoint replyTo(Address::fromString(QStringLiteral("127.0.0.1")),
                           m_senderUDP->connectedPort());
    QVERIFY2(m_clientList->findByEndpoint_UDP(replyTo.address(), replyTo.port()) == nullptr,
             "the sender must be unknown, or the handler takes the reask-ACK branch");

    QSignalSpy fullSpy(m_senderUDP, &ClientUDPSocket::queueFullReceived);

    // 60 + 50 <= 5000: not full, so nothing is sent.
    queue.onReaskFilePing(replyTo, sharedHash, 16);
    flushUDPSocket(m_receiverUDP);
    QTest::qWait(200);
    QCoreApplication::processEvents();
    QCOMPARE(fullSpy.count(), 0);

    // 60 + 50 > 100: full. The old hardcoded 200 would have stayed silent here.
    thePrefs.setQueueSize(100);
    queue.onReaskFilePing(replyTo, sharedHash, 16);
    flushUDPSocket(m_receiverUDP);
    QTRY_COMPARE_WITH_TIMEOUT(fullSpy.count(), 1, 3000);

    // Leave the queue empty so the clients can be destroyed safely.
    for (auto& c : waiting)
        queue.removeFromWaitingQueue(c.get());
}

// ===========================================================================
// Who a re-ask may be answered to
//
// The answer is a queue rank, so only a client on the waiting queue has one. The port
// looked the sender up across the whole client list and then called addClientToQueue(),
// so a UDP datagram could put a peer on the queue that had never asked over TCP — and a
// peer we knew from anywhere else got a rank of 0. MFC ClientUDPSocket.cpp:235-293.
// ===========================================================================

/// A shared file plus an upload queue wired to it, for the reask-receiver tests.
struct ReaskFixture {
    UploadQueue queue;
    KnownFile* shared = nullptr;
    std::array<uint8, 16> hash{};

    ReaskFixture(SharedFileList* sharedFiles, uint8 hashByte)
    {
        hash.fill(hashByte);
        auto* file = new KnownFile();
        file->setFileHash(hash.data());
        file->setFileName(QStringLiteral("reask-target.bin"));
        file->setFileSize(EMFileSize(PARTSIZE));
        sharedFiles->safeAddKFile(file);
        shared = file;
        queue.setSharedFileList(sharedFiles);
    }
};

void tst_CallbackAndQueueRank::reaskFilePing_answersOnlyAWaitingClient()
{
    ReaskFixture fixture(m_sharedFiles, 0x7A);

    // The peer's UDP endpoint is where the answer goes, so point it at m_senderUDP.
    const Endpoint replyTo(Address::fromString(QStringLiteral("127.0.0.1")),
                           m_senderUDP->connectedPort());

    auto peer = std::make_unique<UpDownClient>();
    peer->setUserAddress(replyTo.address());
    peer->setUserPort(4662);
    peer->setUDPPort(replyTo.port());
    uint8 peerHash[16];
    std::memset(peerHash, 0x2B, sizeof(peerHash));
    peer->setUserHash(peerHash);
    peer->setReqUpFileId(fixture.hash.data());
    // Deliberately NOT added to m_clientList: the answer comes from the waiting queue now,
    // and a socketless client sitting in the list is reaped by ClientList::process() —
    // whose deleteLater() would land inside the waits below and double-free this one.

    QSignalSpy ackSpy(m_senderUDP, &ClientUDPSocket::reaskAckReceived);

    // Not waiting for a slot: no rank to report, so MFC stays silent and the peer
    // reconnects over TCP instead.
    fixture.queue.onReaskFilePing(replyTo, fixture.hash.data(), 16);
    flushUDPSocket(m_receiverUDP);
    QTest::qWait(200);
    QCoreApplication::processEvents();
    QCOMPARE(ackSpy.count(), 0);
    QVERIFY2(!fixture.queue.isOnUploadQueue(peer.get()),
             "a datagram must not put a peer on the queue that never asked over TCP");

    // Once it is actually waiting, the same ping is answered.
    fixture.queue.addClientToQueue(peer.get());
    fixture.queue.onReaskFilePing(replyTo, fixture.hash.data(), 16);
    flushUDPSocket(m_receiverUDP);
    QTRY_COMPARE_WITH_TIMEOUT(ackSpy.count(), 1, 3000);

    fixture.queue.removeFromWaitingQueue(peer.get());
    fixture.queue.removeFromUploadQueue(peer.get());
}

void tst_CallbackAndQueueRank::reaskFilePing_fileMismatchIsNotAnswered()
{
    // "Make sure we are still thinking about the same file" — MFC ClientUDPSocket.cpp:255.
    // Without it any waiting peer's ping was answered with a rank for whatever file it
    // named, and its asked-count was bumped for a file it was never queued for.
    ReaskFixture fixture(m_sharedFiles, 0x7B);

    const Endpoint replyTo(Address::fromString(QStringLiteral("127.0.0.1")),
                           m_senderUDP->connectedPort());

    auto peer = std::make_unique<UpDownClient>();
    peer->setUserAddress(replyTo.address());
    peer->setUserPort(4663);
    peer->setUDPPort(replyTo.port());
    uint8 peerHash[16];
    std::memset(peerHash, 0x3C, sizeof(peerHash));
    peer->setUserHash(peerHash);

    // Queued for a different file than the one the ping names.
    std::array<uint8, 16> otherFile{};
    otherFile.fill(0x5D);
    peer->setReqUpFileId(otherFile.data());
    fixture.queue.addClientToQueue(peer.get());

    const uint32 askedBefore = peer->askedCount();
    QSignalSpy ackSpy(m_senderUDP, &ClientUDPSocket::reaskAckReceived);

    fixture.queue.onReaskFilePing(replyTo, fixture.hash.data(), 16);
    flushUDPSocket(m_receiverUDP);
    QTest::qWait(200);
    QCoreApplication::processEvents();

    QCOMPARE(ackSpy.count(), 0);
    QCOMPARE(peer->askedCount(), askedBefore);

    fixture.queue.removeFromWaitingQueue(peer.get());
    fixture.queue.removeFromUploadQueue(peer.get());
}

// ===========================================================================
// UDP re-ask accounting
//
// MFC keeps two counters on the download queue (srchybrid/DownloadQueue.h:114-117) and
// charges a re-ask as failed at the head of AskForDownload (DownloadClient.cpp:179-183):
// if we are falling back to TCP while a datagram is still outstanding, that datagram is
// never going to be answered. Neither the counters nor the charge existed here, and the
// in-flight flag they hang off (m_udpPending) was declared and never written.
// ===========================================================================

/// A UDP-capable High-ID source on loopback, already attached to @p file.
static UpDownClient* makeUdpSource(ClientList* clientList, PartFile* file,
                                   uint16 udpPort, uint8 hashByte)
{
    const Address loopback = Address::fromString(QStringLiteral("127.0.0.1"));
    auto* client = new UpDownClient();
    client->setUserAddress(loopback);
    client->setConnectAddress(loopback);
    client->setUserIDHybrid(loopback.toUint32());   // high ID
    client->setUserPort(4662);
    uint8 hash[16];
    std::memset(hash, hashByte, sizeof(hash));
    client->setUserHash(hash);

    auto miBuf = buildMinimalMuleInfo();
    client->processMuleInfoPacket(reinterpret_cast<const uint8*>(miBuf.constData()),
                                  static_cast<uint32>(miBuf.size()));
    // Set AFTER processMuleInfoPacket, which overwrites m_udpPort from the ET_UDPPORT tag.
    client->setUDPPort(udpPort);

    client->setReqFile(file);
    file->addSource(client);
    // See doUdpReaskTest: an unstamped clock makes PartFile::process() TCP-re-ask this
    // source, and askForDownload()'s head would consume the flag under test.
    client->setLastAskedTime();
    clientList->addClient(client);
    return client;
}

void tst_CallbackAndQueueRank::udpReask_countsSentAndUnansweredReasks()
{
    UdpReaskReadyGuard udpReady;

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("reask_count.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    uint8 fileHash[16];
    std::memset(fileHash, 0x7A, sizeof(fileHash));
    partFile->setFileHash(fileHash);
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);

    auto* client = makeUdpSource(m_clientList, partFile, m_senderUDP->connectedPort(), 0x7B);
    QVERIFY(client->supportsUDP());

    const uint32 sentBefore = m_downloadQueue->udpFileReasks();
    const uint32 failedBefore = m_downloadQueue->failedUDPFileReasks();

    client->udpReaskForDownload();
    QVERIFY2(client->udpPacketPending(), "the datagram is in flight");
    QCOMPARE(m_downloadQueue->udpFileReasks(), sentBefore + 1);
    QCOMPARE(m_downloadQueue->failedUDPFileReasks(), failedBefore);

    // Nothing answered it, and now we re-ask over TCP instead. OnQueue makes
    // askForDownload() bail straight after the accounting, so no dial is attempted —
    // the charge happens ahead of every other check, exactly as in MFC.
    client->setDownloadState(DownloadState::OnQueue);
    client->askForDownload();

    QVERIFY2(!client->udpPacketPending(), "the stale in-flight flag must be released");
    QCOMPARE(m_downloadQueue->failedUDPFileReasks(), failedBefore + 1);
    QCOMPARE(m_downloadQueue->udpFileReasks(), sentBefore + 1);

    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(partFile);
}

void tst_CallbackAndQueueRank::udpReask_notBlockedByADelayedTcpReask()
{
    // The regression the m_udpPending / m_reaskPending split fixes. Both flags used to be
    // the same bool, so once askForDownload() delayed a TCP re-ask on one of its LowID
    // paths — "it is already on our upload queue" or "neither of us can call the other" —
    // udpReaskForDownload() hit that flag on its early return and the source stopped
    // getting UDP re-asks entirely until it happened to connect.
    UdpReaskReadyGuard udpReady;

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("reask_split.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    uint8 fileHash[16];
    std::memset(fileHash, 0x7C, sizeof(fileHash));
    partFile->setFileHash(fileHash);
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);

    auto* client = makeUdpSource(m_clientList, partFile, m_senderUDP->connectedPort(), 0x7D);
    QVERIFY(client->supportsUDP());

    client->setReaskPending(true);          // a TCP re-ask we owe but held back
    QVERIFY(!client->udpPacketPending());

    const uint32 sentBefore = m_downloadQueue->udpFileReasks();
    client->udpReaskForDownload();

    QVERIFY2(client->udpPacketPending(), "the UDP re-ask must still go out");
    QCOMPARE(m_downloadQueue->udpFileReasks(), sentBefore + 1);
    QVERIFY2(client->reaskPending(), "the owed TCP re-ask is untouched by the UDP path");

    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(partFile);
}

void tst_CallbackAndQueueRank::udpReask_payloadFollowsPeerUdpVersion_data()
{
    QTest::addColumn<int>("udpVer");
    QTest::addColumn<int>("expectedSize");
    // hash 16 | + complete-source count 2 from v3 | + part status 2+1 (one part) from v4
    QTest::newRow("udp v2") << 2 << 16;
    QTest::newRow("udp v3") << 3 << 18;
    QTest::newRow("udp v4") << 4 << 21;
}

void tst_CallbackAndQueueRank::udpReask_payloadFollowsPeerUdpVersion()
{
    // The peer parses OP_REASKFILEPING by the UDP version it advertised, so that is what the
    // sender gates on (MFC DownloadClient.cpp:1361-1369). Gating on our SX1 and extended-
    // request versions made a peer with a different mix misparse the ping and never answer,
    // and the count sent was all sources rather than complete ones.
    QFETCH(int, udpVer);
    QFETCH(int, expectedSize);
    UdpReaskReadyGuard udpReady;

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("reask_payload.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    uint8 fileHash[16];
    std::memset(fileHash, 0x7E, sizeof(fileHash));
    partFile->setFileHash(fileHash);
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);

    auto* client = makeUdpSource(m_clientList, partFile, m_senderUDP->connectedPort(), 0x7F);
    client->setUdpVer(static_cast<uint8>(udpVer));
    client->setConnectOptions(0, false, false);   // plaintext, so the sink can read it

    QByteArray payload;
    QObject sink;   // declared after payload: dies first and takes the connection with it
    connect(m_senderUDP, &ClientUDPSocket::reaskFilePingReceived, &sink,
            [&payload, &fileHash](const Endpoint&, const uint8* data, uint32 size) {
                // earlier cases leave pings queued: take only this file's
                if (size >= 16 && md4equ(data, fileHash))
                    payload = QByteArray(reinterpret_cast<const char*>(data),
                                         static_cast<qsizetype>(size));
            });

    client->udpReaskForDownload();
    QVERIFY(client->udpPacketPending());
    flushUDPSocket(m_receiverUDP);   // theApp.clientUDP in this fixture
    QTRY_VERIFY_WITH_TIMEOUT(!payload.isEmpty(), 5000);

    QCOMPARE(payload.size(), expectedSize);
    QCOMPARE(std::memcmp(payload.constData(), fileHash, 16), 0);
    if (udpVer > 2) {
        const auto lo = static_cast<uint8>(payload.at(payload.size() - 2));
        const auto hi = static_cast<uint8>(payload.at(payload.size() - 1));
        QCOMPARE(static_cast<uint16>(lo | (hi << 8)), partFile->completeSourcesCount());
    }

    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(partFile);
}

void tst_CallbackAndQueueRank::udpReask_abortsAboveThirtyPercentOfFourSends()
{
    // MFC DownloadClient.cpp:1344 gives up on UDP once more than three re-asks went out and
    // over 30 % of them went unanswered. The port waited for six, so a dead source kept
    // getting pinged.
    UdpReaskReadyGuard udpReady;

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("reask_abort.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    uint8 fileHash[16];
    std::memset(fileHash, 0x80, sizeof(fileHash));
    partFile->setFileHash(fileHash);
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);

    auto* client = makeUdpSource(m_clientList, partFile, m_senderUDP->connectedPort(), 0x81);

    for (int i = 1; i <= 4; ++i) {
        client->udpReaskForDownload();
        QVERIFY2(client->udpPacketPending(), qPrintable(QStringLiteral("re-ask %1 must go out").arg(i)));
        // Unanswered, then charged as failed by the next TCP re-ask — see
        // udpReask_countsSentAndUnansweredReasks.
        client->setDownloadState(DownloadState::OnQueue);
        client->askForDownload();
        QVERIFY(!client->udpPacketPending());
    }

    client->udpReaskForDownload();
    QVERIFY2(!client->udpPacketPending(), "four unanswered re-asks out of four must end UDP");

    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(partFile);
}

void tst_CallbackAndQueueRank::udpReask_firewalledOnlyOverIPv6Session_data()
{
    QTest::addColumn<QString>("session");
    QTest::addColumn<bool>("advertisesIPv6");
    QTest::addColumn<bool>("pinned");
    QTest::addColumn<bool>("sent");
    QTest::newRow("IPv6 session") << QStringLiteral("::1") << true << true << true;
    QTest::newRow("IPv6 session, no pinned source") << QStringLiteral("::1") << true << false << false;
    QTest::newRow("IPv4 session") << QStringLiteral("127.0.0.1") << false << true << false;
    // the uploader knows us by our IPv4 there and would not find us
    QTest::newRow("IPv4 session, IPv6 advertised") << QStringLiteral("127.0.0.1") << true << true << false;
}

void tst_CallbackAndQueueRank::udpReask_firewalledOnlyOverIPv6Session()
{
    QFETCH(QString, session);
    QFETCH(bool, advertisesIPv6);
    QFETCH(bool, pinned);
    QFETCH(bool, sent);

    // UDP on, but no Kad and no server: firewalled
    const uint16 savedPort = thePrefs.udpPort();
    thePrefs.setUdpPort(5672);
    const Address loopback6 = Address::fromString(QStringLiteral("::1"));
    IPv6SourcePin::setPinAddress(pinned ? loopback6 : Address());
    const auto restore = qScopeGuard([savedPort] {
        thePrefs.setUdpPort(savedPort);
        IPv6SourcePin::setPinAddress(Address());
    });
    QVERIFY(theApp.isFirewalled());
    QVERIFY(theApp.listeningUdpPort() != 0);

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("reask_v6.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    uint8 fileHash[16];
    std::memset(fileHash, 0x82, sizeof(fileHash));
    partFile->setFileHash(fileHash);
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);

    auto* client = makeUdpSource(m_clientList, partFile, m_senderUDP->connectedPort(), 0x83);
    client->setUserAddress(Address::fromString(session));   // as the hello does
    client->setConnectOptions(0, false, false);   // plaintext, so the sink can read it
    if (advertisesIPv6) {
        client->setUserIPv6(loopback6);
        client->setOpenIPv6(true);
    }

    Address from;
    QObject sink;
    connect(m_senderUDP, &ClientUDPSocket::reaskFilePingReceived, &sink,
            [&from](const Endpoint& sender, const uint8*, uint32) { from = sender.address(); });

    const uint32 sentBefore = m_downloadQueue->udpFileReasks();
    client->udpReaskForDownload();
    client->udpReaskForDownload();   // one in flight: no second one
    QCOMPARE(client->udpPacketPending(), sent);
    QCOMPARE(m_downloadQueue->udpFileReasks(), sentBefore + (sent ? 1u : 0u));
    if (sent) {
        flushUDPSocket(m_receiverUDP);
        QTRY_COMPARE_WITH_TIMEOUT(from, loopback6, 5000);

        // An answer replaces the TCP re-ask, no further one is due
        client->udpReaskACK(7);
        QVERIFY(client->timeUntilReask(partFile) > MIN2MS(2));
    }

    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(partFile);
}

void tst_CallbackAndQueueRank::udpReask_lowIdSourceAtItsHelloIPv6_data()
{
    // As aMule: the IPv6 of an earlier hello, never a merely advertised one
    QTest::addColumn<bool>("helloIPv6");
    QTest::addColumn<bool>("firewalled");
    QTest::addColumn<bool>("moved");
    QTest::addColumn<QString>("target");   // empty: nothing sent, "buddy": through the buddy
    const QString v6 = QStringLiteral("::1");
    QTest::newRow("said hello over IPv6") << true << false << false << v6;
    QTest::newRow("said hello over IPv6, we are firewalled") << true << true << false << v6;
    QTest::newRow("said hello over IPv6, IPv4 changed since") << true << false << true << QStringLiteral("buddy");
    QTest::newRow("only advertised") << false << false << false << QStringLiteral("buddy");
    QTest::newRow("only advertised, we are firewalled") << false << true << false << QString();
}

void tst_CallbackAndQueueRank::udpReask_lowIdSourceAtItsHelloIPv6()
{
    QFETCH(bool, helloIPv6);
    QFETCH(bool, firewalled);
    QFETCH(bool, moved);
    QFETCH(QString, target);

    const uint16 savedPort = thePrefs.udpPort();
    thePrefs.setUdpPort(5672);
    std::optional<UdpReaskReadyGuard> udpReady;
    if (!firewalled)
        udpReady.emplace();
    const Address loopback6 = Address::fromString(QStringLiteral("::1"));
    IPv6SourcePin::setPinAddress(loopback6);
    const auto restore = qScopeGuard([savedPort] {
        thePrefs.setUdpPort(savedPort);
        IPv6SourcePin::setPinAddress(Address());
    });
    QCOMPARE(theApp.isFirewalled(), firewalled);

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("reask_alias.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    uint8 fileHash[16];
    std::memset(fileHash, 0x84, sizeof(fileHash));
    partFile->setFileHash(fileHash);
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);

    QUdpSocket buddy;
    QVERIFY(buddy.bind(QHostAddress::LocalHost, 0));

    auto* client = makeUdpSource(m_clientList, partFile, m_senderUDP->connectedPort(), 0x85);
    client->setUserIDHybrid(100);   // LowID
    client->setConnectOptions(0, false, false);
    client->setUserIPv6(loopback6);
    client->setOpenIPv6(true);
    uint8 buddyId[16];
    std::memset(buddyId, 0x86, sizeof(buddyId));
    client->setBuddyID(buddyId);
    client->setBuddyAddress(Address::fromString(QStringLiteral("127.0.0.1")));
    client->setBuddyPort(buddy.localPort());

    if (helloIPv6)
        client->noteHelloAddress(loopback6);
    client->noteHelloAddress(Address::fromString(QStringLiteral("127.0.0.1")));
    if (moved)
        client->noteHelloAddress(Address::fromString(QStringLiteral("127.0.0.2")));
    QVERIFY(client->connectAddress().isIPv4());

    Address from;
    QObject sink;
    connect(m_senderUDP, &ClientUDPSocket::reaskFilePingReceived, &sink,
            [&from](const Endpoint& sender, const uint8*, uint32) { from = sender.address(); });

    const uint32 sentBefore = m_downloadQueue->udpFileReasks();
    client->udpReaskForDownload();
    client->udpReaskForDownload();
    QCOMPARE(m_downloadQueue->udpFileReasks(), sentBefore + (target.isEmpty() ? 0u : 1u));
    flushUDPSocket(m_receiverUDP);
    if (target == QStringLiteral("buddy")) {
        QTRY_VERIFY_WITH_TIMEOUT(buddy.hasPendingDatagrams(), 5000);
    } else if (!target.isEmpty()) {
        QTRY_COMPARE_WITH_TIMEOUT(from, loopback6, 5000);
        QVERIFY(!buddy.hasPendingDatagrams());
        // the answer comes from there and has to find the source
        QCOMPARE(m_downloadQueue->downloadClientByIP_UDP(loopback6, client->udpPort(), true), client);
    }

    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(partFile);
}

void tst_CallbackAndQueueRank::udpReask_unansweredFallsBackToTcp_data()
{
    QTest::addColumn<bool>("ipv6");
    QTest::addColumn<bool>("queueFull");
    QTest::newRow("IPv6, no answer") << true << false;
    QTest::newRow("IPv6, OP_QUEUEFULL though queued") << true << true;
    QTest::newRow("IPv4, no answer") << false << false;
    QTest::newRow("IPv4, OP_QUEUEFULL though queued") << false << true;
}

void tst_CallbackAndQueueRank::udpReask_unansweredFallsBackToTcp()
{
    QFETCH(bool, ipv6);
    QFETCH(bool, queueFull);

    UdpReaskReadyGuard udpReady;
    LabModeGuard lab(true);
    const Address loopback6 = Address::fromString(QStringLiteral("::1"));
    IPv6SourcePin::setPinAddress(loopback6);
    const auto restore = qScopeGuard([] { IPv6SourcePin::setPinAddress(Address()); });

    QTcpServer peer;
    QVERIFY(peer.listen(ipv6 ? QHostAddress::LocalHostIPv6 : QHostAddress::LocalHost, 0));

    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("reask_fallback.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    uint8 fileHash[16];
    std::memset(fileHash, 0x87, sizeof(fileHash));
    partFile->setFileHash(fileHash);
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));
    m_downloadQueue->addDownload(partFile);

    // Not makeUdpSource(): its clock stays unstamped, so the TCP re-ask is due
    auto* client = new UpDownClient();
    uint8 hash[16];
    std::memset(hash, 0x88, sizeof(hash));
    client->setUserHash(hash);
    const auto miBuf = buildMinimalMuleInfo();
    client->processMuleInfoPacket(reinterpret_cast<const uint8*>(miBuf.constData()),
                                  static_cast<uint32>(miBuf.size()));
    client->setUDPPort(m_senderUDP->connectedPort());
    client->setUserPort(peer.serverPort());
    client->setConnectOptions(0, false, false);
    if (ipv6) {
        client->setUserIDHybrid(100);   // LowID
        client->noteHelloAddress(loopback6);
    } else {
        const Address loopback4 = Address::fromString(QStringLiteral("127.0.0.1"));
        client->setUserIDHybrid(loopback4.toUint32());   // high ID
        client->noteHelloAddress(loopback4);
        client->setConnectAddress(loopback4);
    }
    client->setReqFile(partFile);
    partFile->addSource(client);
    client->setDownloadState(DownloadState::OnQueue);
    m_clientList->addClient(client);

    const uint32 failedBefore = m_downloadQueue->failedUDPFileReasks();
    client->udpReaskForDownload();
    QVERIFY(client->udpPacketPending());

    if (queueFull) {
        QVERIFY(!client->remoteQueueFull());
        client->udpReaskQueueFull();
        QVERIFY2(client->udpPacketPending(), "no answer: must not put off the TCP re-ask");
        QCOMPARE(client->timeUntilReask(partFile), 0u);
    }

    partFile->process(0, 0);
    QVERIFY(!client->udpPacketPending());
    QCOMPARE(m_downloadQueue->failedUDPFileReasks(), failedBefore + 1);
    QTRY_VERIFY_WITH_TIMEOUT(peer.hasPendingConnections(), 5000);

    // A queue that was full at our last ask as well: a real answer
    client->setRemoteQueueFull(true);
    client->setUdpPacketPending(true);
    client->udpReaskQueueFull();
    QVERIFY(!client->udpPacketPending());

    m_downloadQueue->removeSource(client);
    m_clientList->removeClient(client);
    m_downloadQueue->removeFile(partFile);
}

// ===========================================================================
// NAT rendezvous — both sides firewalled: tryToConnect asks the server to
// introduce us instead of giving up (net/natt)
// ===========================================================================

void tst_CallbackAndQueueRank::natRendezvous_startsWhenBothFirewalled()
{
    natt::test::HubFixture f;
    auto* client = new UpDownClient(4662, 77, htonl(0x5DB8D822), 4661, nullptr, false);
    uint8 hash[16];
    std::memset(hash, 0x31, 16);
    client->setUserHash(hash);
    QVERIFY(client->hasLowID());
    f.env->logIn(client->serverAddress(), client->serverPort(), SrvTcpFlag::LowIdHolePunch);
    m_clientList->addClient(client);
    QVERIFY(theApp.isFirewalled());

    // without the hub: no route
    QVERIFY(!client->tryToConnect());
    QCOMPARE(client->connectingState(), ConnectingState::None);

    theApp.natRendezvous = f.hub.get();
    const auto restore = qScopeGuard([] { theApp.natRendezvous = nullptr; });
    QVERIFY(client->tryToConnect());
    QCOMPARE(client->connectingState(), ConnectingState::NatRendezvous);
    QCOMPARE(f.env->tcp.size(), size_t{1});
    QCOMPARE(f.env->tcp[0].opcode, uint8{OP_LOWID_HOLEPUNCH_REQUEST});
    QCOMPARE(peekUInt32(f.env->tcp[0].payload.constData()), 77u);
    QVERIFY(f.hub->attempts().front()->client == client);

    m_clientList->removeClient(client);
    delete client;
}

// A LowID source published an IPv6 that turned out firewalled: the failed v6 dial
// must not kill the source but fall back to its LowID route.
void tst_CallbackAndQueueRank::natRendezvous_followsFailedIPv6Dial()
{
    natt::test::HubFixture f;
    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("v6fallback.bin"));
    partFile->setFileSize(EMFileSize(1024 * 1024));
    partFile->setFileHash(m_fileHash.data());
    QVERIFY(partFile->createPartFile(m_tmpDir->filePath(QStringLiteral("temp"))));

    auto* client = new UpDownClient(4662, 77, htonl(0x5DB8D822), 4661, nullptr, false);
    uint8 hash[16];
    std::memset(hash, 0x32, 16);
    client->setUserHash(hash);
    client->setReqFile(partFile);
    const Address v6 = Address::fromString(QStringLiteral("2001:db8::5"));
    client->setUserIPv6(v6);
    client->setOpenIPv6(true);
    client->setConnectAddress(v6);
    client->setDownloadState(DownloadState::Connecting);
    client->setConnectingState(ConnectingState::DirectTCP);
    f.env->logIn(client->serverAddress(), client->serverPort(), SrvTcpFlag::LowIdHolePunch);
    m_clientList->addClient(client);
    theApp.natRendezvous = f.hub.get();
    const auto restore = qScopeGuard([] { theApp.natRendezvous = nullptr; });

    client->disconnected(QStringLiteral("Connection refused"));
    QVERIFY(!client->openIPv6());
    QVERIFY(client->connectAddress().isNull());
    QCOMPARE(client->reqFile(), partFile);
    QTRY_COMPARE(client->connectingState(), ConnectingState::NatRendezvous);
    QCOMPARE(f.env->tcp.size(), size_t{1});

    // a second failed v6 dial cannot happen: the route is gone
    client->disconnected(QStringLiteral("timeout"));
    QVERIFY(client->connectAddress().isNull());

    m_clientList->removeClient(client);
    client->setReqFile(nullptr);
    delete partFile;
    delete client;
}

QTEST_MAIN(tst_CallbackAndQueueRank)
#include "tst_CallbackAndQueueRank.moc"
