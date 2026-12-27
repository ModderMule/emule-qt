/// @file tst_IrcTabActivity.cpp
/// @brief Chat tab colours: joins/leaves/notices = soft (Info), someone's message = red,
///   the same moment the toolbar "!" (unreadChanged) goes on.

#include "app/UiState.h"
#include "IpcMessage.h"
#include "panels/Ed3kRoomList.h"
#include "panels/IrcPanel.h"
#include "prefs/Preferences.h"
#include "utils/Appearance.h"

#include <QCborArray>
#include <QCborMap>
#include <QDateTime>
#include <QLineEdit>
#include <QListView>
#include <QPushButton>
#include <QSignalSpy>
#include <QTabBar>
#include <QTabWidget>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QTreeWidget>

using namespace eMule;

class TestIrcTabActivity : public QObject {
    Q_OBJECT

private slots:
    void joinIsSoftMessageIsRed();
    void sendOnlyWhereItGoes();
    void closedRoomStillAlerts();
    void mutedRoomOnlyBlue();
    void mutedChannelOnlyBlue();
    void mutedPrivateOnlyBlue();
    void mutedEd3kPrivateChatOnlyBlue();
    void messageIconOfMembers();
};

namespace {

QTabWidget* chatTabs(IrcPanel& panel)
{
    for (auto* tabs : panel.findChildren<QTabWidget*>())
        for (int i = 0; i < tabs->count(); ++i)
            if (tabs->tabText(i).contains(QStringLiteral("#a")))
                return tabs;
    return nullptr;
}

int tabOf(QTabWidget* tabs, const QString& name)
{
    for (int i = 0; i < tabs->count(); ++i)
        if (tabs->tabText(i).remove(QLatin1Char('&')).contains(name))
            return i;
    return -1;
}

void invoke(IrcPanel& panel, const char* slot, const QString& a, const QString& b)
{
    QVERIFY(QMetaObject::invokeMethod(&panel, slot, Q_ARG(QString, a), Q_ARG(QString, b)));
}

} // namespace

void TestIrcTabActivity::joinIsSoftMessageIsRed()
{
    thePrefs.setIrcIgnoreJoinMessages(false);   // join lines shown
    IrcPanel panel;
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    QSignalSpy unread(&panel, &IrcPanel::unreadChanged);

    // own joins (no nick while offline = ours): #b ends up current
    invoke(panel, "onUserJoined", QStringLiteral("#a"), QString());
    invoke(panel, "onUserJoined", QStringLiteral("#b"), QString());
    QTabWidget* tabs = chatTabs(panel);
    QVERIFY(tabs);
    const int a = tabOf(tabs, QStringLiteral("#a"));
    const int b = tabOf(tabs, QStringLiteral("#b"));
    QVERIFY(a >= 0 && b >= 0);
    QCOMPARE(tabs->currentIndex(), b);
    QCOMPARE(tabs->tabBar()->tabTextColor(a), QColor());

    // someone joins #a: soft colour, no "!"
    invoke(panel, "onUserJoined", QStringLiteral("#a"), QStringLiteral("bob"));
    QCOMPARE(tabs->tabBar()->tabTextColor(a), roleColor(TextRole::Info));
    QCOMPARE(unread.count(), 0);

    // bob writes: red with the "!"
    QVERIFY(QMetaObject::invokeMethod(&panel, "onChannelMessage", Q_ARG(QString, QStringLiteral("#a")),
                                      Q_ARG(QString, QStringLiteral("bob")), Q_ARG(QString, QStringLiteral("hi"))));
    QCOMPARE(tabs->tabBar()->tabTextColor(a), roleColor(TextRole::Error));
    QCOMPARE(unread.count(), 1);
    QCOMPARE(unread.first().first().toBool(), true);

    // a later join keeps the red
    invoke(panel, "onUserJoined", QStringLiteral("#a"), QStringLiteral("carol"));
    QCOMPARE(tabs->tabBar()->tabTextColor(a), roleColor(TextRole::Error));

    // reading #a clears both
    tabs->setCurrentIndex(a);
    QCOMPARE(tabs->tabBar()->tabTextColor(a), QColor());
    QCOMPARE(unread.count(), 2);
    QCOMPARE(unread.last().first().toBool(), false);
}

void TestIrcTabActivity::sendOnlyWhereItGoes()
{
    QTcpServer irc;
    QVERIFY(irc.listen(QHostAddress::LocalHost));
    thePrefs.setIrcServer(QStringLiteral("127.0.0.1:%1").arg(irc.serverPort()));
    thePrefs.setIrcNick(QStringLiteral("tester"));
    IrcPanel panel;
    auto* input = panel.findChild<QLineEdit*>();
    QPushButton* send = nullptr;
    for (auto* b : panel.findChildren<QPushButton*>())
        if (b->text() == QStringLiteral("Send"))
            send = b;
    QVERIFY(input && send);

    // offline: greyed, Enter keeps the line
    input->setText(QStringLiteral("hello"));
    QVERIFY(!send->isEnabled());
    QTest::keyClick(input, Qt::Key_Return);
    QCOMPARE(input->text(), QStringLiteral("hello"));

    QVERIFY(QMetaObject::invokeMethod(&panel, "onConnectClicked"));
    QTRY_VERIFY(send->isEnabled());   // Status: a raw line
    input->setText(QStringLiteral("/me waves"));
    QVERIFY(!send->isEnabled());      // no channel to wave in

    invoke(panel, "onUserJoined", QStringLiteral("#a"), QStringLiteral("tester"));
    QVERIFY(send->isEnabled());
    QTest::keyClick(input, Qt::Key_Return);
    QVERIFY(input->text().isEmpty());
    QVERIFY(!send->isEnabled());

    // kicked: text goes nowhere, a command still does
    QVERIFY(QMetaObject::invokeMethod(&panel, "onUserKicked", Q_ARG(QString, QStringLiteral("#a")),
                                      Q_ARG(QString, QStringLiteral("tester")), Q_ARG(QString, QStringLiteral("op")),
                                      Q_ARG(QString, QString())));
    input->setText(QStringLiteral("hello"));
    QVERIFY(!send->isEnabled());
    input->setText(QStringLiteral("/join #a"));
    QVERIFY(send->isEnabled());

    QVERIFY(QMetaObject::invokeMethod(&panel, "onConnectClicked"));   // disconnects
    QVERIFY(!send->isEnabled());
}

// an ed3k room whose tab was closed: same "!" and sound, red in the rooms list, read once opened
void TestIrcTabActivity::closedRoomStillAlerts()
{
    const QString room(32, u'a');
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    theUiState.setRoomReadUpTo(room, now - 5);
    IrcPanel panel;
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    const auto sendList = [&](bool joined) {
        QCborArray rooms;
        if (joined)
            rooms.append(QCborMap{{QStringLiteral("room"), room}, {QStringLiteral("title"), QStringLiteral("Den")},
                                  {QStringLiteral("nick"), QStringLiteral("tester")}, {QStringLiteral("memberKey"), QStringLiteral("me")},
                                  {QStringLiteral("muted"), QCborArray{QStringLiteral("0f")}}});
        const auto msg = Ipc::IpcMessage::makeResult(1, true, QCborMap{{QStringLiteral("running"), true}, {QStringLiteral("rooms"), rooms}});
        panel.onEd3kRooms(msg);
    };
    const auto post = [&](const QString& id, const QString& author, const QString& authorId, const QString& text, bool edited = false) {
        Ipc::IpcMessage msg(Ipc::IpcMsgType::PushEd3kRoomPost, 0);
        msg.append(room);
        msg.append(QCborMap{{QStringLiteral("id"), id}, {QStringLiteral("author"), author}, {QStringLiteral("authorId"), authorId},
                            {QStringLiteral("at"), now}, {QStringLiteral("text"), text}, {QStringLiteral("edited"), edited}});
        panel.onEd3kRoomPost(msg);
    };
    sendList(true);
    auto* list = panel.findChild<Ed3kRoomList*>();
    QVERIFY(list);
    auto* tabs = qobject_cast<QTabWidget*>(list->parentWidget()->parentWidget());
    QVERIFY(tabs);
    const int tab = tabOf(tabs, QStringLiteral("Den"));
    QVERIFY(tab >= 0);
    emit tabs->tabCloseRequested(tab);
    QCOMPARE(tabOf(tabs, QStringLiteral("Den")), -1);
    QVERIFY(theUiState.roomTabClosed(room));
    tabs->setCurrentIndex(0);

    QSignalSpy unread(&panel, &IrcPanel::unreadChanged);
    QSignalSpy arrived(&panel, &IrcPanel::messageArrived);
    const auto rowColor = [&] {
        return list->findChild<QTreeWidget*>()->topLevelItem(0)->foreground(0).color();
    };

    post(QStringLiteral("1"), QStringLiteral("bob"), QStringLiteral("0F"), QStringLiteral("muted"));
    QCOMPARE(arrived.count(), 0);

    theUiState.setRoomReadUpTo(room, now - 5);
    post(QStringLiteral("2"), QStringLiteral("eve"), QStringLiteral("01"), QStringLiteral("hi Tester"));
    QCOMPARE(arrived.count(), 1);
    QCOMPARE(arrived.first().first().toBool(), true);   // names us
    QCOMPARE(unread.count(), 1);
    QCOMPARE(rowColor(), roleColor(TextRole::Error));
    QCOMPARE(tabs->tabBar()->tabTextColor(tabs->indexOf(list)), roleColor(TextRole::Error));
    QCOMPARE(tabOf(tabs, QStringLiteral("Den")), -1);   // no tab comes back

    // an edit is no new message; the next one is
    post(QStringLiteral("2"), QStringLiteral("eve"), QStringLiteral("01"), QStringLiteral("hi"), true);
    QCOMPARE(arrived.count(), 1);
    post(QStringLiteral("3"), QStringLiteral("eve"), QStringLiteral("01"), QStringLiteral("again"));
    QCOMPARE(arrived.count(), 2);
    QCOMPARE(arrived.last().first().toBool(), false);
    sendList(true);
    QCOMPARE(rowColor(), roleColor(TextRole::Error));

    // the status bar icon opens it: read
    panel.showFirstUnread();
    QVERIFY(tabOf(tabs, QStringLiteral("Den")) >= 0);
    QCOMPARE(unread.count(), 2);
    QCOMPARE(unread.last().first().toBool(), false);
    QVERIFY(rowColor() != roleColor(TextRole::Error));
    QVERIFY(!theUiState.roomTabClosed(room));

    // left while closed and unread: nothing stays lit
    emit tabs->tabCloseRequested(tabOf(tabs, QStringLiteral("Den")));
    theUiState.setRoomReadUpTo(room, now - 5);
    post(QStringLiteral("4"), QStringLiteral("eve"), QStringLiteral("01"), QStringLiteral("bye"));
    QCOMPARE(unread.last().first().toBool(), true);
    sendList(false);
    QCOMPARE(unread.last().first().toBool(), false);
    QVERIFY(!theUiState.roomTabClosed(room));
    QCOMPARE(theUiState.roomReadUpTo(room), 0);
}

// a muted room: no "!", alert or sound; tab and row blue; a closed tab stays closed
void TestIrcTabActivity::mutedRoomOnlyBlue()
{
    const QString room(32, u'b');
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    theUiState.setRoomReadUpTo(room, now - 5);
    IrcPanel panel;
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    const auto sendList = [&](bool joined) {
        QCborArray rooms;
        if (joined)
            rooms.append(QCborMap{{QStringLiteral("room"), room}, {QStringLiteral("title"), QStringLiteral("Quiet")},
                                  {QStringLiteral("nick"), QStringLiteral("tester")}, {QStringLiteral("memberKey"), QStringLiteral("me")}});
        const auto msg = Ipc::IpcMessage::makeResult(1, true, QCborMap{{QStringLiteral("running"), true}, {QStringLiteral("rooms"), rooms}});
        panel.onEd3kRooms(msg);
    };
    const auto post = [&](const QString& id, const QString& text) {
        Ipc::IpcMessage msg(Ipc::IpcMsgType::PushEd3kRoomPost, 0);
        msg.append(room);
        msg.append(QCborMap{{QStringLiteral("id"), id}, {QStringLiteral("author"), QStringLiteral("eve")},
                            {QStringLiteral("authorId"), QStringLiteral("01")}, {QStringLiteral("at"), now},
                            {QStringLiteral("text"), text}});
        panel.onEd3kRoomPost(msg);
    };
    sendList(true);
    auto* list = panel.findChild<Ed3kRoomList*>();
    QVERIFY(list);
    auto* tabs = qobject_cast<QTabWidget*>(list->parentWidget()->parentWidget());
    QVERIFY(tabs);
    QVERIFY(tabOf(tabs, QStringLiteral("Quiet")) >= 0);
    tabs->setCurrentIndex(0);
    panel.onEd3kRoomAction(int(Ed3kRoomList::Action::Mute), room);
    QVERIFY(theUiState.roomMuted(room));

    QSignalSpy unread(&panel, &IrcPanel::unreadChanged);
    QSignalSpy arrived(&panel, &IrcPanel::messageArrived);
    const auto rowColor = [&] {
        return list->findChild<QTreeWidget*>()->topLevelItem(0)->foreground(0).color();
    };

    // open tab, not current: blue, nothing else
    post(QStringLiteral("1"), QStringLiteral("hi tester"));
    QCOMPARE(arrived.count(), 0);
    QCOMPARE(unread.count(), 0);
    QCOMPARE(tabs->tabBar()->tabTextColor(tabOf(tabs, QStringLiteral("Quiet"))), roleColor(TextRole::Info));

    // closed tab: blue row and list tab, no tab opens
    emit tabs->tabCloseRequested(tabOf(tabs, QStringLiteral("Quiet")));
    tabs->setCurrentIndex(0);
    theUiState.setRoomReadUpTo(room, now - 5);   // closing read post 1, sent in the same second
    post(QStringLiteral("2"), QStringLiteral("again"));
    QCOMPARE(arrived.count(), 0);
    QCOMPARE(unread.count(), 0);
    QCOMPARE(tabOf(tabs, QStringLiteral("Quiet")), -1);
    QCOMPARE(rowColor(), roleColor(TextRole::Info));
    QCOMPARE(tabs->tabBar()->tabTextColor(tabs->indexOf(list)), roleColor(TextRole::Info));
    sendList(true);
    QCOMPARE(tabOf(tabs, QStringLiteral("Quiet")), -1);
    QCOMPARE(rowColor(), roleColor(TextRole::Info));

    // unmute: what came while muted is unread now (red, "!"), no sound
    panel.onEd3kRoomAction(int(Ed3kRoomList::Action::Mute), room);
    QVERIFY(!theUiState.roomMuted(room));
    QCOMPARE(unread.count(), 1);
    QCOMPARE(arrived.count(), 0);
    QCOMPARE(rowColor(), roleColor(TextRole::Error));

    // mute again: red goes blue, "!" off
    panel.onEd3kRoomAction(int(Ed3kRoomList::Action::Mute), room);
    QCOMPARE(unread.count(), 2);
    QCOMPARE(unread.last().first().toBool(), false);
    QCOMPARE(rowColor(), roleColor(TextRole::Info));

    // left: the mute goes with the room
    sendList(false);
    QVERIFY(!theUiState.roomMuted(room));
}

void TestIrcTabActivity::mutedChannelOnlyBlue()
{
    IrcPanel panel;
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    QSignalSpy unread(&panel, &IrcPanel::unreadChanged);
    QSignalSpy arrived(&panel, &IrcPanel::messageArrived);
    const auto say = [&panel](const QString& text) {
        QVERIFY(QMetaObject::invokeMethod(&panel, "onChannelMessage", Q_ARG(QString, QStringLiteral("#a")),
                                          Q_ARG(QString, QStringLiteral("bob")), Q_ARG(QString, text)));
    };

    invoke(panel, "onUserJoined", QStringLiteral("#a"), QString());
    invoke(panel, "onUserJoined", QStringLiteral("#b"), QString());
    QTabWidget* tabs = chatTabs(panel);
    QVERIFY(tabs);
    const int a = tabOf(tabs, QStringLiteral("#a"));
    QVERIFY(a >= 0 && tabs->currentIndex() != a);

    // unread, then muted: blue, the "!" goes
    say(QStringLiteral("hi"));
    QCOMPARE(tabs->tabBar()->tabTextColor(a), roleColor(TextRole::Error));
    QCOMPARE(unread.count(), 1);
    panel.setIrcChannelMuted(QStringLiteral("#a"), true);
    QVERIFY(theUiState.ircChannelMuted(QStringLiteral("#a")));
    QCOMPARE(tabs->tabBar()->tabTextColor(a), roleColor(TextRole::Info));
    QCOMPARE(unread.count(), 2);
    QCOMPARE(unread.last().first().toBool(), false);
    QCOMPARE(tabs->tabToolTip(a), QStringLiteral("Muted"));

    // muted: messages, mentions too, stay blue with no signal
    arrived.clear();
    say(QStringLiteral("again"));
    say(QStringLiteral("hey tester"));
    QCOMPARE(tabs->tabBar()->tabTextColor(a), roleColor(TextRole::Info));
    QCOMPARE(unread.count(), 2);
    QCOMPARE(arrived.count(), 0);

    // unmuted: red again on the next message
    panel.setIrcChannelMuted(QStringLiteral("#a"), false);
    QVERIFY(tabs->tabToolTip(a).isEmpty());
    say(QStringLiteral("back"));
    QCOMPARE(tabs->tabBar()->tabTextColor(a), roleColor(TextRole::Error));
    QCOMPARE(unread.count(), 3);
}

void TestIrcTabActivity::mutedPrivateOnlyBlue()
{
    IrcPanel panel;
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    QSignalSpy unread(&panel, &IrcPanel::unreadChanged);
    QSignalSpy arrived(&panel, &IrcPanel::messageArrived);
    const auto pm = [&panel](const QString& text) {
        QVERIFY(QMetaObject::invokeMethod(&panel, "onPrivateMessage", Q_ARG(QString, QStringLiteral("Carol")),
                                          Q_ARG(QString, text)));
    };

    // muted before the chat exists: tab opens in the background, blue, no signal
    invoke(panel, "onUserJoined", QStringLiteral("#a"), QString());
    panel.setIrcChannelMuted(QStringLiteral("carol"), true);
    pm(QStringLiteral("psst"));
    QTabWidget* tabs = chatTabs(panel);
    QVERIFY(tabs);
    const int c = tabOf(tabs, QStringLiteral("carol"));
    QVERIFY(c >= 0 && tabs->currentIndex() != c);
    QCOMPARE(tabs->tabBar()->tabTextColor(c), roleColor(TextRole::Info));
    QCOMPARE(tabs->tabToolTip(c), QStringLiteral("Muted"));
    QCOMPARE(unread.count(), 0);
    QCOMPARE(arrived.count(), 0);

    // unmuted: red + alert again
    panel.setIrcChannelMuted(QStringLiteral("carol"), false);
    pm(QStringLiteral("hello?"));
    QCOMPARE(tabs->tabBar()->tabTextColor(c), roleColor(TextRole::Error));
    QCOMPARE(unread.count(), 1);
    QCOMPARE(arrived.count(), 1);
}

void TestIrcTabActivity::mutedEd3kPrivateChatOnlyBlue()
{
    // §2.7 private chat: a room row with privateChat, muted like any room
    const QString room(32, u'c');
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    theUiState.setRoomReadUpTo(room, now - 5);
    IrcPanel panel;
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    QCborArray rooms;
    rooms.append(QCborMap{{QStringLiteral("room"), room}, {QStringLiteral("title"), QStringLiteral("Whisper")},
                          {QStringLiteral("nick"), QStringLiteral("tester")}, {QStringLiteral("memberKey"), QStringLiteral("me")},
                          {QStringLiteral("private"), true}, {QStringLiteral("privateChat"), true}});
    panel.onEd3kRooms(Ipc::IpcMessage::makeResult(1, true, QCborMap{{QStringLiteral("running"), true}, {QStringLiteral("rooms"), rooms}}));
    auto* list = panel.findChild<Ed3kRoomList*>();
    QVERIFY(list);
    auto* tabs = qobject_cast<QTabWidget*>(list->parentWidget()->parentWidget());
    QVERIFY(tabs);
    const int idx = tabOf(tabs, QStringLiteral("Whisper"));
    QVERIFY(idx >= 0);
    tabs->setCurrentIndex(0);
    panel.onEd3kRoomAction(int(Ed3kRoomList::Action::Mute), room);
    QVERIFY(theUiState.roomMuted(room));
    QCOMPARE(tabs->tabToolTip(idx), QStringLiteral("Muted"));

    QSignalSpy unread(&panel, &IrcPanel::unreadChanged);
    QSignalSpy arrived(&panel, &IrcPanel::messageArrived);
    Ipc::IpcMessage msg(Ipc::IpcMsgType::PushEd3kRoomPost, 0);
    msg.append(room);
    msg.append(QCborMap{{QStringLiteral("id"), QStringLiteral("1")}, {QStringLiteral("author"), QStringLiteral("eve")},
                        {QStringLiteral("authorId"), QStringLiteral("01")}, {QStringLiteral("at"), now},
                        {QStringLiteral("text"), QStringLiteral("psst tester")}});
    panel.onEd3kRoomPost(msg);
    QCOMPARE(arrived.count(), 0);
    QCOMPARE(unread.count(), 0);
    QCOMPARE(tabs->tabBar()->tabTextColor(tabOf(tabs, QStringLiteral("Whisper"))), roleColor(TextRole::Info));
    panel.onEd3kRoomAction(int(Ed3kRoomList::Action::Mute), room);
    QVERIFY(!theUiState.roomMuted(room));
}

void TestIrcTabActivity::messageIconOfMembers()
{
    // §2.7: the icon only for members that take private chats: not ourselves, not a muted one
    thePrefs.setChatModStar(true);
    IrcPanel panel;
    panel.resize(900, 500);
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    const auto member = [](const char* key, const char* id, const char* nick, bool invites) {
        return QCborMap{{QStringLiteral("key"), QLatin1StringView(key)}, {QStringLiteral("id"), QLatin1StringView(id)},
                        {QStringLiteral("nick"), QLatin1StringView(nick)}, {QStringLiteral("invites"), invites}};
    };
    const auto show = [&](const QCborArray& muted) {
        QCborMap row{{QStringLiteral("room"), QString(32, u'd')}, {QStringLiteral("title"), QStringLiteral("Icons")},
                     {QStringLiteral("nick"), QStringLiteral("tester")}, {QStringLiteral("memberKey"), QStringLiteral("me")},
                     {QStringLiteral("memberId"), QStringLiteral("aaaa1111")}, {QStringLiteral("muted"), muted},
                     {QStringLiteral("mods"), QCborArray{QStringLiteral("k1")}},
                     {QStringLiteral("members"), QCborArray{member("k1", "bbbb1111", "anna", true), member("k2", "cccc1111", "bert", false),
                                                            member("k3", "dddd1111", "carl", true), member("me", "aaaa1111", "tester", true)}}};
        panel.onEd3kRooms(Ipc::IpcMessage::makeResult(1, true, QCborMap{{QStringLiteral("running"), true},
                                                                        {QStringLiteral("rooms"), QCborArray{row}}}));
    };
    show({});
    auto* roomList = panel.findChild<Ed3kRoomList*>();
    QVERIFY(roomList);
    auto* tabs = qobject_cast<QTabWidget*>(roomList->parentWidget()->parentWidget());
    QVERIFY(tabs);
    tabs->setCurrentIndex(tabOf(tabs, QStringLiteral("Icons")));
    QListView* nicks = nullptr;
    for (QListView* v : panel.findChildren<QListView*>())
        if (v->model() && v->model()->rowCount() == 4 && v->model()->index(0, 0).data().toString().contains(QLatin1String("anna")))
            nicks = v;
    QVERIFY(nicks);
    const auto messageable = [nicks] {
        QStringList out;
        for (int r = 0; r < nicks->model()->rowCount(); ++r) {
            const QModelIndex i = nicks->model()->index(r, 0);
            if (i.data(Qt::ToolTipRole).toString().contains(QLatin1String("private messages")))
                out << i.data().toString().section(QLatin1Char('#'), 0, 0).remove(QLatin1Char('@'));
        }
        return out;
    };
    QCOMPARE(messageable(), (QStringList{QStringLiteral("anna"), QStringLiteral("carl")}));
    if (const QString shot = qEnvironmentVariable("TST_IRC_SHOT"); !shot.isEmpty())
        QVERIFY(panel.grab().save(shot));
    show({QStringLiteral("dddd1111")});
    QCOMPARE(messageable(), QStringList{QStringLiteral("anna")});
}

QTEST_MAIN(TestIrcTabActivity)
#include "tst_IrcTabActivity.moc"
