/// @file tst_Ed3kSession.cpp
/// @brief The ed3k node of the daemon (src/ed3k): key file, two nodes on loopback, state.

#include "Ed3kHttp.h"
#include "Ed3kSession.h"
#include "Ed3kStore.h"

#include <QDeadlineTimer>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QUdpSocket>

using namespace eMule::ed3k;
using eMule::UdpSocketSet;

class tst_Ed3kSession : public QObject {
    Q_OBJECT

private slots:
    void keyFileCreatedOnceAndReused();
    void twoNodesFindEachOther();
    void sharedSocketCarriesBothProtocols();
    void openProofOnlyOnTheSharedSocket();
    void peerFilterDropsBothWays();
    void derivedUserHashIsTheNodes();
    void staleDerivedUserHashDerivedAgain();
    void stateSavedOnStopAndLoaded();
    void brokenKadStoreDoesNotStopTheStart();
    void kadStoreWrittenAfterAStop();
    void brokenKeyFileIsNotReplaced();
    void httpAnswersFromLiteralAddress_data();
    void httpAnswersFromLiteralAddress();
    void httpResolvesNameAndAsksFirst();
    void httpAnonReportsGoOnlyThroughTheReportProxy();
    void httpProgressCountsBodyBytesAsTheyCome();
    void rpcUrlRule();
    void rpcCancelDropsTheCall();
    void rpcPostedToTheConfiguredEndpoint();
    void rpcWithoutEndpointFails();
    void trafficCountedAcrossRestart();
    void limitsKeptAcrossRestart();
    void roomGatewayServesAcrossRestart();
    void serverIndexNode_dialledOnlyWithAutoConnect();
    void serverIndexNode_pickedByUser();
    void declineListParsed();
    void declineListPrefixes();
    void declineFileReadAtStartAndOnChange();
    void declinedChangedAfterApply();
    void declineUrlCacheMerged();

private:
    static Ed3kSettings loopback(const QString& dir);
    /// As loopback(), an index node: a client holds no other as one (§11)
    static Ed3kSettings indexNode(const QString& dir);
    /// A and B on 127.0.0.1; A bootstraps from B. true: A has B as a contact.
    static bool connectPair(Ed3kSession& a, Ed3kSession& b);
};

void tst_Ed3kSession::keyFileCreatedOnceAndReused()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Ed3kSession s;
    QSignalSpy status(&s, &Ed3kSession::statusChanged);
    QVERIFY(s.start(loopback(dir.path())));
    QVERIFY(s.isRunning());
    QVERIFY(s.udpPort() != 0);
    QVERIFY(status.count() >= 1);
    const QString id = s.nodeIdHex();
    QCOMPARE(id.size(), 32);

    const QString keyPath = QDir(stateDir(dir.path())).filePath(QStringLiteral("node.key"));
    QFile key(keyPath);
    QVERIFY(key.open(QIODevice::ReadOnly));
    const QByteArray first = key.readAll();
    key.close();
    QCOMPARE(first.size(), 32);
#ifdef Q_OS_UNIX
    const auto perms = key.permissions();
    QVERIFY(perms.testFlag(QFileDevice::ReadOwner));
    QVERIFY(!(perms & (QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup
                       | QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther)));
#endif
    s.stop();
    QVERIFY(!s.isRunning());
    QCOMPARE(s.udpPort(), std::uint16_t(0));

    // second start: the same key, the same node
    QVERIFY(s.start(loopback(dir.path())));
    QCOMPARE(s.nodeIdHex(), id);
    s.stop();
    QVERIFY(key.open(QIODevice::ReadOnly));
    QCOMPARE(key.readAll(), first);
}

void tst_Ed3kSession::twoNodesFindEachOther()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    QVERIFY(a.nodeIdHex() != b.nodeIdHex());
    QVERIFY(connectPair(a, b));
    // B learnt A from its lookups too
    QTRY_VERIFY_WITH_TIMEOUT(b.contactCount() > 0, 20000);
}

// §14.1: A runs on a socket it does not own, as on the eD2K UDP port. Its owner hands over
// what is not plain eD2K; A takes the ed3k datagrams and leaves the rest
void tst_Ed3kSession::sharedSocketCarriesBothProtocols()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    UdpSocketSet shared(QStringLiteral("eD2K UDP"));
    QVERIFY(shared.bindTo({QHostAddress(QHostAddress::LocalHost)}, 0));
    Ed3kSession a, b;
    int ed2k = 0;
    int notOurs = 0;
    QObject::connect(&shared, &UdpSocketSet::readyRead, &shared, [&] {
        while (shared.hasPendingDatagrams()) {
            const QNetworkDatagram d = shared.receiveDatagram();
            const QByteArray data = d.data();
            const auto first = data.isEmpty() ? std::uint8_t(0) : static_cast<std::uint8_t>(data.at(0));
            if (first == 0xE3 || first == 0xC5)
                ++ed2k;   // plain eD2K: never offered
            else if (!a.offerDatagram(d))
                ++notOurs;
        }
    });
    Ed3kSettings sa = loopback(da.path());
    sa.udpPort = shared.localPort();
    sa.sharedSocket = &shared;
    QVERIFY(a.start(sa));
    QCOMPARE(a.udpPort(), shared.localPort());
    QVERIFY(b.start(loopback(db.path())));
    QVERIFY(connectPair(a, b));
    QTRY_VERIFY_WITH_TIMEOUT(b.contactCount() > 0, 20000);

    // eD2K's datagrams on the same port stay eD2K's
    QUdpSocket peer;
    QVERIFY(peer.bind(QHostAddress::LocalHost, 0));
    peer.writeDatagram(QByteArray("\xC5\x90hello", 7), QHostAddress::LocalHost, shared.localPort());
    peer.writeDatagram(QByteArray(32, '\x5A'), QHostAddress::LocalHost, shared.localPort());   // obfuscated-looking
    QTRY_COMPARE_WITH_TIMEOUT(ed2k, 1, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(notOurs, 1, 5000);

    // stop leaves the socket to its owner
    a.stop();
    QVERIFY(shared.isBound());
    b.stop();
}

// eD2K Kad's open port counts for ed3k on eD2K's socket only, and goes with it
void tst_Ed3kSession::openProofOnlyOnTheSharedSocket()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    UdpSocketSet shared(QStringLiteral("eD2K UDP"));
    QVERIFY(shared.bindTo({QHostAddress(QHostAddress::LocalHost)}, 0));
    Ed3kSession a, own;
    bool open = true;
    QList<quint16> asked;
    a.setOpenProof([&](const QHostAddress& ip, quint16 port) {
        asked.append(port);
        return open && ip == QHostAddress(QHostAddress::LocalHost);
    });
    bool ownAsked = false;
    own.setOpenProof([&ownAsked](const QHostAddress&, quint16) { return ownAsked = true; });
    Ed3kSettings sa = loopback(da.path());
    sa.forceOpen = false;
    sa.udpPort = shared.localPort();
    sa.sharedSocket = &shared;
    QVERIFY(a.start(sa));
    Ed3kSettings so = loopback(db.path());
    so.forceOpen = false;
    QVERIFY(own.start(so));
    // loopback is adopted at creation, without the event a reported endpoint comes with
    for (Ed3kSession* s : {&a, &own}) {
        s->post([&](::ed3k::Engine& e, ::ed3k::Now now) {
            QVERIFY(e.setLocalAddr(now, 4, std::nullopt).has_value());
            QVERIFY(e.setLocalAddr(now, 4, ::ed3k::Address::v4(127, 0, 0, 1, s->udpPort())).has_value());
        });
    }
    QTRY_VERIFY(!a.status().endpoint4.isEmpty() && !own.status().endpoint4.isEmpty());
    QVERIFY(!a.status().router);
    QTRY_VERIFY_WITH_TIMEOUT(a.status().router, 12000);
    QCOMPARE(a.status().class4, 1u);
    QCOMPARE(asked.constFirst(), shared.localPort());
    QVERIFY(!own.status().router && !ownAsked);
    open = false;
    QTRY_VERIFY_WITH_TIMEOUT(!a.status().router, 12000);
    a.stop();
    own.stop();
}

// #177: the app's IP filter on ed3k: nothing from or to a filtered address
void tst_Ed3kSession::peerFilterDropsBothWays()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    bool blockLoopback = true;
    const auto filter = [&blockLoopback](const QHostAddress& addr) { return blockLoopback && addr.isLoopback(); };
    b.setPeerFilter(filter);
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    const auto bId = b.nodeId();
    QVERIFY(bId.has_value());
    const ::ed3k::Node bNode{*bId, ::ed3k::Address::v4(127, 0, 0, 1, b.udpPort())};
    a.post([&](::ed3k::Engine& e, ::ed3k::Now now) { QVERIFY(e.bootstrap(now, std::span<const ::ed3k::Node>{&bNode, 1})); });
    // B drops A's datagrams: A learns nobody
    QTRY_VERIFY_WITH_TIMEOUT(b.filteredDatagrams() > 0, 5000);
    QTest::qWait(1500);
    QCOMPARE(a.contactCount(), std::uint64_t(0));
    QCOMPARE(b.contactCount(), std::uint64_t(0));

    // A filtering: its own sends to B stay home
    a.setPeerFilter(filter);
    b.setPeerFilter({});
    a.post([&](::ed3k::Engine& e, ::ed3k::Now now) { QVERIFY(e.bootstrap(now, std::span<const ::ed3k::Node>{&bNode, 1})); });
    QTRY_VERIFY_WITH_TIMEOUT(a.filteredDatagrams() > 0, 5000);
    QCOMPARE(b.contactCount(), std::uint64_t(0));

    // a filter change takes effect at once
    blockLoopback = false;
    QVERIFY(connectPair(a, b));
    a.stop();
    b.stop();
}

// §14.2: the user hash a new config gets is the one of this node's ID
void tst_Ed3kSession::derivedUserHashIsTheNodes()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto hash = derivedUserHash(dir.path());   // creates node.key
    QVERIFY(hash.has_value());
    QCOMPARE((*hash)[5], std::uint8_t(14));
    QCOMPARE((*hash)[14], std::uint8_t(111));
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    const auto id = s.nodeId();
    QVERIFY(id.has_value());
    QCOMPARE(*hash, ::ed3k::userHash(*id));
    const auto hint = ::ed3k::userHashHint(*hash);
    QVERIFY(hint.has_value());
    QVERIFY(std::equal(hint->begin(), hint->end(), id->bytes.begin()));
    s.stop();
}

// a derived hash of a lost / replaced node.key is derived again; a random one stays
void tst_Ed3kSession::staleDerivedUserHashDerivedAgain()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const auto mine = derivedUserHash(dir.path());
    QVERIFY(mine.has_value());
    QVERIFY(!staleDerivedUserHash(dir.path(), *mine).has_value());

    // another node's hash: what is left after node.key was replaced
    QTemporaryDir other;
    QVERIFY(other.isValid());
    const auto old = derivedUserHash(other.path());
    QVERIFY(old.has_value() && *old != *mine);
    const auto fresh = staleDerivedUserHash(dir.path(), *old);
    QVERIFY(fresh.has_value());
    QCOMPARE(*fresh, *mine);

    // legacy random hash (no §14.2 marker): kept
    std::array<std::uint8_t, 16> legacy{};
    legacy.fill(0x42);
    QVERIFY(!staleDerivedUserHash(dir.path(), legacy).has_value());
}

void tst_Ed3kSession::stateSavedOnStopAndLoaded()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    const QString kad = QDir(stateDir(da.path())).filePath(QStringLiteral("kad.dat"));
    Ed3kSession b;
    QVERIFY(b.start(loopback(db.path())));
    {
        Ed3kSession a;
        QVERIFY(a.start(loopback(da.path())));
        QVERIFY(connectPair(a, b));
        // kad.dat is written only with contacts (saveState): B is in the table after its Hello
        QTRY_VERIFY_WITH_TIMEOUT(a.contactCount() > 0, 10000);
        a.stop();
        // written in the background (writeBlobLater)
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo(kad).size() > 0, 5000);
    }
    // no bootstrap call this time: B comes back from kad.dat (loaded before any datagram)
    Ed3kSession again;
    QVERIFY(again.start(loopback(da.path())));
    QTRY_VERIFY_WITH_TIMEOUT(again.contactCount() > 0, 20000);
    again.stop();
    b.stop();
}

// kadstore.dat is read on a worker during start(): a blob that does not parse is dropped
void tst_Ed3kSession::brokenKadStoreDoesNotStopTheStart()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QDir().mkpath(stateDir(dir.path())));
    QFile store(QDir(stateDir(dir.path())).filePath(QStringLiteral("kadstore.dat")));
    QVERIFY(store.open(QIODevice::WriteOnly));
    store.write(QByteArray(4096, '\x5a'));
    store.close();

    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    QVERIFY(s.isRunning());
    s.stop();
    // started again with no file left behind by a broken one: still fine
    Ed3kSession again;
    QVERIFY(again.start(loopback(dir.path())));
    again.stop();
}

// stop() leaves kadstore.dat to a worker: a start right after it, more stops, and the
// destructor wait for it where they must
void tst_Ed3kSession::kadStoreWrittenAfterAStop()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString store = QDir(stateDir(dir.path())).filePath(QStringLiteral("kadstore.dat"));
    {
        Ed3kSession s;
        for (int i = 0; i < 3; ++i) {
            QVERIFY(s.start(loopback(dir.path())));
            QVERIFY(s.isRunning());
            s.stop();
            QVERIFY(!s.isRunning());
        }
    }
    QVERIFY(QFileInfo(store).size() > 0);   // on disk once the session is gone
}

void tst_Ed3kSession::brokenKeyFileIsNotReplaced()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QDir().mkpath(stateDir(dir.path())));
    const QString keyPath = QDir(stateDir(dir.path())).filePath(QStringLiteral("node.key"));
    QFile key(keyPath);
    QVERIFY(key.open(QIODevice::WriteOnly));
    key.write("short");
    key.close();

    Ed3kSession s;
    QVERIFY(!s.start(loopback(dir.path())));
    QVERIFY(!s.isRunning());
    QVERIFY(key.open(QIODevice::ReadOnly));
    QCOMPARE(key.readAll(), QByteArray("short"));
}

void tst_Ed3kSession::httpAnswersFromLiteralAddress_data()
{
    QTest::addColumn<QByteArray>("response");
    QTest::addColumn<quint64>("maxLen");
    QTest::addColumn<bool>("answered");
    QTest::addColumn<int>("status");
    QTest::addColumn<QByteArray>("body");
    QTest::newRow("length") << QByteArray("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello") << quint64(100)
                            << true << 200 << QByteArray("hello");
    QTest::newRow("chunked") << QByteArray("HTTP/1.1 206 Partial\r\nTransfer-Encoding: chunked\r\n\r\n"
                                           "3\r\nabc\r\n2;x=1\r\nde\r\n0\r\n\r\n")
                             << quint64(100) << true << 206 << QByteArray("abcde");
    QTest::newRow("redirect as it came") << QByteArray("HTTP/1.1 302 Found\r\nLocation: https://x.example/\r\n"
                                                       "Content-Length: 0\r\n\r\n")
                                         << quint64(100) << true << 302 << QByteArray();
    QTest::newRow("too long") << QByteArray("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello") << quint64(4)
                              << false << 0 << QByteArray();
    QTest::newRow("cut off") << QByteArray("HTTP/1.1 200 OK\r\nContent-Length: 50\r\n\r\nhello") << quint64(100)
                             << false << 0 << QByteArray();
}

void tst_Ed3kSession::httpAnswersFromLiteralAddress()
{
    QFETCH(QByteArray, response);
    QFETCH(quint64, maxLen);
    QFETCH(bool, answered);
    QFETCH(int, status);
    QFETCH(QByteArray, body);

    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    QByteArray request;
    connect(&server, &QTcpServer::newConnection, &server, [&] {
        QTcpSocket* c = server.nextPendingConnection();
        connect(c, &QTcpSocket::readyRead, c, [&, c] {
            request += c->readAll();
            if (request.contains("\r\n\r\n")) {
                c->write(response);
                c->disconnectFromHost();
            }
        });
    });

    int answers = 0, failures = 0, gotStatus = 0;
    QByteArray gotBody;
    Ed3kHttp http({[](std::uint64_t, const ::ed3k::Address&) { return false; }, [](std::uint64_t) {},
                   [&](std::uint64_t id, std::uint16_t st, const QByteArray&, const QByteArray& b) {
                       QCOMPARE(id, std::uint64_t(7));
                       ++answers;
                       gotStatus = st;
                       gotBody = b;
                   },
                   [&](std::uint64_t) { ++failures; }},
                  QStringLiteral("eMuleQt/test"));
    ::ed3k::event::HttpRequest req{};
    req.id = 7;
    req.method = ED3K_HTTP_GET;
    req.url = "http://seed.example:" + std::to_string(server.serverPort()) + "/nodes?x=1";
    req.addr = ::ed3k::Address::v4(127, 0, 0, 1, server.serverPort());
    req.port = server.serverPort();
    req.headers = "Accept-Encoding: identity\r\n";
    req.maxLen = maxLen;
    req.timeoutS = 10;
    http.start(req);
    QTRY_VERIFY_WITH_TIMEOUT(answers + failures > 0, 5000);
    QCOMPARE(answers, answered ? 1 : 0);
    QCOMPARE(failures, answered ? 0 : 1);
    if (answered) {
        QCOMPARE(gotStatus, status);
        QCOMPARE(gotBody, body);
    }
    // the core's headers as given, the name of the URL as Host, no cookies
    QVERIFY(request.startsWith("GET /nodes?x=1 HTTP/1.1\r\n"));
    QVERIFY(request.contains("Host: seed.example:"));
    QVERIFY(request.contains("Accept-Encoding: identity\r\n"));
    QVERIFY(request.contains("User-Agent: eMuleQt/test\r\n"));
    QVERIFY(!request.contains("Cookie"));
    QCOMPARE(http.pending(), std::size_t(0));
}

void tst_Ed3kSession::httpResolvesNameAndAsksFirst()
{
    // a name: every address is offered first; Denied ends the request without a connection
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    int asked = 0, failures = 0, answers = 0;
    ::ed3k::Address offered;
    Ed3kHttp http({[&](std::uint64_t, const ::ed3k::Address& a) {
                       ++asked;
                       offered = a;
                       return false;
                   },
                   [](std::uint64_t) {}, [&](std::uint64_t, std::uint16_t, const QByteArray&, const QByteArray&) { ++answers; },
                   [&](std::uint64_t) { ++failures; }},
                  QStringLiteral("eMuleQt/test"));
    ::ed3k::event::HttpRequest req{};
    req.id = 9;
    req.method = ED3K_HTTP_GET;
    req.url = "http://localhost:" + std::to_string(server.serverPort()) + "/";
    req.port = server.serverPort();
    req.maxLen = 100;
    req.timeoutS = 10;
    http.start(req);
    QTRY_VERIFY_WITH_TIMEOUT(asked > 0, 5000);
    QCOMPARE(asked, 1);   // not the next address of the name
    QCOMPARE(offered.port, server.serverPort());
    QTest::qWait(100);
    QVERIFY(!server.hasPendingConnections());
    QCOMPARE(answers + failures, 0);   // over: IoCancel follows from the core
    QCOMPARE(http.pending(), std::size_t(0));
}

// subscription.md §5.3: a share report of the anonymous key only through the report proxy;
// none set: failed, never direct (a loopback target is not bypassed either)
void tst_Ed3kSession::httpAnonReportsGoOnlyThroughTheReportProxy()
{
    QTcpServer target, proxy;
    QVERIFY(target.listen(QHostAddress::LocalHost));
    QVERIFY(proxy.listen(QHostAddress::LocalHost));
    QByteArray proxied;
    connect(&proxy, &QTcpServer::newConnection, this, [&] {
        QTcpSocket* c = proxy.nextPendingConnection();
        connect(c, &QTcpSocket::readyRead, c, [&, c] { proxied += c->readAll(); });
    });
    int failures = 0, answers = 0;
    Ed3kHttp http({[](std::uint64_t, const ::ed3k::Address&) { return true; }, [](std::uint64_t) {},
                   [&](std::uint64_t, std::uint16_t, const QByteArray&, const QByteArray&) { ++answers; },
                   [&](std::uint64_t) { ++failures; }},
                  QStringLiteral("eMuleQt/test"));
    ::ed3k::event::HttpRequest req{};
    req.id = 11;
    req.method = ED3K_HTTP_POST;
    req.url = "http://report.example:" + std::to_string(target.serverPort()) + "/report";
    req.addr = ::ed3k::Address::v4(127, 0, 0, 1, target.serverPort());
    req.port = target.serverPort();
    req.maxLen = 100;
    req.timeoutS = 5;
    req.via = ED3K_HTTP_VIA_ANON_REPORT_PROXY;
    // no report proxy: failed at once, nothing sent
    http.start(req);
    QCOMPARE(failures, 1);
    QCOMPARE(http.pending(), std::size_t(0));
    // an unknown route: failed too
    req.id = 12;
    req.via = 7;
    http.start(req);
    QCOMPARE(failures, 2);
    // through the report proxy alone, though the normal proxy is direct and the target local
    http.setReportProxy(QNetworkProxy(QNetworkProxy::HttpProxy, QStringLiteral("127.0.0.1"), proxy.serverPort()));
    req.id = 13;
    req.via = ED3K_HTTP_VIA_ANON_REPORT_PROXY;
    http.start(req);
    QTRY_VERIFY_WITH_TIMEOUT(proxied.contains("CONNECT 127.0.0.1:"), 5000);
    QVERIFY(!target.hasPendingConnections());
    http.clear();
}

// the live rate of an HTTP source: body bytes reported as they arrive, all of them before
// the answer, never the headers
void tst_Ed3kSession::httpProgressCountsBodyBytesAsTheyCome()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    QTcpSocket* peer = nullptr;
    connect(&server, &QTcpServer::newConnection, this, [&] { peer = server.nextPendingConnection(); });
    std::uint64_t progressed = 0;
    std::uint64_t atAnswer = 0;
    QByteArray body;
    Ed3kHttp::Answers answers{[](std::uint64_t, const ::ed3k::Address&) { return true; }, [](std::uint64_t) {},
                              [&](std::uint64_t, std::uint16_t, const QByteArray&, const QByteArray& b) {
                                  atAnswer = progressed;
                                  body = b;
                              },
                              [](std::uint64_t) {}};
    answers.progress = [&](std::uint64_t id, std::uint64_t bytes) {
        QCOMPARE(id, std::uint64_t(21));
        progressed += bytes;
    };
    Ed3kHttp http(answers, QStringLiteral("eMuleQt/test"));
    ::ed3k::event::HttpRequest req{};
    req.id = 21;
    req.method = ED3K_HTTP_GET;
    req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/f";
    req.addr = ::ed3k::Address::v4(127, 0, 0, 1, server.serverPort());
    req.port = server.serverPort();
    req.maxLen = 1 << 20;
    req.timeoutS = 10;
    http.start(req);
    QTRY_VERIFY_WITH_TIMEOUT(peer != nullptr, 5000);
    const QByteArray first(3000, 'a');
    const QByteArray second(5000, 'b');
    peer->write("HTTP/1.1 206 Partial Content\r\nContent-Length: 8000\r\n\r\n" + first);
    QTRY_COMPARE_WITH_TIMEOUT(progressed, std::uint64_t(first.size()), 5000);   // before the rest is there
    QVERIFY(body.isEmpty());
    peer->write(second);
    QTRY_COMPARE_WITH_TIMEOUT(body.size(), qsizetype(8000), 5000);
    QCOMPARE(atAnswer, std::uint64_t(8000));
    QCOMPARE(progressed, std::uint64_t(8000));
}

void tst_Ed3kSession::rpcUrlRule()
{
    QVERIFY(Ed3kHttp::rpcUrlUsable(QStringLiteral("https://rpc.example/v1")));
    QVERIFY(Ed3kHttp::rpcUrlUsable(QStringLiteral("http://127.0.0.1:8545")));
    QVERIFY(Ed3kHttp::rpcUrlUsable(QStringLiteral("http://[::1]:8545/")));
    QVERIFY(Ed3kHttp::rpcUrlUsable(QStringLiteral("http://localhost:8545")));
    // plain http only to this machine; no credentials in the URL
    QVERIFY(!Ed3kHttp::rpcUrlUsable(QStringLiteral("http://rpc.example/")));
    QVERIFY(!Ed3kHttp::rpcUrlUsable(QStringLiteral("http://10.0.0.1:8545/")));
    QVERIFY(!Ed3kHttp::rpcUrlUsable(QStringLiteral("https://user:pw@rpc.example/")));
    QVERIFY(!Ed3kHttp::rpcUrlUsable(QStringLiteral("ftp://rpc.example/")));
    QVERIFY(!Ed3kHttp::rpcUrlUsable(QString()));
}

void tst_Ed3kSession::rpcCancelDropsTheCall()
{
    // IoCancel of an RPC id: dropped, no answer either way
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    int answers = 0, failures = 0;
    Ed3kHttp::Answers answers_{[](std::uint64_t, const ::ed3k::Address&) { return false; }, [](std::uint64_t) {},
                               [](std::uint64_t, std::uint16_t, const QByteArray&, const QByteArray&) {},
                               [](std::uint64_t) {}};
    answers_.rpcAnswer = [&](std::uint64_t, const QByteArray&) { ++answers; };
    answers_.rpcFailed = [&](std::uint64_t) { ++failures; };
    Ed3kHttp http(answers_, QStringLiteral("eMuleQt/test"));
    http.startRpc(5, QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort()), "{}");
    QCOMPARE(http.pending(), std::size_t(1));
    http.cancel(5);
    QCOMPARE(http.pending(), std::size_t(0));
    QTest::qWait(200);
    QCOMPARE(answers + failures, 0);
    // a URL the rule refuses: failed at once
    http.startRpc(6, QStringLiteral("http://rpc.example/"), "{}");
    QCOMPARE(failures, 1);
}

void tst_Ed3kSession::rpcPostedToTheConfiguredEndpoint()
{
    // a JSON-RPC node on loopback: the eth_chainId answer is taken (the eth_call follows),
    // a 500 fails the read
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost));
    QList<QByteArray> requests;
    connect(&server, &QTcpServer::newConnection, &server, [&] {
        QTcpSocket* c = server.nextPendingConnection();
        auto buf = std::make_shared<QByteArray>();
        connect(c, &QTcpSocket::readyRead, c, [&, c, buf] {
            *buf += c->readAll();
            const qsizetype end = buf->indexOf("\r\n\r\n");
            if (end < 0)
                return;
            const qsizetype lenAt = buf->indexOf("Content-Length: ");
            const qsizetype len = lenAt < 0 ? 0 : buf->mid(lenAt + 16, buf->indexOf("\r\n", lenAt) - lenAt - 16).toLongLong();
            if (buf->size() < end + 4 + len)
                return;
            requests << *buf;
            const QJsonObject call = QJsonDocument::fromJson(buf->mid(end + 4, len)).object();
            QByteArray reply;
            if (call.value(QStringLiteral("method")).toString() == QStringLiteral("eth_chainId")) {
                const QByteArray body = QJsonDocument(QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                                                  {QStringLiteral("id"), call.value(QStringLiteral("id"))},
                                                                  {QStringLiteral("result"), QStringLiteral("0x1")}})
                                            .toJson(QJsonDocument::Compact);
                reply = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
                        + QByteArray::number(body.size()) + "\r\n\r\n" + body;
            } else if (call.value(QStringLiteral("method")).toString() == QStringLiteral("eth_getBlockByNumber")) {
                const QByteArray body = QJsonDocument(QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                                                  {QStringLiteral("id"), call.value(QStringLiteral("id"))},
                                                                  {QStringLiteral("result"), QJsonObject{{QStringLiteral("number"), QStringLiteral("0x10")}}}})
                                            .toJson(QJsonDocument::Compact);
                reply = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
                        + QByteArray::number(body.size()) + "\r\n\r\n" + body;
            } else {
                reply = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n\r\n";
            }
            c->write(reply);
            c->disconnectFromHost();
        });
    });

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Ed3kSettings settings = loopback(dir.path());
    settings.chaintubeRpc = {QStringLiteral("http://127.0.0.1:%1/rpc").arg(server.serverPort())};
    Ed3kSession s;
    QVERIFY(s.start(settings));
    int failed = 0;
    connect(&s, &Ed3kSession::eventPolled, &s, [&](const ::ed3k::Event& ev, bool*) {
        if (std::holds_alternative<::ed3k::event::ChainFailed>(ev))
            ++failed;
    });
    bool ok = false;
    s.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
        ::ed3k::Engine::ChainAddress content{}, comment{}, vote{};
        content.fill(0x11);
        comment.fill(0x22);
        vote.fill(0x33);
        ok = e.chainConfigure(1, content, comment, vote, 1).has_value() && e.chainRead(now, ED3K_CHAIN_CONTENT, 7).has_value();
    });
    QVERIFY(ok);
    QTRY_VERIFY_WITH_TIMEOUT(requests.size() >= 3, 10000);
    const QByteArray& first = requests.at(0);
    QVERIFY(first.startsWith("POST /rpc HTTP/1.1\r\n"));
    QVERIFY(first.contains("Content-Type: application/json\r\n"));
    QVERIFY(first.contains("eth_chainId"));
    QVERIFY(requests.at(1).contains("eth_getBlockByNumber"));
    QVERIFY(requests.at(2).contains("eth_call"));   // the answer was taken
    QTRY_COMPARE_WITH_TIMEOUT(failed, 1, 10000);
    s.stop();
}

void tst_Ed3kSession::rpcWithoutEndpointFails()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));   // no endpoints
    int failed = 0;
    connect(&s, &Ed3kSession::eventPolled, &s, [&](const ::ed3k::Event& ev, bool*) {
        if (std::holds_alternative<::ed3k::event::ChainFailed>(ev))
            ++failed;
    });
    s.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
        ::ed3k::Engine::ChainAddress a{};
        a.fill(0x11);
        (void)e.chainConfigure(1, a, a, a, 1);
        (void)e.chainRead(now, ED3K_CHAIN_CONTENT, 7);
    });
    QTRY_COMPARE_WITH_TIMEOUT(failed, 1, 5000);
    s.stop();
}

void tst_Ed3kSession::trafficCountedAcrossRestart()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QCOMPARE(a.traffic().sent, std::uint64_t(0));
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    QVERIFY(connectPair(a, b));
    const Ed3kTraffic t = a.traffic();
    QVERIFY(t.sent > 0);
    QVERIFY(t.recv > 0);
    // no file moved: node traffic only, the rates show no transfer (status bar Down)
    QCOMPARE(t.recvFile, std::uint64_t(0));
    QCOMPARE(t.sentFile, std::uint64_t(0));
    const Ed3kStatus st = a.status();
    QVERIFY(st.running);
    QCOMPARE(st.udpPort, a.udpPort());
    QCOMPARE(st.nodeId, a.nodeIdHex());
    QVERIFY(st.contacts > 0);
    // the counts of a stopped engine stay
    a.stop();
    QVERIFY(a.traffic().sent >= t.sent);
    QVERIFY(!a.status().running);
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(a.traffic().sent >= t.sent);
    a.stop();
    b.stop();
}

void tst_Ed3kSession::limitsKeptAcrossRestart()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Ed3kSession s;
    s.setLimits(1000, 64 * 1024);   // below the 16 KiB/s floor: raised when applied
    QVERIFY(s.start(loopback(dir.path())));
    QCOMPARE(s.limits().up, std::uint64_t(1000));
    QCOMPARE(s.limits().down, std::uint64_t(64 * 1024));
    s.setLimits(0, 0);
    QCOMPARE(s.limits().up, std::uint64_t(0));
    s.stop();
}

// gateway.md: off by default; on, a thin client is taken and its room is held over a restart
// of the node; off again drops the accounts and their file
void tst_Ed3kSession::roomGatewayServesAcrossRestart()
{
    namespace e = ::ed3k::event;
    QTemporaryDir dg, dp;
    QVERIFY(dg.isValid() && dp.isValid());
    Ed3kSession gw, phone;
    int ready = 0, down = 0;
    std::uint32_t asked = 0;   // puzzle bits
    connect(&phone, &Ed3kSession::eventPolled, this, [&](const PolledEvent& p, bool*) {
        const ::ed3k::Event& ev = p;
        if (std::holds_alternative<e::GwReady>(ev))
            ++ready;
        else if (std::holds_alternative<e::GwDown>(ev))
            ++down;
        else if (const auto* z = std::get_if<e::GwPuzzle>(&ev))
            asked = z->bits;
    });
    Ed3kSettings gs = loopback(dg.path());
    gs.idleS = 1;
    Ed3kSettings ps = loopback(dp.path());
    ps.idleS = 1;
    QVERIFY(gw.start(gs));
    QVERIFY(phone.start(ps));
    const auto dial = [&] {
        const ::ed3k::Source at{*gw.nodeId(), false, ::ed3k::Address::v4(127, 0, 0, 1, gw.udpPort()), std::nullopt, {}};
        const bool ok = phone.engine()->gwConnect(phone.now(), at).has_value();
        phone.pump();
        return ok;
    };
    // redialled as the app does: a connection still open has the Hello of before the switch
    const auto reach = [&](int want) {
        const QDeadlineTimer until(30000);
        while (ready < want && !until.hasExpired()) {
            if (!dial())
                return false;
            (void)QTest::qWaitFor([&] { return ready >= want; }, 3000);
        }
        return ready >= want;
    };
    const QString file = QDir(stateDir(dg.path())).filePath(QStringLiteral("gateway.dat"));

    // off: no gateway answers
    QVERIFY(!gw.servesRooms());
    QVERIFY(dial());
    QTRY_VERIFY_WITH_TIMEOUT(down > 0, 20000);
    QCOMPARE(ready, 0);

    // on, live: a new account owes the puzzle
    gw.setRoomGateway(true, 12);
    QVERIFY(gw.servesRooms());
    for (const QDeadlineTimer until(30000); !asked && !until.hasExpired();) {
        QVERIFY(dial());
        (void)QTest::qWaitFor([&] { return asked != 0; }, 3000);
    }
    QCOMPARE(asked, 12u);
    QCOMPARE(ready, 0);
    // none any more: taken at once
    gw.setRoomGateway(true, 0);
    QVERIFY(gw.servesRooms());
    QVERIFY(reach(1));

    // the phone holds a public room there
    ::ed3k::Key32 ownerSeed{}, roomSeed{}, owner{}, member{};
    ownerSeed.fill(0x11);
    roomSeed.fill(0x5b);
    owner.fill(0x72);
    member.fill(0x73);
    ::ed3k::Config oc;
    oc.seed = ownerSeed;
    auto maker = ::ed3k::Engine::create(oc, ::ed3k::Now::system());
    QVERIFY(maker.has_value());
    const auto made = maker->roomCreate(::ed3k::Now::system(), roomSeed, owner, "owner", std::as_bytes(std::span("gw", 2)), 0, "Room");
    QVERIFY(made.has_value());
    const auto link = made->link.text();
    QVERIFY(phone.engine()->gwHold(phone.now(), std::string_view(link.data(), link.size()), member, "phone").has_value());
    phone.pump();
    // was the account written with its room: the blob grows by the room
    const auto held = [&] {
        const auto blob = gw.engine()->stateGet(gw.now(), ::ed3k::State::Gateway);
        return blob ? blob->bytes().size() : std::size_t(0);
    };
    QTRY_VERIFY_WITH_TIMEOUT(held() > 200, 20000);
    const std::size_t before = held();

    // the node restarts (the pref unchanged): the account and its room are back
    gw.stop();
    QVERIFY(QFile::exists(file));
    QVERIFY(!gw.servesRooms());
    QVERIFY(gw.start(gs));
    QVERIFY(gw.servesRooms());
    QCOMPARE(held(), before);
    // a harder puzzle: the account stays and owes none
    gw.setRoomGateway(true, 16);
    QCOMPARE(held(), before);
    asked = 0;
    QVERIFY(reach(ready + 1));
    QCOMPARE(asked, 0u);

    // off: dropped, file and all; no gateway any more
    gw.setRoomGateway(false, 16);
    QVERIFY(!gw.servesRooms());
    QTRY_VERIFY(!QFile::exists(file));
    gw.stop();
    QVERIFY(!QFile::exists(file));
}

// the server list's "Connect to ed3k": one index node at a time, whatever the pref says
void tst_Ed3kSession::serverIndexNode_pickedByUser()
{
    QTemporaryDir dirA, dirB, dirC;
    QVERIFY(dirA.isValid() && dirB.isValid() && dirC.isValid());
    Ed3kSession a, b, c;
    QVERIFY(b.start(indexNode(dirB.path())));
    QVERIFY(c.start(indexNode(dirC.path())));
    const auto linkOf = [](const Ed3kSession& s) {
        return QStringLiteral("ed3k:node?id=%1&ep=127.0.0.1:%2").arg(s.nodeIdHex().toLower()).arg(s.udpPort());
    };
    const auto onlyConnectedTo = [&a](const Ed3kSession& s) {
        const auto links = a.status().indexLinks;
        return links.size() == 1 && links.front().state == 2   // ED3K_INDEX_CONNECTED
            && links.front().nodeId.toLower() == s.nodeIdHex().toLower();
    };
    const QString linkB = linkOf(b), linkC = linkOf(c);
    QVERIFY(!a.connectIndexLink(linkB));   // not running
    QVERIFY(a.start(loopback(dirA.path())));
    QVERIFY(!a.connectIndexLink(QStringLiteral("ed3k:node?id=zz")));

    // auto connect off: dialled all the same; another pick replaces it
    QVERIFY(!a.autoIndexNodes());
    QVERIFY(a.connectIndexLink(linkB));
    QTRY_VERIFY_WITH_TIMEOUT(onlyConnectedTo(b), 15000);
    QVERIFY(a.connectIndexLink(linkC));
    QTRY_VERIFY_WITH_TIMEOUT(onlyConnectedTo(c), 15000);

    // a new eD2K server's own: only noted while auto connect is off, else it takes over
    QVERIFY(a.addIndexLink(linkB));
    QTest::qWait(300);
    QVERIFY(onlyConnectedTo(c));
    a.setAutoIndexNodes(true);
    QTRY_VERIFY_WITH_TIMEOUT(onlyConnectedTo(b), 15000);

    // a pick over the server's own, kept across a restart
    QVERIFY(a.connectIndexLink(linkC));
    QTRY_VERIFY_WITH_TIMEOUT(onlyConnectedTo(c), 15000);
    a.setAutoIndexNodes(false);
    a.stop();
    QVERIFY(a.start(loopback(dirA.path())));
    QTRY_VERIFY_WITH_TIMEOUT(onlyConnectedTo(c), 15000);

    // the row's Disconnect
    QVERIFY(a.removeIndexLink(linkC));
    QVERIFY(a.status().indexLinks.isEmpty());
    a.stop();
    b.stop();
    c.stop();
}

// pref ed3kAutoIndexNode: a server's ST_ED3K node is kept while off, dialled once on; off
// again keeps the connection; the server's Disconnect drops it without a restart
void tst_Ed3kSession::serverIndexNode_dialledOnlyWithAutoConnect()
{
    QTemporaryDir dirA, dirB;
    QVERIFY(dirA.isValid() && dirB.isValid());
    Ed3kSession a, b;
    QVERIFY(b.start(indexNode(dirB.path())));
    QVERIFY(a.start(loopback(dirA.path())));
    const QString link = QStringLiteral("ed3k:node?id=%1&ep=127.0.0.1:%2").arg(b.nodeIdHex().toLower()).arg(b.udpPort());
    const auto connectedToB = [&] {
        const auto links = a.status().indexLinks;
        return links.size() == 1 && links.front().state == 2;   // ED3K_INDEX_CONNECTED
    };

    QVERIFY(!a.autoIndexNodes());
    QVERIFY(a.addIndexLink(link));
    QTest::qWait(300);
    QVERIFY(a.status().indexLinks.isEmpty());

    a.setAutoIndexNodes(true);
    QTRY_COMPARE_WITH_TIMEOUT(a.status().indexLinks.size(), 1, 5000);
    QCOMPARE(a.status().indexLinks.front().nodeId.toLower(), b.nodeIdHex().toLower());
    QVERIFY(a.status().indexLinks.front().current);
    QTRY_VERIFY_WITH_TIMEOUT(connectedToB(), 15000);

    // off again: no restart, the connection stays
    const quint16 port = a.udpPort();
    a.setAutoIndexNodes(false);
    QTest::qWait(500);
    QVERIFY(a.isRunning());
    QCOMPARE(a.udpPort(), port);
    QVERIFY(connectedToB());

    // the server's Disconnect: dropped and closed, the node keeps running
    QVERIFY(a.removeIndexLink(link));
    QVERIFY(a.status().indexLinks.isEmpty());
    QVERIFY(a.isRunning());
    QCOMPARE(a.udpPort(), port);
    QVERIFY(!a.removeIndexLink(QStringLiteral("ed3k:node?id=zz")));
    // the server names it again at its next login: dialled again (auto connect on)
    a.setAutoIndexNodes(true);
    QVERIFY(a.addIndexLink(link));
    QTRY_VERIFY_WITH_TIMEOUT(connectedToB(), 15000);

    // kept across a restart, applied again at start
    a.stop();
    QVERIFY(a.start(loopback(dirA.path())));
    QTRY_COMPARE_WITH_TIMEOUT(a.status().indexLinks.size(), 1, 5000);

    // off: kept, not handed to the next engine
    a.setAutoIndexNodes(false);
    a.stop();
    QVERIFY(a.start(loopback(dirA.path())));
    QTest::qWait(300);
    QVERIFY(a.status().indexLinks.isEmpty());
    a.stop();
    b.stop();
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void tst_Ed3kSession::declineListParsed()
{
    const QString hex = QStringLiteral("00112233445566778899AABBCCDDEEFF00112233445566778899aabbccddeeff");
    const DeclineList l = parseDeclineList(QStringLiteral("# comment\n\n%1\r\n  some words  \nzz%2\n").arg(hex, hex.mid(2)));
    QCOMPARE(l.roots.size(), std::size_t(1));
    QCOMPARE(l.roots.front().bytes[0], std::uint8_t(0x00));
    QCOMPARE(l.roots.front().bytes[31], std::uint8_t(0xff));
    // not hex: a keyword like any other line
    QCOMPARE(l.keywords, QStringList({QStringLiteral("some words"), QStringLiteral("zz") + hex.mid(2)}));
    QVERIFY(parseDeclineList(QStringLiteral("# only\n")).isEmpty());
}

void tst_Ed3kSession::declineListPrefixes()
{
    const QString md4 = QStringLiteral("0123456789abcdef0123456789ABCDEF");
    const QString key(64, u'b');
    const DeclineList l = parseDeclineList(QStringLiteral("ed2k:%1\n"
                                                          "ED2K://|file|some.name.avi|1234|%1|h=ABC|/\n"
                                                          "key:%2\n"
                                                          "kind:note\nKIND: Alias\nkind:7\n"
                                                          "kind:0\nkind:bogus\ned2k:12\nkey:zz\ned2k://|server|1.2.3.4|4661|/\n"
                                                          "%2\n"
                                                          "plain words\n")
                                               .arg(md4, key));
    QCOMPARE(l.ed2k.size(), std::size_t(2));
    QCOMPARE(l.ed2k[0], l.ed2k[1]);
    QCOMPARE(l.ed2k[0][0], std::uint8_t(0x01));
    QCOMPARE(l.ed2k[0][15], std::uint8_t(0xef));
    QCOMPARE(l.keys.size(), std::size_t(1));
    QCOMPARE(l.keys[0][31], std::uint8_t(0xbb));
    QCOMPARE(l.kinds, (std::vector<std::uint32_t>{3, 13, 7}));
    // a bad prefixed value: skipped, never a keyword
    QCOMPARE(l.invalid.size(), 5);
    QCOMPARE(l.roots.size(), std::size_t(1));
    QCOMPARE(l.keywords, QStringList{QStringLiteral("plain words")});
    QVERIFY(l.listsEd2k(QByteArray::fromHex(md4.toLatin1())));
    QVERIFY(!l.listsEd2k(QByteArray(16, '\0')));
    QVERIFY(l.listsFile(l.roots.front()));
    QCOMPARE(declineKindOf(QStringLiteral("claim")), std::optional<std::uint32_t>(15));
    QVERIFY(!declineKindOf(QStringLiteral("none")));
    // to the engine as they are
    const auto ffi = l.toFfi();
    QCOMPARE(ffi.ed2k.size(), std::size_t(2));
    QCOMPARE(ffi.keywords, (std::vector<std::string>{"plain words"}));
}

void tst_Ed3kSession::declineFileReadAtStartAndOnChange()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QDir().mkpath(stateDir(dir.path())));
    const QString path = QDir(stateDir(dir.path())).filePath(QString::fromLatin1(kDeclineFile));
    const auto write = [&](const QByteArray& text) {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(text);
    };
    write(QByteArrayLiteral("sleep\n"));
    Ed3kSession s;
    QVERIFY(s.start(loopback(dir.path())));
    QCOMPARE(s.declined().keywords, QStringList{QStringLiteral("sleep")});
    write(QByteArrayLiteral("sleep\nrain\n") + QByteArray(64, 'a') + '\n');
    QTRY_COMPARE_WITH_TIMEOUT(s.declined().roots.size(), std::size_t(1), 10000);
    QCOMPARE(s.declined().keywords.size(), 2);
    // every list to the engine (kadDeclineLists); a reload at once
    write(QByteArrayLiteral("sleep\nrain\n") + QByteArray(64, 'a') + "\ned2k:" + QByteArray(32, 'c') + "\nkey:" + QByteArray(64, 'd')
          + "\nkind:NOTE\n");
    s.reloadDeclineFile();
    QCOMPARE(s.declined().ed2k.size(), std::size_t(1));
    QCOMPARE(s.declined().keys.size(), std::size_t(1));
    QCOMPARE(s.declined().kinds, std::vector<std::uint32_t>{3});
    // file gone: the list stays; an API list over no file
    QFile::remove(path);
    QTest::qWait(300);
    QCOMPARE(s.declined().keywords.size(), 2);
    s.setDeclined(DeclineList{.keywords = {QStringLiteral("quiet")}});
    QCOMPARE(s.declined().keywords, QStringList{QStringLiteral("quiet")});
    QVERIFY(s.isRunning());
    s.stop();
    // stopped: kept for the next start, no engine call
    s.setDeclined({});
}

// a list change goes to the engine, then declinedChanged; the same list again: no signal
void tst_Ed3kSession::declinedChangedAfterApply()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Ed3kSession s;
    QSignalSpy changed(&s, &Ed3kSession::declinedChanged);
    QVERIFY(s.start(loopback(dir.path())));
    QCOMPARE(changed.count(), 0);   // nothing listed
    DeclineList l;
    l.roots.push_back(::ed3k::Root{});
    l.roots.front().bytes[0] = 7;
    s.setDeclined(l);
    QCOMPARE(changed.count(), 1);
    QVERIFY(s.declined().listsRoot(l.roots.front()));
    s.setDeclined(l);
    QCOMPARE(changed.count(), 1);
    // the MD4 → root hook: its roots added for the engine, the user's list as it is
    ::ed3k::Root known{};
    known.bytes[0] = 9;
    s.setDeclineRootsOf([known](const DeclineList& list) {
        return list.ed2k.empty() ? std::vector<::ed3k::Root>{} : std::vector<::ed3k::Root>{known};
    });
    l.ed2k.push_back(::ed3k::Ed2kHash{});
    s.setDeclined(l);
    QCOMPARE(changed.count(), 2);
    QVERIFY(s.declined().listsRoot(known));
    QVERIFY(!s.ownDeclined().listsRoot(known));
    s.stop();
}

// a URL list's cache (decline-url-<n>.txt with its URL on the first line) is merged; one of
// another URL is not; a failed fetch keeps the cache
void tst_Ed3kSession::declineUrlCacheMerged()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString state = stateDir(dir.path());
    QVERIFY(QDir().mkpath(state));
    // not http(s): the fetch fails at once (no network in the test)
    const QString url = QStringLiteral("ftp://127.0.0.1/list.txt");
    const auto cache = [&](int n, const QString& forUrl, const QByteArray& body) {
        QFile f(QDir(state).filePath(Ed3kDeclineUrls::cacheName(n)));
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("# url: " + forUrl.toUtf8() + '\n' + body);
    };
    cache(0, url, QByteArrayLiteral("thunder\n") + QByteArray(64, 'b') + '\n');
    cache(1, QStringLiteral("ftp://127.0.0.1/other.txt"), QByteArrayLiteral("hail\n"));
    {
        QFile f(QDir(state).filePath(QString::fromLatin1(kDeclineFile)));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("sleep\n");
    }
    Ed3kSession s;
    s.setDeclineUrls({url, QStringLiteral("ftp://127.0.0.1/list2.txt")});
    QSignalSpy changed(&s, &Ed3kSession::declinedChanged);
    QVERIFY(s.start(loopback(dir.path())));
    QCOMPARE(s.declined().keywords, (QStringList{QStringLiteral("sleep"), QStringLiteral("thunder")}));
    QCOMPARE(s.declined().roots.size(), std::size_t(1));
    QCOMPARE(s.ownDeclined().keywords, QStringList{QStringLiteral("sleep")});
    QCOMPARE(s.declineUrls().status().size(), std::size_t(2));
    QCOMPARE(s.declineUrls().status().at(0).entries, 2);
    QVERIFY(s.declineUrls().status().at(0).fetchedAt > 0);
    QCOMPARE(s.declineUrls().status().at(1).fetchedAt, qint64(0));
    // the fetch fails: logged, the cache stays in use
    QTRY_VERIFY_WITH_TIMEOUT(!s.declineUrls().status().at(0).error.isEmpty(), 10000);
    QVERIFY(s.declined().keywords.contains(QStringLiteral("thunder")));
    // the URL taken out: its list leaves, joins and search are told
    const qsizetype before = changed.count();
    s.setDeclineUrls({});
    QCOMPARE(s.declined().keywords, QStringList{QStringLiteral("sleep")});
    QCOMPARE(changed.count(), before + 1);
    QVERIFY(!QFileInfo::exists(QDir(state).filePath(Ed3kDeclineUrls::cacheName(0))));
    s.stop();
}

Ed3kSettings tst_Ed3kSession::loopback(const QString& dir)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = 0;   // ephemeral
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");   // private addresses only in a named network
    s.forceOpen = true;
    return s;
}

Ed3kSettings tst_Ed3kSession::indexNode(const QString& dir)
{
    Ed3kSettings s = loopback(dir);
    s.indexNode = true;
    return s;
}

bool tst_Ed3kSession::connectPair(Ed3kSession& a, Ed3kSession& b)
{
    const auto bId = b.nodeId();
    if (!bId || !a.engine())
        return false;
    const ::ed3k::Node bNode{*bId, ::ed3k::Address::v4(127, 0, 0, 1, b.udpPort())};
    bool started = false;
    a.post([&](::ed3k::Engine& e, ::ed3k::Now now) {
        const auto n = e.bootstrap(now, std::span<const ::ed3k::Node>{&bNode, 1});
        started = n.has_value();
    });
    if (!started)
        return false;
    QDeadlineTimer deadline(20000);
    while (a.contactCount() == 0 && !deadline.hasExpired())
        QTest::qWait(50);
    return a.contactCount() > 0;
}

QTEST_GUILESS_MAIN(tst_Ed3kSession)
#include "tst_Ed3kSession.moc"
