/// @file Ed3kFriendsBridge.cpp
/// @brief ed3k friends and chat over IPC — implementation.

#include "Ed3kFriendsBridge.h"
#include "Ed3kBridge.h"
#include "utils/ArgStr.h"

#include <QCborArray>
#include <QCborMap>

#ifdef EMULE_HAVE_ED3K
#include "Ed3kBrowse.h"
#include "Ed3kFriends.h"
#include "Ed3kTunnelBridge.h"
#include "app/AppContext.h"
#include "friends/FriendList.h"
#include "prefs/Preferences.h"

#include <QHostAddress>
#include <QObject>
#endif

namespace eMule::Ed3kFriendsBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

ed3k::Ed3kFriends* s_friends = nullptr;
ed3k::Ed3kBrowse* s_browse = nullptr;

/// error 0: no ed3k node (not built or not running); else an ed3k::Error.
IpcMessage failure(int seqId, int error)
{
    return IpcMessage::makeResult(seqId, false, QCborMap{{QStringLiteral("error"), error}});
}

#ifdef EMULE_HAVE_ED3K
namespace ffi = ::ed3k;

QString hexOf(std::span<const std::uint8_t> bytes)
{
    return QString::fromLatin1(ed3k::Ed3kFriends::toBytes(bytes).toHex());
}

QString addressText(const ffi::Address& a)
{
    QHostAddress ip;
    if (a.isV4()) {
        ip = QHostAddress((quint32(a.ip[12]) << 24) | (quint32(a.ip[13]) << 16) | (quint32(a.ip[14]) << 8) | quint32(a.ip[15]));
        return QStringLiteral("%1:%2").arg(ip.toString()).arg(a.port);
    }
    Q_IPV6ADDR v6;
    std::copy(a.ip.begin(), a.ip.end(), v6.c);
    return QStringLiteral("[%1]:%2").arg(argStr(QHostAddress(v6).toString()), argStr(a.port));
}

/// @p ip and @p port of a peer row; nullopt: none given.
std::optional<ffi::Address> addressFrom(const QString& ip, qint64 port)
{
    const QHostAddress host(ip);
    if (host.isNull() || port <= 0 || port > 65535)
        return std::nullopt;
    bool v4 = false;
    if (const quint32 a = host.toIPv4Address(&v4); v4)
        return ffi::Address::v4(std::uint8_t(a >> 24), std::uint8_t(a >> 16), std::uint8_t(a >> 8), std::uint8_t(a), std::uint16_t(port));
    ffi::Address out;
    const Q_IPV6ADDR v6 = host.toIPv6Address();
    std::copy(std::begin(v6.c), std::end(v6.c), out.ip.begin());
    out.port = std::uint16_t(port);
    return out;
}

/// BrowseEd3kNode
void browseNode(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    const auto node = ed3k::Ed3kFriends::nodeFrom(QByteArray::fromHex(msg.fieldString(0).toLatin1()));
    if (!s_browse || !node) {
        reply(failure(msg.seqId(), s_browse ? int(ffi::Error::Argument) : 0));
        return;
    }
    const auto refused = s_browse->browse(*node, msg.fieldString(1), addressFrom(msg.fieldString(2), msg.fieldInt(3)));
    reply(refused ? failure(msg.seqId(), int(*refused)) : IpcMessage::makeResult(msg.seqId(), true));
}

QCborMap friendsToCbor(ed3k::Ed3kFriends& f)
{
    QCborArray list;
    for (const auto& row : f.friends()) {
        QCborMap m{
            {QStringLiteral("key"), hexOf(row.key)},
            {QStringLiteral("node"), hexOf(row.node.bytes)},
            {QStringLiteral("name"), row.name},
            {QStringLiteral("mutual"), row.mutual},
            {QStringLiteral("asking"), row.asking},
            {QStringLiteral("heldLink"), row.heldLink},
            {QStringLiteral("lastSeen"), row.lastSeen},
            {QStringLiteral("friendSlot"), row.friendSlot},
            {QStringLiteral("paired"), Ed3kTunnelBridge::isPeer(ed3k::Ed3kFriends::toBytes(row.node.bytes))},
        };
        if (row.addr)
            m.insert(QStringLiteral("addr"), addressText(*row.addr));
        list.append(m);
    }
    QCborArray requests;
    for (const auto& r : f.requests())
        requests.append(QCborMap{
            {QStringLiteral("key"), hexOf(r.key)},
            {QStringLiteral("node"), hexOf(r.node.bytes)},
            {QStringLiteral("text"), r.text},
            {QStringLiteral("issued"), qint64(r.issued)},
        });
    return QCborMap{
        {QStringLiteral("running"), f.isRunning()},
        {QStringLiteral("starting"), Ed3kBridge::nodeStarting},
        {QStringLiteral("friends"), list},
        {QStringLiteral("requests"), requests},
    };
}

QCborMap entryToCbor(const ed3k::Ed3kFriends::ChatEntry& e)
{
    return QCborMap{
        {QStringLiteral("at"), e.at},
        {QStringLiteral("id"), qint64(e.id)},
        {QStringLiteral("mine"), e.mine},
        {QStringLiteral("text"), e.text},
        {QStringLiteral("state"), int(e.state)},
        {QStringLiteral("why"), e.why},
        {QStringLiteral("retryAfter"), qint64(e.retryAfter)},
        {QStringLiteral("whole"), e.whole},
        {QStringLiteral("edited"), e.edited},
        {QStringLiteral("retracted"), e.retracted},
    };
}

QCborMap chatsToCbor(ed3k::Ed3kFriends& f)
{
    QCborArray chats;
    for (const auto& node : f.chatNodes()) {
        const auto log = f.chatLog(node);
        QCborArray arrivals;
        for (const auto& e : log)
            if (!e.mine)
                arrivals.append(e.at);
        chats.append(QCborMap{
            {QStringLiteral("node"), hexOf(node.bytes)},
            {QStringLiteral("name"), f.nameOf(node)},
            {QStringLiteral("last"), entryToCbor(log.back())},
            {QStringLiteral("arrivals"), arrivals},
        });
    }
    return QCborMap{{QStringLiteral("chats"), chats}};
}

void answer(const IpcMessage& msg, ed3k::Ed3kFriends& f, const std::function<void(const IpcMessage&)>& reply)
{
    const int seq = msg.seqId();
    const auto ok = [&](const QCborValue& data = {}) { reply(IpcMessage::makeResult(seq, true, data)); };
    const auto fail = [&](ffi::Error e) { reply(failure(seq, int(e))); };
    const auto keyArg = [&] { return ed3k::Ed3kFriends::keyFrom(QByteArray::fromHex(msg.fieldString(0).toLatin1())); };
    const auto nodeArg = [&] { return ed3k::Ed3kFriends::nodeFrom(QByteArray::fromHex(msg.fieldString(0).toLatin1())); };

    if (msg.type() == IpcMsgType::GetEd3kFriends) {
        ok(friendsToCbor(f));
        return;
    }
    // the log outlives the node's run
    if (msg.type() == IpcMsgType::GetEd3kChatLog) {
        if (msg.fieldString(0).isEmpty()) {
            ok(chatsToCbor(f));
        } else if (const auto node = nodeArg()) {
            QCborArray messages;
            for (const auto& e : f.chatLog(*node))
                messages.append(entryToCbor(e));
            ok(QCborMap{{QStringLiteral("editSecs"), ed3k::Ed3kFriends::kEditS},
                        {QStringLiteral("retractSecs"), ed3k::Ed3kFriends::kRetractS},
                        {QStringLiteral("messages"), messages}});
        } else {
            fail(ffi::Error::Argument);
        }
        return;
    }
    if (msg.type() == IpcMsgType::EndEd3kChat) {
        if (const auto node = nodeArg()) {
            f.endChat(*node);
            if (msg.fieldBool(1))
                f.clearChatLog(*node);
        }
        ok();
        return;
    }
    if (!f.isRunning()) {
        reply(failure(seq, 0));
        return;
    }
    switch (msg.type()) {
    case IpcMsgType::AddEd3kFriend:
        if (auto key = f.add(msg.fieldString(0), msg.fieldString(1)))
            ok(QCborMap{{QStringLiteral("key"), hexOf(*key)}});
        else
            fail(key.error());
        break;
    case IpcMsgType::RemoveEd3kFriend:
    case IpcMsgType::AnswerEd3kFriendRequest: {
        const auto key = keyArg();
        if (!key) {
            fail(ffi::Error::Argument);
            break;
        }
        const auto r = msg.type() == IpcMsgType::RemoveEd3kFriend ? f.remove(*key) : f.answerRequest(*key, msg.fieldBool(1));
        r ? ok() : fail(r.error());
        break;
    }
    case IpcMsgType::RenameEd3kFriend: {
        const auto key = keyArg();
        const auto r = key ? f.rename(*key, msg.fieldString(1)) : ffi::Result<>(std::unexpected(ffi::Error::Argument));
        r ? ok() : fail(r.error());
        break;
    }
    case IpcMsgType::SetEd3kFriendSlot: {
        const auto key = keyArg();
        if (!key) {
            fail(ffi::Error::Argument);
            break;
        }
        const bool on = msg.fieldBool(1);
        const auto r = f.setFriendSlot(*key, on);
        // one friend slot for both networks, as MFC has one (FriendListCtrl.cpp:218-224)
        if (r && on && theApp.friendList) {
            theApp.friendList->removeAllFriendSlots();
            theApp.friendList->save(thePrefs.configDir());
        }
        r ? ok() : fail(r.error());
        break;
    }
    case IpcMsgType::GetEd3kMyFriendLink:
        if (auto link = f.myLink(msg.fieldBool(0), msg.fieldString(1)))
            ok(*link);
        else
            fail(link.error());
        break;
    case IpcMsgType::SendEd3kChat: {
        const auto node = nodeArg();
        if (!node) {
            fail(ffi::Error::Argument);
            break;
        }
        if (const auto edits = std::uint64_t(msg.fieldInt(2)); edits != 0) {   // chat.md §2
            if (const auto id = f.changeChat(*node, edits, msg.fieldBool(3) ? std::nullopt : std::optional(msg.fieldString(1))))
                ok(QCborArray{qint64(*id)});
            else
                fail(id.error());
            break;
        }
        if (auto ids = f.sendChat(*node, msg.fieldString(1))) {
            QCborArray out;
            for (const std::uint64_t id : *ids)
                out.append(qint64(id));
            ok(out);
        } else {
            fail(ids.error());
        }
        break;
    }
    default:
        reply(IpcMessage::makeError(seq, 400, QStringLiteral("Unknown ed3k request")));
        break;
    }
}
#endif

} // namespace

void setFriends(ed3k::Ed3kFriends* friends)
{
    s_friends = friends;
}

void setBrowse(ed3k::Ed3kBrowse* browse)
{
    s_browse = browse;
}

void clearFriendSlot()
{
#ifdef EMULE_HAVE_ED3K
    if (s_friends)
        s_friends->clearFriendSlot();
#endif
}

bool isFriendsRequest(IpcMsgType type)
{
    const int t = static_cast<int>(type);
    return (t >= 1001 && t <= 1009) || type == IpcMsgType::RenameEd3kFriend || type == IpcMsgType::BrowseEd3kNode;
}

bool handleRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    if (!isFriendsRequest(msg.type()))
        return false;
#ifdef EMULE_HAVE_ED3K
    if (msg.type() == IpcMsgType::BrowseEd3kNode) {
        browseNode(msg, reply);
        return true;
    }
    if (s_friends) {
        answer(msg, *s_friends, reply);
        return true;
    }
#endif
    if (msg.type() == IpcMsgType::GetEd3kFriends)
        reply(IpcMessage::makeResult(msg.seqId(), true,
                                     QCborMap{{QStringLiteral("running"), false},
                                              {QStringLiteral("friends"), QCborArray{}},
                                              {QStringLiteral("requests"), QCborArray{}}}));
    else
        reply(failure(msg.seqId(), 0));
    return true;
}

void connectPushes(ed3k::Ed3kFriends& friends, std::function<void(const IpcMessage&)> broadcast)
{
#ifdef EMULE_HAVE_ED3K
    using F = ed3k::Ed3kFriends;
    const auto hex = [](const QByteArray& b) { return QString::fromLatin1(b.toHex()); };
    QObject::connect(&friends, &F::friendsChanged, &friends, [broadcast] {
        broadcast(IpcMessage(IpcMsgType::PushEd3kFriendsChanged, 0));
    });
    QObject::connect(&friends, &F::chatMessage, &friends,
                     [broadcast, hex](const QByteArray& node, const QString& name, const QString& text, quint64 id, quint64 edits, bool retract) {
                         IpcMessage m(IpcMsgType::PushEd3kChatMessage, 0);
                         m.append(hex(node));
                         m.append(name);
                         m.append(text);
                         m.append(qint64(id));
                         m.append(qint64(edits));
                         m.append(retract);
                         broadcast(m);
                     });
    QObject::connect(&friends, &F::chatSent, &friends, [broadcast, hex](const QByteArray& node, quint64 id) {
        IpcMessage m(IpcMsgType::PushEd3kChatSent, 0);
        m.append(hex(node));
        m.append(qint64(id));
        broadcast(m);
    });
    QObject::connect(&friends, &F::chatFailed, &friends,
                     [broadcast, hex](const QByteArray& node, quint64 id, int why, quint32 retryAfter) {
                         IpcMessage m(IpcMsgType::PushEd3kChatFailed, 0);
                         m.append(hex(node));
                         m.append(qint64(id));
                         m.append(qint64(why));
                         m.append(qint64(retryAfter));
                         broadcast(m);
                     });
    QObject::connect(&friends, &F::friendRequest, &friends,
                     [broadcast, hex](const QByteArray& key, const QByteArray& node, const QString& text, quint64 issued) {
                         IpcMessage m(IpcMsgType::PushEd3kFriendRequest, 0);
                         m.append(hex(key));
                         m.append(hex(node));
                         m.append(text);
                         m.append(qint64(issued));
                         broadcast(m);
                     });
    QObject::connect(&friends, &F::chatProgress, &friends, [broadcast, hex](const QByteArray& node, int progress) {
        IpcMessage m(IpcMsgType::PushEd3kChatState, 0);
        m.append(hex(node));
        m.append(qint64(progress));
        broadcast(m);
    });
    QObject::connect(&friends, &F::chatLogged, &friends,
                     [broadcast, hex](const QByteArray& node, const QString& name, const std::optional<F::ChatEntry>& entry, bool isNew) {
                         IpcMessage m(IpcMsgType::PushEd3kChatLog, 0);
                         m.append(hex(node));
                         m.append(name);
                         m.append(entry ? entryToCbor(*entry) : QCborMap());
                         m.append(isNew);
                         broadcast(m);
                     });
#else
    (void)friends;
    (void)broadcast;
#endif
}

void connectPushes(ed3k::Ed3kBrowse& browse, std::function<void(const IpcMessage&)> broadcast)
{
#ifdef EMULE_HAVE_ED3K
    QObject::connect(&browse, &ed3k::Ed3kBrowse::listed, &browse,
                     [broadcast](const QByteArray& node, const QString& title, uint32 searchID, bool first) {
                         IpcMessage m(IpcMsgType::PushClientSharedFiles, 0);
                         m.append(QString::fromLatin1(node.toHex()));
                         m.append(title);
                         m.append(qint64(searchID));
                         m.append(first);
                         broadcast(m);
                     });
#else
    (void)browse;
    (void)broadcast;
#endif
}

} // namespace eMule::Ed3kFriendsBridge
