/// @file tst_Ed3kRooms.cpp
/// @brief ed3k rooms (src/ed3k/Ed3kRooms) and their IPC (Ed3kRoomsBridge): two nodes on
/// loopback; an open room joined by its link with posts both ways, a closed room with the
/// out-of-band admit, a ban that drops the member's posts, the rooms across a restart.

#include "TestPorts.h"
#include "utils/OfficialRooms.h"
#include "Ed3kFriends.h"
#include "Ed3kRoomDirectory.h"
#include "Ed3kRooms.h"
#include "Ed3kRoomsBridge.h"
#include "Ed3kSession.h"

#include "IpcProtocol.h"
#include "controls/LogTextView.h"
#include "panels/Ed3kRoomTab.h"

#include <QCborArray>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QBuffer>
#include <QCborMap>
#include <QImage>
#include <QRandomGenerator>
#include <QDir>
#include <QFile>
#include <QLineEdit>
#include <QSignalSpy>
#include "prefs/Preferences.h"

#include <QTemporaryDir>
#include <QTest>

#include "utils/MediaSniff.h"

using namespace eMule;
using eMule::ed3k::Ed3kHideSettings;
using eMule::ed3k::Ed3kFriends;
using eMule::ed3k::Ed3kRoomDirectory;
using eMule::ed3k::Ed3kRooms;
using eMule::ed3k::Ed3kSession;
using eMule::ed3k::Ed3kSettings;
using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

Ed3kSettings loopback(const QString& dir, std::uint16_t port = 0)
{
    Ed3kSettings s;
    s.configDir = dir;
    s.udpPort = port ? port : eMule::testing::freePort();   // some start again on it
    s.bindAddress = QHostAddress::LocalHost;
    s.network = QStringLiteral("ed3k test");
    s.forceOpen = true;
    return s;
}

/// The message as the GUI gets it: through a CBOR frame.
IpcMessage roundTrip(const IpcMessage& msg)
{
    const auto decoded = Ipc::tryDecodeFrame(msg.toFrame());
    return decoded ? IpcMessage(decoded->message) : IpcMessage();
}

/// The bridge's answer to @p msg for @p rooms, through a frame both ways.
IpcMessage ask(Ed3kRooms* rooms, const IpcMessage& msg)
{
    Ed3kRoomsBridge::setRooms(rooms);
    IpcMessage out;
    const bool taken = Ed3kRoomsBridge::handleRequest(roundTrip(msg), [&](const IpcMessage& r) { out = roundTrip(r); });
    return taken ? out : IpcMessage();
}

/// @p b takes @p a as its neighbour in @p room.
bool connectTo(Ed3kRooms& rb, const ::ed3k::Room& room, Ed3kSession& a)
{
    const auto id = a.nodeId();
    if (!id)
        return false;
    const ::ed3k::Source peer{*id, false, ::ed3k::Address::v4(127, 0, 0, 1, a.udpPort()), std::nullopt, {}};
    const auto ok = rb.connectPeer(room, peer);
    return ok || ok.error() == ::ed3k::Error::State;   // joined already
}

QString hexOf(const ::ed3k::Room& room)
{
    return Ed3kRooms::roomHex(room);
}

/// The texts of the posts @p rooms shows in @p room.
QStringList texts(const Ed3kRooms& rooms, const ::ed3k::Room& room)
{
    QStringList out;
    if (const auto* r = rooms.find(room))
        for (const auto& p : r->posts)
            out << p.text;
    return out;
}

IpcMessage create(Ed3kRooms& rooms, const QString& title, int flags, const QString& nick)
{
    IpcMessage m(IpcMsgType::CreateEd3kRoom, 1);
    m.append(title);
    m.append(QStringLiteral("about %1").arg(title));
    m.append(qint64(flags));
    m.append(nick);
    return ask(&rooms, m);
}

IpcMessage join(Ed3kRooms& rooms, const QString& link, const QString& nick)
{
    IpcMessage m(IpcMsgType::JoinEd3kRoom, 2);
    m.append(link);
    m.append(nick);
    return ask(&rooms, m);
}

IpcMessage post(Ed3kRooms& rooms, const ::ed3k::Room& room, const QString& text, const QString& replyTo = {})
{
    IpcMessage m(IpcMsgType::PostEd3kRoom, 3);
    m.append(hexOf(room));
    m.append(text);
    m.append(replyTo);
    return ask(&rooms, m);
}

/// The room's row of GetEd3kRooms.
QCborMap rowOf(Ed3kRooms& rooms, const ::ed3k::Room& room)
{
    for (const QCborValue& v : ask(&rooms, IpcMessage(IpcMsgType::GetEd3kRooms, 20)).fieldMap(1).value(QStringLiteral("rooms")).toArray())
        if (v.toMap().value(QStringLiteral("room")).toString() == hexOf(room))
            return v.toMap();
    return {};
}

/// A room tab drawing "[reply] text" lines, as the IRC panel does with its own look.
std::unique_ptr<eMule::Ed3kRoomTab> tabOf(const ::ed3k::Room& room)
{
    return std::make_unique<eMule::Ed3kRoomTab>(hexOf(room), [](const QString&) {},
        [](const eMule::Ed3kRoomTab::Post& p, const QString&, bool, const QString& reply) {
            return (reply.isEmpty() ? QString() : QStringLiteral("[%1] ").arg(reply)) + p.text.toHtmlEscaped();
        });
}

QVector<eMule::Ed3kRoomTab::Post> postsOf(Ed3kRooms& rooms, const ::ed3k::Room& room)
{
    IpcMessage m(IpcMsgType::GetEd3kRoomPosts, 21);
    m.append(hexOf(room));
    QVector<eMule::Ed3kRoomTab::Post> out;
    for (const QCborValue& v : ask(&rooms, m).fieldArray(1))
        out << eMule::Ed3kRoomTab::postFrom(v.toMap());
    return out;
}

IpcMessage privateChat(Ed3kRooms& rooms, int action, const QString& a, const QString& b = {})
{
    IpcMessage m(IpcMsgType::Ed3kRoomPrivateChat, 30);
    m.append(qint64(action));
    m.append(a);
    m.append(b);
    return ask(&rooms, m);
}

QCborArray invitesOf(Ed3kRooms& rooms)
{
    return ask(&rooms, IpcMessage(IpcMsgType::GetEd3kRooms, 31)).fieldMap(1).value(QStringLiteral("invites")).toArray();
}

/// Whether the row of @p room lists member @p key as taking invites; its tab agrees.
bool listedInvitable(Ed3kRooms& rooms, const ::ed3k::Room& room, const QString& key)
{
    const QCborMap row = rowOf(rooms, room);
    auto tab = tabOf(room);
    tab->setRow(row);
    for (const QCborValue& v : row.value(QStringLiteral("members")).toArray())
        if (v.toMap().value(QStringLiteral("key")).toString() == key)
            return v.toMap().value(QStringLiteral("invites")).toBool() && tab->takesInvites(key);
    return false;
}

} // namespace

class tst_Ed3kRooms : public QObject {
    Q_OBJECT

private slots:
    void cleanup();
    void withoutNodeEveryRequestFails();
    void admitTextRoundTrip();
    void linkCarriesNameAndMatchesByKeyAndId();
    void openRoomByLinkPostsBothWays();
    void closedRoomAdmitRoundTrip();
    void banDropsPosts();
    void roomsAcrossRestart();
    void ownerWithLostMemberKeyIsModeratorAgain();
    void starFollowsCurrentMods();
    // batch 13
    void replyRoundTripShowsTheQuotedLine();
    void postEditedAndDeleted();
    void moderatorDeletesMembersPost();
    void changeWithoutItsTargetIsNotShown();
    void muteIsKeptAndHidesPosts();
    void roomMemberShowsTheMemberKey();
    void anonymousRoomKeepsItsKey();
    void leaveKeepsOrDropsTheRoomKey();
    void postsStoredAcrossRestart();
    void postsOfOldIdFormulaMerged();
    void storedAnswerToOldIdRepaired();
    void postsOfPrivateRoomSealed();
    void mediaFetchedFromNeighbour_data();
    void mediaFetchedFromNeighbour();
    void listedRoomIsFoundAndRecommended();
    void privateChatByInvite();
    void privateChatDeclined();
    void postWithoutRoomInfo();
};

void tst_Ed3kRooms::cleanup()
{
    thePrefs.setChatRoomPrivateMessages(false);
    Ed3kRoomsBridge::setRooms(nullptr);
    QTest::qWait(10);
}

// no Ed3kRooms: an empty list and error 0 (no node), never silence
void tst_Ed3kRooms::withoutNodeEveryRequestFails()
{
    const IpcMessage list = ask(nullptr, IpcMessage(IpcMsgType::GetEd3kRooms, 1));
    QCOMPARE(list.type(), IpcMsgType::Result);
    QVERIFY(list.fieldBool(0));
    QCOMPARE(list.fieldMap(1).value(QStringLiteral("running")).toBool(), false);
    QVERIFY(list.fieldMap(1).value(QStringLiteral("rooms")).toArray().isEmpty());

    IpcMessage j(IpcMsgType::JoinEd3kRoom, 2);
    j.append(QStringLiteral("ed3k:room?key=abc&id=aa"));
    j.append(QStringLiteral("me"));
    const IpcMessage r = ask(nullptr, j);
    QVERIFY(!r.fieldBool(0));
    QCOMPARE(r.fieldMap(1).value(QStringLiteral("error")).toInteger(), 0);

    // a stopped node behind it: the same
    Ed3kSession s;
    Ed3kRooms rooms(s);
    QVERIFY(!ask(&rooms, j).fieldBool(0));
    QCOMPARE(ask(&rooms, IpcMessage(IpcMsgType::GetEd3kRooms, 3)).fieldMap(1).value(QStringLiteral("running")).toBool(), false);
    // not ours
    QVERIFY(!Ed3kRoomsBridge::isRoomsRequest(IpcMsgType::GetEd3kFriends));
    QVERIFY(Ed3kRoomsBridge::isRoomsRequest(IpcMsgType::ImportEd3kRoomAdmit));
}

// the admit text the app hands over: room and item survive blanks and line breaks
void tst_Ed3kRooms::linkCarriesNameAndMatchesByKeyAndId()
{
    using R = eMule::ed3k::Ed3kRooms;
    const QString base = QStringLiteral("ed3k:room?key=b62rvpi4oawzn7o54efqj34k5s5d66k2yalveabg6u653pgkc7jq&id=h2id42fprwhvs");
    // room.md §1.3: dn added, s kept as written, an old dn replaced
    QCOMPARE(R::linkWithName(base, QStringLiteral("My room & co")), base + QStringLiteral("&dn=My%20room%20%26%20co"));
    QCOMPARE(R::linkWithName(base + QStringLiteral("&dn=old&s=abc"), QStringLiteral("New")), base + QStringLiteral("&s=abc&dn=New"));
    QCOMPARE(R::linkWithName(base, QString()), base);
    // same room: any dn, any case; another id is another room
    QVERIFY(R::sameRoomLink(base, base.toUpper().replace(QStringLiteral("ED3K:ROOM?KEY="), QStringLiteral("ed3k:room?key="))
                                       .replace(QStringLiteral("&ID="), QStringLiteral("&id=")) + QStringLiteral("&dn=x")));
    QVERIFY(!R::sameRoomLink(base, base.left(base.size() - 1) + QLatin1Char('t')));
    QVERIFY(!R::sameRoomLink(QStringLiteral("ed3k:room?dn=a"), QStringLiteral("ed3k:room?dn=a")));
}

void tst_Ed3kRooms::admitTextRoundTrip()
{
    ::ed3k::Room room;
    room.bytes.fill(0x42);
    const QByteArray item("\x01\x02\x03 item bytes", 15);
    const QString text = Ed3kRooms::admitText(room, std::as_bytes(std::span{item.constData(), std::size_t(item.size())}));
    QVERIFY(text.startsWith(QLatin1String("ed3k-admit:")));
    QString mangled = text;
    mangled.insert(20, QStringLiteral("\n  "));
    const auto parsed = Ed3kRooms::parseAdmitText(mangled);
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->first, room);
    QCOMPARE(parsed->second, item);
    QVERIFY(!Ed3kRooms::parseAdmitText(QStringLiteral("ed3k-admit:zz")).has_value());
    QVERIFY(!Ed3kRooms::parseAdmitText(QStringLiteral("hello")).has_value());
    // a member key as base32 (52) or hex (64)
    ::ed3k::Key32 key{};
    key.fill(7);
    QCOMPARE(Ed3kRooms::keyText(key).size(), 52);
    QCOMPARE(Ed3kRooms::keyFromText(Ed3kRooms::keyText(key)), std::optional{key});
    QCOMPARE(Ed3kRooms::keyFromText(QString::fromLatin1(QByteArray(32, 7).toHex())), std::optional{key});
    QVERIFY(!Ed3kRooms::keyFromText(QStringLiteral("abc")).has_value());
}

void tst_Ed3kRooms::openRoomByLinkPostsBothWays()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);
    QList<IpcMessage> pushes;
    Ed3kRoomsBridge::connectPushes(rb, [&](const IpcMessage& m) { pushes.append(roundTrip(m)); });

    // A makes an open room over IPC
    const IpcMessage made = create(ra, QStringLiteral("Lobby"), 0, QStringLiteral("alice"));
    QVERIFY2(made.fieldBool(0), qPrintable(made.fieldMap(1).value(QStringLiteral("error")).toVariant().toString()));
    const QString link = made.fieldMap(1).value(QStringLiteral("link")).toString();
    QVERIFY2(link.startsWith(QLatin1String("ed3k:room?")) && !link.contains(QLatin1String("&s=")), qPrintable(link));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QVERIFY(ra.find(*room) && ra.find(*room)->owner && ra.find(*room)->canModerate());

    // B joins by the link, takes A as its neighbour
    const IpcMessage joined = join(rb, link, QStringLiteral("bob"));
    QVERIFY(joined.fieldBool(0));
    QCOMPARE(joined.fieldMap(1).value(QStringLiteral("room")).toString(), hexOf(*room));
    // the same link again: the same room
    QCOMPARE(join(rb, link, QStringLiteral("bob")).fieldMap(1).value(QStringLiteral("room")).toString(), hexOf(*room));
    QVERIFY(connectTo(rb, *room, a));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->joined, 30000);
    // the room info reached B: the title shows as the topic
    QTRY_COMPARE_WITH_TIMEOUT(rb.find(*room)->title, QStringLiteral("Lobby"), 30000);
    QVERIFY(!rb.find(*room)->canModerate());

    // A -> B and B -> A
    QVERIFY(post(ra, *room, QStringLiteral("hello from A")).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(texts(rb, *room).contains(QStringLiteral("hello from A")), 30000);
    const IpcMessage sent = post(rb, *room, QStringLiteral("hi from B"));
    QVERIFY(sent.fieldBool(0));
    QCOMPARE(sent.fieldArray(1).size(), 1);
    QTRY_VERIFY_WITH_TIMEOUT(texts(ra, *room).contains(QStringLiteral("hi from B")), 30000);
    // A's post at B: A's nick, a moderator (the owner's member key is in mods)
    const auto& atB = rb.find(*room)->posts;
    const auto fromA = std::ranges::find_if(atB, [](const auto& p) { return p.text == QStringLiteral("hello from A"); });
    QVERIFY(fromA != atB.end());
    QCOMPARE(fromA->nick, QStringLiteral("alice"));
    QVERIFY(fromA->moderator);

    // the pushes of B: the post, a presence of A, the list
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(pushes, [](const IpcMessage& m) {
        return m.type() == IpcMsgType::PushEd3kRoomPost && m.fieldMap(1).value(QStringLiteral("text")).toString() == QStringLiteral("hello from A");
    }), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(pushes, [](const IpcMessage& m) {
        return m.type() == IpcMsgType::PushEd3kRoomPresence && m.fieldString(2) == QStringLiteral("alice");
    }), 30000);
    // the presence carries the member ID (room §6): 16 bytes as hex
    QVERIFY(std::ranges::any_of(pushes, [](const IpcMessage& m) {
        return m.type() == IpcMsgType::PushEd3kRoomPresence && m.fieldString(2) == QStringLiteral("alice")
            && m.fieldString(4).size() == 32;
    }));
    QVERIFY(std::ranges::any_of(pushes, [](const IpcMessage& m) { return m.type() == IpcMsgType::PushEd3kRoomsChanged; }));

    // the list and the posts over IPC
    const QCborArray list = ask(&rb, IpcMessage(IpcMsgType::GetEd3kRooms, 9)).fieldMap(1).value(QStringLiteral("rooms")).toArray();
    QCOMPARE(list.size(), 1);
    const QCborMap row = list.at(0).toMap();
    QCOMPARE(row.value(QStringLiteral("title")).toString(), QStringLiteral("Lobby"));
    QCOMPARE(row.value(QStringLiteral("nick")).toString(), QStringLiteral("bob"));
    QCOMPARE(row.value(QStringLiteral("memberKey")).toString().size(), 52);
    QCOMPARE(row.value(QStringLiteral("memberId")).toString().size(), 32);
    QVERIFY(!row.value(QStringLiteral("owner")).toBool());
    IpcMessage getPosts(IpcMsgType::GetEd3kRoomPosts, 10);
    getPosts.append(hexOf(*room));
    const QCborArray all = ask(&rb, getPosts).fieldArray(1);
    QVERIFY(all.size() >= 2);
    // only those sent from then on (the phone's unread counts). The posts come in order of arrival,
    // each member's clock has its own shift: the last one isn't always the latest `sent`
    qint64 latest = 0;
    for (const auto& p : all)
        latest = std::max(latest, p.toMap().value(QStringLiteral("sent")).toInteger());
    getPosts.append(latest);
    QVERIFY(!ask(&rb, getPosts).fieldArray(1).isEmpty());
    IpcMessage getNewer(IpcMsgType::GetEd3kRoomPosts, 10);
    getNewer.append(hexOf(*room));
    getNewer.append(latest + 1);
    QVERIFY(ask(&rb, getNewer).fieldArray(1).isEmpty());

    // a new nick: in the list at once; the others take it with the next presence, as one
    // presence a minute is the rate (§4.4: the one sent right after the join's is dropped)
    IpcMessage nick(IpcMsgType::SetEd3kRoomNick, 11);
    nick.append(hexOf(*room));
    nick.append(QStringLiteral("robert"));
    QVERIFY(ask(&rb, nick).fieldBool(0));
    QCOMPARE(rb.find(*room)->nick, QStringLiteral("robert"));

    // B leaves: gone from its list, its member key file too
    IpcMessage leave(IpcMsgType::LeaveEd3kRoom, 12);
    leave.append(hexOf(*room));
    QVERIFY(ask(&rb, leave).fieldBool(0));
    QVERIFY(rb.rooms().empty());
    QVERIFY(!QFile::exists(QDir(b.stateDir()).filePath(QStringLiteral("rooms/%1.member").arg(hexOf(*room)))));
}

void tst_Ed3kRooms::closedRoomAdmitRoundTrip()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);

    const IpcMessage made = create(ra, QStringLiteral("Closed"), ED3K_ROOM_CLOSED, QStringLiteral("owner"));
    QVERIFY(made.fieldBool(0));
    const QString link = made.fieldMap(1).value(QStringLiteral("link")).toString();
    QVERIFY(link.contains(QLatin1String("&s=")));   // closed implies private
    QVERIFY(eMule::RoomIdentity::sealedFromGateway(link));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room && ra.find(*room)->closed && ra.find(*room)->isPrivate);

    // the newcomer joins and copies its member key (base32, §1.1)
    QVERIFY(join(rb, link, QStringLiteral("newbie")).fieldBool(0));
    const QString memberKey = rb.memberKeyText(*room);
    QCOMPARE(memberKey.size(), 52);
    // the moderator's core signs the admit; a non-moderator cannot
    IpcMessage admit(IpcMsgType::ModerateEd3kRoom, 4);
    admit.append(hexOf(*room));
    admit.append(qint64(Ed3kRooms::Moderation::Admit));
    admit.append(memberKey);
    admit.append(qint64(0));
    const IpcMessage notMod = ask(&rb, admit);
    QVERIFY(!notMod.fieldBool(0));
    const IpcMessage admitted = ask(&ra, admit);
    QVERIFY(admitted.fieldBool(0));
    const QString text = admitted.fieldMap(1).value(QStringLiteral("admit")).toString();
    QVERIFY(text.startsWith(QLatin1String("ed3k-admit:")));
    // the newcomer imports it, then takes a neighbour
    IpcMessage import(IpcMsgType::ImportEd3kRoomAdmit, 5);
    import.append(text);
    const IpcMessage imported = ask(&rb, import);
    QVERIFY(imported.fieldBool(0));
    QCOMPARE(imported.fieldMap(1).value(QStringLiteral("room")).toString(), hexOf(*room));
    QVERIFY(connectTo(rb, *room, a));
    // the generation key came with the first answer: posting works
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->keyHeld, 30000);
    QVERIFY(post(rb, *room, QStringLiteral("sealed hello")).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(texts(ra, *room).contains(QStringLiteral("sealed hello")), 30000);
    QVERIFY(post(ra, *room, QStringLiteral("welcome")).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(texts(rb, *room).contains(QStringLiteral("welcome")), 30000);

    // the newcomer's identity for a phone: its key, link, nick and the admit
    const auto identityOf = [&room](Ed3kRooms& r) {
        IpcMessage exp(IpcMsgType::ExportEd3kRoomIdentities, 8);
        exp.append(QCborArray{hexOf(*room), QStringLiteral("00")});
        const IpcMessage e = ask(&r, exp);
        return eMule::RoomIdentity::fromCode(e.fieldMap(1).value(QStringLiteral("identities")).toMap().value(hexOf(*room)).toString());
    };
    QVERIFY(Ed3kRoomsBridge::carriesKey(IpcMsgType::ExportEd3kRoomIdentities) && !Ed3kRoomsBridge::carriesKey(IpcMsgType::GetEd3kRooms));
    {
        const auto id = identityOf(rb);
        QVERIFY(id && id->isPrivate());
        ::ed3k::Key32 seed{};
        std::copy(id->seed.cbegin(), id->seed.cend(), reinterpret_cast<char*>(seed.data()));
        QCOMPARE(Ed3kRooms::keyText(*::ed3k::roomMemberKey(seed)), memberKey);
        QVERIFY(Ed3kRooms::sameRoomLink(id->link, link));
        QCOMPARE(id->nick, QStringLiteral("newbie"));
        QCOMPARE(Ed3kRooms::admitText(*room, std::as_bytes(std::span{id->admit.constData(), std::size_t(id->admit.size())})), text);
    }
    // the admit is saved with the room
    QFile saved(db.path() + QStringLiteral("/ed3k/rooms/joined.cbor"));
    if (!saved.exists())
        saved.setFileName(db.path() + QStringLiteral("/rooms/joined.cbor"));
    QVERIFY(saved.open(QIODevice::ReadOnly));
    QVERIFY(!QCborValue::fromCbor(saved.readAll()).toArray().at(0).toMap().value(QStringLiteral("admit")).toByteArray().isEmpty());

    // a new generation by the moderator
    IpcMessage gen(IpcMsgType::ModerateEd3kRoom, 6);
    gen.append(hexOf(*room));
    gen.append(qint64(Ed3kRooms::Moderation::NewGeneration));
    gen.append(QString());
    gen.append(qint64(0));
    const IpcMessage g = ask(&ra, gen);
    QVERIFY(g.fieldBool(0));
    QVERIFY(g.fieldMap(1).value(QStringLiteral("generation")).toInteger() >= 2);
    // a garbled admit is refused
    IpcMessage bad(IpcMsgType::ImportEd3kRoomAdmit, 7);
    bad.append(QStringLiteral("ed3k-admit:nonsense"));
    QCOMPARE(ask(&rb, bad).fieldMap(1).value(QStringLiteral("error")).toInteger(), qint64(::ed3k::Error::Malformed));
}

void tst_Ed3kRooms::banDropsPosts()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);

    const IpcMessage made = create(ra, QStringLiteral("Open"), 0, QStringLiteral("mod"));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QVERIFY(join(rb, made.fieldMap(1).value(QStringLiteral("link")).toString(), QStringLiteral("troll")).fieldBool(0));
    QVERIFY(connectTo(rb, *room, a));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->joined, 30000);
    QVERIFY(post(rb, *room, QStringLiteral("spam 1")).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(texts(ra, *room).contains(QStringLiteral("spam 1")), 30000);

    // A bans B's member key (from its post): B's posts go, also the one held
    QSignalSpy removed(&ra, &Ed3kRooms::postsRemoved);
    QSignalSpy notices(&ra, &Ed3kRooms::notice);
    const auto& posts = ra.find(*room)->posts;
    const auto spam = std::ranges::find_if(posts, [](const auto& p) { return p.text == QStringLiteral("spam 1"); });
    QVERIFY(spam != posts.end());
    const auto troll = spam->author;   // the deque changes below
    // a ban that keeps them first: nothing goes, new ones are refused
    IpcMessage keep(IpcMsgType::ModerateEd3kRoom, 3);
    keep.append(hexOf(*room));
    keep.append(qint64(Ed3kRooms::Moderation::BanKeep));
    keep.append(Ed3kRooms::keyText(troll));
    keep.append(qint64(a.now().unixS + 3600));
    QVERIFY(ask(&ra, keep).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(ra.memberStatus(*room, troll) & ED3K_ROOM_MEMBER_BANNED_KEEP, 10000);
    (void)post(rb, *room, QStringLiteral("spam kept out"));
    QTest::qWait(1500);
    QVERIFY(texts(ra, *room).contains(QStringLiteral("spam 1")));
    QVERIFY(!texts(ra, *room).contains(QStringLiteral("spam kept out")));
    QCOMPARE(removed.count(), 0);
    notices.clear();
    IpcMessage ban(IpcMsgType::ModerateEd3kRoom, 4);
    ban.append(hexOf(*room));
    ban.append(qint64(Ed3kRooms::Moderation::Ban));
    ban.append(Ed3kRooms::keyText(troll));
    ban.append(qint64(a.now().unixS + 3600));
    QVERIFY(ask(&ra, ban).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(!texts(ra, *room).contains(QStringLiteral("spam 1")), 10000);
    QVERIFY(removed.count() >= 1);
    QVERIFY(std::ranges::any_of(notices, [](const QList<QVariant>& n) { return n.at(1).toInt() == int(Ed3kRooms::Notice::Banned); }));
    // the moderator's ban list and member status (menus, "Banned members...")
    QCOMPARE(ra.bans(*room).size(), std::size_t(1));
    QVERIFY(ra.bans(*room).front().member == troll);
    QVERIFY(ra.memberStatus(*room, troll) & ED3K_ROOM_MEMBER_BANNED);
    // a later post of B does not show at A
    (void)post(rb, *room, QStringLiteral("spam 2"));
    QTest::qWait(1500);
    QVERIFY(!texts(ra, *room).contains(QStringLiteral("spam 2")));

    // lifted: B posts again
    IpcMessage lift(IpcMsgType::ModerateEd3kRoom, 5);
    lift.append(hexOf(*room));
    lift.append(qint64(Ed3kRooms::Moderation::Lift));
    lift.append(Ed3kRooms::keyText(troll));
    lift.append(qint64(0));
    QVERIFY(ask(&ra, lift).fieldBool(0));
    QVERIFY(ra.bans(*room).empty());
    QCOMPARE(ra.memberStatus(*room, troll) & ED3K_ROOM_MEMBER_BANNED, 0u);
}

void tst_Ed3kRooms::roomsAcrossRestart()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    const std::uint16_t aPort = a.udpPort();
    auto ra = std::make_unique<Ed3kRooms>(a);
    Ed3kRooms rb(b);

    const IpcMessage made = create(*ra, QStringLiteral("Kept"), ED3K_ROOM_PRIVATE, QStringLiteral("keeper"));
    QVERIFY(made.fieldBool(0));
    const QString link = made.fieldMap(1).value(QStringLiteral("link")).toString();
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    const auto memberKey = ra->find(*room)->memberKey;
    // the secrets: owner-only files, never the link in a log
    const QString dir = QDir(a.stateDir()).filePath(QStringLiteral("rooms"));
    const QString memberFile = QDir(dir).filePath(QStringLiteral("%1.member").arg(hexOf(*room)));
    QVERIFY(QFile::exists(memberFile));
    QCOMPARE(QFile(memberFile).size(), 32);
#ifndef Q_OS_WIN
    QCOMPARE(QFile::permissions(memberFile) & (QFileDevice::ReadGroup | QFileDevice::ReadOther), QFileDevice::Permissions());
    QCOMPARE(QFile::permissions(QDir(dir).filePath(QStringLiteral("joined.cbor"))) & (QFileDevice::ReadGroup | QFileDevice::ReadOther),
             QFileDevice::Permissions());
#endif

    // A restarts: the room is joined again, as owner, with the same member key and nick
    a.stop();
    QVERIFY(ra->rooms().empty());
    QVERIFY(a.start(loopback(da.path(), aPort)));
    const auto* again = ra->find(*room);
    QVERIFY(again);
    QVERIFY(again->owner);
    // the handed-out link carries the title as dn (room.md §1.3)
    QVERIFY(link.endsWith(QStringLiteral("&dn=Kept")));
    QCOMPARE(Ed3kRooms::linkWithName(again->link, again->title), link);
    QCOMPARE(again->nick, QStringLiteral("keeper"));
    // the room info of the last run shows before a neighbour sends one
    QCOMPARE(again->title, QStringLiteral("Kept"));
    QVERIFY(again->canModerate());
    QVERIFY(again->memberKey == memberKey);
    // a new Ed3kRooms on the running node (the daemon's start order) finds it too
    ra = std::make_unique<Ed3kRooms>(a);
    QVERIFY(ra->find(*room) && ra->find(*room)->owner);

    // and it works: B joins, posts reach the restarted owner
    QVERIFY(join(rb, link, QStringLiteral("guest")).fieldBool(0));
    QVERIFY(connectTo(rb, *room, a));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->joined, 30000);
    QVERIFY(post(rb, *room, QStringLiteral("still here?")).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(texts(*ra, *room).contains(QStringLiteral("still here?")), 30000);
    // the owner can still set the info (the room key came back from its file)
    IpcMessage info(IpcMsgType::SetEd3kRoomInfo, 8);
    info.append(hexOf(*room));
    info.append(QStringLiteral("Kept, renamed"));
    info.append(QStringLiteral("new about"));
    info.append(qint64(0));
    info.append(QCborArray{Ed3kRooms::keyText(memberKey)});
    QVERIFY(ask(ra.get(), info).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(rb.find(*room)->title, QStringLiteral("Kept, renamed"), 30000);
}

// owner restarts without its member key file (cleanup): the new member key goes into the mods
void tst_Ed3kRooms::ownerWithLostMemberKeyIsModeratorAgain()
{
    QTemporaryDir da;
    QVERIFY(da.isValid());
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    const std::uint16_t aPort = a.udpPort();
    Ed3kRooms ra(a);
    const IpcMessage made = create(ra, QStringLiteral("Mine"), 0, QStringLiteral("owner"));
    QVERIFY(made.fieldBool(0));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    const auto oldKey = ra.find(*room)->memberKey;
    QVERIFY(ra.find(*room)->isModerator(oldKey));

    a.stop();
    QVERIFY(QFile::remove(QDir(a.stateDir()).filePath(QStringLiteral("rooms/%1.member").arg(hexOf(*room)))));
    QVERIFY(a.start(loopback(da.path(), aPort)));
    const auto* again = ra.find(*room);
    QVERIFY(again && again->owner);
    QVERIFY(again->memberKey != oldKey);
    QTRY_VERIFY_WITH_TIMEOUT(ra.find(*room)->isModerator(ra.find(*room)->memberKey), 10000);
    QVERIFY(ra.find(*room)->isModerator(oldKey));   // only added, nothing dropped
}

// §6 star: a post stored without it gets it once its author is a moderator (and redraws)
void tst_Ed3kRooms::starFollowsCurrentMods()
{
    eMule::Ed3kRoomTab tab(QStringLiteral("00"), [](const QString&) {},
        [](const eMule::Ed3kRoomTab::Post& p, const QString&, bool, const QString&) {
            return (p.moderator ? QStringLiteral("STAR ") : QString()) + p.text.toHtmlEscaped();
        });
    eMule::Ed3kRoomTab::Post p;
    p.id = QStringLiteral("01");
    p.author = QStringLiteral("newkey");
    p.text = QStringLiteral("hello");
    tab.setPosts({p});
    const auto shown = [&] { return tab.log()->document()->toPlainText(); };
    QVERIFY(shown().contains(QStringLiteral("hello")));
    QVERIFY(!shown().contains(QStringLiteral("STAR")));
    tab.setRow(QCborMap{{QStringLiteral("mods"), QCborArray{QStringLiteral("newkey")}}});
    QVERIFY(shown().contains(QStringLiteral("STAR hello")));
    tab.setRow(QCborMap{{QStringLiteral("mods"), QCborArray{}}});
    QVERIFY(!shown().contains(QStringLiteral("STAR")));
}

// §2.5: reply_to round trip; the post shows a quoted line of its post, or that it answers
// a post not held (room.md: a reply_to naming no held post)
void tst_Ed3kRooms::replyRoundTripShowsTheQuotedLine()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);
    const IpcMessage made = create(ra, QStringLiteral("Talk"), 0, QStringLiteral("alice"));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QVERIFY(join(rb, made.fieldMap(1).value(QStringLiteral("link")).toString(), QStringLiteral("bob")).fieldBool(0));
    QVERIFY(connectTo(rb, *room, a));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->joined, 30000);
    QVERIFY(post(ra, *room, QStringLiteral("who has the film?")).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(texts(rb, *room).contains(QStringLiteral("who has the film?")), 30000);
    const auto& atB = rb.find(*room)->posts;
    const auto question = std::ranges::find_if(atB, [](const auto& p) { return p.text == QStringLiteral("who has the film?"); });
    QVERIFY(question != atB.end());
    // copied: B's own post below grows the deque, which invalidates `question`
    const auto questionRaw = question->id;
    const QString questionId = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(questionRaw.data()), 16).toHex());
    QVERIFY(post(rb, *room, QStringLiteral("I do"), questionId).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(texts(ra, *room).contains(QStringLiteral("I do")), 30000);
    const auto& atA = ra.find(*room)->posts;
    const auto answer = std::ranges::find_if(atA, [](const auto& p) { return p.text == QStringLiteral("I do"); });
    QVERIFY(answer != atA.end() && answer->replyTo.has_value());
    QVERIFY(*answer->replyTo == questionRaw);
    // over IPC and in the tab: the quoted parent
    auto tab = tabOf(*room);
    tab->setRow(rowOf(ra, *room));
    auto posts = postsOf(ra, *room);
    tab->setPosts(posts);
    QVERIFY2(tab->log()->toPlainText().contains(QStringLiteral("] I do")), qPrintable(tab->log()->toPlainText()));
    QVERIFY(tab->log()->toPlainText().contains(QStringLiteral("who has the film?] I do")));
    // a reply whose post is not held
    eMule::Ed3kRoomTab::Post orphan = posts.last();
    orphan.id = QStringLiteral("ff").repeated(16);
    orphan.replyTo = QStringLiteral("ee").repeated(16);
    orphan.text = QStringLiteral("late");
    orphan.sent = posts.last().sent + 1;
    QVERIFY(tab->addPost(orphan));
    QVERIFY(tab->log()->toPlainText().contains(QStringLiteral("[answer to a post not held] late")));
    // the pending reply of the input is taken once
    tab->setReplyTo(questionId);
    QCOMPARE(tab->takeReplyTo(), questionId);
    QVERIFY(tab->replyTo().isEmpty());
}

// §2.8: an own post edited, then taken back: one line at both, kept across a restart
void tst_Ed3kRooms::postEditedAndDeleted()
{
    thePrefs.setEd3kRoomHistoryStore(true);
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);
    const IpcMessage made = create(ra, QStringLiteral("Talk"), 1, QStringLiteral("alice"));   // private: sealed
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QVERIFY(join(rb, made.fieldMap(1).value(QStringLiteral("link")).toString(), QStringLiteral("bob")).fieldBool(0));
    QVERIFY(connectTo(rb, *room, a));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->joined, 30000);
    // a tab at B fed by the pushes
    auto tab = tabOf(*room);
    Ed3kRoomsBridge::connectPushes(rb, [&](const IpcMessage& m) {
        const IpcMessage r = roundTrip(m);
        if (r.type() == IpcMsgType::PushEd3kRoomPost)
            tab->addPost(eMule::Ed3kRoomTab::postFrom(r.fieldMap(1)));
    });
    const IpcMessage posted = post(ra, *room, QStringLiteral("helo"));
    QVERIFY(posted.fieldBool(0));
    const QString id = posted.fieldArray(1).first().toString();
    QTRY_VERIFY_WITH_TIMEOUT(tab->posts().size() == 1, 30000);
    const auto change = [&](Ed3kRooms& rooms, const QString& text, bool retract) {
        IpcMessage m(IpcMsgType::PostEd3kRoom, 4);
        m.append(hexOf(*room));
        m.append(text);
        m.append(QString());
        m.append(false);
        m.append(id);
        m.append(retract);
        return ask(&rooms, m);
    };
    QCOMPARE(rowOf(ra, *room).value(QStringLiteral("editSecs")).toInteger(), 900);
    QCOMPARE(rowOf(ra, *room).value(QStringLiteral("retractSecs")).toInteger(), 3600);
    // not B's
    QVERIFY(!change(rb, QStringLiteral("mine"), false).fieldBool(0));
    QVERIFY(change(ra, QStringLiteral("hello"), false).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(tab->posts().first().text == QStringLiteral("hello"), 30000);
    QVERIFY(tab->posts().first().edited);
    QCOMPARE(tab->posts().size(), 1);
    QVERIFY2(tab->log()->toPlainText().contains(QStringLiteral("hello (edited)")), qPrintable(tab->log()->toPlainText()));
    QCOMPARE(postsOf(ra, *room).size(), 1);
    QCOMPARE(postsOf(ra, *room).first().text, QStringLiteral("hello"));
    // own posts only, in time
    auto tabA = tabOf(*room);
    tabA->setRow(rowOf(ra, *room));
    auto own = postsOf(ra, *room).first();
    QVERIFY(tabA->canChange(own, false) && tabA->canChange(own, true));
    own.sent -= 901;
    QVERIFY(!tabA->canChange(own, false) && tabA->canChange(own, true));
    own.sent -= 3600;
    QVERIFY(tabA->canChange(own, true));   // a moderator at any time
    QCborMap plain = rowOf(ra, *room);
    plain.insert(QStringLiteral("mods"), QCborArray());
    tabA->setRow(plain);
    QVERIFY(!tabA->canChange(own, true));
    tab->setRow(rowOf(rb, *room));
    QVERIFY(!tab->canChange(tab->posts().first(), true));

    QVERIFY(change(ra, {}, true).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(tab->posts().first().retracted, 30000);
    QVERIFY(tab->posts().first().text.isEmpty());
    QCOMPARE(tab->posts().size(), 1);
    QVERIFY(tab->log()->toPlainText().contains(QStringLiteral("Message deleted")));
    QVERIFY(!tab->log()->toPlainText().contains(QStringLiteral("hello")));
    // final
    QVERIFY(!change(ra, QStringLiteral("back"), false).fieldBool(0));

    const std::uint16_t bPort = b.udpPort();
    b.stop();
    eMule::ed3k::flushBlobWrites();
    QVERIFY(b.start(loopback(db.path(), bPort)));
    const auto again = postsOf(rb, *room);
    QCOMPARE(again.size(), 1);
    QVERIFY(again.first().retracted);
}

// §2.8: the moderator (owner) deletes a member's message at any time, a member nobody else's;
// a moderator dropped from the mods: the message is back
void tst_Ed3kRooms::moderatorDeletesMembersPost()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);
    const IpcMessage made = create(ra, QStringLiteral("Links"), 1, QStringLiteral("alice"));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QVERIFY(join(rb, made.fieldMap(1).value(QStringLiteral("link")).toString(), QStringLiteral("bob")).fieldBool(0));
    QVERIFY(connectTo(rb, *room, a));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->joined && !rb.find(*room)->mods.empty(), 30000);
    const auto remove = [&](Ed3kRooms& rooms, const QString& id) {
        IpcMessage m(IpcMsgType::PostEd3kRoom, 4);
        m.append(hexOf(*room));
        m.append(QString());
        m.append(QString());
        m.append(false);
        m.append(id);
        m.append(true);
        return ask(&rooms, m).fieldBool(0);
    };
    const IpcMessage byA = post(ra, *room, QStringLiteral("rules"));
    const IpcMessage byB = post(rb, *room, QStringLiteral("a link"));
    QVERIFY(byA.fieldBool(0) && byB.fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(postsOf(ra, *room).size() == 2 && postsOf(rb, *room).size() == 2, 30000);
    const auto linkAt = [&](Ed3kRooms& rooms) {
        const auto posts = postsOf(rooms, *room);
        const auto it = std::ranges::find(posts, byB.fieldArray(1).first().toString(), &eMule::Ed3kRoomTab::Post::id);
        return it != posts.end() ? *it : eMule::Ed3kRoomTab::Post{};
    };
    // the menu: old posts too, never an edit; the member not the moderator's
    auto tabA = tabOf(*room);
    tabA->setRow(rowOf(ra, *room));
    auto old = linkAt(ra);
    old.sent -= 7 * 24 * 3600;
    QVERIFY(tabA->canChange(old, true) && !tabA->canChange(old, false));
    auto tabB = tabOf(*room);
    tabB->setRow(rowOf(rb, *room));
    for (const auto& p : postsOf(rb, *room))
        QCOMPARE(tabB->canChange(p, true), p.text == QStringLiteral("a link"));

    QVERIFY(!remove(rb, byA.fieldArray(1).first().toString()));
    QVERIFY(remove(ra, byB.fieldArray(1).first().toString()));
    QTRY_VERIFY_WITH_TIMEOUT(linkAt(rb).retracted, 30000);
    QVERIFY(linkAt(ra).retracted && linkAt(rb).text.isEmpty());
    QCOMPARE(postsOf(rb, *room).size(), 2);

    QVERIFY(ra.setInfo(*room, QStringLiteral("Links"), QString(), 0, {}).has_value());
    QTRY_VERIFY_WITH_TIMEOUT(linkAt(rb).text == QStringLiteral("a link"), 30000);
    QVERIFY(!linkAt(rb).retracted);
}

// §2.8: a change is shown as a post only while its target is held and it doesn't count
void tst_Ed3kRooms::changeWithoutItsTargetIsNotShown()
{
    Ed3kRooms::Room r;
    const auto add = [&r](std::uint8_t id, const char* text, std::uint8_t edits, bool counted, std::uint64_t sent) {
        Ed3kRooms::Post p;
        p.id[0] = id;
        p.sent = sent;
        p.text = QString::fromUtf8(text);
        if (edits != 0) {
            p.edits.emplace();
            (*p.edits)[0] = edits;
        }
        p.counted = counted;
        r.posts.push_back(p);
        r.postIds.insert(p.id);
    };
    const auto texts = [&r] {
        QStringList out;
        for (const auto& p : Ed3kRooms::shownPosts(r))
            out << p.text;
        return out;
    };
    add(5, "late", 1, false, 2000);
    QCOMPARE(texts(), QStringList());
    QVERIFY(!Ed3kRooms::shownPost(r, r.posts.front().id));
    add(1, "first", 0, false, 1000);
    QCOMPARE(texts(), (QStringList{QStringLiteral("late"), QStringLiteral("first")}));
    // of one second the higher id
    add(7, "seven", 1, true, 1001);
    add(6, "six", 1, true, 1001);
    QCOMPARE(texts(), (QStringList{QStringLiteral("late"), QStringLiteral("seven")}));
    // the target leaves first
    r.postIds.erase(r.posts[1].id);
    r.posts.erase(r.posts.begin() + 1);
    QCOMPARE(texts(), QStringList());
}

// §6: a member muted here alone, kept across a restart (joined.cbor); its posts not drawn
void tst_Ed3kRooms::muteIsKeptAndHidesPosts()
{
    QTemporaryDir da;
    QVERIFY(da.isValid());
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    const std::uint16_t aPort = a.udpPort();
    auto ra = std::make_unique<Ed3kRooms>(a);
    const IpcMessage made = create(*ra, QStringLiteral("Quiet"), 0, QStringLiteral("me"));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    const QString troll = QStringLiteral("ab").repeated(16);
    QVERIFY(Ed3kRoomsBridge::isRoomsRequest(IpcMsgType::MuteEd3kRoomMember));
    IpcMessage mute(IpcMsgType::MuteEd3kRoomMember, 30);
    mute.append(hexOf(*room));
    mute.append(troll);
    mute.append(true);
    QVERIFY(ask(ra.get(), mute).fieldBool(0));
    IpcMessage bad(IpcMsgType::MuteEd3kRoomMember, 31);
    bad.append(hexOf(*room));
    bad.append(QStringLiteral("ab"));
    bad.append(true);
    QVERIFY(!ask(ra.get(), bad).fieldBool(0));
    QCOMPARE(rowOf(*ra, *room).value(QStringLiteral("muted")).toArray(), QCborArray{troll});

    // a restart: still muted
    a.stop();
    QVERIFY(a.start(loopback(da.path(), aPort)));
    ra = std::make_unique<Ed3kRooms>(a);
    QVERIFY(ra->find(*room));
    QCOMPARE(rowOf(*ra, *room).value(QStringLiteral("muted")).toArray(), QCborArray{troll});

    // the tab draws no post of that member ID; unmuted, it does again
    auto tab = tabOf(*room);
    tab->setRow(rowOf(*ra, *room));
    eMule::Ed3kRoomTab::Post p;
    p.id = QStringLiteral("01").repeated(16);
    p.author = QStringLiteral("x").repeated(52);
    p.authorId = troll;
    p.nick = QStringLiteral("troll");
    p.sent = 100;
    p.text = QStringLiteral("buy cheap");
    eMule::Ed3kRoomTab::Post q = p;
    q.id = QStringLiteral("02").repeated(16);
    q.authorId = QStringLiteral("cd").repeated(16);
    q.text = QStringLiteral("hello");
    q.sent = 101;
    tab->setPosts({p, q});
    QVERIFY(tab->isMuted(troll));
    QVERIFY(!tab->log()->toPlainText().contains(QStringLiteral("buy cheap")));
    QVERIFY(tab->log()->toPlainText().contains(QStringLiteral("hello")));
    IpcMessage unmute(IpcMsgType::MuteEd3kRoomMember, 32);
    unmute.append(hexOf(*room));
    unmute.append(troll);
    unmute.append(false);
    QVERIFY(ask(ra.get(), unmute).fieldBool(0));
    tab->setRow(rowOf(*ra, *room));
    QVERIFY(tab->log()->toPlainText().contains(QStringLiteral("buy cheap")));
}

// #17: a newcomer of a closed room is refused with ROOM_MEMBER: the row says so, the tab
// shows the own member key to send, "Import admit" is offered; an open room offers no import
void tst_Ed3kRooms::roomMemberShowsTheMemberKey()
{
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);
    const IpcMessage made = create(ra, QStringLiteral("Members"), ED3K_ROOM_CLOSED, QStringLiteral("owner"));
    QVERIFY(made.fieldBool(0));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QVERIFY(join(rb, made.fieldMap(1).value(QStringLiteral("link")).toString(), QStringLiteral("newbie")).fieldBool(0));
    // before any refusal: a room with `s` whose info is not known yet offers no import
    auto tab = tabOf(*room);
    tab->setRow(rowOf(rb, *room));
    QVERIFY(!tab->admitImportable());
    QVERIFY(!tab->showsMemberKeyBar());
    QSignalSpy notices(&rb, &Ed3kRooms::notice);
    QVERIFY(connectTo(rb, *room, a));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->notAdmitted, 30000);
    QVERIFY(std::ranges::any_of(notices, [](const QList<QVariant>& n) {
        return n.at(1).toInt() == int(Ed3kRooms::Notice::Refused) && n.at(2).toULongLong() == ED3K_ROOM_MEMBER;
    }));
    const QCborMap row = rowOf(rb, *room);
    QVERIFY(row.value(QStringLiteral("notAdmitted")).toBool());
    tab->setRow(row);
    QVERIFY(tab->showsMemberKeyBar());
    QVERIFY(tab->admitImportable());
    const auto* edit = tab->findChild<QLineEdit*>();
    QVERIFY(edit);
    QCOMPARE(edit->text(), rb.memberKeyText(*room));
    QCOMPARE(edit->text().size(), 52);

    // an open private room: never for its `s` alone
    const IpcMessage open = create(ra, QStringLiteral("Private"), ED3K_ROOM_PRIVATE, QStringLiteral("owner"));
    const auto openRoom = Ed3kRooms::roomFrom(open.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(openRoom.has_value());
    auto openTab = tabOf(*openRoom);
    openTab->setRow(rowOf(ra, *openRoom));
    QVERIFY(openTab->row().value(QStringLiteral("private")).toBool());
    QVERIFY(!openTab->admitImportable());
}

// hops.md §1: a room made while hiding is under the anonymous key and stays there: its calls
// and events go to that node, it waits (listed) while hiding is off, the key is kept
void tst_Ed3kRooms::anonymousRoomKeepsItsKey()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Ed3kHideSettings hide;
    hide.on = true;
    Ed3kSession a;
    a.setHideSettings(hide);
    QVERIFY(a.start(loopback(dir.path())));
    QVERIFY(a.hide().hiding());
    auto ra = std::make_unique<Ed3kRooms>(a);

    const IpcMessage made = create(*ra, QStringLiteral("Hidden"), 0, QStringLiteral("anon"));
    QVERIFY(made.fieldBool(0));
    const QString link = made.fieldMap(1).value(QStringLiteral("link")).toString();
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QCOMPARE(ra->find(*room)->key, ::ed3k::KeyKind::Anon);
    QCOMPARE(rowOf(*ra, *room).value(QStringLiteral("key")).toString(), QStringLiteral("Anonymous"));
    // the anonymous node has the room: a post goes there
    QVERIFY(post(*ra, *room, QStringLiteral("hello")).fieldBool(0));

    // keyed events: the node key's event for this room is not this room's
    bool handled = false;
    emit a.eventPolled(::ed3k::Event{::ed3k::event::RoomKeyMissing{*room, 7}}, &handled);
    QVERIFY(!ra->find(*room)->keyMissing);
    handled = false;
    emit a.keyedEventPolled(::ed3k::Event{::ed3k::event::RoomKeyMissing{*room, 7}}, ::ed3k::KeyKind::Anon, &handled);
    QVERIFY(handled);
    QVERIFY(ra->find(*room)->keyMissing);

    // hiding off: listed, waiting; nothing falls back to the node key
    a.setHideSettings(Ed3kHideSettings{});
    QVERIFY(!a.hide().hiding());
    QVERIFY(ra->find(*room));
    QVERIFY(ra->find(*room)->waitingHide);
    QVERIFY(rowOf(*ra, *room).value(QStringLiteral("waitingHide")).toBool());
    QVERIFY(!post(*ra, *room, QStringLiteral("not now")).fieldBool(0));
    QVERIFY(!join(*ra, link, QStringLiteral("anon")).fieldBool(0));

    // hiding on: joined again under the anonymous key
    a.setHideSettings(hide);
    QVERIFY(a.hide().hiding());
    QVERIFY(!ra->find(*room)->waitingHide);
    QCOMPARE(ra->find(*room)->key, ::ed3k::KeyKind::Anon);
    QVERIFY(post(*ra, *room, QStringLiteral("back")).fieldBool(0));

    // the key is kept across a restart: without hiding it waits, with hiding it is joined
    a.stop();
    a.setHideSettings(Ed3kHideSettings{});
    QVERIFY(a.start(loopback(dir.path())));
    ra = std::make_unique<Ed3kRooms>(a);
    QVERIFY(ra->find(*room));
    QVERIFY(ra->find(*room)->waitingHide);
    QCOMPARE(ra->find(*room)->key, ::ed3k::KeyKind::Anon);
    QCOMPARE(ra->find(*room)->title, QStringLiteral("Hidden"));
    a.setHideSettings(hide);
    QVERIFY(!ra->find(*room)->waitingHide);

    // made without hiding: the node key
    a.setHideSettings(Ed3kHideSettings{});
    const IpcMessage plain = create(*ra, QStringLiteral("Plain"), 0, QStringLiteral("me"));
    QVERIFY(plain.fieldBool(0));
    const auto plainRoom = Ed3kRooms::roomFrom(plain.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(plainRoom.has_value());
    QCOMPARE(ra->find(*plainRoom)->key, ::ed3k::KeyKind::Node);
    QCOMPARE(rowOf(*ra, *plainRoom).value(QStringLiteral("key")).toString(), QStringLiteral("Node"));
}

// leave: the room key stays (a join by the link makes the owner again) unless asked to drop it
void tst_Ed3kRooms::leaveKeepsOrDropsTheRoomKey()
{
    QTemporaryDir da;
    QVERIFY(da.isValid());
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    Ed3kRooms ra(a);
    const IpcMessage made = create(ra, QStringLiteral("Mine"), 0, QStringLiteral("owner"));
    QVERIFY(made.fieldBool(0));
    const QString link = made.fieldMap(1).value(QStringLiteral("link")).toString();
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    const QDir dir(QDir(a.stateDir()).filePath(QStringLiteral("rooms")));
    const auto ownerFiles = [&] { return dir.entryList({QStringLiteral("owner-*.key")}, QDir::Files).size(); };
    QCOMPARE(ownerFiles(), 1);

    const auto leave = [&](bool drop) {
        IpcMessage m(IpcMsgType::LeaveEd3kRoom, 20);
        m.append(hexOf(*room));
        m.append(drop);
        return ask(&ra, m).fieldBool(0);
    };
    // kept: back by the link as owner
    QVERIFY(leave(false));
    QCOMPARE(ownerFiles(), 1);
    QVERIFY(join(ra, link, QStringLiteral("owner")).fieldBool(0));
    QVERIFY(ra.find(*room) && ra.find(*room)->owner);
    // dropped: back by the link as a plain member
    QVERIFY(leave(true));
    QCOMPARE(ownerFiles(), 0);
    QVERIFY(join(ra, link, QStringLiteral("owner")).fieldBool(0));
    QVERIFY(ra.find(*room) && !ra.find(*room)->owner);
}

// ed3k.roomHistoryStore: the posts come back from rooms/<room>.posts after a restart, even
// with no member online to give its history; off deletes the files
void tst_Ed3kRooms::postsStoredAcrossRestart()
{
    thePrefs.setEd3kRoomHistoryStore(true);
    thePrefs.setEd3kRoomHistoryMax(Preferences::kMinEd3kRoomHistoryMax);
    QTemporaryDir da;
    QVERIFY(da.isValid());
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    const std::uint16_t aPort = a.udpPort();
    Ed3kRooms ra(a);
    const IpcMessage made = create(ra, QStringLiteral("Alone"), 0, QStringLiteral("solo"));
    QVERIFY(made.fieldBool(0));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QVERIFY(post(ra, *room, QStringLiteral("first")).fieldBool(0));
    QVERIFY(post(ra, *room, QStringLiteral("second")).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(texts(ra, *room), (QStringList{QStringLiteral("first"), QStringLiteral("second")}), 10000);

    // the stop writes them at once; the restart shows them before any neighbour
    a.stop();
    QVERIFY(ra.rooms().empty());
    const QString file = QDir(QDir(a.stateDir()).filePath(QStringLiteral("rooms"))).filePath(hexOf(*room) + QStringLiteral(".posts"));
    QVERIFY(a.start(loopback(da.path(), aPort)));
    QCOMPARE(texts(ra, *room), (QStringList{QStringLiteral("first"), QStringLiteral("second")}));
    QCOMPARE(postsOf(ra, *room).size(), 2);
    eMule::ed3k::flushBlobWrites();
    QVERIFY(QFile::exists(file));
#ifndef Q_OS_WIN
    QCOMPARE(QFile::permissions(file) & (QFileDevice::ReadGroup | QFileDevice::ReadOther), QFileDevice::Permissions());
#endif
    // new posts after the restart join them, no repeat
    QVERIFY(post(ra, *room, QStringLiteral("third")).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(texts(ra, *room).size(), 3, 10000);
    QCOMPARE(texts(ra, *room).count(QStringLiteral("first")), 1);

    // off: the files go, the posts stay in memory
    thePrefs.setEd3kRoomHistoryStore(false);
    ra.applyHistoryPrefs();
    eMule::ed3k::flushBlobWrites();
    QVERIFY(!QFile::exists(file));
    QCOMPARE(texts(ra, *room).size(), 3);
    a.stop();
    eMule::ed3k::flushBlobWrites();
    QVERIFY(!QFile::exists(file));
    // the node keeps its history in rooms.dat (room.md §4.3): the 24 h come back without the file
    QVERIFY(a.start(loopback(da.path(), aPort)));
    QCOMPARE(texts(ra, *room).size(), 3);
    QCOMPARE(texts(ra, *room).count(QStringLiteral("first")), 1);
    // without rooms.dat too: nothing
    a.stop();
    eMule::ed3k::flushBlobWrites();
    QVERIFY(QFile::remove(QDir(a.stateDir()).filePath(QStringLiteral("rooms.dat"))));
    QVERIFY(a.start(loopback(da.path(), aPort)));
    QVERIFY(texts(ra, *room).isEmpty());
    thePrefs.setEd3kRoomHistoryStore(true);
    ra.applyHistoryPrefs();
}

// §2.5: the post id formula changed: posts stored under old ids take the new ones, pairs
// already stored twice become one line
// ToDo: remove with Ed3kRooms::renamePost once all clients use the new post id formula
void tst_Ed3kRooms::postsOfOldIdFormulaMerged()
{
    thePrefs.setEd3kRoomHistoryStore(true);
    QTemporaryDir da;
    QVERIFY(da.isValid());
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    const std::uint16_t aPort = a.udpPort();
    Ed3kRooms ra(a);
    const IpcMessage made = create(ra, QStringLiteral("Alone"), 0, QStringLiteral("solo"));
    QVERIFY(made.fieldBool(0));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    const QStringList all{QStringLiteral("first"), QStringLiteral("second"), QStringLiteral("third")};
    for (const QString& t : all)
        QVERIFY(post(ra, *room, t).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(texts(ra, *room), all, 10000);
    a.stop();
    eMule::ed3k::flushBlobWrites();

    const QString file = QDir(QDir(a.stateDir()).filePath(QStringLiteral("rooms"))).filePath(hexOf(*room) + QStringLiteral(".posts"));
    const auto read = [&] {
        QFile f(file);
        return f.open(QIODevice::ReadOnly) ? QCborValue::fromCbor(f.readAll()).toArray() : QCborArray{};
    };
    const QCborArray now = read();
    QCOMPARE(now.size(), 3);
    const auto idOf = [](const QCborArray& l, qsizetype i) { return l.at(i).toMap().value(QStringLiteral("id")).toByteArray(); };
    // first: old id alone; second: old id, and again under the new one without a nick; third
    // answers the first by its old id
    QCborArray old;
    const QByteArray oldFirst(16, '\x11');
    QCborMap m = now.at(0).toMap();
    m[QStringLiteral("id")] = oldFirst;
    m[QStringLiteral("nick")] = QStringLiteral("solo");
    old.append(m);
    m = now.at(1).toMap();
    m[QStringLiteral("id")] = QByteArray(16, '\x22');
    m[QStringLiteral("nick")] = QStringLiteral("solo");
    old.append(m);
    m = now.at(2).toMap();
    m[QStringLiteral("replyTo")] = oldFirst;
    old.append(m);
    m = now.at(1).toMap();
    m[QStringLiteral("nick")] = QString();
    old.append(m);
    {
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(old.toCborValue().toCbor());
    }
    QVERIFY(a.start(loopback(da.path(), aPort)));
    QCOMPARE(texts(ra, *room), all);
    a.stop();
    eMule::ed3k::flushBlobWrites();
    const QCborArray got = read();
    QCOMPARE(got.size(), 3);
    for (qsizetype i = 0; i < 3; ++i)
        QCOMPARE(idOf(got, i), idOf(now, i));
    QCOMPARE(got.at(0).toMap().value(QStringLiteral("nick")).toString(), QStringLiteral("solo"));
    QCOMPARE(got.at(1).toMap().value(QStringLiteral("nick")).toString(), QStringLiteral("solo"));
    QCOMPARE(got.at(2).toMap().value(QStringLiteral("replyTo")).toByteArray(), idOf(now, 0));

    // the same text again this run is a post of its own
    QVERIFY(a.start(loopback(da.path(), aPort)));
    QTest::qWait(1100);   // the same second and text would be the same post
    QVERIFY(post(ra, *room, QStringLiteral("first")).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(texts(ra, *room).size(), 4, 10000);
}

// an answer stored with a post id not held takes the one the core resolved (older nodes name
// posts by the old id formula)
// ToDo: remove with Ed3kRooms::renamePost once all clients use the new post id formula
void tst_Ed3kRooms::storedAnswerToOldIdRepaired()
{
    thePrefs.setEd3kRoomHistoryStore(true);
    QTemporaryDir da;
    QVERIFY(da.isValid());
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    const std::uint16_t aPort = a.udpPort();
    Ed3kRooms ra(a);
    const IpcMessage made = create(ra, QStringLiteral("Alone"), 0, QStringLiteral("solo"));
    QVERIFY(made.fieldBool(0));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QVERIFY(post(ra, *room, QStringLiteral("asked")).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(texts(ra, *room).size(), 1, 10000);
    const auto asked = ra.find(*room)->posts.front().id;
    QVERIFY(ra.post(*room, QStringLiteral("answer"), asked).has_value());
    QTRY_COMPARE_WITH_TIMEOUT(texts(ra, *room).size(), 2, 10000);
    a.stop();
    eMule::ed3k::flushBlobWrites();

    const QString file = QDir(QDir(a.stateDir()).filePath(QStringLiteral("rooms"))).filePath(hexOf(*room) + QStringLiteral(".posts"));
    QFile f(file);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCborArray list = QCborValue::fromCbor(f.readAll()).toArray();
    f.close();
    QCOMPARE(list.size(), 2);
    QCborMap m = list.at(1).toMap();
    m[QStringLiteral("replyTo")] = QByteArray(16, '\x33');
    list[1] = m;
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(list.toCborValue().toCbor());
    f.close();

    QVERIFY(a.start(loopback(da.path(), aPort)));
    QTRY_VERIFY_WITH_TIMEOUT(ra.find(*room) && ra.find(*room)->posts.size() == 2 && ra.find(*room)->posts.back().replyTo == asked, 10000);
}

// room.md §5.1, §5.2: the owner lists a public room; another node finds it by a word of its
// title (the file fetched and checked), and as a friend's recommendation
void tst_Ed3kRooms::listedRoomIsFoundAndRecommended()
{
    QTemporaryDir da, db, dc;
    QVERIFY(da.isValid() && db.isValid() && dc.isValid());
    Ed3kSession a, b, c;
    const auto start = [](Ed3kSession& s, const QString& dir) {
        auto set = loopback(dir);
        set.smallNetS = 1;
        return s.start(set);
    };
    QVERIFY(start(c, dc.path()));
    QVERIFY(start(a, da.path()));
    QVERIFY(start(b, db.path()));
    const ::ed3k::Node cNode{*c.nodeId(), ::ed3k::Address::v4(127, 0, 0, 1, c.udpPort())};
    for (Ed3kSession* s : {&a, &b}) {
        s->post([&](::ed3k::Engine& e, ::ed3k::Now now) { (void)e.bootstrap(now, std::span<const ::ed3k::Node>{&cNode, 1}); });
        QTRY_VERIFY_WITH_TIMEOUT(s->contactCount() > 0, 15000);
    }
    Ed3kRooms ra(a), rb(b);
    Ed3kFriends fa(a), fb(b);
    Ed3kRoomDirectory ad(a, ra, da.path()), bd(b, rb, db.path());

    const auto set = [&](IpcMsgType type, const QString& room, bool on) {
        IpcMessage m(type, 5);
        m.append(room);
        m.append(on);
        return ask(&ra, m);
    };
    // a room with a secret is neither listed nor recommended
    const auto priv = create(ra, QStringLiteral("hidden club"), ED3K_ROOM_PRIVATE, QStringLiteral("owner"));
    QVERIFY(priv.fieldBool(0));
    const QString privRoom = priv.fieldMap(1).value(QStringLiteral("room")).toString();
    QVERIFY(!set(IpcMsgType::SetEd3kRoomListed, privRoom, true).fieldBool(0));
    QVERIFY(!set(IpcMsgType::SetEd3kRoomRecommended, privRoom, true).fieldBool(0));

    const auto made = create(ra, QStringLiteral("Marmalade fans"), 0, QStringLiteral("owner"));
    QVERIFY(made.fieldBool(0));
    const QString link = made.fieldMap(1).value(QStringLiteral("link")).toString();
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room);
    QVERIFY(!rowOf(ra, *room).value(QStringLiteral("listed")).toBool());
    QVERIFY(!rowOf(ra, *room).value(QStringLiteral("recommended")).toBool());
    QVERIFY(set(IpcMsgType::SetEd3kRoomListed, hexOf(*room), true).fieldBool(0));
    QVERIFY(rowOf(ra, *room).value(QStringLiteral("recommended")).toBool());   // with the listing
    QVERIFY(rowOf(ra, *room).value(QStringLiteral("listed")).toBool());
    // a new room info keeps it listed
    QVERIFY(ra.setInfo(*room, QStringLiteral("Marmalade fans"), QStringLiteral("orange"), 0, {}));
    QVERIFY(rowOf(ra, *room).value(QStringLiteral("listed")).toBool());

    // by a word, over IPC
    Ed3kRoomsBridge::setDirectory(&bd, [](const QByteArray&) { return QStringLiteral("Alice"); });
    const auto directory = [&] { return ask(&rb, IpcMessage(IpcMsgType::GetEd3kRoomDirectory, 6)).fieldMap(1); };
    // the official room is always a row: left out here
    const auto rowsFound = [&] {
        QCborArray out;
        for (const QCborValue& r : directory().value(QStringLiteral("rooms")).toArray())
            if (!r.toMap().value(QStringLiteral("official")).toBool())
                out.append(r);
        return out;
    };
    const auto officialRows = [&] {
        return std::ranges::count_if(directory().value(QStringLiteral("rooms")).toArray(),
                                     [](const QCborValue& r) { return r.toMap().value(QStringLiteral("official")).toBool(); });
    };
    QCOMPARE(officialRows(), std::ptrdiff_t(eMule::kOfficialRooms.size()));
    QDeadlineTimer deadline(60000);
    // the last push of a search says it ended: the GUI asks only on a push
    bool pushedSearching = false;
    connect(&bd, &Ed3kRoomDirectory::changed, &bd, [&] { pushedSearching = bd.searching(); });
    while (rowsFound().isEmpty() && !deadline.hasExpired()) {
        IpcMessage find(IpcMsgType::FindEd3kRooms, 7);
        find.append(QStringLiteral("marma"));   // the beginning of a title word
        QVERIFY(ask(&rb, find).fieldBool(0));
        QVERIFY(pushedSearching);
        QTRY_VERIFY_WITH_TIMEOUT(!bd.searching(), 40000);
        QVERIFY(!pushedSearching);
        QTest::qWait(500);
    }
    // the own room at once, by a part of its title
    QVERIFY(ad.search(QStringLiteral("MALADE")));
    {
        const auto f = ad.found();
        QCOMPARE(f.size(), 1 + eMule::kOfficialRooms.size());   // + the official rooms
        QCOMPARE(std::ranges::count_if(f, &Ed3kRoomDirectory::Found::official), std::ptrdiff_t(eMule::kOfficialRooms.size()));
        QVERIFY(std::ranges::find_if(f, [](const auto& x) { return !x.official; })->own);
    }
    QTRY_VERIFY_WITH_TIMEOUT(!ad.searching(), 40000);
    // file names
    QCOMPARE(eMule::ed3k::Ed3kRoomFiles::fileNameOf(QStringLiteral("eMuleQt Chat")), QStringLiteral("eMuleQt Chat emul emule emuleq.ed3kroom"));
    QCOMPARE(eMule::ed3k::Ed3kRoomFiles::fileNameOf(QStringLiteral("a/b")), QStringLiteral("a_b.ed3kroom"));
    QCOMPARE(eMule::ed3k::Ed3kRoomFiles::fileNameOf(QString()), QStringLiteral("room.ed3kroom"));
    QCOMPARE(rowsFound().size(), 1);
    QCborMap row = rowsFound().first().toMap();
    QCOMPARE(row.value(QStringLiteral("title")).toString(), QStringLiteral("Marmalade fans"));
    QCOMPARE(row.value(QStringLiteral("about")).toString(), QStringLiteral("orange"));
    QVERIFY(row.value(QStringLiteral("kad")).toBool());
    QVERIFY(row.value(QStringLiteral("friends")).toArray().isEmpty());
    QVERIFY(Ed3kRooms::sameRoomLink(row.value(QStringLiteral("link")).toString(), link));

    // no friends yet: told so, and not counted as a search
    const auto askFriends = [&] { return ask(&rb, IpcMessage(IpcMsgType::AskEd3kFriendRooms, 8)); };
    QCOMPARE(askFriends().fieldMap(1).value(QStringLiteral("error")).toInteger(), qint64(::ed3k::Error::NotFound));
    QCOMPARE(directory().value(QStringLiteral("friendsNext")).toInteger(), 0);
    // both add each other; the records go through Kad
    const auto la = fa.myLink(false, QStringLiteral("Alice")), lb = fb.myLink(false, QStringLiteral("Bob"));
    QVERIFY(la && lb);
    QVERIFY(fa.add(*lb, {}));
    QVERIFY(fb.add(*la, {}));
    QTest::qWait(4000);   // A's record for B is stored
    // friends left out (paired phones) are none to ask
    bd.setSkip([](const ::ed3k::NodeId&) { return true; });
    QCOMPARE(askFriends().fieldMap(1).value(QStringLiteral("error")).toInteger(), qint64(::ed3k::Error::NotFound));
    QCOMPARE(directory().value(QStringLiteral("friendsNext")).toInteger(), 0);
    QCOMPARE(directory().value(QStringLiteral("friendsAsked")).toInteger(), 0);
    bd.setSkip({});
    QVERIFY(askFriends().fieldBool(0));
    QCOMPARE(directory().value(QStringLiteral("friendsAsked")).toInteger(), 1);
    QCOMPARE(directory().value(QStringLiteral("friendsAnswered")).toInteger(), 0);
    QCOMPARE(askFriends().fieldMap(1).value(QStringLiteral("error")).toInteger(), qint64(::ed3k::Error::Busy));
    QTRY_VERIFY_WITH_TIMEOUT(!bd.askingFriends(), 60000);
    QCOMPARE(directory().value(QStringLiteral("friendsAnswered")).toInteger(), 1);
    QCOMPARE(rowsFound().size(), 1);
    row = rowsFound().first().toMap();
    QCOMPARE(row.value(QStringLiteral("friends")).toArray(), QCborArray{QStringLiteral("Alice")});
    // not again within 5 min
    QVERIFY(directory().value(QStringLiteral("friendsNext")).toInteger() > QDateTime::currentSecsSinceEpoch());
    QCOMPARE(askFriends().fieldMap(1).value(QStringLiteral("error")).toInteger(), qint64(::ed3k::Error::Busy));

    // joined by what was found
    QVERIFY(join(rb, row.value(QStringLiteral("link")).toString(), QStringLiteral("bob")).fieldBool(0));
    QVERIFY(rb.find(*room));
    QVERIFY(connectTo(rb, *room, a));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->infoSeq > 0, 10000);
    QCOMPARE(rowsFound().size(), 1);
    // both marks are kept; no longer listed
    QVERIFY(set(IpcMsgType::SetEd3kRoomListed, hexOf(*room), false).fieldBool(0));
    QVERIFY(!rowOf(ra, *room).value(QStringLiteral("listed")).toBool());
    QVERIFY(rowOf(ra, *room).value(QStringLiteral("recommended")).toBool());
    // §5.1: the room info held, unlisted now, beats the entry found
    QTRY_COMPARE_WITH_TIMEOUT(rowsFound().size(), 0, 10000);
    QCOMPARE(officialRows(), std::ptrdiff_t(eMule::kOfficialRooms.size()));
    Ed3kRoomsBridge::setDirectory(nullptr);
    ad.stop();
    bd.stop();
}

// room.md §2.7: off by default; on: A invites B, B accepts, both talk in a room of two
void tst_Ed3kRooms::privateChatByInvite()
{
    QTemporaryDir da, db;
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);
    const IpcMessage made = create(ra, QStringLiteral("Lobby"), 0, QStringLiteral("alice"));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room);
    QVERIFY(join(rb, made.fieldMap(1).value(QStringLiteral("link")).toString(), QStringLiteral("bob")).fieldBool(0));
    QVERIFY(connectTo(rb, *room, a));
    const QString bobKey = rb.memberKeyText(*room);
    const QString aliceKey = ra.memberKeyText(*room);
    QTRY_VERIFY_WITH_TIMEOUT(ra.find(*room)->present.size() == 2 || ra.find(*room)->present.contains(rb.find(*room)->memberKey), 30000);

    // default off: not listed as invitable, refused
    QVERIFY(!listedInvitable(ra, *room, bobKey));
    IpcMessage r = privateChat(ra, 0, hexOf(*room), bobKey);
    QVERIFY(!r.fieldBool(0));
    QCOMPARE(r.fieldMap(1).value(QStringLiteral("error")).toInteger(), -17);
    QCOMPARE(ra.rooms().size(), 1);
    QCOMPARE(ask(&ra, IpcMessage(IpcMsgType::GetEd3kRooms, 32)).fieldMap(1).value(QStringLiteral("privateMessages")).toBool(), false);

    // B allows it: told in its next presence, 60 s after the last one at the latest
    QSignalSpy told(&ra, &Ed3kRooms::presenceChanged);
    thePrefs.setChatRoomPrivateMessages(true);
    rb.applyInvitePref();
    QTRY_VERIFY_WITH_TIMEOUT(listedInvitable(ra, *room, bobKey), 90000);
    QVERIFY(std::ranges::any_of(told, [](const auto& args) { return args.at(4).toBool(); }));
    QVERIFY(!listedInvitable(ra, *room, aliceKey));   // A's own presence does not say so

    r = privateChat(ra, 0, hexOf(*room), bobKey);
    QVERIFY2(r.fieldBool(0), qPrintable(QString::number(r.fieldMap(1).value(QStringLiteral("error")).toInteger())));
    const auto chat = Ed3kRooms::roomFrom(r.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(chat && *chat != *room);
    QVERIFY(ra.find(*chat)->isPrivate && ra.find(*chat)->owner);
    QVERIFY(eMule::RoomIdentity::sealedFromGateway(ra.find(*chat)->link) && !eMule::RoomIdentity::sealedFromGateway(ra.find(*room)->link));
    QVERIFY(rowOf(ra, *chat).value(QStringLiteral("privateChat")).toBool());
    QVERIFY(rowOf(ra, *chat).value(QStringLiteral("private")).toBool());
    // the same member again: the same room
    QCOMPARE(privateChat(ra, 0, hexOf(*room), bobKey).fieldMap(1).value(QStringLiteral("room")).toString(), hexOf(*chat));
    QCOMPARE(ra.rooms().size(), 2);

    // B is asked: no post shows, no link in the list
    QTRY_COMPARE_WITH_TIMEOUT(invitesOf(rb).size(), 1, 30000);
    const QCborMap inv = invitesOf(rb).at(0).toMap();
    QCOMPARE(inv.value(QStringLiteral("author")).toString(), aliceKey);
    QCOMPARE(inv.value(QStringLiteral("nick")).toString(), QStringLiteral("alice"));
    QCOMPARE(inv.value(QStringLiteral("room")).toString(), hexOf(*room));
    QCOMPARE(inv.value(QStringLiteral("title")).toString(), QStringLiteral("Lobby"));
    QVERIFY(!inv.contains(QStringLiteral("link")));
    QVERIFY(texts(rb, *room).isEmpty() && texts(ra, *room).isEmpty());
    QCOMPARE(rb.rooms().size(), 1);   // never joined by itself

    // written before B accepts: kept for it
    QVERIFY(post(ra, *chat, QStringLiteral("psst")).fieldBool(0));
    QVERIFY(!privateChat(rb, 1, QStringLiteral("00")).fieldBool(0));
    r = privateChat(rb, 1, inv.value(QStringLiteral("id")).toString());
    QVERIFY(r.fieldBool(0));
    QCOMPARE(r.fieldMap(1).value(QStringLiteral("room")).toString(), hexOf(*chat));
    QVERIFY(invitesOf(rb).isEmpty());
    QCOMPARE(rb.find(*chat)->nick, QStringLiteral("bob"));
    QVERIFY(rowOf(rb, *chat).value(QStringLiteral("privateChat")).toBool());
    QVERIFY(rb.find(*chat)->memberKey != rb.find(*room)->memberKey);
    QVERIFY(connectTo(rb, *chat, a));
    QTRY_VERIFY_WITH_TIMEOUT(texts(rb, *chat).contains(QStringLiteral("psst")), 30000);
    QVERIFY(post(rb, *chat, QStringLiteral("hi")).fieldBool(0));
    QTRY_VERIFY_WITH_TIMEOUT(texts(ra, *chat).contains(QStringLiteral("hi")), 30000);
    QTRY_COMPARE_WITH_TIMEOUT(rb.find(*chat)->title, QStringLiteral("alice - bob"), 30000);

    // kept across a restart of B; not asked about again
    b.stop();
    QVERIFY(b.start(loopback(db.path())));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*chat) != nullptr, 30000);
    QVERIFY(rowOf(rb, *chat).value(QStringLiteral("privateChat")).toBool());
    QTest::qWait(500);
    QVERIFY(invitesOf(rb).isEmpty());
}

// declined: nothing joined, not asked again, also after a restart; off drops open ones
void tst_Ed3kRooms::privateChatDeclined()
{
    QTemporaryDir da, db;
    Ed3kSession a, b;
    thePrefs.setChatRoomPrivateMessages(true);   // on before the first presence
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);
    const IpcMessage made = create(ra, QStringLiteral("Lobby"), 0, QStringLiteral("alice"));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(join(rb, made.fieldMap(1).value(QStringLiteral("link")).toString(), QStringLiteral("bob")).fieldBool(0));
    QVERIFY(connectTo(rb, *room, a));
    const QString bobKey = rb.memberKeyText(*room);
    QTRY_VERIFY_WITH_TIMEOUT(listedInvitable(ra, *room, bobKey), 30000);
    QVERIFY(privateChat(ra, 0, hexOf(*room), bobKey).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(invitesOf(rb).size(), 1, 30000);
    const QString id = invitesOf(rb).at(0).toMap().value(QStringLiteral("id")).toString();

    // an open one comes back after a restart (from the kept history) ...
    b.stop();
    QVERIFY(invitesOf(rb).isEmpty());
    QVERIFY(b.start(loopback(db.path())));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room) != nullptr, 30000);
    QVERIFY(connectTo(rb, *room, a));
    QTRY_COMPARE_WITH_TIMEOUT(invitesOf(rb).size(), 1, 30000);
    QCOMPARE(invitesOf(rb).at(0).toMap().value(QStringLiteral("id")).toString(), id);
    // ... a declined one does not
    QVERIFY(privateChat(rb, 2, id).fieldBool(0));
    QVERIFY(invitesOf(rb).isEmpty());
    QVERIFY(!privateChat(rb, 2, id).fieldBool(0));
    QCOMPARE(rb.rooms().size(), 1);
    b.stop();
    QVERIFY(b.start(loopback(db.path())));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room) != nullptr, 30000);
    QVERIFY(connectTo(rb, *room, a));
    QTest::qWait(2000);
    QVERIFY(invitesOf(rb).isEmpty());
}

QTEST_MAIN(tst_Ed3kRooms)   // the room tab is a widget
// private room: posts file sealed (no plain text), posts.key owner-only; a lost key loses them
// §2.1: a private room joined by its link, no room info yet: refused until the user, told so, wants to
void tst_Ed3kRooms::postWithoutRoomInfo()
{
    QTemporaryDir da, db;
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);
    const IpcMessage made = create(ra, QStringLiteral("Secret"), ED3K_ROOM_PRIVATE, QStringLiteral("alice"));
    QVERIFY(join(rb, made.fieldMap(1).value(QStringLiteral("link")).toString(), QStringLiteral("bob")).fieldBool(0));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room);
    QVERIFY(post(ra, *room, QStringLiteral("mine")).fieldBool(0));   // its own room info
    const IpcMessage r = post(rb, *room, QStringLiteral("early"));
    QVERIFY(!r.fieldBool(0));
    QVERIFY(r.fieldMap(1).value(QStringLiteral("waitsInfo")).toBool());
    QVERIFY(texts(rb, *room).isEmpty());
    IpcMessage m(IpcMsgType::PostEd3kRoom, 3);
    m.append(hexOf(*room));
    m.append(QStringLiteral("anyway"));
    m.append(QString());
    m.append(true);
    QVERIFY(ask(&rb, m).fieldBool(0));
    QVERIFY(post(rb, *room, QStringLiteral("again")).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(texts(rb, *room).size(), 2, 10000);
}

void tst_Ed3kRooms::postsOfPrivateRoomSealed()
{
    thePrefs.setEd3kRoomHistoryStore(true);
    QTemporaryDir da;
    QVERIFY(da.isValid());
    Ed3kSession a;
    QVERIFY(a.start(loopback(da.path())));
    const std::uint16_t aPort = a.udpPort();
    Ed3kRooms ra(a);
    const IpcMessage made = create(ra, QStringLiteral("Secret"), ED3K_ROOM_PRIVATE, QStringLiteral("solo"));
    QVERIFY(made.fieldBool(0));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    QVERIFY(ra.find(*room)->isPrivate);
    QVERIFY(post(ra, *room, QStringLiteral("whisper one")).fieldBool(0));
    QVERIFY(post(ra, *room, QStringLiteral("whisper two")).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(texts(ra, *room).size(), 2, 10000);

    a.stop();
    eMule::ed3k::flushBlobWrites();
    const QDir dir(QDir(a.stateDir()).filePath(QStringLiteral("rooms")));
    const QString file = dir.filePath(hexOf(*room) + QStringLiteral(".posts"));
    const QString keyFile = dir.filePath(QStringLiteral("posts.key"));
    // the node's history (rooms.dat) would bring the posts back: only the posts file is tested
    const QString nodeFile = QDir(a.stateDir()).filePath(QStringLiteral("rooms.dat"));
    QFile f(file);
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QByteArray raw = f.readAll();
    f.close();
    QVERIFY(!raw.contains("whisper"));
    QVERIFY(!raw.contains("solo"));
    QVERIFY(QFile::exists(keyFile));
#ifndef Q_OS_WIN
    QCOMPARE(QFile::permissions(keyFile) & (QFileDevice::ReadGroup | QFileDevice::ReadOther), QFileDevice::Permissions());
#endif

    // the restart opens them
    QVERIFY(a.start(loopback(da.path(), aPort)));
    QCOMPARE(texts(ra, *room), (QStringList{QStringLiteral("whisper one"), QStringLiteral("whisper two")}));

    // a damaged file is refused, not shown
    a.stop();
    eMule::ed3k::flushBlobWrites();
    QByteArray bad = raw;
    bad[bad.size() - 1] = char(bad.at(bad.size() - 1) ^ 1);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(bad);
    f.close();
    QVERIFY(QFile::remove(nodeFile));
    QVERIFY(a.start(loopback(da.path(), aPort)));
    QVERIFY(texts(ra, *room).isEmpty());

    // the key gone: the old file is unreadable
    a.stop();
    eMule::ed3k::flushBlobWrites();
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write(raw);
    f.close();
    QVERIFY(QFile::remove(keyFile));
    QFile::remove(nodeFile);
    QVERIFY(a.start(loopback(da.path(), aPort)));
    QVERIFY(texts(ra, *room).isEmpty());

    // off: the key goes with the files
    QVERIFY(post(ra, *room, QStringLiteral("whisper three")).fieldBool(0));
    QTRY_COMPARE_WITH_TIMEOUT(texts(ra, *room).size(), 1, 10000);
    a.stop();
    eMule::ed3k::flushBlobWrites();
    QVERIFY(QFile::exists(keyFile));
    QVERIFY(a.start(loopback(da.path(), aPort)));
    QCOMPARE(texts(ra, *room), QStringList{QStringLiteral("whisper three")});
    thePrefs.setEd3kRoomHistoryStore(false);
    ra.applyHistoryPrefs();
    eMule::ed3k::flushBlobWrites();
    QVERIFY(!QFile::exists(file));
    QVERIFY(!QFile::exists(keyFile));
    a.stop();
    thePrefs.setEd3kRoomHistoryStore(true);
    ra.applyHistoryPrefs();
}

void tst_Ed3kRooms::mediaFetchedFromNeighbour_data()
{
    QTest::addColumn<int>("flags");
    QTest::newRow("public") << 0;
    QTest::newRow("private, sealed") << int(ED3K_ROOM_PRIVATE);
}

void tst_Ed3kRooms::mediaFetchedFromNeighbour()
{
    // room.md §2.6, §4.6: A posts an image, B gets it from its neighbour A
    QFETCH(int, flags);
    thePrefs.setChatRoomMedia(true);
    thePrefs.setEd3kRoomMediaPerHour(60);
    QTemporaryDir da, db;
    QVERIFY(da.isValid() && db.isValid());
    Ed3kSession a, b;
    QVERIFY(a.start(loopback(da.path())));
    QVERIFY(b.start(loopback(db.path())));
    Ed3kRooms ra(a), rb(b);
    QList<IpcMessage> pushes;
    Ed3kRoomsBridge::connectPushes(rb, [&](const IpcMessage& m) { pushes.append(roundTrip(m)); });

    const IpcMessage made = create(ra, QStringLiteral("Memes"), flags, QStringLiteral("alice"));
    QVERIFY(made.fieldBool(0));
    const auto room = Ed3kRooms::roomFrom(made.fieldMap(1).value(QStringLiteral("room")).toString());
    QVERIFY(room.has_value());
    // no media yet: refused
    QImage img(40, 30, QImage::Format_RGB32);
    img.fill(Qt::darkCyan);
    QByteArray png;
    {
        QBuffer buf(&png);
        buf.open(QIODevice::WriteOnly);
        QVERIFY(img.save(&buf, "PNG"));
    }
    const auto postImage = [&](Ed3kRooms& rooms) {
        IpcMessage m(IpcMsgType::PostEd3kRoomMedia, 30);
        m.append(hexOf(*room));
        m.append(QStringLiteral("tok%1").arg(QRandomGenerator::global()->generate()));
        m.append(qint64(0));
        m.append(qint64(png.size()));
        m.append(QCborValue(png));
        m.append(QStringLiteral("look"));
        m.append(QString());
        m.append(QStringLiteral("cyan.png"));
        m.append(qint64(40));
        m.append(qint64(30));
        return ask(&rooms, m);
    };
    QVERIFY(!postImage(ra).fieldBool(0));
    // owner allows 6.5 MiB and two days
    IpcMessage limits(IpcMsgType::SetEd3kRoomLimits, 31);
    limits.append(hexOf(*room));
    limits.append(qint64(6815744));
    limits.append(qint64(48));
    limits.append(qint64(2000));
    QVERIFY(ask(&ra, limits).fieldBool(0));
    QCOMPARE(rowOf(ra, *room).value(QStringLiteral("mediaMax")).toInteger(), 6815744);
    QCOMPARE(rowOf(ra, *room).value(QStringLiteral("keepHours")).toInteger(), 48);

    QVERIFY(join(rb, made.fieldMap(1).value(QStringLiteral("link")).toString(), QStringLiteral("bob")).fieldBool(0));
    QVERIFY(connectTo(rb, *room, a));
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->joined, 30000);
    QTRY_COMPARE_WITH_TIMEOUT(rb.find(*room)->mediaMax, std::uint64_t(6815744), 30000);

    const IpcMessage sent = postImage(ra);
    QVERIFY2(sent.fieldBool(0), qPrintable(sent.fieldMap(1).value(QStringLiteral("error")).toVariant().toString()));
    // B: the post with its media, fetched by itself (an image, under the hourly limit)
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(rb.find(*room)->posts, [](const Ed3kRooms::Post& p) { return p.media.has_value(); }), 30000);
    const auto& posts = rb.find(*room)->posts;
    const auto it = std::ranges::find_if(posts, [](const Ed3kRooms::Post& p) { return p.media.has_value(); });
    QCOMPARE(it->text, QStringLiteral("look"));
    QCOMPARE(it->media->name, QStringLiteral("cyan.png"));
    QCOMPARE(it->media->type, QStringLiteral("image/png"));
    QCOMPARE(it->media->key.has_value(), flags != 0);
    const auto root = it->media->root;
    QTRY_COMPARE_WITH_TIMEOUT(int(rb.media().state(root)), int(eMule::ed3k::Ed3kRoomMedia::State::Ready), 60000);
    // the state reached the GUI's pushes
    QVERIFY(std::ranges::any_of(pushes, [](const IpcMessage& m) {
        return m.type() == IpcMsgType::PushEd3kRoomMedia && m.fieldInt(2) == int(eMule::ed3k::Ed3kRoomMedia::State::Ready);
    }));
    // B shows the opened file, over IPC as the GUI asks
    IpcMessage get(IpcMsgType::GetEd3kRoomMedia, 32);
    get.append(eMule::ed3k::Ed3kRoomMedia::rootHex(root));
    get.append(qint64(0));
    const IpcMessage got = ask(&rb, get);
    QVERIFY(got.fieldBool(0));
    QCOMPARE(got.fieldMap(1).value(QStringLiteral("data")).toByteArray(), png);
    // on disk as transferred: sealed in a room with a secret
    QFile cached(QDir(b.stateDir()).filePath(QStringLiteral("rooms/media/%1").arg(eMule::ed3k::Ed3kRoomMedia::rootHex(root))));
    QVERIFY(cached.open(QIODevice::ReadOnly));
    QCOMPARE(cached.readAll() == png, flags == 0);

    // §2.6 `files`: an NZB only where the owner allows other small files; never fetched by itself
    const QByteArray nzb = "<?xml version=\"1.0\"?>\n<nzb xmlns=\"http://www.newzbin.com/DTD/2003/nzb\">\n</nzb>\n";
    const auto postNzb = [&]() {
        IpcMessage m(IpcMsgType::PostEd3kRoomMedia, 33);
        m.append(hexOf(*room));
        m.append(QStringLiteral("tok%1").arg(QRandomGenerator::global()->generate()));
        m.append(qint64(0));
        m.append(qint64(nzb.size()));
        m.append(QCborValue(nzb));
        m.append(QString());
        m.append(QString());
        m.append(QStringLiteral("release.nzb"));
        m.append(qint64(0));
        m.append(qint64(0));
        return ask(&ra, m);
    };
    QVERIFY(!postNzb().fieldBool(0));
    limits.append(true);
    QVERIFY(ask(&ra, limits).fieldBool(0));
    QVERIFY(rowOf(ra, *room).value(QStringLiteral("files")).toBool());
    QTRY_VERIFY_WITH_TIMEOUT(rb.find(*room)->files, 30000);
    const IpcMessage sentNzb = postNzb();
    QVERIFY2(sentNzb.fieldBool(0), qPrintable(sentNzb.fieldMap(1).value(QStringLiteral("error")).toVariant().toString()));
    const auto isNzb = [](const Ed3kRooms::Post& p) { return p.media && p.media->type == u"application/x-nzb"; };
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(rb.find(*room)->posts, isNzb), 30000);
    const auto nzbPost = std::ranges::find_if(rb.find(*room)->posts, isNzb);
    QCOMPARE(nzbPost->text, QStringLiteral("release.nzb"));
    const auto nzbRoot = nzbPost->media->root;
    QTRY_COMPARE_WITH_TIMEOUT(int(rb.media().state(nzbRoot)), int(eMule::ed3k::Ed3kRoomMedia::State::Click), 10000);
    QVERIFY(rb.media().fetch(*room, nzbRoot));
    QTRY_COMPARE_WITH_TIMEOUT(int(rb.media().state(nzbRoot)), int(eMule::ed3k::Ed3kRoomMedia::State::Ready), 60000);
    QCOMPARE(rb.media().read(nzbRoot).value_or(QByteArray()), nzb);
    // any other file is refused by the bytes and name
    QCOMPARE(eMule::MediaSniff::fileKind(nzb, QStringLiteral("x.exe")), eMule::MediaSniff::FileKind::None);
    QCOMPARE(eMule::MediaSniff::fileKind(QByteArray("a\0b", 3),QStringLiteral("x.txt")), eMule::MediaSniff::FileKind::None);
    QCOMPARE(eMule::MediaSniff::fileKind(QByteArray("plain words\n"), QStringLiteral("x.TXT")), eMule::MediaSniff::FileKind::Text);
    QCOMPARE(eMule::MediaSniff::fileKind(QByteArray(120, 'A') + "==\n", QStringLiteral("l.dlc")), eMule::MediaSniff::FileKind::Dlc);
    QCOMPARE(eMule::MediaSniff::fileKind(QByteArray(120, '<'), QStringLiteral("l.dlc")), eMule::MediaSniff::FileKind::None);
    QCOMPARE(eMule::MediaSniff::fileKind(png, QStringLiteral("cyan.txt")), eMule::MediaSniff::FileKind::None);
    const QByteArray torrent("d8:announce9:http://x/4:infod6:lengthi5e4:name1:a12:piece lengthi16384e6:pieces20:01234567890123456789ee");
    QCOMPARE(eMule::MediaSniff::fileKind(torrent, QStringLiteral("a.torrent")), eMule::MediaSniff::FileKind::Torrent);
    QCOMPARE(eMule::MediaSniff::fileKind(QByteArray("d4:name1:ae"), QStringLiteral("a.torrent")), eMule::MediaSniff::FileKind::None);
    QCOMPARE(eMule::MediaSniff::fileType(eMule::MediaSniff::FileKind::Torrent), QStringLiteral("application/x-bittorrent"));
}

#include "tst_Ed3kRooms.moc"
