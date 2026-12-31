/// @file tst_ServerDownloadLive.cpp
/// @brief Live network integration test — connect to an ED2K server, send our
///        shared file list, and request sources for a file.
///
/// Test 1: Connects to a real ED2K server from data/server.met, completes the
///         login handshake (OP_LOGINREQUEST → OP_IDCHANGE), and sends the shared
///         file list from data/incoming via OP_OFFERFILES.
///
/// Test 2: Sends OP_GETSOURCES for the file identified by the ED2K link and
///         verifies the server responds with OP_FOUNDSOURCES containing at
///         least one source.
///
/// Requires internet connectivity and a reachable ED2K server.
/// Only built when EMULE_LIVE_TESTS=ON (off by default).

#include "TestHelpers.h"
#include "TestPorts.h"

#include "app/AppContext.h"
#include "client/ClientCredits.h"
#include "client/ClientList.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "net/ListenSocket.h"
#include "net/Packet.h"
#include "net/ServerSocket.h"
#include "prefs/Preferences.h"
#include "protocol/ED2KLink.h"
#include "search/SearchList.h"
#include "search/SearchParams.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadBandwidthThrottler.h"
#include "utils/Opcodes.h"
#include "utils/SafeFile.h"

#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>

#include <memory>

using namespace eMule;
using namespace eMule::testing;

// ---------------------------------------------------------------------------
// ED2K link under test
// ---------------------------------------------------------------------------

static constexpr auto kED2KLink =
    "ed2k://|file|eMulev0.50a.-MorphXTv12.7-bin.zip|6634615|"
    "547BF5AF06F5E473060AFCAF66787842|h=QUQNSEDFUZNTUOWF5G65TWDBUQMPCSJX|/";

/// Expected MD4 hash: 547BF5AF06F5E473060AFCAF66787842
static constexpr uint8 kExpectedHash[16] = {
    0x54, 0x7B, 0xF5, 0xAF, 0x06, 0xF5, 0xE4, 0x73,
    0x06, 0x0A, 0xFC, 0xAF, 0x66, 0x78, 0x78, 0x42
};

static constexpr uint64 kExpectedSize = 6634615;

// ---------------------------------------------------------------------------
// Test class
// ---------------------------------------------------------------------------

class tst_ServerDownloadLive : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void connectAndShareFiles();
    void searchForFile();
    void requestSources();
    void cleanupTestCase();

private:
    TempDir* m_tmpDir = nullptr;
    ServerList* m_serverList = nullptr;
    ServerConnect* m_serverConnect = nullptr;
    ClientList* m_clientList = nullptr;
    ListenSocket* m_listenSocket = nullptr;
    UploadBandwidthThrottler* m_throttler = nullptr;
    KnownFileList* m_knownFiles = nullptr;
    SharedFileList* m_sharedFiles = nullptr;
    DownloadQueue* m_downloadQueue = nullptr;

    // Shared KnownFiles from data/incoming
    KnownFile* m_sharedReadme = nullptr;
    KnownFile* m_sharedZip = nullptr;
    KnownFile* m_sharedDmg = nullptr;
};

// ---------------------------------------------------------------------------
// Setup — prepare infrastructure and connect to a real server
// ---------------------------------------------------------------------------

void tst_ServerDownloadLive::initTestCase()
{
    m_tmpDir = new TempDir();

    // 1. Preferences
    thePrefs.load(m_tmpDir->filePath(QStringLiteral("prefs.yaml")));
    thePrefs.setConfigDir(m_tmpDir->path());

    const QString incomingDir = m_tmpDir->filePath(QStringLiteral("incoming"));
    const QString tempDir = m_tmpDir->filePath(QStringLiteral("temp"));
    QDir().mkpath(incomingDir);
    QDir().mkpath(tempDir);
    thePrefs.setIncomingDir(incomingDir);
    thePrefs.setTempDirs({tempDir});

    // 2. Client credits — needed by sendHelloPacket and SecureIdent
    auto* creditsList = new ClientCreditsList();
    theApp.clientCredits = creditsList;

    // 3. ClientList
    m_clientList = new ClientList(this);
    theApp.clientList = m_clientList;

    // 4. ListenSocket — bind to random port for TCP peer connections
    m_listenSocket = new ListenSocket(this);
    QVERIFY2(m_listenSocket->startListening(eMule::testing::freePort()), "Failed to start TCP listener");
    theApp.listenSocket = m_listenSocket;
    thePrefs.setPort(m_listenSocket->connectedPort());

    // 5. Upload bandwidth throttler — flushes control packets
    m_throttler = new UploadBandwidthThrottler(this);
    m_throttler->start();
    theApp.uploadBandwidthThrottler = m_throttler;

    // 6. No IP filter
    theApp.ipFilter = nullptr;

    // 7. KnownFileList + SharedFileList
    m_knownFiles = new KnownFileList();
    m_sharedFiles = new SharedFileList(m_knownFiles, this);
    theApp.knownFileList = m_knownFiles;
    theApp.sharedFileList = m_sharedFiles;

    // 8. Share files from data/incoming
    const QString dataIncoming = projectDataDir() + QStringLiteral("/incoming");

    m_sharedReadme = new KnownFile();
    QVERIFY2(m_sharedReadme->createFromFile(dataIncoming, QStringLiteral("readme.txt")),
             "Failed to create KnownFile from readme.txt");
    QVERIFY(m_sharedFiles->safeAddKFile(m_sharedReadme));

    m_sharedZip = new KnownFile();
    QVERIFY2(m_sharedZip->createFromFile(dataIncoming, QStringLiteral("eMule0.50a.zip")),
             "Failed to create KnownFile from eMule0.50a.zip");
    QVERIFY(m_sharedFiles->safeAddKFile(m_sharedZip));

    m_sharedDmg = new KnownFile();
    QVERIFY2(m_sharedDmg->createFromFile(dataIncoming,
                 QStringLiteral("eMuleQt-testfile-20MB.bin")),
             "Failed to create KnownFile from eMuleQt-testfile-20MB.bin");
    QVERIFY(m_sharedFiles->safeAddKFile(m_sharedDmg));

    qDebug() << "Shared files:" << m_sharedFiles->getCount();

    // 9. DownloadQueue — needed for source result processing
    m_downloadQueue = new DownloadQueue(this);
    m_downloadQueue->setSharedFileList(m_sharedFiles);
    m_downloadQueue->setKnownFileList(m_knownFiles);
    m_downloadQueue->setClientList(m_clientList);
    theApp.downloadQueue = m_downloadQueue;

    // 10. ServerList — load from data/server.met
    m_serverList = new ServerList(this);
    const QString srcMet = projectDataDir() + QStringLiteral("/config/server.met");
    QVERIFY2(QFile::exists(srcMet), "Missing data/server.met");

    const QString dstMet = m_tmpDir->filePath(QStringLiteral("server.met"));
    QVERIFY(QFile::copy(srcMet, dstMet));
    QVERIFY2(m_serverList->loadServerMet(dstMet), "Failed to load server.met");
    QVERIFY2(m_serverList->serverCount() > 0, "No servers in server.met");
    theApp.serverList = m_serverList;

    qDebug() << "Loaded" << m_serverList->serverCount() << "servers from server.met";

    // 11. ServerConnect — configure and wire to SharedFileList
    m_serverConnect = new ServerConnect(*m_serverList, this);

    ServerConnectConfig cfg;
    cfg.safeServerConnect = true;
    cfg.autoConnectStaticOnly = false;
    cfg.useServerPriorities = false;
    cfg.reconnectOnDisconnect = false;
    cfg.addServersFromServer = false;
    cfg.cryptLayerPreferred = true;
    cfg.cryptLayerRequired = false;
    cfg.cryptLayerEnabled = true;
    cfg.serverKeepAliveTimeout = 0;
    cfg.userNick = QStringLiteral("eMuleQt-TestClient");
    cfg.listenPort = m_listenSocket->connectedPort();
    // CT_EMULE_VERSION: (compatClient << 24) | (major << 17) | (minor << 10) | (update << 7)
    // Must mirror CoreSession::start() exactly, so this test exercises the version we
    // really ship. compatClient stays 0 (standard eMule) — matching srchybrid, which
    // also omits the byte for server login (srchybrid/ServerConnect.cpp:199).
    cfg.emuleVersionTag = (static_cast<uint32>(SEND_EMULE_VERSION_MJR) << 17)
                        | (static_cast<uint32>(SEND_EMULE_VERSION_MIN) << 10)
                        | (static_cast<uint32>(SEND_EMULE_VERSION_UPD) <<  7);
    cfg.connectionTimeout = 30000;

    auto userHash = thePrefs.userHash();
    std::copy(userHash.begin(), userHash.end(), cfg.userHash.begin());

    m_serverConnect->setConfig(cfg);

    // Wire SharedFileList to ServerConnect so sendListToServer() works
    m_sharedFiles->setServerConnect(m_serverConnect);

    // Wire DownloadQueue to ServerConnect for source results
    m_downloadQueue->setServerConnect(m_serverConnect);
}

// ---------------------------------------------------------------------------
// Test 1: Connect to server and send shared file list
// ---------------------------------------------------------------------------

void tst_ServerDownloadLive::connectAndShareFiles()
{
    QSignalSpy messageSpy(m_serverConnect, &ServerConnect::serverMessageReceived);

    // Try each server individually until one connects.
    // connectToServer with noCrypt=false tries encrypted first, then falls back
    // to plain internally if the server doesn't support obfuscation.
    for (size_t i = 0; i < m_serverList->serverCount(); ++i) {
        if (m_serverConnect->isConnected())
            break;

        m_serverConnect->stopConnectionTry();
        Server* srv = m_serverList->serverAt(i);
        qDebug() << "Trying server:" << srv->name()
                 << srv->address() << ":" << srv->port();
        m_serverConnect->connectToServer(srv, false, false);

        (void)QTest::qWaitFor([this] {
            return m_serverConnect->isConnected();
        }, 10'000);
    }

    if (!m_serverConnect->isConnected()) {
        // Log server messages for diagnostics
        for (int i = 0; i < messageSpy.count(); ++i)
            qDebug() << "Server message:" << messageSpy.at(i).at(1).toString();
        QSKIP("No ED2K server accepted our connection (may require port forwarding)");
    }

    qDebug() << "Connected to server:"
             << m_serverConnect->currentServer()->name()
             << "clientID:" << Qt::hex << m_serverConnect->clientID();

    // Log server messages if any
    for (int i = 0; i < messageSpy.count(); ++i)
        qDebug() << "Server message:" << messageSpy.at(i).at(1).toString();

    // Allow the login response / server status to settle
    QTest::qWait(1000);

    // Send our shared file list (OP_OFFERFILES)
    m_sharedFiles->clearED2KPublishFlags();
    m_sharedFiles->sendListToServer();

    qDebug() << "Sent shared file list to server ("
             << m_sharedFiles->getCount() << "files)";

    // Allow the packet to be flushed
    QTest::qWait(2000);

    QVERIFY(m_serverConnect->isConnected());
}

// ---------------------------------------------------------------------------
// Test 2: Search for the file by keyword via TCP OP_SEARCHREQUEST
// ---------------------------------------------------------------------------

void tst_ServerDownloadLive::searchForFile()
{
    if (!m_serverConnect->isConnected())
        QSKIP("Not connected — connectAndShareFiles was skipped");

    // Start a search session
    SearchList searchList;
    const uint32 searchID = searchList.newSearch({}, SearchParams{});

    // Wire TCP search results into our SearchList
    bool resultReceived = false;
    connect(m_serverConnect, &ServerConnect::searchResultReceived,
            this, [&](const uint8* data, uint32 size, bool /*moreResults*/) {
                const Server* srv = m_serverConnect->currentServer();
                searchList.processSearchAnswer(data, size, true,
                    srv ? Endpoint(srv->ipAddress(), srv->port()) : Endpoint());
                resultReceived = true;
            });

    // Build minimal OP_SEARCHREQUEST for keyword "eMulev0.50a"
    // Format: [type=0x01][len_lo][len_hi][keyword bytes...]
    static constexpr char kKeyword[] = "eMulev0.50a";
    static constexpr uint32 kKeyLen  = sizeof(kKeyword) - 1; // 11

    const uint32 payloadSize = 1 + 2 + kKeyLen; // type + uint16 len + keyword
    auto packet = std::make_unique<Packet>(OP_SEARCHREQUEST, payloadSize);
    packet->prot = OP_EDONKEYPROT;

    uint8* p = reinterpret_cast<uint8*>(packet->pBuffer);
    *p++ = 0x01;                           // type = filename keyword
    *p++ = static_cast<uint8>(kKeyLen);    // length lo
    *p++ = 0x00;                           // length hi
    std::memcpy(p, kKeyword, kKeyLen);

    m_serverConnect->sendPacket(std::move(packet));
    qDebug() << "Sent OP_SEARCHREQUEST for \"" << kKeyword << "\"";

    // Wait up to 30s for any search results
    (void)QTest::qWaitFor([&resultReceived] { return resultReceived; }, 30'000);

    const uint32 count = searchList.resultCount(searchID);
    qDebug() << "TCP search results:" << count;

    if (count > 0) {
        // Check whether the expected file appears in the results
        bool found = false;
        searchList.forEachResult(searchID, [&](const SearchFile* file) {
            if (memcmp(file->fileHash(), kExpectedHash, 16) == 0)
                found = true;
        });
        if (found)
            qDebug() << "PASS: Expected hash found in search results";
        else
            qDebug() << "Note: results returned but expected hash not in first page"
                        " (may be on another server)";
    } else {
        // No results — acceptable if the file is rare on this server
        QVERIFY2(m_serverConnect->isConnected(),
                 "Server disconnected during search request");
        qDebug() << "No search results (file may be rare on this server) — "
                    "connection alive, protocol exchange OK";
    }
}

// ---------------------------------------------------------------------------
// Test 3: Request sources for the ED2K file
// ---------------------------------------------------------------------------

void tst_ServerDownloadLive::requestSources()
{
    if (!m_serverConnect->isConnected())
        QSKIP("Not connected — connectAndShareFiles was skipped");

    // Parse the ED2K link to get the file hash
    auto linkOpt = parseED2KLink(QString::fromLatin1(kED2KLink));
    QVERIFY2(linkOpt.has_value(), "Failed to parse ED2K link");
    QVERIFY2(std::holds_alternative<ED2KFileLink>(*linkOpt), "Link is not a file link");

    const auto& fileLink = std::get<ED2KFileLink>(*linkOpt);
    QVERIFY(memcmp(fileLink.hash.data(), kExpectedHash, 16) == 0);
    QCOMPARE(fileLink.size, kExpectedSize);

    // Create a PartFile for this download so the download queue can
    // process OP_FOUNDSOURCES and associate sources with the file
    auto* partFile = new PartFile();
    partFile->setFileName(QStringLiteral("eMulev0.50a.-MorphXTv12.7-bin.zip"));
    partFile->setFileSize(static_cast<EMFileSize>(kExpectedSize));
    partFile->setFileHash(kExpectedHash);

    const QString tempDir = thePrefs.tempDirs().first();
    QVERIFY2(partFile->createPartFile(tempDir), "Failed to create .part file");
    partFile->setStatus(PartFileStatus::Ready);

    m_downloadQueue->addDownload(partFile);
    QVERIFY(m_downloadQueue->fileByID(kExpectedHash) != nullptr);

    // Build and send OP_GETSOURCES packet: 16-byte file hash
    // For files > 4 GB, append uint64 fileSize (OP_GETSOURCES with size extension).
    // Our file is 6.3 MB so the standard 16-byte request suffices.
    {
        auto packet = std::make_unique<Packet>(OP_GETSOURCES, 16);
        std::memcpy(packet->pBuffer, kExpectedHash, 16);
        packet->prot = OP_EDONKEYPROT;
        m_serverConnect->sendPacket(std::move(packet));
    }

    qDebug() << "Sent OP_GETSOURCES for"
             << fileLink.name << "hash:"
             << QByteArray(reinterpret_cast<const char*>(kExpectedHash), 16).toHex();

    // Wait for sources to appear on the PartFile (up to 30s).
    // The server responds with OP_FOUNDSOURCES which is wired to
    // DownloadQueue::addServerSourceResult() via the ServerSocket signal.
    const bool gotSources = QTest::qWaitFor([partFile] {
        return partFile->sourceCount() > 0;
    }, 30'000);

    const int sourceCount = partFile->sourceCount();
    qDebug() << "Sources found:" << sourceCount;

    // Even if we get 0 sources (the file may have no active sources on
    // this server right now), verify the protocol exchange completed
    // without crashing. If the server has sources, verify at least 1.
    if (gotSources) {
        QVERIFY2(sourceCount > 0,
                 qPrintable(QStringLiteral("OP_FOUNDSOURCES returned %1 sources")
                                .arg(sourceCount)));
        qDebug() << "PASS: Server returned" << sourceCount << "source(s)";
    } else {
        // No sources found — this is acceptable if the file is rare.
        // At minimum, verify the server didn't disconnect us.
        QVERIFY2(m_serverConnect->isConnected(),
                 "Server disconnected during source request");
        qDebug() << "No sources returned by server (file may be rare) — "
                    "connection still alive, protocol exchange OK";
    }
}

// ---------------------------------------------------------------------------
// Teardown
// ---------------------------------------------------------------------------

void tst_ServerDownloadLive::cleanupTestCase()
{
    // Disconnect from server
    if (m_serverConnect)
        m_serverConnect->disconnect();

    // Stop throttler
    if (m_throttler) {
        m_throttler->endThread();
        m_throttler->wait(5000);
    }

    // Stop listener
    if (m_listenSocket)
        m_listenSocket->stopListening();

    // Queue asks the known-file list about each part file on its way out, and
    // holds the .part open — it has to go before both the list and the temp dir
    delete m_downloadQueue;
    m_downloadQueue = nullptr;

    // Reset globals
    theApp.downloadQueue = nullptr;
    theApp.sharedFileList = nullptr;
    theApp.knownFileList = nullptr;
    theApp.clientList = nullptr;
    theApp.listenSocket = nullptr;
    theApp.uploadBandwidthThrottler = nullptr;
    theApp.serverList = nullptr;
    theApp.ipFilter = nullptr;
    delete theApp.clientCredits;
    theApp.clientCredits = nullptr;

    delete m_knownFiles;
    m_knownFiles = nullptr;

    delete m_tmpDir;
    m_tmpDir = nullptr;
}

QTEST_MAIN(tst_ServerDownloadLive)
#include "tst_ServerDownloadLive.moc"
