/// @file tst_FriendChatIpc.cpp
/// @brief Messages panel <-> daemon for a friend added by IP: sent and ended by address,
///        and the open chat goes on under the hash once the friend's hello taught it.
///        View Shared Files dials such a friend, learns the hash and asks for the list.

#include "CoreNotifierBridge.h"
#include "IpcServer.h"

#include "app/AppContext.h"
#include "app/IpcClient.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "controls/FriendListModel.h"
#include "friends/Friend.h"
#include "friends/FriendList.h"
#include "panels/MessagesPanel.h"
#include "prefs/Preferences.h"
#include "protocol/Tag.h"
#include "search/SearchList.h"
#include "utils/Opcodes.h"
#include "utils/OtherFunctions.h"
#include "utils/SafeFile.h"

#include <QAction>
#include <QCborMap>
#include <QLineEdit>
#include <QListView>
#include <QPushButton>
#include <QSignalSpy>
#include <QTabBar>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTextEdit>
#include <QtEndian>

#include <array>
#include <memory>

using namespace eMule;

namespace {
constexpr const char* kIP = "81.2.69.170";
constexpr uint16 kPort = 4662;

/// A plain eD2K packet as it goes over the wire.
QByteArray wire(uint8 opcode, const QByteArray& body)
{
    QByteArray out(6, '\0');
    out[0] = static_cast<char>(OP_EDONKEYPROT);
    qToLittleEndian(static_cast<quint32>(body.size() + 1), out.data() + 1);
    out[5] = static_cast<char>(opcode);
    return out + body;
}
} // namespace

class tst_FriendChatIpc : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void init();
    void cleanup();

    void rowsWithoutHashHaveTheirOwnKey();
    void messageIsParkedAndDialled();
    void chatMovesToTheHash();
    void chatMergesIntoAnOpenHashChat();
    void closingEndsTheDial();
    void unknownAddressFails();
    void sharedFilesAreAskedAfterTheHello();
    void sharedFilesOfAnUnknownAddressFail();

private:
    [[nodiscard]] static QString key() { return FriendListModel::addressKey(QLatin1String(kIP), kPort); }
    /// Opens the chat by address and sends @p text through the panel.
    void sendByAddress(const QString& text);
    /// View Shared Files on the friend in the first row.
    void viewSharedFiles();
    /// The dialled peer says hello with a hash of @p byte.
    void answerHello(uint8 byte);
    [[nodiscard]] QString log() const;

    QTemporaryDir m_dir;
    std::unique_ptr<FriendList> m_friends;
    std::unique_ptr<ClientList> m_clients;
    std::unique_ptr<IpcServer> m_server;
    std::unique_ptr<CoreNotifierBridge> m_bridge;
    std::unique_ptr<IpcClient> m_ipc;
    std::unique_ptr<MessagesPanel> m_panel;
    QTabBar* m_tabs = nullptr;
    Friend* m_friend = nullptr;
};

void tst_FriendChatIpc::initTestCase()
{
    QVERIFY(m_dir.isValid());
    thePrefs.load(m_dir.filePath(QStringLiteral("prefs.yaml")));
    thePrefs.setConfigDir(m_dir.path());
    theApp.loading = false;
}

void tst_FriendChatIpc::init()
{
    m_friends = std::make_unique<FriendList>();
    m_clients = std::make_unique<ClientList>();
    theApp.friendList = m_friends.get();
    theApp.clientList = m_clients.get();
    m_friend = m_friends->addFriend(nullptr, Address::fromString(QLatin1String(kIP)), kPort,
                                    QStringLiteral("by-address"), /*hasHash*/ false);
    QVERIFY(m_friend != nullptr);

    quint16 port = 0;
    {
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
        port = probe.serverPort();
    }
    m_server = std::make_unique<IpcServer>();
    QVERIFY(m_server->start(QHostAddress(QHostAddress::LocalHost), port));
    m_bridge = std::make_unique<CoreNotifierBridge>(m_server.get());
    m_bridge->connectAll();

    m_ipc = std::make_unique<IpcClient>();
    m_panel = std::make_unique<MessagesPanel>();
    m_panel->setIpcClient(m_ipc.get());
    m_tabs = m_panel->findChild<QTabBar*>();
    QVERIFY(m_tabs != nullptr);
    QSignalSpy connected(m_ipc.get(), &IpcClient::connected);
    m_ipc->connectToDaemon(QHostAddress(QHostAddress::LocalHost), port);
    QVERIFY(connected.count() > 0 || connected.wait(10000));
    auto* model = m_panel->findChild<FriendListModel*>();
    QVERIFY(model != nullptr);
    QTRY_COMPARE(model->findByHash(key()), 0);
}

void tst_FriendChatIpc::cleanup()
{
    m_tabs = nullptr;
    m_panel.reset();
    m_ipc.reset();
    m_bridge.reset();
    m_server.reset();
    m_friends.reset();
    m_clients.reset();
    theApp.friendList = nullptr;
    theApp.clientList = nullptr;
}

void tst_FriendChatIpc::sendByAddress(const QString& text)
{
    m_panel->startSession(key(), QStringLiteral("by-address"));
    m_panel->findChild<QLineEdit*>()->setText(text);
    for (auto* button : m_panel->findChildren<QPushButton*>()) {
        if (button->text() == QLatin1String("Send"))
            button->click();
    }
}

void tst_FriendChatIpc::answerHello(uint8 byte)
{
    std::array<uint8, 16> hash;
    hash.fill(byte);
    UpDownClient* client = m_friend->linkedClient();
    QVERIFY(client != nullptr);
    SafeMemFile data;
    data.writeHash16(hash.data());
    data.writeUInt32(client->connectAddress().toNetworkUint32());
    data.writeUInt16(kPort);
    data.writeUInt32(0);   // no tags
    data.writeUInt32(0);   // server IP
    data.writeUInt16(0);   // server port
    const auto& buf = data.buffer();
    client->processHelloAnswer(reinterpret_cast<const uint8*>(buf.constData()),
                               static_cast<uint32>(buf.size()));
    m_friend->updateFriendConnectionState(FriendConnectReport::Established);
}

QString tst_FriendChatIpc::log() const
{
    const auto* browser = m_panel->findChild<QTextEdit*>();
    return browser ? browser->toPlainText() : QString();
}

// Two of them used to share the empty key
void tst_FriendChatIpc::rowsWithoutHashHaveTheirOwnKey()
{
    const auto row = [](const QString& hash, const QString& addr, int port) {
        return QCborMap{{QStringLiteral("hash"), hash}, {QStringLiteral("addr"), addr},
                        {QStringLiteral("port"), port}};
    };
    QCborArray rows;
    rows.append(row({}, QStringLiteral("81.2.69.170"), 4662));
    rows.append(row({}, QStringLiteral("2001:db8::1"), 4663));
    FriendListModel model;
    model.refreshFromCborArray(rows);

    const QString v6 = FriendListModel::addressKey(QStringLiteral("2001:db8::1"), 4663);
    QCOMPARE(model.findByHash(key()), 0);
    QCOMPARE(model.findByHash(v6), 1);
    QVERIFY(model.rowAt(1)->id.isEmpty());
    QString addr;
    int port = 0;
    QVERIFY(FriendListModel::parseAddressKey(v6, addr, port));
    QCOMPARE(addr, QStringLiteral("2001:db8::1"));
    QCOMPARE(port, 4663);
    const QString hash(32, u'a');
    QVERIFY(!FriendListModel::parseAddressKey(hash, addr, port));
    QCOMPARE(model.currentKey(v6), v6);

    rows.removeLast();
    rows.append(row(hash, QStringLiteral("2001:db8::1"), 4663));
    model.refreshFromCborArray(rows);
    QCOMPARE(model.currentKey(v6), hash);
    QCOMPARE(model.currentKey(key()), key());
}

void tst_FriendChatIpc::messageIsParkedAndDialled()
{
    sendByAddress(QStringLiteral("hello there"));
    QTRY_VERIFY(m_friend->linkedClient() != nullptr);
    QVERIFY(m_friend->isTryingToConnect());
    QCOMPARE(m_friend->linkedClient()->takePendingChatMessage(), QStringLiteral("hello there"));
    QTRY_VERIFY(log().contains(QStringLiteral("hello there")));
    QVERIFY2(log().contains(QStringLiteral("*** Connecting")), qPrintable(log()));
}

void tst_FriendChatIpc::chatMovesToTheHash()
{
    sendByAddress(QStringLiteral("hello there"));
    QTRY_VERIFY(log().contains(QStringLiteral("hello there")));
    answerHello(0x71);

    const QString hash = md4str(m_friend->userHash().data());
    QTRY_COMPARE(m_tabs->tabData(0).toString(), hash);
    QVERIFY(log().contains(QStringLiteral("hello there")));
    QTRY_VERIFY(log().contains(QStringLiteral("*** Authenticating")));

    // the answer goes into the same chat
    emit m_friend->linkedClient()->chatMessageReceived(QStringLiteral("peer"), QStringLiteral("hi back"));
    QTRY_VERIFY(log().contains(QStringLiteral("hi back")));
    QCOMPARE(m_tabs->count(), 1);
}

void tst_FriendChatIpc::chatMergesIntoAnOpenHashChat()
{
    sendByAddress(QStringLiteral("hello there"));
    QTRY_VERIFY(log().contains(QStringLiteral("hello there")));
    std::array<uint8, 16> raw;
    raw.fill(0x72);
    const QString hash = md4str(raw.data());
    m_panel->startSession(hash, QStringLiteral("peer"));
    QCOMPARE(m_tabs->count(), 2);
    m_tabs->setCurrentIndex(0);

    answerHello(0x72);
    QTRY_COMPARE(m_tabs->count(), 1);
    QCOMPARE(m_tabs->tabData(m_tabs->currentIndex()).toString(), hash);
    QVERIFY(log().contains(QStringLiteral("hello there")));
    // the dial goes on: a merge is no close
    QVERIFY(m_friend->isTryingToConnect());
}

void tst_FriendChatIpc::closingEndsTheDial()
{
    sendByAddress(QStringLiteral("never mind"));
    QTRY_VERIFY(m_friend->isTryingToConnect());
    emit m_tabs->tabCloseRequested(0);
    QTRY_VERIFY(!m_friend->isTryingToConnect());
    QVERIFY(!m_friend->linkedClient() || !m_friend->linkedClient()->hasPendingChatMessage());
    QCOMPARE(m_tabs->count(), 0);
}

void tst_FriendChatIpc::unknownAddressFails()
{
    m_friends->removeFriend(m_friend);
    m_friend = nullptr;
    sendByAddress(QStringLiteral("anyone?"));
    QTRY_VERIFY(log().contains(QStringLiteral("...failed")));
    QVERIFY(!log().contains(QStringLiteral("anyone?")));
}

void tst_FriendChatIpc::viewSharedFiles()
{
    auto* model = m_panel->findChild<FriendListModel*>();
    for (auto* view : m_panel->findChildren<QAbstractItemView*>()) {
        if (view->model() == model)
            view->setCurrentIndex(model->index(0, 0));
    }
    for (auto* action : m_panel->findChildren<QAction*>()) {
        if (action->text() == QLatin1String("&View Shared Files"))
            action->trigger();
    }
}

// The whole way over a real socket: menu, IPC, dial, hello, list, push
void tst_FriendChatIpc::sharedFilesAreAskedAfterTheHello()
{
    SearchList searches;
    theApp.searchList = &searches;
    const auto reset = qScopeGuard([] { theApp.searchList = nullptr; });

    std::array<uint8, 16> hash;
    hash.fill(0x73);
    QTcpServer peer;
    QVERIFY(peer.listen(QHostAddress::LocalHost, 0));
    QList<uint8> opcodes;
    connect(&peer, &QTcpServer::newConnection, this, [&] {
        QTcpSocket* s = peer.nextPendingConnection();
        connect(s, &QTcpSocket::readyRead, s, [&opcodes, &hash, s, in = QByteArray()]() mutable {
            in += s->readAll();
            while (in.size() >= 6) {
                const auto len = qFromLittleEndian<quint32>(in.constData() + 1);
                if (in.size() < qsizetype(len) + 5)
                    return;
                const auto prot = static_cast<uint8>(in.at(0));
                const auto opcode = static_cast<uint8>(in.at(5));
                in.remove(0, qsizetype(len) + 5);
                if (prot != OP_EDONKEYPROT)
                    continue;
                opcodes << opcode;
                SafeMemFile body;
                if (opcode == OP_HELLO) {
                    body.writeHash16(hash.data());
                    body.writeUInt32(Address::fromString(QStringLiteral("127.0.0.1")).toNetworkUint32());
                    body.writeUInt16(4999);   // not the port dialled: behind a forward
                    body.writeUInt32(0);      // no tags
                    body.writeUInt32(0);      // server IP
                    body.writeUInt16(0);      // server port
                    s->write(wire(OP_HELLOANSWER, body.buffer()));
                } else if (opcode == OP_ASKSHAREDFILES) {
                    std::array<uint8, 16> file;
                    file.fill(0x42);
                    body.writeUInt32(1);
                    body.writeHash16(file.data());
                    body.writeUInt32(0);
                    body.writeUInt16(0);
                    body.writeUInt32(2);
                    Tag(FT_FILENAME, QStringLiteral("shared.avi")).writeNewEd2kTag(body, UTF8Mode::Raw);
                    Tag(FT_FILESIZE, uint32{123456}).writeNewEd2kTag(body);
                    s->write(wire(OP_ASKSHAREDFILESANSWER, body.buffer()));
                }
            }
        });
    });

    m_friend->setLastUsedAddress(Address::fromString(QStringLiteral("127.0.0.1")));
    m_friend->setLastUsedPort(peer.serverPort());
    emit m_friends->friendUpdated(m_friend);
    auto* model = m_panel->findChild<FriendListModel*>();
    QTRY_COMPARE(model->findByHash(FriendListModel::addressKey(QStringLiteral("127.0.0.1"), peer.serverPort())), 0);

    QSignalSpy lists(m_ipc.get(), &IpcClient::clientSharedFilesReceived);
    viewSharedFiles();
    QTRY_COMPARE_WITH_TIMEOUT(lists.count(), 1, 10000);
    QCOMPARE(opcodes.count(uint8(OP_ASKSHAREDFILES)), 1);
    QVERIFY(opcodes.indexOf(uint8(OP_HELLO)) < opcodes.indexOf(uint8(OP_ASKSHAREDFILES)));

    const QString hex = md4str(hash.data());
    const auto push = lists.at(0).at(0).value<Ipc::IpcMessage>();
    QCOMPARE(push.fieldString(0).toLower(), hex.toLower());
    QCOMPARE(searches.resultCount(static_cast<uint32>(push.fieldInt(2))), uint32{1});
    QVERIFY(m_friend->hasUserhash());
    QTRY_COMPARE(model->findByHash(hex), 0);   // the row goes on under the hash
}

void tst_FriendChatIpc::sharedFilesOfAnUnknownAddressFail()
{
    const auto ask = [this](const QString& hash, const QString& addr, int port) {
        int code = -1;
        Ipc::IpcMessage msg(Ipc::IpcMsgType::RequestClientSharedFiles);
        msg.append(hash);
        msg.append(addr);
        msg.append(qint64(port));
        m_ipc->sendRequest(std::move(msg), [&code](const Ipc::IpcMessage& resp) {
            code = resp.type() == Ipc::IpcMsgType::Error ? int(resp.fieldInt(0)) : 0;
        });
        (void)QTest::qWaitFor([&code] { return code >= 0; }, 5000);
        return code;
    };
    QCOMPARE(ask({}, QStringLiteral("81.2.69.171"), kPort), 404);
    QCOMPARE(ask({}, {}, 0), 400);
    QCOMPARE(ask(QStringLiteral("nohash"), QLatin1String(kIP), kPort), 400);
    QVERIFY(m_friend->linkedClient() == nullptr);
}

QTEST_MAIN(tst_FriendChatIpc)
#include "tst_FriendChatIpc.moc"
