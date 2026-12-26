/// @file Ed3kFriends.cpp
/// @brief ed3k friends and chat in the daemon — implementation.

#include "Ed3kFriends.h"

#include "Ed3kSession.h"
#include "Ed3kStore.h"

#include "protocol/ED2KLink.h"
#include "utils/Log.h"

#include <QDateTime>
#include <QDir>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <cstring>
#include <utility>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

const QString kNamesFile = QStringLiteral("friend-names.dat");
const QString kSlotFile = QStringLiteral("friend-slot.dat");

QString hexOf(std::span<const std::uint8_t> bytes)
{
    return QString::fromLatin1(Ed3kFriends::toBytes(bytes).toHex());
}

/// The query of an `ed3k:friend?...` link; empty for anything else.
QUrlQuery linkQuery(const QString& link)
{
    if (!link.startsWith(QLatin1String("ed3k:friend"), Qt::CaseInsensitive))
        return {};
    return ed3kLinkQuery(link);
}

/// base32 of Protocol.md §13.2 (RFC 4648 alphabet, no padding, either case).
std::optional<QByteArray> base32Decode(const QString& text)
{
    QByteArray out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (const QChar c : text) {
        const char ch = char(c.toLower().toLatin1());
        int v = -1;
        if (ch >= 'a' && ch <= 'z')
            v = ch - 'a';
        else if (ch >= '2' && ch <= '7')
            v = ch - '2' + 26;
        if (v < 0)
            return std::nullopt;
        acc = (acc << 5) | std::uint32_t(v);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            out.append(char((acc >> bits) & 0xFF));
        }
    }
    return out;
}

} // namespace

Ed3kFriends::Ed3kFriends(Ed3kSession& session, QObject* parent)
    : QObject(parent)
    , m_session(session)
{
    connect(&m_session, &Ed3kSession::eventPolled, this, &Ed3kFriends::onEventPolled, Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::statusChanged, this, &Ed3kFriends::onSessionStatus);
    onSessionStatus();
}

Ed3kFriends::~Ed3kFriends() = default;

void Ed3kFriends::setChatOptions(const ChatOptions& options)
{
    m_options = options;
    applyChatOptions();
}

bool Ed3kFriends::isRunning() const
{
    return m_session.isRunning();
}

std::vector<Ed3kFriends::Friend> Ed3kFriends::friends()
{
    std::vector<Friend> out;
    auto* e = m_session.engine();
    if (!e)
        return out;
    auto list = e->friends();
    if (!list)
        return out;
    out.reserve(list->size());
    for (const auto& f : *list) {
        Friend row;
        row.key = f.key;
        row.node = f.node;
        row.mutual = f.mutual;
        row.asking = f.asking;
        row.heldLink = f.heldLink;
        if (const auto n = m_names.find(f.key); n != m_names.end())
            row.name = n->second;
        if (const auto a = m_addr.find(f.node); a != m_addr.end())
            row.addr = a->second;
        if (const auto s = m_seen.find(f.node); s != m_seen.end())
            row.lastSeen = s->second;
        row.friendSlot = m_slot == f.key;
        out.push_back(std::move(row));
    }
    return out;
}

std::vector<Ed3kFriends::Request> Ed3kFriends::requests() const
{
    std::vector<Request> out;
    out.reserve(m_requests.size());
    for (const auto& [key, r] : m_requests)
        out.push_back(r);
    return out;
}

bool Ed3kFriends::isFriend(const ffi::NodeId& node)
{
    return keyOfNode(node).has_value();
}

QString Ed3kFriends::nameOf(const ffi::NodeId& node)
{
    // the node ID is derived from the key: the name map is by key
    auto* e = m_session.engine();
    if (!e)
        return {};
    const auto list = e->friends();
    if (!list)
        return {};
    for (const auto& f : *list) {
        if (f.node == node) {
            const auto n = m_names.find(f.key);
            return n == m_names.end() ? QString() : n->second;
        }
    }
    return {};
}

ffi::Result<ffi::Key32> Ed3kFriends::add(const QString& link, const QString& text)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const QByteArray l = link.trimmed().toUtf8();
    const QByteArray t = text.toUtf8();
    if (auto ok = e->friendAdd(m_session.now(), std::string_view(l.constData(), std::size_t(l.size())),
                               std::string_view(t.constData(), std::size_t(t.size())));
        !ok)
        return std::unexpected(ok.error());
    // the engine took the link, so `key` is valid (friend.md §1)
    const QUrlQuery q = linkQuery(link.trimmed());
    const auto raw = base32Decode(q.queryItemValue(QStringLiteral("key")));
    const auto key = raw ? keyFrom(*raw) : std::nullopt;
    m_session.pump();
    if (!key)
        return std::unexpected(ffi::Error::Malformed);
    const QString name = q.queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded).trimmed();
    if (!name.isEmpty()) {
        m_names[*key] = name;
        saveNames();
    }
    logEd3k(QStringLiteral("ed3k: friend %1 added").arg(hexOf(*key).left(16)));
    emit friendsChanged();
    return *key;
}

ffi::Result<> Ed3kFriends::remove(const ffi::Key32& key)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    auto ok = e->friendRemove(m_session.now(), key);
    m_session.pump();
    if (!ok)
        return ok;
    if (m_names.erase(key) > 0)
        saveNames();
    // the engine ended its slot with it
    if (m_slot == key) {
        m_slot.reset();
        saveSlot();
    }
    emit friendsChanged();
    return {};
}

ffi::Result<> Ed3kFriends::rename(const ffi::Key32& key, const QString& name)
{
    const auto list = friends();
    if (std::ranges::none_of(list, [&](const Friend& f) { return f.key == key; }))
        return std::unexpected(ffi::Error::NotFound);
    const QString clean = name.simplified().left(64);   // one line of friend-names.dat
    if (clean.isEmpty())
        m_names.erase(key);
    else
        m_names[key] = clean;
    saveNames();
    emit friendRenamed(toBytes(key), clean);
    emit friendsChanged();
    return {};
}

ffi::Result<> Ed3kFriends::setFriendSlot(const ffi::Key32& key, bool on)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    if (!on && m_slot != key)
        return {};
    auto ok = e->friendSlotSet(m_session.now(), on ? std::optional(key) : std::nullopt);
    m_session.pump();
    if (!ok)
        return ok;
    m_slot = on ? std::optional(key) : std::nullopt;
    saveSlot();
    logEd3k(on ? QStringLiteral("ed3k: friend slot to %1").arg(hexOf(key).left(16))
               : QStringLiteral("ed3k: friend slot ended"));
    emit friendsChanged();
    return {};
}

void Ed3kFriends::clearFriendSlot()
{
    if (m_slot)
        (void)setFriendSlot(*m_slot, false);
}

ffi::Result<> Ed3kFriends::answerRequest(const ffi::Key32& key, bool accept)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const ffi::Now t = m_session.now();
    auto ok = accept ? e->friendAccept(t, key) : e->friendDecline(t, key);
    m_session.pump();
    // a request the engine no longer has is gone here too
    m_requests.erase(key);
    if (ok && accept)
        logEd3k(QStringLiteral("ed3k: friend request of %1 accepted").arg(hexOf(key).left(16)));
    emit friendsChanged();
    return ok;
}

ffi::Result<QString> Ed3kFriends::myLink(bool withRequest, const QString& name)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const QByteArray n = name.toUtf8();
    auto link = e->friendMyLink(m_session.now(), withRequest, std::string_view(n.constData(), std::size_t(n.size())));
    m_session.pump();
    if (!link)
        return std::unexpected(link.error());
    const auto text = link->text();
    return QString::fromUtf8(text.data(), qsizetype(text.size()));
}

ffi::Result<QString> Ed3kFriends::openLink(const QString& name)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    if (const auto held = openLinksNamed(name); !held.empty())
        return held.front().second;
    const QByteArray n = name.toUtf8();
    auto link = e->friendLinkNew(m_session.now(), std::string_view(n.constData(), std::size_t(n.size())));
    m_session.pump();   // its record goes to Kad now
    if (!link)
        return std::unexpected(link.error());
    const auto text = link->text.text();
    return QString::fromUtf8(text.data(), qsizetype(text.size()));
}

void Ed3kFriends::revokeOpenLinks(const QString& name)
{
    auto* e = m_session.engine();
    const auto held = openLinksNamed(name);
    if (!e || held.empty())
        return;
    for (const auto& [id, text] : held)
        (void)e->friendLinkRevoke(m_session.now(), id);
    m_session.pump();
}

ffi::Result<std::vector<std::uint64_t>> Ed3kFriends::sendChat(const ffi::NodeId& node, const QString& text)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const QByteArray t = text.toUtf8();
    auto ids = e->chatSend(m_session.now(), sourceOf(node), std::string_view(t.constData(), std::size_t(t.size())));
    if (!ids) {
        m_session.pump();
        return ids;
    }
    const std::uint64_t group = ids->empty() ? 0 : ids->front();
    for (const std::uint64_t id : *ids)
        m_out[id] = Outgoing{node, text, group, false, 0, false, group};
    if (group != 0)
        logEntry(node, {.id = group, .mine = true, .text = text, .state = ChatEntry::State::Sending, .whole = ids->size() == 1});
    m_session.pump();   // may end it already
    return ids;
}

ffi::Result<std::uint64_t> Ed3kFriends::changeChat(const ffi::NodeId& node, std::uint64_t edits, const std::optional<QString>& text)
{
    // not before the target's ChatAck; of an older change no more tries: it would be taken last
    if (const auto* target = findEntry(node, edits, true); target && target->state != ChatEntry::State::Sent)
        return std::unexpected(ffi::Error::State);
    if (const auto w = m_waiting.find(node); w != m_waiting.end()) {
        std::vector<std::uint64_t> dropped;
        std::erase_if(w->second, [&](const Outgoing& x) {
            if (x.edits != edits)
                return false;
            dropped.push_back(x.group);
            return true;
        });
        if (w->second.empty())
            m_waiting.erase(w);
        for (const std::uint64_t id : dropped)
            emit chatFailed(toBytes(node.bytes), id, int(ffi::AskFailure::Lost), 0);
    }
    for (auto& [id, x] : m_out)
        if (x.node == node && x.edits == edits)
            x.retried = true;
    Outgoing o{node, text.value_or(QString()), 0, false, edits, !text};
    auto ids = sendNow(o);
    if (!ids) {
        m_session.pump();
        return std::unexpected(ids.error());
    }
    o.group = ids->front();
    m_out[o.group] = o;
    m_session.pump();   // may end it already
    return o.group;
}

void Ed3kFriends::endChat(const ffi::NodeId& node)
{
    const auto waiting = m_waiting.extract(node);
    if (waiting.empty())
        return;
    for (const Outgoing& o : waiting.mapped())
        logFailed(o, int(ffi::AskFailure::Unreachable), 0);
}

std::vector<Ed3kFriends::ChatEntry> Ed3kFriends::chatLog(const ffi::NodeId& node) const
{
    const auto it = m_log.find(node);
    return it == m_log.end() ? std::vector<ChatEntry>{} : std::vector<ChatEntry>(it->second.begin(), it->second.end());
}

std::vector<ffi::NodeId> Ed3kFriends::chatNodes() const
{
    std::vector<ffi::NodeId> out;
    out.reserve(m_log.size());
    for (const auto& [node, entries] : m_log)
        out.push_back(node);
    return out;
}

void Ed3kFriends::clearChatLog(const ffi::NodeId& node)
{
    if (m_log.erase(node) > 0)
        emit chatLogged(toBytes(node.bytes), nameOf(node), std::nullopt, false);
}

QByteArray Ed3kFriends::toBytes(std::span<const std::uint8_t> bytes)
{
    return QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size()));
}

std::optional<ffi::Key32> Ed3kFriends::keyFrom(const QByteArray& bytes)
{
    ffi::Key32 key{};
    if (bytes.size() != qsizetype(key.size()))
        return std::nullopt;
    std::memcpy(key.data(), bytes.constData(), key.size());
    return key;
}

std::optional<ffi::NodeId> Ed3kFriends::nodeFrom(const QByteArray& bytes)
{
    ffi::NodeId node;
    if (bytes.size() != qsizetype(node.bytes.size()))
        return std::nullopt;
    std::memcpy(node.bytes.data(), bytes.constData(), node.bytes.size());
    return node;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

std::vector<std::pair<std::uint64_t, QString>> Ed3kFriends::openLinksNamed(const QString& name)
{
    std::vector<std::pair<std::uint64_t, QString>> out;
    auto* e = m_session.engine();
    const auto ids = e ? e->friendLinks() : ffi::Result<std::vector<std::uint64_t>>{};
    if (!ids)
        return out;
    for (const std::uint64_t id : *ids) {
        const auto link = e->friendLinkText(id);
        if (!link)
            continue;
        const auto t = link->text();
        const QString text = QString::fromUtf8(t.data(), qsizetype(t.size()));
        if (linkQuery(text).queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded) == name)
            out.emplace_back(id, text);
    }
    return out;
}

void Ed3kFriends::onEventPolled(const ffi::Event& ev, bool* handled)
{
    namespace e = ffi::event;
    const auto nodeBytes = [](const ffi::NodeId& n) { return toBytes(n.bytes); };
    if (const auto* m = std::get_if<e::ChatMessage>(&ev)) {
        *handled = true;
        const QString text = QString::fromUtf8(m->text.data(), qsizetype(m->text.size()));
        // the engine's policy may lag a pref change: the host checks again
        if ((m_options.friendsOnly && !isFriend(m->node)) || filtered(text)) {
            logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: chat message of %1 filtered").arg(hexOf(m->node.bytes)); });
            return;
        }
        const bool change = noteTaken(*m);
        if (auto* target = change ? findEntry(m->node, m->edits, false) : nullptr)
            changeEntry(m->node, *target, text, m->retract);
        else
            logEntry(m->node, {.id = m->id, .text = text});
        emit chatMessage(nodeBytes(m->node), nameOf(m->node), text, m->id, change ? m->edits : 0, change && m->retract);
        // taken before it, shown then: they count now
        for (const Taken& early : earlyChanges(*m)) {
            if (auto* target = findEntry(m->node, m->id, false))
                changeEntry(m->node, *target, early.text, early.retract);
            emit chatMessage(nodeBytes(m->node), nameOf(m->node), early.text, early.id, m->id, early.retract);
        }
    } else if (const auto* s = std::get_if<e::ChatSent>(&ev)) {
        *handled = true;
        if (const auto out = m_out.extract(s->id); !out.empty())
            logSent(out.mapped());
        m_suppressed.erase(s->id);
        emit chatSent(nodeBytes(s->node), s->id);
    } else if (const auto* f = std::get_if<e::ChatFailed>(&ev)) {
        *handled = true;
        onChatFailed(*f);
    } else if (const auto* r = std::get_if<e::FriendRequest>(&ev)) {
        *handled = true;
        const QString text = QString::fromUtf8(r->text.data(), qsizetype(r->text.size()));
        m_requests[r->key] = Request{r->key, r->node, text, r->issued};
        logEd3k(QStringLiteral("ed3k: friend request of %1").arg(hexOf(r->node.bytes)));
        emit friendRequest(toBytes(r->key), nodeBytes(r->node), text, r->issued);
        emit friendsChanged();
    } else if (const auto* fo = std::get_if<e::FriendFound>(&ev)) {
        *handled = true;
        onFound(fo->key, fo->node, fo->addr, QDateTime::currentSecsSinceEpoch());
    } else if (const auto* se = std::get_if<e::FriendSeen>(&ev)) {
        *handled = true;
        onFound(se->key, se->node, se->addr, qint64(se->issued));
    } else if (const auto* nf = std::get_if<e::FriendNotFound>(&ev)) {
        *handled = true;
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: friend %1 not found (%2)").arg(hexOf(nf->node.bytes)).arg(int(nf->why)); });
        onNotFound(nf->node);
    } else if (const auto* a = std::get_if<e::FriendAccepted>(&ev)) {
        *handled = true;
        logEd3k(QStringLiteral("ed3k: friend %1 accepted our request").arg(hexOf(a->node.bytes)));
        emit friendsChanged();
    } else if (const auto* x = std::get_if<e::FriendRequestExpired>(&ev)) {
        *handled = true;
        logEd3k(QStringLiteral("ed3k: our friend request to %1 went unanswered for 7 days").arg(hexOf(x->node.bytes)));
        emit friendsChanged();
    } else if (std::holds_alternative<e::FriendChanged>(ev)) {
        // the session saves the state (saveFriends)
        *handled = true;
        emit friendsChanged();
    }
}

void Ed3kFriends::onSessionStatus()
{
    if (m_session.isRunning() && !m_attached)
        attach();
    else if (!m_session.isRunning() && m_attached) {
        m_attached = false;
        m_requests.clear();
        for (const auto& [id, o] : std::exchange(m_out, {}))
            logFailed(o, int(ffi::AskFailure::Lost), 0);
        m_suppressed.clear();
        for (const auto& [node, sends] : std::exchange(m_waiting, {}))
            for (const Outgoing& o : sends)
                logFailed(o, int(ffi::AskFailure::Lost), 0);
        emit friendsChanged();
    }
}

void Ed3kFriends::attach()
{
    m_attached = true;
    loadNames();
    loadSlot();
    applySlot();
    applyChatOptions();
    if (auto* e = m_session.engine()) {
        // presence looks: a friend's address is known before a chat needs it
        if (auto ok = e->friendSetPresence(m_session.now(), true); !ok && ok.error() != ffi::Error::Unsupported)
            logEd3kWarning(QStringLiteral("ed3k: friend presence not set (error %1)").arg(int(ok.error())));
    }
    m_session.pump();
    emit friendsChanged();
}

void Ed3kFriends::applyChatOptions()
{
    auto* e = m_session.engine();
    if (!e)
        return;
    const auto policy = m_options.friendsOnly ? ffi::ChatPolicy::FriendsOnly : ffi::ChatPolicy::Everyone;
    (void)e->chatSetPolicy(policy, ffi::ChatBlock::Deny);
    // chat.md §2: 20 a minute is the engine's default
    (void)e->chatSetRate(m_options.rateLimit ? std::optional<std::uint32_t>{20} : std::optional<std::uint32_t>{});
}

void Ed3kFriends::onChatFailed(const ffi::event::ChatFailed& f)
{
    // a piece of a send that waits for a look already
    if (m_suppressed.erase(f.id) > 0)
        return;
    const auto it = m_out.find(f.id);
    std::optional<Outgoing> sent;
    if (it != m_out.end()) {
        sent = it->second;
        m_out.erase(it);
    }
    const bool noRoute = f.failure.why == ffi::AskFailure::Unreachable || f.failure.why == ffi::AskFailure::Lost;
    const auto key = keyOfNode(f.node);
    if (sent && noRoute && !sent->retried && key) {
        // the whole text once more after a look; the other pieces of that send are dropped
        auto& waiting = m_waiting[f.node];
        const bool looking = !waiting.empty();
        // was: Outgoing{f.node, sent->text, sent->group, true}; a change stays one
        waiting.push_back(*sent);
        waiting.back().retried = true;
        for (auto o = m_out.begin(); o != m_out.end();) {
            if (o->second.group == sent->group) {
                m_suppressed.insert(o->first);
                o = m_out.erase(o);
            } else {
                ++o;
            }
        }
        if (!looking) {
            if (auto* e = m_session.engine())
                (void)e->friendFind(m_session.now(), *key);
            emit chatProgress(toBytes(f.node.bytes), int(Progress::Searching));
        }
        return;
    }
    if (sent)
        logFailed(*sent, int(f.failure.why), f.failure.retryAfter);
    emit chatFailed(toBytes(f.node.bytes), f.id, int(f.failure.why), f.failure.retryAfter);
}

void Ed3kFriends::onFound(const ffi::Key32& key, const ffi::NodeId& node, const ffi::Address& addr, qint64 when)
{
    (void)key;
    m_addr[node] = addr;
    m_seen[node] = when;
    const auto waiting = m_waiting.find(node);
    if (waiting != m_waiting.end()) {
        std::vector<Outgoing> sends = std::move(waiting->second);
        m_waiting.erase(waiting);
        emit chatProgress(toBytes(node.bytes), int(Progress::Found));
        auto* e = m_session.engine();
        for (const Outgoing& o : sends) {
            ffi::Result<std::vector<std::uint64_t>> ids = std::unexpected(ffi::Error::State);
            if (e)
                ids = sendNow(o);
            if (!ids) {
                logFailed(o, int(ffi::AskFailure::Unreachable), 0);
                emit chatFailed(toBytes(node.bytes), o.group, int(ffi::AskFailure::Unreachable), 0);
                continue;
            }
            if (ids->size() == 1 && o.edits == 0) {
                if (m_resentAs.size() >= kTakenMax)
                    m_resentAs.clear();
                m_resentAs[o.group] = ids->front();
            }
            for (const std::uint64_t id : *ids) {
                m_out[id] = o;
                m_out[id].group = ids->empty() ? 0 : ids->front();
            }
        }
    }
    emit friendsChanged();
}

void Ed3kFriends::onNotFound(const ffi::NodeId& node)
{
    const auto waiting = m_waiting.find(node);
    if (waiting == m_waiting.end())
        return;
    const std::vector<Outgoing> sends = std::move(waiting->second);
    m_waiting.erase(waiting);
    emit chatProgress(toBytes(node.bytes), int(Progress::Failed));
    for (const Outgoing& o : sends) {
        logFailed(o, int(ffi::AskFailure::Unreachable), 0);
        emit chatFailed(toBytes(node.bytes), o.group, int(ffi::AskFailure::Unreachable), 0);
    }
}

bool Ed3kFriends::noteTaken(const ffi::event::ChatMessage& m)
{
    // own clock, from when the target was taken (chat.md §2)
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (auto it = m_taken.begin(); it != m_taken.end();) {
        std::erase_if(it->second, [now](const Taken& t) { return t.at + kRetractS < now; });
        it = it->second.empty() ? m_taken.erase(it) : std::next(it);
    }
    auto& list = m_taken[m.node];
    const auto target = std::ranges::find(list, m.edits, &Taken::id);
    const bool counts = m.edits != 0 && target != list.end() && !target->change && target->subject == m.subject
                        && now - target->at <= (m.retract ? kRetractS : kEditS);
    const bool early = m.edits != 0 && target == list.end();
    list.push_back(Taken{m.id, now, m.edits != 0, m.subject, early ? m.edits : 0, m.retract,
                         early ? QString::fromStdString(m.text) : QString()});
    if (list.size() > kTakenMax)
        list.pop_front();
    return counts;
}

std::vector<Ed3kFriends::Taken> Ed3kFriends::earlyChanges(const ffi::event::ChatMessage& m) const
{
    std::vector<Taken> out;
    if (const auto it = m_taken.find(m.node); it != m_taken.end() && m.edits == 0)
        std::ranges::copy_if(it->second, std::back_inserter(out),
                             [&](const Taken& t) { return m.id != 0 && t.edits == m.id && t.subject == m.subject; });
    return out;
}

ffi::Result<std::vector<std::uint64_t>> Ed3kFriends::sendNow(const Outgoing& o)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const QByteArray t = o.text.toUtf8();
    const std::string_view text(t.constData(), std::size_t(t.size()));
    if (o.edits == 0)
        return e->chatSend(m_session.now(), sourceOf(o.node), text);
    const auto again = m_resentAs.find(o.edits);
    auto id = e->chatChange(m_session.now(), sourceOf(o.node), again != m_resentAs.end() ? again->second : o.edits,
                            o.retract ? std::nullopt : std::optional(text));
    if (!id)
        return std::unexpected(id.error());
    return std::vector{*id};
}

void Ed3kFriends::logEntry(const ffi::NodeId& node, ChatEntry entry)
{
    m_lastAt = std::max(QDateTime::currentMSecsSinceEpoch(), m_lastAt + 1);
    entry.at = m_lastAt;
    auto& list = m_log[node];
    list.push_back(entry);
    qsizetype chars = 0;
    for (const ChatEntry& x : list)
        chars += x.text.size();
    while (list.size() > 1 && (list.size() > kLogEntries || chars > kLogChars)) {
        chars -= list.front().text.size();
        list.pop_front();
    }
    // too many chats: strangers' first, then the one quiet for longest
    if (m_log.size() > kLogChats) {
        auto drop = m_log.end();
        bool dropFriend = true;
        for (auto it = m_log.begin(); it != m_log.end(); ++it) {
            if (it->first == node)
                continue;
            const bool known = isFriend(it->first);
            if (drop == m_log.end() || (dropFriend && !known)
                || (dropFriend == known && it->second.back().at < drop->second.back().at)) {
                drop = it;
                dropFriend = known;
            }
        }
        if (drop != m_log.end())
            clearChatLog(ffi::NodeId(drop->first));
    }
    emit chatLogged(toBytes(node.bytes), nameOf(node), entry, true);
}

Ed3kFriends::ChatEntry* Ed3kFriends::findEntry(const ffi::NodeId& node, std::uint64_t id, bool mine)
{
    const auto it = m_log.find(node);
    if (it == m_log.end())
        return nullptr;
    // the newest: a peer may use an id twice
    const auto e = std::find_if(it->second.rbegin(), it->second.rend(), [&](const ChatEntry& x) { return x.id == id && x.mine == mine; });
    return e == it->second.rend() ? nullptr : &*e;
}

void Ed3kFriends::changeEntry(const ffi::NodeId& node, ChatEntry& entry, const QString& text, bool retract)
{
    if (entry.retracted)
        return;   // final
    entry.text = retract ? QString() : text;
    entry.edited = !retract;
    entry.retracted = retract;
    emit chatLogged(toBytes(node.bytes), nameOf(node), entry, false);
}

void Ed3kFriends::logSent(const Outgoing& o)
{
    if (o.edits != 0) {
        if (auto* target = findEntry(o.node, o.edits, true))
            changeEntry(o.node, *target, o.text, o.retract);
        return;
    }
    // of several pieces the last
    if (std::ranges::any_of(m_out, [&](const auto& x) { return x.second.entry == o.entry; }))
        return;
    auto* entry = findEntry(o.node, o.entry, true);
    if (!entry || entry->state != ChatEntry::State::Sending)
        return;
    entry->state = ChatEntry::State::Sent;
    emit chatLogged(toBytes(o.node.bytes), nameOf(o.node), *entry, false);
}

void Ed3kFriends::logFailed(const Outgoing& o, int why, quint32 retryAfter)
{
    // a change that failed: the message stays as it was
    auto* entry = o.edits == 0 ? findEntry(o.node, o.entry, true) : nullptr;
    if (!entry || entry->state == ChatEntry::State::Failed)
        return;
    entry->state = ChatEntry::State::Failed;
    entry->why = why;
    entry->retryAfter = retryAfter;
    emit chatLogged(toBytes(o.node.bytes), nameOf(o.node), *entry, false);
}

bool Ed3kFriends::filtered(const QString& text) const
{
    return std::ranges::any_of(m_options.filter, [&](const QString& word) {
        const QString w = word.trimmed();
        return !w.isEmpty() && text.contains(w, Qt::CaseInsensitive);
    });
}

ffi::Source Ed3kFriends::sourceOf(const ffi::NodeId& node) const
{
    ffi::Source s{node, false, std::nullopt, std::nullopt, {}};
    if (const auto a = m_addr.find(node); a != m_addr.end()) {
        if (a->second.isV4())
            s.ep4 = a->second;
        else
            s.ep6 = a->second;
    }
    return s;
}

std::optional<ffi::Key32> Ed3kFriends::keyOfNode(const ffi::NodeId& node)
{
    auto* e = m_session.engine();
    if (!e)
        return std::nullopt;
    const auto list = e->friends();
    if (!list)
        return std::nullopt;
    for (const auto& f : *list)
        if (f.node == node)
            return f.key;
    return std::nullopt;
}

void Ed3kFriends::loadNames()
{
    m_names.clear();
    const QByteArray blob = readBlob(namesPath());
    for (const QByteArray& line : blob.split('\n')) {
        const qsizetype tab = line.indexOf('\t');
        if (tab <= 0)
            continue;
        const auto key = keyFrom(QByteArray::fromHex(line.left(tab)));
        if (key)
            m_names[*key] = QString::fromUtf8(line.mid(tab + 1));
    }
}

void Ed3kFriends::saveNames() const
{
    if (m_session.stateDir().isEmpty())
        return;
    QByteArray blob;
    for (const auto& [key, name] : m_names) {
        QString clean = name;
        clean.replace(QLatin1Char('\n'), QLatin1Char(' ')).replace(QLatin1Char('\t'), QLatin1Char(' '));
        blob += toBytes(key).toHex() + '\t' + clean.toUtf8() + '\n';
    }
    writeBlobLater(namesPath(), {reinterpret_cast<const std::byte*>(blob.constData()), std::size_t(blob.size())});
}

QString Ed3kFriends::namesPath() const
{
    return QDir(m_session.stateDir()).filePath(kNamesFile);
}

void Ed3kFriends::applySlot()
{
    auto* e = m_session.engine();
    if (!e || !m_slot)
        return;
    if (auto ok = e->friendSlotSet(m_session.now(), m_slot); !ok) {
        logEd3kWarning(QStringLiteral("ed3k: friend slot dropped (error %1)").arg(int(ok.error())));
        m_slot.reset();
        saveSlot();
    }
}

void Ed3kFriends::loadSlot()
{
    m_slot = keyFrom(QByteArray::fromHex(readBlob(QDir(m_session.stateDir()).filePath(kSlotFile)).trimmed()));
}

void Ed3kFriends::saveSlot() const
{
    if (m_session.stateDir().isEmpty())
        return;
    const QByteArray blob = m_slot ? toBytes(*m_slot).toHex() + '\n' : QByteArray();
    writeBlobLater(QDir(m_session.stateDir()).filePath(kSlotFile),
                   {reinterpret_cast<const std::byte*>(blob.constData()), std::size_t(blob.size())});
}

} // namespace eMule::ed3k
