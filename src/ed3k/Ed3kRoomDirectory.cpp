/// @file Ed3kRoomDirectory.cpp
/// @brief Finding ed3k rooms — implementation.

#include "Ed3kRoomDirectory.h"

#include "Ed3kHide.h"
#include "Ed3kPlumbing.h"
#include "Ed3kProto.h"
#include "Ed3kRooms.h"
#include "Ed3kSession.h"

#include "utils/Log.h"

#include <QDateTime>
#include <QPointer>
#include <QUrl>

#include <algorithm>
#include <utility>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

QString textOf(QByteArrayView v)
{
    return QString::fromUtf8(v.data(), v.size());
}

/// Calls @p onBytes (field, value) and @p onInt (field, value); false: not framed.
template <typename B, typename I>
bool readMessage(QByteArrayView data, B onBytes, I onInt)
{
    Ed3kProtoReader r(data);
    while (!r.atEnd()) {
        std::uint32_t field = 0, wire = 0;
        if (!r.tag(field, wire))
            return false;
        if (wire == 2) {
            QByteArrayView v;
            if (!r.bytes(v))
                return false;
            onBytes(field, v);
        } else if (wire == 0) {
            std::uint64_t v = 0;
            if (!r.varint(v))
                return false;
            onInt(field, v);
        } else if (!r.skip(wire)) {
            return false;
        }
    }
    return true;
}

std::span<const std::uint8_t> spanOf8(QByteArrayView b)
{
    return {reinterpret_cast<const std::uint8_t*>(b.data()), std::size_t(b.size())};
}

/// A RoomEntry (room.md §5.1) the core checked.
std::optional<Ed3kRoomDirectory::Found> readEntry(QByteArrayView entry)
{
    const auto noInt = [](std::uint32_t, std::uint64_t) {};
    QByteArrayView id, item, body, key, info;
    if (!readMessage(entry, [&](std::uint32_t f, QByteArrayView v) { f == 1 ? void(id = v) : f == 2 ? void(item = v) : void(); }, noInt)
        || !readMessage(item, [&](std::uint32_t f, QByteArrayView v) { f == 1 ? void(body = v) : f == 2 ? void(key = v) : void(); }, noInt)
        || !readMessage(body, [&](std::uint32_t f, QByteArrayView v) { if (f == 1) info = v; }, noInt)
        || id.isEmpty() || key.size() != 32 || info.isEmpty())
        return std::nullopt;
    Ed3kRoomDirectory::Found out;
    std::uint64_t issued = 0;
    const bool ok = readMessage(
        info,
        [&](std::uint32_t f, QByteArrayView v) {
            if (f == 3)
                out.title = textOf(v);
            else if (f == 4)
                out.about = textOf(v);
        },
        [&](std::uint32_t f, std::uint64_t v) {
            switch (f) {
            case 1: out.seq = v; break;
            case 2: issued = v; break;
            case 7: out.moderated = v != 0; break;
            case 9: out.media = v != 0; break;
            case 13: out.until = v; break;
            default: break;
            }
        });
    if (!ok)
        return std::nullopt;
    out.until = std::min(out.until, issued + Ed3kRooms::kListedS);   // §2.1
    out.title = out.title.simplified();
    out.key = QStringLiteral("key=%1&id=%2").arg(base32(spanOf8(key)), base32(spanOf8(id)));
    out.link = Ed3kRooms::linkWithName(QStringLiteral("ed3k:room?") + out.key, out.title);
    return out;
}

} // namespace

Ed3kRoomDirectory::Ed3kRoomDirectory(Ed3kSession& session, Ed3kRooms& rooms, const QString& configDir, QObject* parent)
    : QObject(parent)
    , m_session(session)
    , m_rooms(rooms)
    , m_files(session, configDir)
{
    // room events come in bursts
    m_syncTimer.setSingleShot(true);
    m_syncTimer.setInterval(2000);
    connect(&m_syncTimer, &QTimer::timeout, this, &Ed3kRoomDirectory::sync);
    m_renewTimer.setInterval(60 * 60 * 1000);
    connect(&m_renewTimer, &QTimer::timeout, this, &Ed3kRoomDirectory::sync);
    m_renewTimer.start();
    m_searchTimer.setSingleShot(true);
    connect(&m_searchTimer, &QTimer::timeout, this, &Ed3kRoomDirectory::endSearch);
    m_friendsTimer.setSingleShot(true);
    connect(&m_friendsTimer, &QTimer::timeout, this, [this] {
        if (m_asked.empty())
            return;
        m_asked.clear();
        m_friendsAt = QDateTime::currentSecsSinceEpoch();
        emit changed();
    });
    connect(&m_rooms, &Ed3kRooms::roomsChanged, this, [this] {
        if (!m_syncTimer.isActive())
            m_syncTimer.start();
    });
    // node key from eventPolled, the anonymous node's from keyedEventPolled: each event once
    connect(&m_session, &Ed3kSession::eventPolled, this,
            [this](const ffi::Event& ev, bool* handled) { onEventPolled(ev, ffi::KeyKind::Node, handled); }, Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::keyedEventPolled, this,
            [this](const ffi::Event& ev, ffi::KeyKind key, bool* handled) {
                if (key == ffi::KeyKind::Anon)
                    onEventPolled(ev, key, handled);
            },
            Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::statusChanged, this, &Ed3kRoomDirectory::onSessionStatus);
    onSessionStatus();
}

Ed3kRoomDirectory::~Ed3kRoomDirectory() = default;

void Ed3kRoomDirectory::stop()
{
    m_syncTimer.stop();
    m_renewTimer.stop();
    endSearch();
    m_asked.clear();
    m_files.stop();
}

std::vector<Ed3kRoomDirectory::Found> Ed3kRoomDirectory::found() const
{
    const auto now = std::uint64_t(QDateTime::currentSecsSinceEpoch());
    std::vector<Found> out;
    // §5.1: a room info held counts too (the anonymous key's: its listing isn't read)
    std::map<QString, const Ed3kRooms::Room*> held;
    for (const auto& [room, r] : m_rooms.rooms())
        if (r.infoSeq > 0 && !r.isPrivate && r.key == ffi::KeyKind::Node)
            held[Ed3kRooms::linkIdent(r.link)] = &r;
    for (const auto& [key, f] : m_found) {
        if (f.until <= now)
            continue;
        const auto h = held.find(Ed3kRooms::linkIdent(f.link));
        if (h == held.end() || h->second->infoSeq < f.seq) {
            out.push_back(f);
            continue;
        }
        const Ed3kRooms::Room& r = *h->second;
        if (r.listedUntil <= now)
            continue;   // no longer listed
        Found mine = f;
        mine.title = r.title.simplified();
        mine.about = r.about;
        mine.moderated = r.moderated;
        mine.media = r.mediaMax > 0;
        mine.seq = r.infoSeq;
        mine.until = r.listedUntil;
        mine.link = Ed3kRooms::linkWithName(QStringLiteral("ed3k:room?") + f.key, mine.title);
        out.push_back(std::move(mine));
    }
    // the official room: always an entry, the info found or held when there is one
    const QString officialKey = QString::fromLatin1(kOfficialKey);
    if (const auto it = std::ranges::find(out, officialKey, &Found::key); it != out.end()) {
        it->official = true;
    } else {
        Found o;
        o.key = officialKey;
        o.title = QStringLiteral("eMuleQt official");
        o.about = QStringLiteral("eMuleQt talk and support");
        o.moderated = true;
        o.official = true;
        const QString link = QStringLiteral("ed3k:room?") + o.key;
        if (const auto h = held.find(Ed3kRooms::linkIdent(link)); h != held.end()) {
            const Ed3kRooms::Room& r = *h->second;
            o.title = r.title.simplified();
            o.about = r.about;
            o.moderated = r.moderated;
            o.media = r.mediaMax > 0;
            o.seq = r.infoSeq;
            o.until = r.listedUntil > now ? r.listedUntil : 0;
        }
        o.link = Ed3kRooms::linkWithName(link, o.title);
        out.push_back(std::move(o));
    }
    return out;
}

bool Ed3kRoomDirectory::search(const QString& words)
{
    auto* e = m_session.engine();
    if (!e)
        return false;
    endSearch();
    ++m_run;
    ffi::Filter filter;
    filter.ext = "ed3kroom";
    filter.maxSize = Ed3kRoomFiles::kFileMax;
    const QByteArray q = words.trimmed().toUtf8();
    const std::string_view text(q.constData(), std::size_t(q.size()));
    // hops.md §1: while hiding the anonymous node searches and fetches
    m_lookupKey = m_session.hide().keyForUse();
    const auto lookup = m_lookupKey == ffi::KeyKind::Anon ? e->anonSearch(m_session.now(), text, filter)
                                                          : e->search(m_session.now(), text, filter);
    if (!lookup) {
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k room search refused (error %1)").arg(int(lookup.error())); });
        return false;
    }
    m_lookup = *lookup;
    m_searching = true;
    addOwn(words);
    m_searchTimer.start(kSearchTimeoutMs);
    m_session.pump();
    emit changed();
    return true;
}

ffi::Result<> Ed3kRoomDirectory::askFriends()
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    if (askingFriends() || friendsNext() > 0)
        return std::unexpected(ffi::Error::Busy);
    const auto list = e->friends();
    if (!list)
        return std::unexpected(list.error());
    bool any = false;
    std::set<ffi::NodeId> asked;
    for (const auto& f : *list) {
        if (m_skip && m_skip(f.node))
            continue;
        any = true;
        // a Kad look for the friend's record, then the dial (friend.md §4)
        if (e->friendFind(m_session.now(), f.key))
            asked.insert(f.node);
    }
    if (!any)
        return std::unexpected(ffi::Error::NotFound);
    if (asked.empty())
        return std::unexpected(ffi::Error::Busy);
    m_asked = asked;
    m_round = std::move(asked);
    m_answered.clear();
    m_friendsAt = QDateTime::currentSecsSinceEpoch();
    m_friendsTimer.start(kFriendsTimeoutMs);
    logEd3kDebug([&]() -> QString { return QStringLiteral(">>> ed3k: asking %1 friend(s) for rooms").arg(m_asked.size()); });
    emit changed();
    m_session.pump();
    return {};
}

qint64 Ed3kRoomDirectory::friendsNext() const
{
    const qint64 next = m_friendsAt + kFriendsEveryS;
    return m_friendsAt != 0 && next > QDateTime::currentSecsSinceEpoch() ? next : 0;
}

std::vector<Ed3kRoomDirectory::Found> Ed3kRoomDirectory::readList(QByteArrayView list)
{
    std::vector<Found> out;
    (void)readMessage(
        list,
        [&](std::uint32_t f, QByteArrayView v) {
            if (f == 1)
                if (auto e = readEntry(v))
                    out.push_back(std::move(*e));
        },
        [](std::uint32_t, std::uint64_t) {});
    return out;
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

void Ed3kRoomDirectory::onEventPolled(const ffi::Event& ev, ffi::KeyKind key, bool* handled)
{
    namespace e = ffi::event;
    if (const auto* k = std::get_if<e::KadFound>(&ev)) {
        if (m_lookup == k->lookup && m_lookupKey == key)
            onKadFound(*k);
    } else if (const auto* l = std::get_if<e::RoomList>(&ev)) {
        *handled = true;
        merge(readList({reinterpret_cast<const char*>(l->list.data()), qsizetype(l->list.size())}), l->node, false);
        if (m_round.contains(l->node))
            m_answered.insert(l->node);   // a late one too
        if (m_asked.contains(l->node))
            friendDone(l->node);
        else
            emit changed();
    } else if (const auto* lf = std::get_if<e::RoomListFailed>(&ev)) {
        *handled = true;
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: a friend gave no room list (%1)").arg(int(lf->failure.why)); });
        friendDone(lf->node);
    } else if (const auto* fo = std::get_if<e::FriendFound>(&ev)) {
        if (!m_asked.contains(fo->node))
            return;
        ffi::Source s{fo->node, false, std::nullopt, std::nullopt, {}};
        if (fo->addr.isV4())
            s.ep4 = fo->addr;
        else
            s.ep6 = fo->addr;
        // not from inside the poll
        QTimer::singleShot(0, this, [this, s] {
            auto* engine = m_session.engine();
            if (!engine || !engine->roomListAsk(m_session.now(), s))
                friendDone(s.id);
            m_session.pump();
        });
    } else if (const auto* nf = std::get_if<e::FriendNotFound>(&ev)) {
        friendDone(nf->node);
    }
}

void Ed3kRoomDirectory::onSessionStatus()
{
    if (m_session.isRunning()) {
        m_files.start();
        m_offered.clear();   // a new engine offers nothing
        m_syncTimer.start();
        return;
    }
    m_files.stop();
    endSearch();
    m_friendsTimer.stop();
    m_asked.clear();
    m_round.clear();
    m_answered.clear();
    emit changed();
}

void Ed3kRoomDirectory::onKadFound(const ffi::event::KadFound& found)
{
    m_lookup.reset();
    struct Candidate {
        ffi::Root root;
        std::uint64_t size = 0;
        std::uint32_t sources = 0;
        bool marked = false;
    };
    std::map<ffi::Root, Candidate> byRoot;
    for (const auto& f : found.files) {
        const QString name = textOf({f.name.data(), qsizetype(f.name.size())});
        if (f.size == 0 || f.size > Ed3kRoomFiles::kFileMax || !name.endsWith(Ed3kRoomFiles::kSuffix, Qt::CaseInsensitive))
            continue;
        const auto v = m_judge ? m_judge(f) : Ed3kSearch::Verdict{};
        if (v.judged == Ed3kSearch::Judged::Hide)
            continue;
        auto& c = byRoot[f.root];
        c = {f.root, f.size, std::max({c.sources, f.sources, f.sites}), c.marked || v.judged == Ed3kSearch::Judged::Mark};
    }
    std::vector<Candidate> list;
    for (const auto& [root, c] : byRoot)
        list.push_back(c);
    std::ranges::stable_sort(list, std::greater{}, &Candidate::sources);
    if (list.size() > std::size_t(kFetchMax))
        list.resize(kFetchMax);
    logEd3kDebug([&]() -> QString { return QStringLiteral("<<< ed3k room search: %1 room file(s) from %2 node(s)").arg(list.size()).arg(found.nodes); });
    m_fetching = int(list.size());
    m_searchTimer.start(kFetchMs + 5000);   // the fetches end before
    // not from inside the poll
    QTimer::singleShot(0, this, [this, list, run = m_run] {
        for (const Candidate& c : list)
            m_files.fetch(c.root, c.size, [self = QPointer(this), run, marked = c.marked](std::optional<QByteArray> file) {
                if (self)
                    self->onFile(run, file.value_or(QByteArray()), marked);
            }, kFetchMs);
        if (list.empty() && run == m_run)
            endSearch();
    });
}

void Ed3kRoomDirectory::clearSearch()
{
    endSearch();
    ++m_run;   // late fetches void
    for (auto& [key, f] : m_found) {
        f.kad = false;
        f.own = false;
    }
    dropOrphans();
    emit changed();
}

void Ed3kRoomDirectory::onFile(int run, const QByteArray& file, bool marked)
{
    if (run != m_run)
        return;   // a later search or a clear voided it
    if (!file.isEmpty()) {
        // the core checks signature and `listed` (§5.1)
        const auto now = std::uint64_t(QDateTime::currentSecsSinceEpoch());
        if (const auto list = ffi::roomListRead(std::as_bytes(std::span(file.constData(), std::size_t(file.size()))), now)) {
            const auto b = list->bytes();
            merge(readList({reinterpret_cast<const char*>(b.data()), qsizetype(b.size())}), std::nullopt, marked);
        }
    }
    if (m_fetching > 0 && --m_fetching == 0)
        endSearch();
    else
        emit changed();
}

void Ed3kRoomDirectory::merge(std::vector<Found> list, const std::optional<ffi::NodeId>& from, bool marked)
{
    const auto now = std::uint64_t(QDateTime::currentSecsSinceEpoch());
    std::erase_if(m_found, [now](const auto& f) { return f.second.until <= now; });
    // a friend's answer is complete: what it no longer names it no longer recommends
    if (from) {
        for (auto& [key, f] : m_found)
            f.friends.erase(*from);
        dropOrphans();
    }
    for (Found& f : list) {
        auto it = m_found.find(f.key);
        if (it == m_found.end()) {
            if (m_found.size() >= kFoundMax)
                break;
            it = m_found.emplace(f.key, f).first;
        } else if (f.seq > it->second.seq) {
            Found newer = f;
            newer.kad = it->second.kad;
            newer.own |= it->second.own;
            newer.marked = it->second.marked;
            newer.friends = it->second.friends;
            it->second = std::move(newer);
        }
        if (from)
            it->second.friends.insert(*from);
        else if (f.own)
            it->second.own = true;
        else
            it->second.kad = true;
        it->second.marked |= marked;
    }
}

void Ed3kRoomDirectory::endSearch()
{
    // was: const bool was = searching();  // false once the last file was counted: no push
    const bool was = std::exchange(m_searching, false);
    m_lookup.reset();
    m_fetching = 0;
    m_searchTimer.stop();
    if (was)
        emit changed();
}

void Ed3kRoomDirectory::addOwn(const QString& words)
{
    const QStringList terms = words.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const auto now = std::uint64_t(QDateTime::currentSecsSinceEpoch());
    std::vector<Found> own;
    for (const auto& [room, o] : m_own) {
        const auto list = ffi::roomListRead(std::as_bytes(std::span(o.file.constData(), std::size_t(o.file.size()))), now);
        if (!list)
            continue;
        const auto b = list->bytes();
        for (Found& f : readList({reinterpret_cast<const char*>(b.data()), qsizetype(b.size())})) {
            const QString text = f.title + QLatin1Char(' ') + f.about;
            if (!std::ranges::all_of(terms, [&](const QString& t) { return text.contains(t, Qt::CaseInsensitive); }))
                continue;
            f.own = true;
            own.push_back(std::move(f));
        }
    }
    merge(std::move(own), std::nullopt, false);
}

void Ed3kRoomDirectory::dropOrphans()
{
    std::erase_if(m_found, [](const auto& f) { return !f.second.kad && !f.second.own && f.second.friends.empty(); });
}

void Ed3kRoomDirectory::friendDone(const ffi::NodeId& node)
{
    if (m_asked.erase(node) == 0)
        return;
    if (m_asked.empty()) {
        m_friendsTimer.stop();
        m_friendsAt = QDateTime::currentSecsSinceEpoch();
    }
    emit changed();
}

void Ed3kRoomDirectory::sync()
{
    auto* e = m_session.engine();
    if (!e)
        return;
    const auto now = std::uint64_t(QDateTime::currentSecsSinceEpoch());
    std::map<ffi::Room, Own> own;
    std::vector<ffi::Room> offered;
    std::vector<ffi::Room> renew;
    for (const auto& [room, r] : m_rooms.rooms()) {
        if (r.isPrivate || r.key != ffi::KeyKind::Node)
            continue;
        if (r.recommended)
            offered.push_back(room);
        if (!r.owner || !r.listWanted)
            continue;
        if (r.listedUntil < now + kRenewBelowS)
            renew.push_back(room);
        if (auto f = e->roomListFile(m_session.now(), room)) {
            const auto b = f->file.bytes();
            const QByteArray bytes(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
            const auto held = m_own.find(room);
            if (held != m_own.end() && held->second.file == bytes)
                own[room] = held->second;
            else if (const auto root = m_files.publish(bytes, Ed3kRoomFiles::fileNameOf(r.title)))
                own[room] = {bytes, *root};
        }
    }
    // a new room info: the file of the old one goes
    for (const auto& [room, o] : m_own)
        if (const auto it = own.find(room); it == own.end() || it->second.root != o.root)
            m_files.withdraw(o.root);
    // one no longer listed is no own result
    if (std::ranges::any_of(m_own, [&](const auto& o) { return !own.contains(o.first); })) {
        for (auto& [key, f] : m_found)
            f.own = false;
        dropOrphans();
        emit changed();
    }
    m_own = std::move(own);
    if (offered != m_offered && e->roomListOffer(offered))
        m_offered = offered;
    for (const auto& room : renew)
        (void)m_rooms.renewListed(room);
}

} // namespace eMule::ed3k
