/// @file tst_IpcStream.cpp
/// @brief StatStream / ReadStream / GetIpcIdentity (IpcStreamBridge): file bytes over IPC
/// for the qDonkey phone app.

#include "TestHelpers.h"

#include "Ed3kTunnelBridge.h"
#include "IndexerGrab.h"
#include "IpcClientHandler.h"
#include "IpcConnection.h"
#include "IpcServer.h"
#include "IpcStreamBridge.h"
#include "SingleTransfer.h"
#include "UsenetBridge.h"

#include "app/AppContext.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"
#include "queue/UsenetQueue.h"
#include "queue/UsenetQueueItem.h"
#include "UsenetSession.h"

#include <QCborMap>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QTest>

#include <cstring>
#include <memory>
#include <optional>
#include <vector>

using namespace eMule;
using Ipc::IpcMessage;
using Ipc::IpcMsgType;

class tst_IpcStream : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void statSharedFile();
    void readRanges();
    void readPastEnd();
    void unknownId();
    void finishedJobOfAnotherNetwork();
    void otherTypesNotHandled();
    void identityAnswers();
    void tunnelPeers();
    void requestBeforeHandshakeCloses();
    void tunnelClientsAreCappedPerNode();
    void loginFailuresCountPerTunnelNode();
    void tokenIsToldToALocalGuiOnly();
    void storedIndexerKeyStaysWithItsAddress();
    void storedServerPasswordStaysWithItsHost();
    void feedFileLinkIsAddedUnlessKnown();
    void playerPassesHolesWhileNobodySends();
    void newestPlayerSteers();

private:
    /// Runs one request, waits for its reply
    std::optional<IpcMessage> ask(IpcMessage msg);

    QTemporaryDir m_dir;
    KnownFileList* m_known = nullptr;
    SharedFileList* m_shared = nullptr;
    QByteArray m_content;
    QString m_hashHex;
};

void tst_IpcStream::initTestCase()
{
    QVERIFY(m_dir.isValid());
    thePrefs.load(m_dir.filePath(QStringLiteral("prefs.yaml")));
    thePrefs.setConfigDir(m_dir.path());

    m_content.resize(300 * 1024);
    for (qsizetype i = 0; i < m_content.size(); ++i)
        m_content[i] = static_cast<char>(i * 7 + 3);
    const QString path = m_dir.filePath(QStringLiteral("clip.bin"));
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(m_content), m_content.size());
    f.close();

    m_known = new KnownFileList();
    theApp.knownFileList = m_known;
    m_shared = new SharedFileList(m_known, this);
    theApp.sharedFileList = m_shared;

    uint8 hash[16];
    std::memset(hash, 0x5A, sizeof(hash));
    auto* kf = new KnownFile();
    kf->setFileHash(hash);
    kf->setFileName(QStringLiteral("clip.bin"));
    kf->setFileSize(static_cast<uint64>(m_content.size()));
    kf->setFilePath(path);
    QVERIFY(m_shared->safeAddKFile(kf));
    m_hashHex = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(hash), 16).toHex());
}

void tst_IpcStream::cleanupTestCase()
{
    theApp.sharedFileList = nullptr;
    theApp.knownFileList = nullptr;
}

std::optional<IpcMessage> tst_IpcStream::ask(IpcMessage msg)
{
    std::optional<IpcMessage> got;
    const bool handled = IpcStreamBridge::handleRequest(msg.withSeqId(7), this,
                                                        [&got](const IpcMessage& r) { got = r; });
    if (!handled)
        return std::nullopt;
    // QTRY_* returns void on failure: wait by hand
    QElapsedTimer clock;
    clock.start();
    while (!got && clock.elapsed() < 5000)
        QTest::qWait(10);
    return got;
}

void tst_IpcStream::statSharedFile()
{
    IpcMessage msg(IpcMsgType::StatStream);
    msg.append(m_hashHex);
    const auto r = ask(msg);
    QVERIFY(r);
    QCOMPARE(r->seqId(), 7);
    QVERIFY(r->fieldBool(0));
    const QCborMap m = r->fieldMap(1);
    QCOMPARE(m.value(QStringLiteral("name")).toString(), QStringLiteral("clip.bin"));
    QCOMPARE(m.value(QStringLiteral("size")).toInteger(), m_content.size());
    QVERIFY(m.value(QStringLiteral("complete")).toBool());
    QVERIFY(!m.value(QStringLiteral("seekable")).toBool());
}

void tst_IpcStream::readRanges()
{
    // a middle chunk, then one capped at kMaxChunk
    IpcMessage msg(IpcMsgType::ReadStream);
    msg.append(m_hashHex);
    msg.append(qint64(1000));
    msg.append(qint64(4096));
    auto r = ask(msg);
    QVERIFY(r && r->fieldBool(0));
    QCOMPARE(r->fieldMap(1).value(QStringLiteral("data")).toByteArray(), m_content.mid(1000, 4096));

    IpcMessage big(IpcMsgType::ReadStream);
    big.append(m_hashHex);
    big.append(qint64(0));
    big.append(qint64(64) * 1024 * 1024);
    r = ask(big);
    QVERIFY(r && r->fieldBool(0));
    // whole file is below the cap: all of it
    QCOMPARE(r->fieldMap(1).value(QStringLiteral("data")).toByteArray(), m_content);
}

void tst_IpcStream::readPastEnd()
{
    IpcMessage msg(IpcMsgType::ReadStream);
    msg.append(m_hashHex);
    msg.append(qint64(m_content.size() + 10));
    msg.append(qint64(100));
    const auto r = ask(msg);
    QVERIFY(r && r->fieldBool(0));
    QVERIFY(r->fieldMap(1).value(QStringLiteral("data")).toByteArray().isEmpty());
    QCOMPARE(r->fieldMap(1).value(QStringLiteral("size")).toInteger(), m_content.size());
}

void tst_IpcStream::unknownId()
{
    IpcMessage msg(IpcMsgType::StatStream);
    msg.append(QStringLiteral("00112233445566778899aabbccddeeff"));
    auto r = ask(msg);
    QVERIFY(r);
    QVERIFY(!r->fieldBool(0));
    QVERIFY(!r->fieldMap(1).value(QStringLiteral("error")).toString().isEmpty());

    IpcMessage bad(IpcMsgType::ReadStream);
    bad.append(QStringLiteral("nothex"));
    bad.append(qint64(0));
    bad.append(qint64(10));
    r = ask(bad);
    QVERIFY(r);
    QVERIFY(!r->fieldBool(0));
}

// "Show all downloads" on the phone: a finished job plays its largest file, also out of a folder
void tst_IpcStream::finishedJobOfAnotherNetwork()
{
    usenet::UsenetSession session;   // not started: nothing is fetched
    usenet::theUsenetSession = &session;
    const auto clear = qScopeGuard([] { usenet::theUsenetSession = nullptr; });
    QString error;
    const QString id = session.queue()->addNzb("<?xml version=\"1.0\"?><nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">"
                                               "<file poster=\"p\" date=\"1700000000\" subject=\"&quot;a.bin&quot; yEnc (1/1)\">"
                                               "<groups><group>a.b</group></groups><segments>"
                                               "<segment bytes=\"3500\" number=\"1\">m@x</segment></segments></file></nzb>",
                                               QStringLiteral("release"), error);
    QVERIFY2(!id.isEmpty(), qPrintable(error));
    const QString key = SingleTransfer::keyOf(QStringLiteral("usenet"), id);
    const auto stat = [&] {
        IpcMessage msg(IpcMsgType::StatStream);
        msg.append(key);
        return ask(msg);
    };
    const auto readable = [&] {
        return SingleTransfer::transferRow(QStringLiteral("usenet"), id, *SingleTransfer::find(key))
            .value(QStringLiteral("readable")).toBool();
    };
    QVERIFY(session.queue()->pauseItem(id));
    auto r = stat();
    QVERIFY(r && !r->fieldBool(0));   // not finished
    QVERIFY(!readable());

    const QString folder = m_dir.filePath(QStringLiteral("job/sub"));
    QVERIFY(QDir().mkpath(folder));
    const auto write = [](const QString& path, const QByteArray& bytes) {
        QFile f(path);
        return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
    };
    const QString note = m_dir.filePath(QStringLiteral("note.nfo"));
    QVERIFY(write(note, "abc") && write(folder + QStringLiteral("/movie.mkv"), "0123456789") && write(folder + QStringLiteral("/a.srt"), "12"));
    auto* item = const_cast<usenet::UsenetQueueItem*>(session.queue()->findItem(id));
    item->status = usenet::UsenetItemStatus::Complete;
    item->publishedPaths = {note, m_dir.filePath(QStringLiteral("job"))};
    QVERIFY(readable());
    r = stat();
    QVERIFY(r && r->fieldBool(0));
    QCOMPARE(r->fieldMap(1).value(QStringLiteral("name")).toString(), QStringLiteral("movie.mkv"));
    QCOMPARE(r->fieldMap(1).value(QStringLiteral("size")).toInteger(), 10);
    IpcMessage read(IpcMsgType::ReadStream);
    read.append(key);
    read.append(qint64(4));
    read.append(qint64(3));
    r = ask(read);
    QVERIFY(r && r->fieldBool(0));
    QCOMPARE(r->fieldMap(1).value(QStringLiteral("data")).toByteArray(), QByteArray("456"));
}

void tst_IpcStream::otherTypesNotHandled()
{
    QVERIFY(!ask(IpcMessage(IpcMsgType::GetStats)).has_value());
}

void tst_IpcStream::identityAnswers()
{
    // no DaemonApp here: no fingerprint, still an answer with the port
    const auto r = ask(IpcMessage(IpcMsgType::GetIpcIdentity));
    QVERIFY(r && r->fieldBool(0));
    QVERIFY(r->fieldMap(1).contains(QStringLiteral("fingerprint")));
    QCOMPARE(r->fieldMap(1).value(QStringLiteral("port")).toInteger(), qint64(thePrefs.ipcPort()));
    // no ed3k session: no tunnel, no pair secret even when asked
    IpcMessage pair(IpcMsgType::GetIpcIdentity);
    pair.append(true);
    const auto p = ask(pair);
    QVERIFY(p && p->fieldBool(0));
    QCOMPARE(p->fieldMap(1).value(QStringLiteral("tunnel")).toBool(), false);
    QVERIFY(!p->fieldMap(1).contains(QStringLiteral("pairSecret")));
}

void tst_IpcStream::tunnelPeers()
{
    const auto run = [](IpcMessage msg) {
        std::optional<IpcMessage> got;
        Ed3kTunnelBridge::handleRequest(msg.withSeqId(9), [&got](const IpcMessage& r) { got = r; });
        return got;
    };
    const QStringList before = thePrefs.ipcTunnelPeers();
    const QString node = QStringLiteral("7ad13509ac378770eb81860c95502159");
    IpcMessage reg(IpcMsgType::RegisterTunnelPeer);
    reg.append(node.toUpper());
    reg.append(QString());
    auto r = run(reg);
    QVERIFY(r && r->fieldBool(0));
    r = run(IpcMessage(IpcMsgType::GetTunnelPeers));
    QVERIFY(r && r->fieldBool(0));
    const QCborArray rows = r->fieldArray(1);
    QCOMPARE(rows.size(), before.size() + 1);
    QCOMPARE(rows.last().toMap().value(QStringLiteral("nodeId")).toString(), node);
    QCOMPARE(rows.last().toMap().value(QStringLiteral("name")).toString(), QStringLiteral("Phone 1"));
    // a bad ID is refused, a second register keeps one row
    IpcMessage bad(IpcMsgType::RegisterTunnelPeer);
    bad.append(QStringLiteral("xyz"));
    QVERIFY(!run(bad)->fieldBool(0));
    QVERIFY(run(reg)->fieldBool(0));
    QCOMPARE(run(IpcMessage(IpcMsgType::GetTunnelPeers))->fieldArray(1).size(), before.size() + 1);
    // the phone's node key with it (an ed3k friend then): kept in the pref, the name stays
    const QString key = QString(64, u'a');
    IpcMessage withKey(IpcMsgType::RegisterTunnelPeer);
    withKey.append(node);
    withKey.append(QString());
    withKey.append(key);
    QVERIFY(run(withKey)->fieldBool(0));
    QVERIFY(thePrefs.ipcTunnelPeers().contains(node + u'/' + key + QStringLiteral(" Phone 1")));
    // a later register without the key keeps it
    QVERIFY(run(reg)->fieldBool(0));
    QVERIFY(thePrefs.ipcTunnelPeers().contains(node + u'/' + key + QStringLiteral(" Phone 1")));
    r = run(IpcMessage(IpcMsgType::GetTunnelPeers));
    QCOMPARE(r->fieldArray(1).last().toMap().value(QStringLiteral("nodeId")).toString(), node);
    IpcMessage rm(IpcMsgType::RemoveTunnelPeer);
    rm.append(node);
    QVERIFY(Ed3kTunnelBridge::isPeer(QByteArray::fromHex(node.toLatin1())));
    QVERIFY(!Ed3kTunnelBridge::isPeer(QByteArray(16, 'x')));
    QVERIFY(run(rm)->fieldBool(0));
    QVERIFY(!run(rm)->fieldBool(0));
    QCOMPARE(thePrefs.ipcTunnelPeers(), before);
    QVERIFY(!Ed3kTunnelBridge::isPeer(QByteArray::fromHex(node.toLatin1())));
    // the proof: HMAC-SHA256(secret, "qdonkey-pair" || node ID), RFC 4231-style check of the shape
    const QByteArray proof = Ed3kTunnelBridge::pairProof(QByteArray(16, 'k'), QByteArray::fromHex(node.toLatin1()));
    QCOMPARE(proof.size(), 32);
    QVERIFY(proof != Ed3kTunnelBridge::pairProof(QByteArray(16, 'j'), QByteArray::fromHex(node.toLatin1())));
}

namespace {

/// A client end and what IpcServer said to it.
struct Client {
    std::unique_ptr<Ipc::IpcConnection> conn;
    std::vector<IpcMessage> got;
    bool gone = false;

    explicit Client(QTcpSocket* socket)
        : conn(std::make_unique<Ipc::IpcConnection>(socket))
    {
        QObject::connect(conn.get(), &Ipc::IpcConnection::messageReceived, conn.get(),
                         [this](const IpcMessage& m) { got.push_back(m); });
        QObject::connect(conn.get(), &Ipc::IpcConnection::disconnected, conn.get(), [this] { gone = true; });
    }

    /// The answer to a handshake with @p token: its type, or the error code.
    int login(const QString& token)
    {
        IpcMessage hs(IpcMsgType::Handshake, 1);
        hs.append(QString::fromLatin1(Ipc::ProtocolVersion)).append(token);
        conn->sendMessage(hs);
        if (!QTest::qWaitFor([this] { return !got.empty(); }, 5000))
            return 0;
        const IpcMessage& m = got.front();
        return m.type() == IpcMsgType::Error ? int(m.fieldInt(0)) : int(m.type());
    }
};

/// A phone's tunnel of @p node, its loopback pipe handed to @p server.
std::unique_ptr<Client> tunnelClient(IpcServer& server, const QString& node)
{
    QTcpServer loop;
    if (!loop.listen(QHostAddress::LocalHost, 0))
        return {};
    auto* socket = new QTcpSocket;
    socket->connectToHost(QHostAddress::LocalHost, loop.serverPort());
    if (!loop.waitForNewConnection(3000) || !socket->waitForConnected(3000)) {
        delete socket;
        return {};
    }
    server.adoptTunnel(loop.nextPendingConnection(), node, node);
    return std::make_unique<Client>(socket);
}

} // namespace

void tst_IpcStream::requestBeforeHandshakeCloses()
{
    IpcServer server;
    auto c = tunnelClient(server, QStringLiteral("aa"));
    QVERIFY(c);
    c->conn->sendMessage(IpcMessage(IpcMsgType::Ping, 5));
    QTRY_VERIFY(c->gone);
    QCOMPARE(c->got.size(), size_t(1));
    QCOMPARE(c->got.front().fieldInt(0), qint64(401));
    QTRY_COMPARE(server.clientCount(), 0);
}

void tst_IpcStream::tunnelClientsAreCappedPerNode()
{
    IpcServer server;
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < 9; ++i) {
        clients.push_back(tunnelClient(server, QStringLiteral("aa")));
        QVERIFY(clients.back());
    }
    QTRY_VERIFY(clients.back()->gone);
    QCOMPARE(server.clientCount(), 8);
    // another phone still gets in, until the core stops
    const auto other = tunnelClient(server, QStringLiteral("bb"));
    QVERIFY(other);
    QCOMPARE(server.clientCount(), 9);
    server.beginShutdown();
    const auto late = tunnelClient(server, QStringLiteral("cc"));
    QVERIFY(late);
    QTRY_VERIFY(late->gone);
    QCOMPARE(server.clientCount(), 9);
}

void tst_IpcStream::loginFailuresCountPerTunnelNode()
{
    const QStringList before = thePrefs.ipcTokens();
    thePrefs.setIpcTokens({QStringLiteral("right")});
    const auto restore = qScopeGuard([&before] { thePrefs.setIpcTokens(before); });
    IpcServer server;
    const auto login = [&server](const char* node, const char* token) {
        const auto c = tunnelClient(server, QString::fromLatin1(node));
        return c ? c->login(QString::fromLatin1(token)) : -1;
    };
    for (int i = 0; i < 5; ++i)
        QCOMPARE(login("a1", "wrong"), 403);
    QCOMPARE(login("a1", "right"), 429);
    QCOMPARE(login("b2", "right"), int(IpcMsgType::HandshakeOk));
    QCOMPARE(login("a1", "right"), 429);   // the other's login clears nothing here
}

void tst_IpcStream::tokenIsToldToALocalGuiOnly()
{
    const QStringList before = thePrefs.ipcTokens();
    thePrefs.setIpcTokens({QStringLiteral("right")});
    const auto restore = qScopeGuard([&before] { thePrefs.setIpcTokens(before); });
    // field 9 of the answer to a login
    const auto told = [this](bool local, const char* token, const char* kind) -> QString {
        QTcpServer loop;
        if (!loop.listen(QHostAddress::LocalHost, 0))
            return QStringLiteral("no listener");
        auto* socket = new QTcpSocket;
        socket->connectToHost(QHostAddress::LocalHost, loop.serverPort());
        if (!loop.waitForNewConnection(3000) || !socket->waitForConnected(3000)) {
            delete socket;
            return QStringLiteral("no connection");
        }
        IpcClientHandler handler(loop.nextPendingConnection(), local, this);
        if (!local)
            handler.setTunnel(QStringLiteral("d4"));   // remote without TLS
        Client c(socket);
        IpcMessage hs(IpcMsgType::Handshake, 1);
        hs.append(QString::fromLatin1(Ipc::ProtocolVersion)).append(QString::fromLatin1(token));
        hs.append(QString::fromLatin1(kind));
        c.conn->sendMessage(hs);
        if (!QTest::qWaitFor([&c] { return !c.got.empty(); }, 5000)
            || c.got.front().type() != IpcMsgType::HandshakeOk)
            return QStringLiteral("no login");
        return c.got.front().fieldString(9);
    };
    QCOMPARE(told(true, "", "gui"), QStringLiteral("right"));   // #366
    QCOMPARE(told(true, "", ""), QString());
    QCOMPARE(told(false, "right", "gui"), QString());
}

void tst_IpcStream::storedIndexerKeyStaysWithItsAddress()
{
    const auto before = thePrefs.indexers();
    const auto restore = qScopeGuard([&before] { thePrefs.setIndexers(before); });
    thePrefs.setIndexers({IndexerConfig{.name = QStringLiteral("One"),
                                        .url = QStringLiteral("https://api.example.org/"),
                                        .apiKey = QStringLiteral("secret")}});
    const auto keyFor = [](const char* url, const char* name = "one") {
        return storedIndexerKey(IndexerConfig{.name = QString::fromLatin1(name), .url = QString::fromLatin1(url)});
    };
    QCOMPARE(keyFor("https://API.example.org:443/other/api"), QStringLiteral("secret"));
    QVERIFY(keyFor("http://api.example.org/").isEmpty());
    QVERIFY(keyFor("https://api.example.org:8443/").isEmpty());
    QVERIFY(keyFor("https://other.example.org/").isEmpty());
    QVERIFY(keyFor("").isEmpty());
    QVERIFY(keyFor("https://api.example.org/", "two").isEmpty());
}

void tst_IpcStream::storedServerPasswordStaysWithItsHost()
{
    const auto before = thePrefs.usenetServers();
    const auto restore = qScopeGuard([&before] { thePrefs.setUsenetServers(before); });
    NewsServer stored;
    stored.host = QStringLiteral("news.example.org");
    stored.user = QStringLiteral("me");
    stored.pass = QStringLiteral("secret");
    stored.accountId = QStringLiteral("id1");
    thePrefs.setUsenetServers({stored});

    NewsServer s = stored;
    s.pass.clear();
    s.port = 443;
    s.tlsMode = NntpTlsMode::StartTls;
    s.host = QStringLiteral("NEWS.example.org");
    QCOMPARE(UsenetBridge::storedServerPassword(s), stored.pass);
    s.host = QStringLiteral("evil.example.org");
    QVERIFY(UsenetBridge::storedServerPassword(s).isEmpty());
    s = stored;
    s.tlsMode = NntpTlsMode::None;
    QVERIFY(UsenetBridge::storedServerPassword(s).isEmpty());
    s.accountId.clear();   // by host:port/user, the same rule
    QVERIFY(UsenetBridge::storedServerPassword(s).isEmpty());
    s.tlsMode = NntpTlsMode(7);   // the socket takes it as cleartext
    QVERIFY(UsenetBridge::storedServerPassword(s).isEmpty());
    s.tlsMode = NntpTlsMode::Implicit;
    QCOMPARE(UsenetBridge::storedServerPassword(s), stored.pass);

    // cleartext from the start: nothing was switched off
    stored.tlsMode = NntpTlsMode::None;
    thePrefs.setUsenetServers({stored});
    QCOMPARE(UsenetBridge::storedServerPassword(stored), stored.pass);
}

/// A feed's ed2k link through the real queue: new ones are added, anything known is not.
void tst_IpcStream::feedFileLinkIsAddedUnlessKnown()
{
    const QString temp = m_dir.filePath(QStringLiteral("temp"));
    QVERIFY(QDir().mkpath(temp));
    const QStringList savedTemp = thePrefs.tempDirs();
    thePrefs.setTempDirs({temp});
    DownloadQueue queue;
    theApp.downloadQueue = &queue;
    const auto restore = qScopeGuard([&savedTemp] {
        theApp.downloadQueue = nullptr;
        thePrefs.setTempDirs(savedTemp);
    });
    using Outcome = FileLinkAdd::Outcome;
    const auto linkFor = [](const QString& hash) {
        return QStringLiteral("ed2k://|file|new.bin|1000|%1|/").arg(hash);
    };

    const QString fresh(32, u'7');
    const FileLinkAdd added = addFileLink(linkFor(fresh), 0, true, /*automatic*/ true);
    QVERIFY2(added.outcome == Outcome::Added, qPrintable(added.error));
    QCOMPARE(added.id, fresh);
    QCOMPARE(queue.fileCount(), 1);
    QVERIFY(addFileLink(linkFor(fresh), 0, true, true).outcome == Outcome::AlreadyHave);
    QVERIFY(addFileLink(linkFor(m_hashHex), 0, true, true).outcome == Outcome::AlreadyHave);   // shared

    // cancelled once: a feed leaves it, a click brings it back
    const QString cancelled(32, u'8');
    m_known->addCancelledFileID(reinterpret_cast<const uint8*>(QByteArray::fromHex(cancelled.toLatin1()).constData()));
    QVERIFY(addFileLink(linkFor(cancelled), 0, true, true).outcome == Outcome::AlreadyHave);
    QCOMPARE(queue.fileCount(), 1);
    QVERIFY(addFileLink(linkFor(cancelled), 0, true, false).outcome == Outcome::Added);
    QVERIFY(addFileLink(QStringLiteral("ed2k://|file|x|"), 0, true, true).outcome == Outcome::Invalid);
}

namespace {

/// An eD2K download of 3 parts, the middle one missing, with seeking on
struct HoleyDownload {
    static constexpr qint64 kSize = qint64(PARTSIZE) * 3;
    static constexpr qint64 kFrom = qint64(PARTSIZE);
    static constexpr qint64 kTo = qint64(PARTSIZE) * 2;
    const QStringList savedTemp = thePrefs.tempDirs();
    const bool savedSeeking = thePrefs.downloadSeeking();
    DownloadQueue queue;
    PartFile* file = nullptr;
    QString id;

    HoleyDownload(const QString& temp, QChar digit) : id(32, digit)
    {
        QDir().mkpath(temp);
        thePrefs.setTempDirs({temp});
        thePrefs.setDownloadSeeking(true);
        theApp.downloadQueue = &queue;
        addFileLink(QStringLiteral("ed2k://|file|movie%1.avi|%2|%3|/").arg(digit).arg(kSize).arg(id), 0, true, false);
        file = queue.fileByID(reinterpret_cast<const uint8*>(QByteArray::fromHex(id.toLatin1()).constData()));
        if (!file)
            return;
        QFile f(file->dataFilePath());
        if (!f.open(QIODevice::ReadWrite) || f.write(QByteArray(kSize, 'x')) != kSize)   // the hole holds junk
            file = nullptr;
        else {
            file->fillGap(0, uint64(kFrom) - 1);
            file->fillGap(uint64(kTo), uint64(kSize) - 1);
        }
    }
    ~HoleyDownload()
    {
        theApp.downloadQueue = nullptr;
        thePrefs.setTempDirs(savedTemp);
        thePrefs.setDownloadSeeking(savedSeeking);
        thePrefs.setPreviewSkipsGaps(true);
    }
    [[nodiscard]] IpcMessage read(qint64 at, qint64 len, int player) const
    {
        IpcMessage msg(IpcMsgType::ReadStream);
        msg.append(id);
        msg.append(at);
        msg.append(len);
        if (player > 0)
            msg.append(qint64(player));
        return msg;
    }
};

} // namespace

/// As WebServer's preview: a player gets on through a missing part, a copy never gets filler
void tst_IpcStream::playerPassesHolesWhileNobodySends()
{
    HoleyDownload d(m_dir.filePath(QStringLiteral("holes")), u'9');
    QVERIFY(d.file);
    const auto dataOf = [](const std::optional<IpcMessage>& r) {
        return r && r->fieldBool(0) ? r->fieldMap(1).value(QStringLiteral("data")).toByteArray() : QByteArray("none");
    };
    // up to the hole, then zeros instead of a wait
    QCOMPARE(dataOf(ask(d.read(d.kFrom - 10, 100, 1))), QByteArray(10, 'x'));
    QCOMPARE(dataOf(ask(d.read(d.kFrom + 5, 100, 1))), QByteArray(100, '\0'));
    // idle for long: at once, and across the end of the hole
    QCOMPARE(dataOf(ask(d.read(d.kTo - 10, 20, 1))), QByteArray(10, '\0') + QByteArray(10, 'x'));

    // no player, or switched off: still waiting when ask() gives up
    std::optional<IpcMessage> copy, off;
    const IpcMessage plain = d.read(d.kFrom + 5, 100, 0);
    QVERIFY(IpcStreamBridge::handleRequest(plain, this, [&copy](const IpcMessage& r) { copy = r; }));
    thePrefs.setPreviewSkipsGaps(false);
    const IpcMessage player = d.read(d.kFrom + 5, 100, 2);
    QVERIFY(IpcStreamBridge::handleRequest(player, this, [&off](const IpcMessage& r) { off = r; }));
    QTest::qWait(1000);
    QVERIFY(!copy && !off);
    thePrefs.setPreviewSkipsGaps(true);
    QTRY_VERIFY(off);
    QCOMPARE(dataOf(off), QByteArray(100, '\0'));
    QVERIFY(!copy);
    d.file->fillGap(uint64(d.kFrom), uint64(d.kTo) - 1);   // came in: the copy gets the real bytes
    QTRY_VERIFY(copy);
    QCOMPARE(dataOf(copy), QByteArray(100, 'x'));
}

/// A seek leaves the old connection's read waiting: it no longer moves what is fetched first
void tst_IpcStream::newestPlayerSteers()
{
    HoleyDownload d(m_dir.filePath(QStringLiteral("steer")), u'6');
    QVERIFY(d.file);
    thePrefs.setPreviewSkipsGaps(false);
    int answers = 0;
    const auto start = [&](qint64 at, int player) {
        return IpcStreamBridge::handleRequest(d.read(at, 100, player), &d.queue, [&answers](const IpcMessage&) { ++answers; });
    };
    QVERIFY(start(d.kFrom + 1000, 11));
    QCOMPARE(d.file->streamFocus().value_or(0), uint64(d.kFrom + 1000));
    QVERIFY(start(d.kFrom + 5000000, 12));
    for (int i = 0; i < 10; ++i) {   // polls of both
        QTest::qWait(80);
        QCOMPARE(d.file->streamFocus().value_or(0), uint64(d.kFrom + 5000000));
    }
    QCOMPARE(answers, 0);
}

QTEST_GUILESS_MAIN(tst_IpcStream)
#include "tst_IpcStream.moc"
