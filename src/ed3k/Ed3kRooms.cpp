/// @file Ed3kRooms.cpp
/// @brief ed3k rooms in the daemon — implementation.

#include "Ed3kRooms.h"

#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"

#include "prefs/Preferences.h"
#include "protocol/ED2KLink.h"
#include "utils/Log.h"
#include "utils/RoomIdentity.h"

#include <QCborArray>
#include <QCborMap>
#include <QCborValue>
#include <QDateTime>
#include <QDir>
#include <QHostAddress>
#include <QFile>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstring>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

namespace {

const QString kRoomsDir = QStringLiteral("rooms");
const QString kJoinedFile = QStringLiteral("joined.cbor");   // links with s: owner-only
const QString kAdmitPrefix = QStringLiteral("ed3k-admit:");
const QString kPostsSuffix = QStringLiteral(".posts");   // stored posts, owner-only; private rooms sealed
const QString kPostsKeyFile = QStringLiteral("posts.key");   // master key of sealed posts files
// sealed posts file: nonce(12) ‖ ChaCha20-Poly1305(CBOR) ‖ tag(16), AAD = room id
constexpr int kNonceLen = 12;
constexpr int kTagLen = 16;
constexpr int kPostsWriteDelayMs = 5000;
const QString kInvitesFile = QStringLiteral("invites.cbor");   // answered invites (§2.7), no secrets
constexpr qint64 kInviteAge = 24 * 3600;       // §2.7 (initial)
constexpr std::uint64_t kInvitePostsS = 30;     // a moderator's count of them is that old at most
constexpr qsizetype kMaxDeclined = 256;
constexpr std::uint64_t kBanMax = 30ull * 24 * 3600;   // §2.3 (initial)

QByteArray bytesOf(std::span<const std::uint8_t> b)
{
    return QByteArray(reinterpret_cast<const char*>(b.data()), qsizetype(b.size()));
}

std::string_view viewOf(const QByteArray& b)
{
    return {b.constData(), std::size_t(b.size())};
}

QString fromStd(const std::string& s)
{
    return QString::fromUtf8(s.data(), qsizetype(s.size()));
}

template <std::size_t N>
std::optional<std::array<std::uint8_t, N>> arrayFrom(const QByteArray& b)
{
    std::array<std::uint8_t, N> out{};
    if (b.size() != qsizetype(N))
        return std::nullopt;
    std::memcpy(out.data(), b.constData(), N);
    return out;
}

/// Per-room subkey: HKDF-SHA256(master, info = "ed3k room posts v1" ‖ room). The master is
/// uniformly random, so Extract adds nothing but costs nothing either.
std::optional<Seed> postsSubkey(const Seed& master, const ffi::Room& room)
{
    static constexpr char kInfo[] = "ed3k room posts v1";
    std::array<std::uint8_t, sizeof kInfo - 1 + 16> info{};
    std::memcpy(info.data(), kInfo, sizeof kInfo - 1);
    std::memcpy(info.data() + sizeof kInfo - 1, room.bytes.data(), room.bytes.size());
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
    Seed out{};
    std::size_t len = out.size();
    const bool ok = ctx && EVP_PKEY_derive_init(ctx) > 0 && EVP_PKEY_CTX_set_hkdf_md(ctx, EVP_sha256()) > 0
        && EVP_PKEY_CTX_set1_hkdf_key(ctx, master.data(), int(master.size())) > 0
        && EVP_PKEY_CTX_add1_hkdf_info(ctx, info.data(), int(info.size())) > 0
        && EVP_PKEY_derive(ctx, out.data(), &len) > 0 && len == out.size();
    EVP_PKEY_CTX_free(ctx);
    if (!ok) {
        wipe(std::span<std::uint8_t>{out});
        return std::nullopt;
    }
    return out;
}

/// ChaCha20-Poly1305 of @p plain under @p key; empty: cipher failed.
QByteArray sealPosts(const Seed& key, const ffi::Room& room, const QByteArray& plain)
{
    QByteArray out(kNonceLen + plain.size() + kTagLen, Qt::Uninitialized);
    auto* nonce = reinterpret_cast<unsigned char*>(out.data());
    auto* ct = nonce + kNonceLen;
    if (RAND_bytes(nonce, kNonceLen) != 1)
        return {};
    const QByteArray aad = bytesOf(room.bytes);   // another room's file fails
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int len = 0;
    int fin = 0;
    const bool ok = ctx && EVP_EncryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, key.data(), nonce) == 1
        && EVP_EncryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(aad.constData()), int(aad.size())) == 1
        && EVP_EncryptUpdate(ctx, ct, &len, reinterpret_cast<const unsigned char*>(plain.constData()), int(plain.size())) == 1
        && EVP_EncryptFinal_ex(ctx, ct + len, &fin) == 1 && len + fin == plain.size()
        && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, kTagLen, ct + plain.size()) == 1;
    EVP_CIPHER_CTX_free(ctx);
    return ok ? out : QByteArray{};
}

/// The CBOR of a sealed posts file; nullopt: wrong key, another room's file or damaged.
std::optional<QByteArray> openPosts(const Seed& key, const ffi::Room& room, const QByteArray& sealed)
{
    const qsizetype size = sealed.size() - kNonceLen - kTagLen;
    if (size < 0)
        return std::nullopt;
    const auto* nonce = reinterpret_cast<const unsigned char*>(sealed.constData());
    const auto* ct = nonce + kNonceLen;
    QByteArray tag(reinterpret_cast<const char*>(ct + size), kTagLen);
    QByteArray plain(size, Qt::Uninitialized);
    const QByteArray aad = bytesOf(room.bytes);   // another room's file fails
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    int len = 0;
    int fin = 0;
    const bool ok = ctx && EVP_DecryptInit_ex(ctx, EVP_chacha20_poly1305(), nullptr, key.data(), nonce) == 1
        && EVP_DecryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(aad.constData()), int(aad.size())) == 1
        && EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(plain.data()), &len, ct, int(size)) == 1
        && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, kTagLen, tag.data()) == 1
        && EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(plain.data()) + len, &fin) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) {
        wipe(plain);
        return std::nullopt;
    }
    return plain;
}

} // namespace

bool Ed3kRooms::Room::isModerator(const ffi::Key32& member) const
{
    return std::ranges::find(mods, member) != mods.end();
}

bool Ed3kRooms::Room::mayRetract(const ffi::Key32& member, const ffi::Key32& author) const
{
    return isModerator(member) && (member == author || !isModerator(author));
}

Ed3kRooms::Ed3kRooms(Ed3kSession& session, QObject* parent)
    : QObject(parent)
    , m_session(session)
{
    // was: connect(&m_session, &Ed3kSession::eventPolled, this, &Ed3kRooms::onEventPolled, Qt::DirectConnection);
    // node key from eventPolled, the anonymous node's from keyedEventPolled: each event once
    connect(&m_session, &Ed3kSession::eventPolled, this,
            [this](const ffi::Event& ev, bool* handled) { onEventPolled(ev, ffi::KeyKind::Node, handled); }, Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::keyedEventPolled, this,
            [this](const ffi::Event& ev, ffi::KeyKind key, bool* handled) {
                if (key == ffi::KeyKind::Anon)
                    onEventPolled(ev, key, handled);
            },
            Qt::DirectConnection);
    connect(&m_session, &Ed3kSession::statusChanged, this, &Ed3kRooms::onSessionStatus);
    connect(&m_session.hide(), &Ed3kHide::started, this, [this] {
        if (m_attached) {
            pushInvitePref(ffi::KeyKind::Anon);
            rejoinSaved(ffi::KeyKind::Anon);
        }
    });
    connect(&m_session.hide(), &Ed3kHide::stopped, this, &Ed3kRooms::hideStopped);
    m_postsTimer = new QTimer(this);
    m_postsTimer->setSingleShot(true);
    m_postsTimer->setInterval(kPostsWriteDelayMs);
    m_historyStored = historyStored();
    m_historyMax = historyMax();
    connect(m_postsTimer, &QTimer::timeout, this, &Ed3kRooms::writeDirtyPosts);
    m_media = new Ed3kRoomMedia(m_session, this);
    onSessionStatus();
    if (qEnvironmentVariableIsSet("EMULE_ED3K_ROOM_PEER")) {
        auto* dial = new QTimer(this);
        connect(dial, &QTimer::timeout, this, &Ed3kRooms::dialDevPeer);
        dial->start(10'000);
    }
}

Ed3kRooms::~Ed3kRooms()
{
    writeDirtyPosts();
}

bool Ed3kRooms::isRunning() const
{
    return m_session.isRunning();
}

const Ed3kRooms::Room* Ed3kRooms::find(const ffi::Room& room) const
{
    const auto it = m_rooms.find(room);
    return it == m_rooms.end() ? nullptr : &it->second;
}

ffi::Result<ffi::Room> Ed3kRooms::create(const QString& title, const QString& about, std::uint32_t flags, const QString& nick)
{
    // hops.md §1: under the anonymous key while hiding, and it stays there
    return createAs(m_session.hide().keyForUse(), title, about, flags, nick);
}

ffi::Result<ffi::Room> Ed3kRooms::join(const QString& link, const QString& nick)
{
    if (!m_session.engine())
        return std::unexpected(ffi::Error::State);
    const QString l = link.trimmed();
    // the same room by key + id: a link with another dn or case is no new join
    for (const auto& [room, r] : m_rooms)
        if (sameRoomLink(r.link, l)) {
            // hops.md §1: a room of the anonymous key is not joined under the node key
            if (r.waitingHide)
                return std::unexpected(ffi::Error::State);
            return room;
        }
    // was: auto room = joinWith(l, nick);
    const ffi::KeyKind key = m_session.hide().keyForUse();
    auto room = joinWith(l, nick, key);
    if (!room)
        return room;
    save();
    logEd3k(QStringLiteral("ed3k: room %1 joined (%2 key)").arg(roomHex(*room), Ed3kHide::keyName(key)));
    emit roomsChanged();
    return room;
}

ffi::Result<> Ed3kRooms::leave(const ffi::Room& room, bool dropRoomKey)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    // a waiting anonymous room is not on any node: only forgotten here
    const auto key = keyOf(room);
    if (key) {
        // was: auto ok = e->roomLeave(m_session.now(), room);
        auto ok = e->roomLeave(*key, m_session.now(), room);
        m_session.pump();
        if (!ok && ok.error() != ffi::Error::NotFound)
            return ok;
    }
    // the member key goes with the room (a new one for a new join, §1.1); the room key stays
    // unless asked
    QFile::remove(QDir(roomsDir()).filePath(memberFile(room)));
    bool keyDropped = false;
    if (dropRoomKey) {
        const auto it = m_rooms.find(room);
        if (it != m_rooms.end())
            if (const auto roomKey = linkKey(it->second.link))
                keyDropped = QFile::remove(QDir(roomsDir()).filePath(ownerFile(*roomKey)));
    }
    m_media->roomLeft(room);
    m_rooms.erase(room);
    m_saved.erase(room);
    std::erase_if(m_invites, [&](const Invite& i) { return i.room == room; });
    m_dirtyPosts.erase(room);
    removePostsFile(room);
    save();
    logEd3k(keyDropped ? QStringLiteral("ed3k: room %1 left, room key deleted").arg(roomHex(room))
                       : QStringLiteral("ed3k: room %1 left").arg(roomHex(room)));
    emit roomsChanged();
    return {};
}

ffi::Result<> Ed3kRooms::connectPeer(const ffi::Room& room, const ffi::Source& peer)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    auto ok = e->roomConnect(*key, m_session.now(), room, peer);
    m_session.pump();
    return ok;
}

ffi::Result<std::vector<ffi::PostId>> Ed3kRooms::post(const ffi::Room& room, const QString& text, std::optional<ffi::PostId> replyTo)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    const QByteArray t = text.toUtf8();
    auto ids = e->roomPost(*key, m_session.now(), room, viewOf(t), replyTo);
    m_session.pump();
    return ids;
}

ffi::Result<ffi::PostId> Ed3kRooms::changePost(const ffi::Room& room, const ffi::PostId& target, const std::optional<QString>& text)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    const QByteArray t = text ? text->toUtf8() : QByteArray();
    // a post of an earlier run, that the core may not hold (§2.8: an own one, or a moderator takes it back)
    const Room* r = find(room);
    const auto p = r ? std::ranges::find(r->posts, target, &Post::id) : decltype(r->posts.end()){};
    const std::uint64_t sent = r && p != r->posts.end() && !p->edits
            && (p->author == r->memberKey || (!text && r->mayRetract(r->memberKey, p->author))) ? p->sent : 0;
    auto id = e->roomChange(*key, m_session.now(), room, target, text ? std::optional(viewOf(t)) : std::nullopt, sent);
    m_session.pump();
    return id;
}

std::vector<Ed3kRooms::Post> Ed3kRooms::shownPosts(const Room& r)
{
    std::map<ffi::PostId, std::vector<const Post*>> changes;
    for (const Post& p : r.posts)
        if (p.counted && p.edits)
            changes[*p.edits].push_back(&p);
    std::vector<Post> out;
    out.reserve(r.posts.size());
    for (const Post& p : r.posts) {
        if (hiddenChange(r, p))
            continue;
        out.push_back(p);
        if (const auto it = changes.find(p.id); it != changes.end())
            applyChanges(out.back(), it->second);
    }
    return out;
}

std::optional<Ed3kRooms::Post> Ed3kRooms::shownPost(const Room& r, const ffi::PostId& id)
{
    // the newest is at the end
    const auto it = std::ranges::find(r.posts.rbegin(), r.posts.rend(), id, &Post::id);
    if (it == r.posts.rend() || hiddenChange(r, *it))
        return std::nullopt;
    std::vector<const Post*> changes;
    for (const Post& q : r.posts)
        if (q.counted && q.edits == id)
            changes.push_back(&q);
    Post p = *it;
    applyChanges(p, changes);
    return p;
}

bool Ed3kRooms::waitsInfo(const ffi::Room& room) const
{
    auto* e = m_session.engine();
    const auto key = keyOf(room);
    return e && key && e->roomWaitsInfo(*key, m_session.now(), room).value_or(false);
}

ffi::Result<> Ed3kRooms::postWithoutInfo(const ffi::Room& room)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    return e->roomPostWithoutInfo(*key, m_session.now(), room);
}

ffi::Result<> Ed3kRooms::setNick(const ffi::Room& room, const QString& nick)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    const QByteArray n = nick.toUtf8();
    auto ok = e->roomSetNick(*key, m_session.now(), room, viewOf(n));
    m_session.pump();
    if (!ok)
        return ok;
    if (auto it = m_rooms.find(room); it != m_rooms.end())
        it->second.nick = nick;
    if (auto it = m_saved.find(room); it != m_saved.end())
        it->second.nick = nick;
    save();
    emit roomsChanged();
    return {};
}

ffi::Result<> Ed3kRooms::setInfo(const ffi::Room& room, const QString& title, const QString& about, std::uint32_t flags,
                                 const std::vector<ffi::Key32>& mods)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    const QByteArray t = title.toUtf8();
    const QByteArray a = about.toUtf8();
    auto ok = e->roomSetInfo(*key, m_session.now(), room, flags & (ED3K_ROOM_CLOSED | ED3K_ROOM_MODERATED), viewOf(t), viewOf(a), mods);
    m_session.pump();
    return ok;
}

ffi::Result<> Ed3kRooms::setLimits(const ffi::Room& room, std::uint64_t mediaMax, std::uint32_t keepHours, std::uint32_t keepPosts,
                                   bool files)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    auto ok = e->roomSetLimits(*key, m_session.now(), room, std::min(mediaMax, Ed3kRoomMedia::kMaxSize), keepHours, keepPosts, files);
    m_session.pump();
    if (ok)
        if (auto it = m_rooms.find(room); it != m_rooms.end()) {
            readLimits(it->second);
            emit roomsChanged();
        }
    return ok;
}

ffi::Result<ffi::PostId> Ed3kRooms::postMedia(const ffi::Room& room, const QString& text, std::optional<ffi::PostId> replyTo,
                                              const QByteArray& bytes, const QString& name, std::uint32_t width, std::uint32_t height)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    const auto it = m_rooms.find(room);
    if (it == m_rooms.end())
        return std::unexpected(ffi::Error::NotFound);
    readLimits(it->second);
    // §2.6: no media in a room without; never above its limit
    if (it->second.mediaMax == 0 || std::uint64_t(bytes.size()) > it->second.mediaMax)
        return std::unexpected(ffi::Error::Denied);
    // a file that is no media only where room info sets `files`
    if (Ed3kRoomMedia::sniffType(bytes).isEmpty() && !it->second.files)
        return std::unexpected(ffi::Error::Denied);
    auto media = m_media->add(room, *key, bytes, name, it->second.isPrivate, width, height);
    if (!media)
        return std::unexpected(media.error());
    // text stays required (§2.6): the caption, else the name
    QString t = text.trimmed().isEmpty() ? media->name : text;
    if (t.isEmpty())
        t = QStringLiteral("[%1]").arg(media->type);
    const QByteArray tb = t.toUtf8().left(4096);
    ffi::RoomMedia m;
    m.root = media->root;
    m.size = media->size;
    m.type = media->type.toStdString();
    m.name = media->name.toStdString();
    m.key = media->key;
    m.width = media->width;
    m.height = media->height;
    auto id = e->roomPostMedia(*key, m_session.now(), room, viewOf(tb), replyTo, m);
    m_session.pump();
    if (m.key)
        std::ranges::fill(*m.key, 0);
    return id;
}

ffi::Result<QString> Ed3kRooms::admit(const ffi::Room& room, const ffi::Key32& member, std::uint64_t until)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    auto item = e->roomAdmit(*key, m_session.now(), room, member, until);
    m_session.pump();
    if (!item)
        return std::unexpected(item.error());
    logEd3k(QStringLiteral("ed3k: room %1: member %2 admitted").arg(roomHex(room), keyText(member).left(8)));
    emit roomsChanged();   // admitted/bans of the rows
    return admitText(room, item->bytes());
}

ffi::Result<ffi::Room> Ed3kRooms::importAdmit(const QString& text)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto parsed = parseAdmitText(text);
    if (!parsed)
        return std::unexpected(ffi::Error::Malformed);
    const auto& [room, item] = *parsed;
    if (!m_rooms.contains(room))
        return std::unexpected(ffi::Error::NotFound);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    auto ok = e->roomImportItem(*key, m_session.now(), room, std::as_bytes(std::span{item.constData(), std::size_t(item.size())}));
    m_session.pump();
    if (!ok)
        return std::unexpected(ok.error());
    logEd3k(QStringLiteral("ed3k: room %1: admit taken in").arg(roomHex(room)));
    m_saved[room].admit = item;
    save();
    return room;
}

std::optional<RoomIdentity> Ed3kRooms::identity(const ffi::Room& room) const
{
    const Room* r = find(room);
    if (!r)
        return std::nullopt;
    auto seed = loadSecret(roomsDir(), memberFile(room));
    if (!seed)
        return std::nullopt;
    RoomIdentity id{.link = r->link, .seed = bytesOf(*seed), .nick = r->nick, .title = r->title, .admit = {}};
    wipe(std::span<std::uint8_t>{*seed});
    if (const auto s = m_saved.find(room); s != m_saved.end())
        id.admit = s->second.admit;
    if (id.title.isEmpty())
        id.title = ed3kLinkQuery(r->link).queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded).trimmed();
    return id;
}

ffi::Result<> Ed3kRooms::ban(const ffi::Room& room, const ffi::Key32& member, std::uint64_t until, bool keep)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    const ffi::Now t = m_session.now();
    // at most 30 days on (§2.3): the core refuses more
    until = std::min(until, t.unixS + kBanMax);
    auto ok = e->roomBan(*key, t, room, member, until, keep);
    m_session.pump();
    if (ok)
        emit roomsChanged();   // admitted/bans of the rows
    return ok;
}

std::uint32_t Ed3kRooms::memberStatus(const ffi::Room& room, const ffi::Key32& member) const
{
    auto* e = m_session.engine();
    const auto key = keyOf(room);
    if (!e || !key)
        return 0;
    return e->roomMemberStatus(*key, m_session.now(), room, member).value_or(0);
}

std::vector<ffi::Engine::RoomBan> Ed3kRooms::bans(const ffi::Room& room) const
{
    auto* e = m_session.engine();
    const auto key = keyOf(room);
    if (!e || !key)
        return {};
    return e->roomBans(*key, m_session.now(), room).value_or(std::vector<ffi::Engine::RoomBan>{});
}

std::vector<ffi::Engine::RoomInvitePosts> Ed3kRooms::invitePosts(const ffi::Room& room) const
{
    auto* e = m_session.engine();
    const auto key = keyOf(room);
    if (!e || !key)
        return {};
    // the core opens every post of the history
    const auto now = m_session.now();
    auto& c = m_invitePosts[room];
    if (c.first == 0 || now.unixS >= c.first + kInvitePostsS)
        c = {now.unixS, e->roomInvitePosts(*key, now, room).value_or(std::vector<ffi::Engine::RoomInvitePosts>{})};
    return c.second;
}

ffi::Result<> Ed3kRooms::lift(const ffi::Room& room, const ffi::Key32& member)
{
    // until at or below now lifts (§2.3)
    return ban(room, member, m_session.now().unixS);
}

ffi::Result<std::uint64_t> Ed3kRooms::startGeneration(const ffi::Room& room)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    auto g = e->roomStartGeneration(*key, m_session.now(), room);
    m_session.pump();
    return g;
}

ffi::Result<> Ed3kRooms::setListed(const ffi::Room& room, bool on)
{
    const auto it = m_rooms.find(room);
    if (it == m_rooms.end())
        return std::unexpected(ffi::Error::NotFound);
    Room& r = it->second;
    if (!r.owner)
        return std::unexpected(ffi::Error::Denied);
    // §5.1: public, and not under the anonymous key (the file would be shared under it)
    if (on && (r.isPrivate || r.key != ffi::KeyKind::Node))
        return std::unexpected(ffi::Error::Config);
    const bool was = r.listWanted;
    r.listWanted = on;
    if (auto ok = renewListed(room); !ok) {
        r.listWanted = was;
        return ok;
    }
    m_saved[room].listWanted = on;
    // who lists a room also recommends it to friends; can be unticked after
    if (on && !was) {
        r.recommended = true;
        m_saved[room].recommended = true;
    }
    save();
    logEd3k(on ? QStringLiteral("ed3k: room %1 listed").arg(roomHex(room)) : QStringLiteral("ed3k: room %1 no longer listed").arg(roomHex(room)));
    emit roomsChanged();
    return {};
}

ffi::Result<> Ed3kRooms::renewListed(const ffi::Room& room)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    const auto it = m_rooms.find(room);
    if (it == m_rooms.end())
        return std::unexpected(ffi::Error::NotFound);
    const std::uint64_t until =
        it->second.listWanted ? std::uint64_t(QDateTime::currentSecsSinceEpoch()) + kListedS : 0;
    auto ok = e->roomSetListed(m_session.now(), room, until);
    m_session.pump();
    if (const auto again = m_rooms.find(room); ok && again != m_rooms.end())
        readLimits(again->second);
    return ok;
}

ffi::Result<> Ed3kRooms::setRecommended(const ffi::Room& room, bool on)
{
    const auto it = m_rooms.find(room);
    if (it == m_rooms.end())
        return std::unexpected(ffi::Error::NotFound);
    if (on && (it->second.isPrivate || it->second.key != ffi::KeyKind::Node))
        return std::unexpected(ffi::Error::Config);
    it->second.recommended = on;
    m_saved[room].recommended = on;
    save();
    emit roomsChanged();
    return {};
}

ffi::Result<> Ed3kRooms::setMuted(const ffi::Room& room, const std::array<std::uint8_t, 16>& memberId, bool on)
{
    const auto it = m_rooms.find(room);
    if (it == m_rooms.end())
        return std::unexpected(ffi::Error::NotFound);
    // local only (§6): nothing goes to the core; posts are kept, the GUI hides them
    Saved& s = m_saved[room];
    if (on) {
        it->second.muted.insert(memberId);
        s.muted.insert(memberId);
        std::erase_if(m_invites, [&](const Invite& i) { return i.room == room && i.authorId == memberId; });   // §2.7
    } else {
        it->second.muted.erase(memberId);
        s.muted.erase(memberId);
    }
    save();
    emit roomsChanged();
    return {};
}

QString Ed3kRooms::memberKeyText(const ffi::Room& room) const
{
    const Room* r = find(room);
    return r ? keyText(r->memberKey) : QString();
}

QString Ed3kRooms::roomHex(const ffi::Room& room)
{
    return QString::fromLatin1(bytesOf(room.bytes).toHex());
}

std::optional<ffi::Room> Ed3kRooms::roomFrom(const QString& hex)
{
    const auto a = arrayFrom<16>(QByteArray::fromHex(hex.toLatin1()));
    if (!a)
        return std::nullopt;
    return ffi::Room{*a};
}

std::optional<ffi::Key32> Ed3kRooms::keyFromText(const QString& text)
{
    const QString t = text.trimmed();
    if (t.size() == 64)
        return arrayFrom<32>(QByteArray::fromHex(t.toLatin1()));
    const auto raw = fromBase32(t);
    return raw ? arrayFrom<32>(*raw) : std::nullopt;
}

QString Ed3kRooms::keyText(const ffi::Key32& key)
{
    return base32(key);
}

QString Ed3kRooms::admitText(const ffi::Room& room, std::span<const std::byte> item)
{
    return kAdmitPrefix + base32(room.bytes) + QLatin1Char(':')
         + base32({reinterpret_cast<const std::uint8_t*>(item.data()), item.size()});
}

std::optional<std::pair<ffi::Room, QByteArray>> Ed3kRooms::parseAdmitText(const QString& text)
{
    // blanks and line breaks of a mail or chat are dropped
    QString t = text;
    t.remove(QRegularExpression(QStringLiteral("\\s")));
    if (!t.startsWith(kAdmitPrefix, Qt::CaseInsensitive))
        return std::nullopt;
    const QStringList parts = t.mid(kAdmitPrefix.size()).split(QLatin1Char(':'));
    if (parts.size() != 2)
        return std::nullopt;
    const auto room = fromBase32(parts.at(0));
    const auto item = fromBase32(parts.at(1));
    const auto r = room ? arrayFrom<16>(*room) : std::nullopt;
    if (!r || !item || item->isEmpty())
        return std::nullopt;
    return std::pair{ffi::Room{*r}, *item};
}

ffi::Result<ffi::Room> Ed3kRooms::startPrivateChat(const ffi::Room& room, const ffi::Key32& member)
{
    auto* e = m_session.engine();
    const Room* r = find(room);
    if (!e || !r)
        return std::unexpected(e ? ffi::Error::NotFound : ffi::Error::State);
    const auto key = keyOf(room);
    if (!key)
        return std::unexpected(key.error());
    const auto present = r->present.find(member);
    if (member == r->memberKey || present == r->present.end() || !r->invitable.contains(member))
        return std::unexpected(ffi::Error::Denied);
    // a chat with this member exists: no second room, unless a gateway could read the old one
    // ToDo: drop the sealedFromGateway check with the old rooms, by February 2027
    const QString from = roomHex(room);
    const QString peer = keyText(member);
    for (const auto& [chat, c] : m_rooms) {
        if (c.chatPeer != peer || c.chatFrom != from || !RoomIdentity::sealedFromGateway(c.link))
            continue;
        // the other is not there (declined, lost, left): invited again; Busy within 10 min is fine
        if (c.owner && c.present.size() < 2) {
            const QByteArray l = c.link.toUtf8();
            (void)e->roomInvite(*key, m_session.now(), room, member, viewOf(l));
            m_session.pump();
        }
        return chat;
    }
    const QString nick = r->nick;
    const QString other = present->second.isEmpty() ? peer.left(8) : present->second;
    const auto chat = createAs(*key, QStringLiteral("%1 - %2").arg(nick.left(30), other.left(30)), {}, ED3K_ROOM_PRIVATE, nick);
    if (!chat)
        return chat;
    const QByteArray l = find(*chat)->link.toUtf8();
    const auto sent = e->roomInvite(*key, m_session.now(), room, member, viewOf(l));
    if (!sent) {
        (void)leave(*chat, true);
        return std::unexpected(sent.error());
    }
    setChatPeer(*chat, room, member);
    m_session.pump();
    logEd3k(QStringLiteral("ed3k: room %1: a member was invited to the private chat %2").arg(from, roomHex(*chat)));
    emit roomsChanged();
    return chat;
}

ffi::Result<ffi::Room> Ed3kRooms::acceptInvite(const ffi::PostId& id, const QString& nick)
{
    const auto it = std::ranges::find_if(m_invites, [&](const Invite& i) { return i.id == id; });
    if (it == m_invites.end())
        return std::unexpected(ffi::Error::NotFound);
    const Invite inv = *it;
    const auto key = keyOf(inv.room);   // §2.7: the key of the shared room
    if (!key)
        return std::unexpected(key.error());
    const Room* shared = find(inv.room);
    const QString me = !nick.isEmpty() ? nick : shared ? shared->nick : QString();
    auto chat = joinWith(linkWithName(inv.link, inv.nick), me, *key);
    if (!chat)
        return chat;
    (void)postWithoutInfo(*chat);   // §2.1: joined by an invite, accepted
    std::erase_if(m_invites, [&](const Invite& i) { return i.id == id; });
    m_invitesSeen[QString::fromLatin1(bytesOf(id).toHex())] = qint64(inv.sent);
    saveInvites();
    setChatPeer(*chat, inv.room, inv.author);
    logEd3k(QStringLiteral("ed3k: private chat %1 joined").arg(roomHex(*chat)));
    emit roomsChanged();
    return chat;
}

ffi::Result<> Ed3kRooms::declineInvite(const ffi::PostId& id)
{
    const auto it = std::ranges::find_if(m_invites, [&](const Invite& i) { return i.id == id; });
    if (it == m_invites.end())
        return std::unexpected(ffi::Error::NotFound);
    m_invitesSeen[QString::fromLatin1(bytesOf(id).toHex())] = qint64(it->sent);
    m_invitesDeclined.append(linkIdent(it->link));
    while (m_invitesDeclined.size() > kMaxDeclined)
        m_invitesDeclined.removeFirst();
    m_invites.erase(it);
    saveInvites();
    emit roomsChanged();
    return {};
}

void Ed3kRooms::applyInvitePref()
{
    if (!m_attached)
        return;
    pushInvitePref(ffi::KeyKind::Node);
    if (m_session.hide().hiding())
        pushInvitePref(ffi::KeyKind::Anon);
    if (!thePrefs.chatRoomPrivateMessages() && !m_invites.empty()) {
        m_invites.clear();
        emit roomsChanged();
    }
}

void Ed3kRooms::applyHistoryPrefs()
{
    m_media->applyPrefs();
    const std::size_t max = historyMax();
    const bool stored = historyStored();
    if (stored == m_historyStored && max == m_historyMax)
        return;
    m_historyStored = stored;
    m_historyMax = max;
    for (auto& [room, r] : m_rooms) {
        bool trimmed = false;
        while (r.posts.size() > max) {
            r.postIds.erase(r.posts.front().id);
            r.posts.pop_front();
            trimmed = true;
        }
        if (trimmed)
            m_dirtyPosts.insert(room);
    }
    if (!historyStored()) {
        // off: nothing stays on disk
        m_dirtyPosts.clear();
        m_postsTimer->stop();
        for (const auto& [room, s] : m_saved)
            removePostsFile(room);
        if (!m_session.stateDir().isEmpty())
            QFile::remove(QDir(roomsDir()).filePath(kPostsKeyFile));
        return;
    }
    // on (again): every room written, the trimmed ones too
    for (const auto& [room, r] : m_rooms)
        m_dirtyPosts.insert(room);
    writeDirtyPosts();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

ffi::Result<ffi::Room> Ed3kRooms::createAs(ffi::KeyKind key, const QString& title, const QString& about, std::uint32_t flags,
                                           const QString& nick)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    // closed needs a secret (§2.1): the link gets s
    if (flags & ED3K_ROOM_CLOSED)
        flags |= ED3K_ROOM_PRIVATE;
    auto roomSeed = newSecret(QStringLiteral("new.key"));
    auto memberSeed = newSecret(QStringLiteral("new.member"));
    QFile::remove(QDir(roomsDir()).filePath(QStringLiteral("new.key")));
    QFile::remove(QDir(roomsDir()).filePath(QStringLiteral("new.member")));
    if (!roomSeed || !memberSeed)
        return std::unexpected(ffi::Error::Io);
    const Secret roomKey(*roomSeed);
    const Secret member(*memberSeed);
    wipe(std::span<std::uint8_t>{*roomSeed});
    wipe(std::span<std::uint8_t>{*memberSeed});

    const auto memberPub = ffi::roomMemberKey(member.expose());
    const auto roomPub = ffi::roomMemberKey(roomKey.expose());   // the same Ed25519 derivation
    if (!memberPub || !roomPub)
        return std::unexpected(ffi::Error::Config);
    // id: 8 random bytes, so one key could hold more rooms (§1.2)
    std::array<quint32, 2> rnd{};
    QRandomGenerator::system()->generate(rnd.begin(), rnd.end());
    std::array<std::byte, 8> id{};
    std::memcpy(id.data(), rnd.data(), id.size());
    const QByteArray n = nick.toUtf8();
    const QByteArray t = title.toUtf8();
    const QByteArray a = about.toUtf8();
    const std::array<ffi::Key32, 1> mods{*memberPub};
    // was: auto made = e->roomCreate(m_session.now(), roomKey.expose(), ...);
    auto made = e->roomCreate(key, m_session.now(), roomKey.expose(), member.expose(), viewOf(n), id, flags, viewOf(t), viewOf(a), mods);
    if (!made) {
        m_session.pump();
        return std::unexpected(made.error());
    }
    // tracked before the pump: the room's first events come with it
    const auto linkText = made->link.text();
    Room& r = track(made->room, QString::fromUtf8(linkText.data(), qsizetype(linkText.size())), nick, key);
    r.owner = true;
    r.memberKey = *memberPub;
    r.title = title;
    r.about = about;
    r.closed = (flags & ED3K_ROOM_CLOSED) != 0;
    r.moderated = (flags & ED3K_ROOM_MODERATED) != 0;
    r.mods.assign(mods.begin(), mods.end());
    QString err;
    if (!replaceSecret(roomsDir(), ownerFile(*roomPub), roomKey.expose(), &err)
        || !replaceSecret(roomsDir(), memberFile(made->room), member.expose(), &err)) {
        // a room whose keys are lost cannot be joined again: leave it
        logEd3kWarning(QStringLiteral("ed3k: room keys not stored (%1)").arg(err));
        (void)e->roomLeave(key, m_session.now(), made->room);
        m_rooms.erase(made->room);
        m_saved.erase(made->room);
        m_session.pump();
        return std::unexpected(ffi::Error::Io);
    }
    m_session.pump();
    save();
    logEd3k(QStringLiteral("ed3k: room %1 made (%2 key)").arg(roomHex(made->room), Ed3kHide::keyName(key)));
    emit roomsChanged();
    return made->room;
}

void Ed3kRooms::onEventPolled(const ffi::Event& ev, ffi::KeyKind key, bool* handled)
{
    namespace e = ffi::event;
    // a room's events come from the node it is joined under (hops.md §1)
    const auto roomOf = [this, key](const ffi::Room& r) -> Room* {
        const auto it = m_rooms.find(r);
        return it == m_rooms.end() || it->second.key != key ? nullptr : &it->second;
    };
    const auto noticeOf = [this](const ffi::Room& r, Notice kind, quint64 value, bool flag, const QByteArray& who) {
        emit notice(bytesOf(r.bytes), int(kind), value, flag, who);
    };
    if (const auto* p = std::get_if<e::RoomPost>(&ev)) {
        *handled = true;
        onPost(*p);
    } else if (const auto* x = std::get_if<e::RoomPostsRemoved>(&ev)) {
        *handled = true;
        QList<QByteArray> ids;
        if (Room* r = roomOf(x->room)) {
            std::set<ffi::PostId> targets;   // a banned moderator's retractions end (§2.8)
            for (const auto& id : x->ids) {
                std::erase_if(r->posts, [&](const Post& q) {
                    if (q.id != id)
                        return false;
                    if (q.counted && q.edits)
                        targets.insert(*q.edits);
                    return true;
                });
                r->postIds.erase(id);
                ids.append(bytesOf(id));
            }
            postsChanged(x->room);
            emit postsRemoved(bytesOf(x->room.bytes), ids);
            for (const auto& id : targets)
                if (shownPost(*r, id))
                    emit postShown(bytesOf(x->room.bytes), bytesOf(id));
        }
    } else if (const auto* pr = std::get_if<e::RoomPresence>(&ev)) {
        *handled = true;
        if (Room* r = roomOf(pr->room)) {
            const QString nick = fromStd(pr->nick);
            const bool invites = pr->invites && !pr->left;
            if (pr->left)
                r->present.erase(pr->member);
            else
                r->present[pr->member] = nick;
            if (invites)
                r->invitable.insert(pr->member);
            else
                r->invitable.erase(pr->member);
            emit presenceChanged(bytesOf(pr->room.bytes), bytesOf(pr->member), nick, pr->left, invites);
        }
    } else if (const auto* iv = std::get_if<e::RoomInvite>(&ev)) {
        *handled = true;
        if (const Room* r = roomOf(iv->room))
            onInvite(*iv, *r);
    } else if (const auto* in = std::get_if<e::RoomInfo>(&ev)) {
        *handled = true;
        if (Room* r = roomOf(in->room)) {
            r->infoSeq = in->seq;
            r->title = fromStd(in->title);
            r->about = fromStd(in->about);
            r->closed = in->closed;
            r->moderated = in->moderated;
            r->mods = in->mods;
            readLimits(*r);
            dropRetractions(*r);
            countChanges(*r);   // a window may be longer now, a moderator new (§2.8)
            save();
            emit roomsChanged();
            if (r->reModSelf)   // not from inside the poll: setInfo pumps
                QTimer::singleShot(0, this, [this, room = in->room] { reModSelf(room); });
        }
    } else if (const auto* b = std::get_if<e::RoomBanned>(&ev)) {
        *handled = true;
        if (Room* r = roomOf(b->room)) {
            r->present.erase(b->member);
            r->invitable.erase(b->member);
            std::erase_if(m_invites, [&](const Invite& i) { return i.room == b->room && i.author == b->member; });
            // a ban drops every post of the key (§2.3). The core now reports RoomPostsRemoved
            // for an own ban too (batch 12); this stays as a cheap guard, a no-op then
            // was: the core's own ban gives no RoomPostsRemoved (take_own drops its notes),
            // so the history is cleared here too
            // a ban that keeps them (§2.3): the core names the few to go
            const bool keep = memberStatus(b->room, b->member) & ED3K_ROOM_MEMBER_BANNED_KEEP;
            QList<QByteArray> ids;
            std::set<ffi::PostId> targets;
            std::erase_if(r->posts, [&](const Post& q) {
                if (keep || q.author != b->member)
                    return false;
                if (q.counted && q.edits)
                    targets.insert(*q.edits);
                r->postIds.erase(q.id);
                ids.append(bytesOf(q.id));
                return true;
            });
            if (!ids.isEmpty()) {
                postsChanged(b->room);
                emit postsRemoved(bytesOf(b->room.bytes), ids);
                for (const auto& id : targets)
                    if (shownPost(*r, id))
                        emit postShown(bytesOf(b->room.bytes), bytesOf(id));
            }
            noticeOf(b->room, Notice::Banned, 0, false, bytesOf(b->member));
            emit roomsChanged();   // present and bans of the row
        }
    } else if (const auto* g = std::get_if<e::RoomGeneration>(&ev)) {
        *handled = true;
        if (Room* r = roomOf(g->room)) {
            r->generation = g->generation;
            r->keyHeld = g->held;
            if (g->held)
                r->keyMissing = false;
            noticeOf(g->room, Notice::Generation, g->generation, g->held, {});
            emit roomsChanged();
        }
    } else if (const auto* k = std::get_if<e::RoomKeyMissing>(&ev)) {
        *handled = true;
        if (Room* r = roomOf(k->room)) {
            r->keyMissing = true;
            noticeOf(k->room, Notice::KeyMissing, k->generation, false, {});
            emit roomsChanged();
        }
    } else if (const auto* w = std::get_if<e::RoomWrapBad>(&ev)) {
        *handled = true;
        noticeOf(w->room, Notice::WrapBad, w->generation, false, bytesOf(w->moderator));
    } else if (const auto* j = std::get_if<e::RoomJoined>(&ev)) {
        *handled = true;
        if (Room* r = roomOf(j->room)) {
            // flag: a re-join, the room was joined before (this run, or posts kept from a past one)
            const bool again = r->everJoined || !r->posts.empty();
            r->joined = true;
            r->everJoined = true;
            r->notAdmitted = false;   // a member took us (admitted, #17)
            readLimits(*r);
            m_media->roomJoined(j->room);
            noticeOf(j->room, Notice::Joined, 0, again, {});
            emit roomsChanged();
        }
    } else if (const auto* l = std::get_if<e::RoomLeft>(&ev)) {
        *handled = true;
        if (Room* r = roomOf(l->room)) {
            r->joined = false;
            r->neighbours = 0;
            r->present.clear();
            r->invitable.clear();
            noticeOf(l->room, Notice::Left, 0, false, {});
            emit roomsChanged();
        }
    } else if (const auto* n = std::get_if<e::RoomNeighbour>(&ev)) {
        *handled = true;
        if (Room* r = roomOf(n->room)) {
            r->neighbours = std::max(0, r->neighbours + (n->up ? 1 : -1));
            noticeOf(n->room, Notice::Neighbour, n->up ? 1 : 0, n->up, bytesOf(n->node.bytes));
            emit roomsChanged();
        }
    } else if (const auto* rf = std::get_if<e::RoomRefused>(&ev)) {
        *handled = true;
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: room %1 refused by %2 (%3)")
                         .arg(roomHex(rf->room), QString::fromLatin1(bytesOf(rf->node.bytes).toHex()))
                         .arg(rf->refusal); });
        // #17: ROOM_MEMBER: the room is closed and we are not admitted; the GUI shows the key
        if (Room* r = roomOf(rf->room); r && rf->refusal == ED3K_ROOM_MEMBER && !r->notAdmitted) {
            r->notAdmitted = true;
            emit roomsChanged();
        }
        noticeOf(rf->room, Notice::Refused, rf->refusal, false, bytesOf(rf->node.bytes));
    } else if (const auto* md = std::get_if<e::RoomMedia>(&ev)) {
        *handled = true;
        if (roomOf(md->room))
            m_media->onFetched(md->room, md->root, md->ok);
    } else if (const auto* f = std::get_if<e::RoomFault>(&ev)) {
        *handled = true;
        logEd3kDebug([&]() -> QString { return QStringLiteral("ed3k: room %1: %2 sent a bad item").arg(roomHex(f->room), QString::fromLatin1(bytesOf(f->node.bytes).toHex())); });
        noticeOf(f->room, Notice::Fault, f->until, false, bytesOf(f->node.bytes));
    }
}

void Ed3kRooms::onSessionStatus()
{
    if (m_session.isRunning() && !m_attached)
        attach();
    else if (!m_session.isRunning() && m_attached) {
        m_attached = false;
        writeDirtyPosts();
        m_media->detach();
        m_rooms.clear();
        m_invites.clear();
        emit roomsChanged();
    }
}

void Ed3kRooms::attach()
{
    m_attached = true;
    if (!m_session.stateDir().isEmpty())
        m_media->attach(roomsDir());
    loadSaved();
    loadInvites();
    applyInvitePref();   // before the joins: their first presences say it
    rejoinSaved(std::nullopt);
}

void Ed3kRooms::rejoinSaved(std::optional<ffi::KeyKind> only)
{
    const bool hiding = m_session.hide().hiding();
    // the rooms of the last run: their State::Rooms blob is in the engine already
    const auto saved = m_saved;
    for (const auto& [room, s] : saved) {
        if (only && s.key != *only)
            continue;
        if (const auto it = m_rooms.find(room); it != m_rooms.end() && !it->second.waitingHide)
            continue;
        // hops.md §1: hiding off, nothing falls back to the node key: listed, waits
        if (s.key == ffi::KeyKind::Anon && !hiding) {
            trackWaiting(room, s);
            continue;
        }
        // was: auto joined = joinWith(s.link, s.nick);
        auto joined = joinWith(s.link, s.nick, s.key);
        if (!joined) {
            logEd3kWarning(QStringLiteral("ed3k: room %1 not joined again (error %2)").arg(roomHex(room)).arg(int(joined.error())));
            continue;
        }
        if (*joined != room) {
            // another room from the same link: kept under the room the core names
            m_saved.erase(room);
            m_saved[*joined] = s;
        }
        if (auto it = m_rooms.find(*joined); it != m_rooms.end()) {
            it->second.muted = s.muted;
            it->second.listWanted = s.listWanted;
            it->second.recommended = s.recommended;
            it->second.chatPeer = s.chatPeer;
            it->second.chatFrom = s.chatFrom;
            // the info of the last run until a neighbour sends a newer one
            applySavedInfo(it->second, s);
        }
    }
    save();
    emit roomsChanged();
}

void Ed3kRooms::hideStopped()
{
    // the anonymous node took its rooms along: they wait, listed (rejoinSaved at the next start)
    bool any = false;
    for (auto& [room, r] : m_rooms) {
        if (r.key != ffi::KeyKind::Anon || r.waitingHide)
            continue;
        r.waitingHide = true;
        r.joined = false;
        r.neighbours = 0;
        r.present.clear();
        r.invitable.clear();
        r.keyHeld = false;
        any = true;
    }
    if (any) {
        logEd3k(QStringLiteral("ed3k: hiding stopped; rooms of the anonymous key wait until it is on again"));
        emit roomsChanged();
    }
}

ffi::Result<ffi::KeyKind> Ed3kRooms::keyOf(const ffi::Room& room) const
{
    const Room* r = find(room);
    if (!r)
        return ffi::KeyKind::Node;   // not tracked: the core answers (NotFound)
    if (r->waitingHide || (r->key == ffi::KeyKind::Anon && !m_session.hide().hiding()))
        return std::unexpected(ffi::Error::State);
    return r->key;
}

void Ed3kRooms::trackWaiting(const ffi::Room& room, const Saved& s)
{
    Room& r = track(room, s.link, s.nick, s.key);
    r.waitingHide = true;
    r.muted = s.muted;
    r.chatPeer = s.chatPeer;
    r.chatFrom = s.chatFrom;
    if (const auto roomKey = linkKey(s.link))
        r.owner = QFile::exists(QDir(roomsDir()).filePath(ownerFile(*roomKey)));
    if (auto seed = loadSecret(roomsDir(), memberFile(room))) {
        const Secret member(*seed);
        wipe(std::span<std::uint8_t>{*seed});
        if (const auto pub = ffi::roomMemberKey(member.expose()))
            r.memberKey = *pub;
    }
    applySavedInfo(r, s);
}

void Ed3kRooms::applySavedInfo(Room& r, const Saved& s)
{
    if (!r.title.isEmpty() || s.info.isEmpty())
        return;
    r.title = s.info.value(QStringLiteral("title")).toString();
    r.about = s.info.value(QStringLiteral("about")).toString();
    r.infoSeq = std::uint64_t(s.info.value(QStringLiteral("seq")).toInteger());
    r.closed = s.info.value(QStringLiteral("closed")).toBool();
    r.moderated = s.info.value(QStringLiteral("moderated")).toBool();
    r.mods.clear();
    for (const QCborValue& v : s.info.value(QStringLiteral("mods")).toArray())
        if (const auto k = keyFromText(v.toString()))
            r.mods.push_back(*k);
}

ffi::Result<ffi::Room> Ed3kRooms::joinWith(const QString& link, const QString& nick, ffi::KeyKind key)
{
    auto* e = m_session.engine();
    if (!e)
        return std::unexpected(ffi::Error::State);
    // the member key of this room when it was joined before, else a new one (§1.1)
    std::optional<ffi::Room> known;
    for (const auto& [room, s] : m_saved)
        if (s.link == link)
            known = room;
    std::optional<Seed> seed = known ? loadSecret(roomsDir(), memberFile(*known)) : std::nullopt;
    const bool fresh = !seed;
    if (fresh) {
        seed = newSecret(QStringLiteral("new.member"));
        QFile::remove(QDir(roomsDir()).filePath(QStringLiteral("new.member")));
    }
    if (!seed)
        return std::unexpected(ffi::Error::Io);
    const Secret member(*seed);
    wipe(std::span<std::uint8_t>{*seed});
    // owner: the room key of the link's key is held
    std::optional<Seed> ownerSeed;
    if (const auto roomKey = linkKey(link))
        ownerSeed = loadSecret(roomsDir(), ownerFile(*roomKey));
    std::optional<Secret> owner;
    if (ownerSeed) {
        owner.emplace(*ownerSeed);
        wipe(std::span<std::uint8_t>{*ownerSeed});
    }

    const QByteArray l = link.toUtf8();
    const QByteArray n = nick.toUtf8();
    // was: auto room = e->roomJoin(m_session.now(), viewOf(l), member.expose(), viewOf(n), owner ? &owner->expose() : nullptr);
    auto room = e->roomJoin(key, m_session.now(), viewOf(l), member.expose(), viewOf(n), owner ? &owner->expose() : nullptr);
    if (!room) {
        m_session.pump();
        return room;
    }
    if (fresh || *room != known) {
        QString err;
        if (!replaceSecret(roomsDir(), memberFile(*room), member.expose(), &err)) {
            logEd3kWarning(QStringLiteral("ed3k: room member key not stored (%1)").arg(err));
            (void)e->roomLeave(key, m_session.now(), *room);
            m_session.pump();
            return std::unexpected(ffi::Error::Io);
        }
    }
    // tracked before the pump: the room's info and history come with it
    Room& r = track(*room, link, nick, key);
    r.waitingHide = false;
    r.owner = owner.has_value();
    // the old member key is gone (cleanup, new machine): the star needs the new one in the mods
    r.reModSelf = fresh && r.owner;
    if (r.reModSelf)   // with the saved info (applied after this), else on the next RoomInfo
        QTimer::singleShot(0, this, [this, id = *room] { reModSelf(id); });
    if (const auto pub = ffi::roomMemberKey(member.expose()))
        r.memberKey = *pub;
    m_session.pump();
    return room;
}

Ed3kRooms::Room& Ed3kRooms::track(const ffi::Room& room, const QString& link, const QString& nick, ffi::KeyKind key)
{
    const auto [it, added] = m_rooms.try_emplace(room);
    Room& r = it->second;
    r.room = room;
    r.link = link;
    r.nick = nick;
    r.key = key;
    r.isPrivate = ed3kLinkQuery(link).hasQueryItem(QStringLiteral("s"));
    // a restart: the posts of the last run before the network's history comes
    if (added)
        loadPosts(r);
    readLimits(r);
    Saved& s = m_saved[room];
    s.link = link;
    s.nick = nick;
    s.key = key;
    return r;
}

void Ed3kRooms::onInvite(const ffi::event::RoomInvite& i, const Room& r)
{
    const QString link = fromStd(i.link);
    const QString ident = linkIdent(link);
    const QString id = QString::fromLatin1(bytesOf(i.id).toHex());
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    if (!thePrefs.chatRoomPrivateMessages() || r.muted.contains(i.authorId) || qint64(i.sent) + kInviteAge < now
        || m_invitesSeen.contains(id) || m_invitesDeclined.contains(ident))
        return;
    if (std::ranges::any_of(m_rooms, [&](const auto& x) { return sameRoomLink(x.second.link, link); }))
        return;
    // one open per author, the newer one
    if (const auto it = std::ranges::find_if(m_invites, [&](const Invite& x) { return x.author == i.author && x.room == i.room; });
        it != m_invites.end()) {
        if (it->sent > i.sent || it->id == i.id)
            return;
        m_invites.erase(it);
    }
    if (m_invites.size() >= kMaxInvites)
        return;
    Invite inv;
    inv.id = i.id;
    inv.room = i.room;
    inv.author = i.author;
    inv.authorId = i.authorId;
    inv.nick = fromStd(i.nick);
    inv.sent = i.sent;
    inv.link = link;
    m_invites.push_back(std::move(inv));
    logEd3k(QStringLiteral("ed3k: room %1: a member invites us to a private chat").arg(roomHex(i.room)));
    emit roomsChanged();
}

void Ed3kRooms::pushInvitePref(ffi::KeyKind key)
{
    auto* e = m_session.engine();
    if (!e)
        return;
    // Unsupported (rooms off), State (rooms not under the anonymous key): nothing to tell
    (void)e->roomSetInvites(key, m_session.now(), thePrefs.chatRoomPrivateMessages());
    m_session.pump();
}

void Ed3kRooms::setChatPeer(const ffi::Room& chat, const ffi::Room& from, const ffi::Key32& peer)
{
    const auto it = m_rooms.find(chat);
    if (it == m_rooms.end())
        return;
    Saved& s = m_saved[chat];
    s.chatPeer = it->second.chatPeer = keyText(peer);
    s.chatFrom = it->second.chatFrom = roomHex(from);
    save();
}

QString Ed3kRooms::linkIdent(const QString& link)
{
    const QUrlQuery q = ed3kLinkQuery(link);
    return q.queryItemValue(QStringLiteral("key")).toLower() + QLatin1Char('/') + q.queryItemValue(QStringLiteral("id")).toLower();
}

void Ed3kRooms::loadInvites()
{
    m_invites.clear();
    m_invitesSeen.clear();
    m_invitesDeclined.clear();
    if (m_session.stateDir().isEmpty())
        return;
    const QCborMap m = QCborValue::fromCbor(readBlob(QDir(roomsDir()).filePath(kInvitesFile))).toMap();
    const QCborMap seen = m.value(QStringLiteral("seen")).toMap();
    for (auto it = seen.cbegin(); it != seen.cend(); ++it)
        m_invitesSeen[it.key().toString()] = it.value().toInteger();
    for (const QCborValue& v : m.value(QStringLiteral("declined")).toArray())
        m_invitesDeclined << v.toString();
}

void Ed3kRooms::saveInvites() const
{
    if (m_session.stateDir().isEmpty() || !QDir().mkpath(roomsDir()))
        return;
    // an older one is dropped for its age anyway (an hour of clock slack)
    const qint64 oldest = QDateTime::currentSecsSinceEpoch() - kInviteAge - 3600;
    QCborMap seen;
    for (const auto& [id, sent] : m_invitesSeen)
        if (sent > oldest)
            seen.insert(id, sent);
    const QByteArray blob = QCborValue(QCborMap{{QStringLiteral("seen"), seen},
                                                {QStringLiteral("declined"), QCborArray::fromStringList(m_invitesDeclined)}}).toCbor();
    if (!writeBlob(QDir(roomsDir()).filePath(kInvitesFile), std::as_bytes(std::span{blob.constData(), std::size_t(blob.size())})))
        logEd3kWarning(QStringLiteral("ed3k: cannot write the answered room invites"));
}

void Ed3kRooms::onPost(const ffi::event::RoomPost& p)
{
    const auto it = m_rooms.find(p.room);
    if (it == m_rooms.end())
        return;
    Room& r = it->second;
    // the network's history repeats stored and shown posts (room.md §4.3: since 0 at start)
    if (!r.postIds.insert(p.id).second) {
        r.unconfirmed.erase(p.id);
        // ToDo: remove once all clients use the new post id formula (see renamePost)
        // stored with an answer to an old id the core resolves now
        const auto post = p.replyTo && r.postIds.contains(*p.replyTo) ? std::ranges::find(r.posts, p.id, &Post::id) : r.posts.end();
        if (post != r.posts.end() && post->replyTo != p.replyTo) {
            post->replyTo = p.replyTo;
            postsChanged(p.room);
            emit postsRemoved(bytesOf(p.room.bytes), {bytesOf(p.id)});
            emit postShown(bytesOf(p.room.bytes), bytesOf(p.id));
        }
        return;
    }
    Post post;
    post.id = p.id;
    post.author = p.author;
    post.authorId = p.authorId;
    post.nick = fromStd(p.nick);
    post.moderator = p.moderator;
    post.sent = p.sent;
    post.at = p.at != 0 ? p.at : p.sent;
    post.text = fromStd(p.text);
    post.replyTo = p.replyTo;
    post.edits = p.edits;
    post.retract = p.retract;
    if (post.edits)
        if (const auto now = r.renamed.find(*post.edits); now != r.renamed.end())
            post.edits = now->second;
    if (post.replyTo)
        if (const auto now = r.renamed.find(*post.replyTo); now != r.renamed.end())
            post.replyTo = now->second;   // an answer to a post stored under its old id
    if (p.media) {
        Ed3kRoomMedia::Media m;
        m.root = p.media->root;
        m.size = p.media->size;
        m.type = fromStd(p.media->type);
        m.name = fromStd(p.media->name);
        m.key = p.media->key;
        m.width = p.media->width;
        m.height = p.media->height;
        post.media = m;
        m_media->onPost(p.room, r.key, m, p.sent);
    }
    // ToDo: remove once all clients use the new post id formula (see renamePost)
    // a stored post under its old id: it takes the new one, no second line
    if (const auto old = std::ranges::find_if(r.posts, [&](const Post& q) { return r.unconfirmed.contains(q.id) && samePost(q, post); });
        old != r.posts.end()) {
        const ffi::PostId oldId = old->id;
        renamePost(r, *old, post.id);
        if (old->nick.isEmpty())
            old->nick = post.nick;
        postsChanged(p.room);
        emit postsRemoved(bytesOf(p.room.bytes), {bytesOf(oldId)});
        emit postShown(bytesOf(p.room.bytes), bytesOf(p.id));
        return;
    }
    // §2.8: a change that counts shows in its post, else as any post
    std::optional<ffi::PostId> changed;
    if (post.edits) {
        readEditLimits(r);
        const auto target = std::ranges::find(r.posts, *post.edits, &Post::id);
        if (target != r.posts.end() && changeCounts(r, post, *target)) {
            post.counted = true;
            changed = post.edits;
        }
    }
    r.posts.push_back(std::move(post));
    const std::size_t max = historyMax();
    while (r.posts.size() > max) {
        r.postIds.erase(r.posts.front().id);
        r.posts.pop_front();
    }
    postsChanged(p.room);
    // a change whose target isn't held is not shown
    const bool shown = changed || !p.edits || r.postIds.contains(r.posts.back().edits.value_or(ffi::PostId{}));
    if (shown)
        emit postShown(bytesOf(p.room.bytes), bytesOf(changed.value_or(p.id)));
    // its changes came first: those that don't count show now
    QList<ffi::PostId> late;
    if (!changed)
        for (const Post& q : r.posts)
            if (q.edits == p.id && !q.counted)
                late.append(q.id);
    if (late.isEmpty())
        return;
    countChanges(r, p.id);
    for (const auto& id : std::as_const(late))
        if (shownPost(r, id))
            emit postShown(bytesOf(p.room.bytes), bytesOf(id));
}

bool Ed3kRooms::hiddenChange(const Room& r, const Post& p)
{
    return p.counted || (p.edits && !r.postIds.contains(*p.edits));
}

bool Ed3kRooms::changeCounts(const Room& r, const Post& change, const Post& target)
{
    if (change.edits != target.id || target.edits || change.sent < target.sent)
        return false;
    // a moderator's retraction: any time
    if (change.retract && r.mayRetract(change.author, target.author))
        return true;
    if (change.author != target.author)
        return false;
    const std::uint32_t window = change.retract ? r.editLimits.retractSecs : r.editLimits.editSecs;
    return window > 0 && change.sent - target.sent <= window;
}

void Ed3kRooms::dropRetractions(Room& r)
{
    std::set<ffi::PostId> back;
    for (Post& q : r.posts) {
        if (!q.counted || !q.retract || !q.edits)
            continue;
        const auto target = std::ranges::find(r.posts, *q.edits, &Post::id);
        if (target == r.posts.end() || target->author == q.author || changeCounts(r, q, *target))
            continue;
        q.counted = false;
        back.insert(q.id);
        back.insert(target->id);
    }
    if (back.empty())
        return;
    postsChanged(r.room);
    for (const auto& id : back)
        if (shownPost(r, id))
            emit postShown(bytesOf(r.room.bytes), bytesOf(id));
}

void Ed3kRooms::countChanges(Room& r, std::optional<ffi::PostId> only)
{
    QList<QByteArray> folded;
    std::set<ffi::PostId> targets;
    readEditLimits(r);
    for (Post& q : r.posts) {
        if (!q.edits || q.counted || (only && *only != *q.edits))
            continue;
        const auto target = std::ranges::find(r.posts, *q.edits, &Post::id);
        if (target == r.posts.end() || !changeCounts(r, q, *target))
            continue;
        q.counted = true;
        folded.append(bytesOf(q.id));
        targets.insert(target->id);
    }
    if (folded.isEmpty())
        return;
    postsChanged(r.room);
    const QByteArray room = bytesOf(r.room.bytes);
    emit postsRemoved(room, folded);
    for (const auto& id : targets)
        emit postShown(room, bytesOf(id));
}

void Ed3kRooms::readEditLimits(Room& r)
{
    auto* e = m_session.engine();
    if (!e || r.waitingHide)
        return;
    if (const auto l = e->roomEditLimits(r.key, m_session.now(), r.room))
        r.editLimits = *l;
}

void Ed3kRooms::applyChanges(Post& p, const std::vector<const Post*>& changes)
{
    const Post* last = nullptr;
    for (const Post* c : changes) {
        if (c->retract) {   // final
            p.retracted = true;
            p.text.clear();
            p.media.reset();
            return;
        }
        // the latest `sent`, of equal ones the higher id
        if (!last || c->sent > last->sent || (c->sent == last->sent && c->id > last->id))
            last = c;
    }
    if (last) {
        p.text = last->text;
        p.edited = true;
    }
}

void Ed3kRooms::readLimits(Room& r)
{
    readEditLimits(r);
    auto* e = m_session.engine();
    if (!e || r.waitingHide)
        return;
    if (const auto l = e->roomLimits(r.key, m_session.now(), r.room)) {
        r.mediaMax = l->mediaMax;
        r.keepHours = l->keepHours;
        r.keepPosts = l->keepPosts;
        r.files = l->files;
    }
    r.listedUntil = 0;
    if (r.key == ffi::KeyKind::Node)
        if (const auto f = e->roomListFile(m_session.now(), r.room))
            r.listedUntil = f->until;
}

std::size_t Ed3kRooms::historyMax()
{
    return historyStored() ? std::size_t(std::max(thePrefs.ed3kRoomHistoryMax(), 1)) : kHistory;
}

bool Ed3kRooms::historyStored()
{
    return thePrefs.ed3kRoomHistoryStore();
}

void Ed3kRooms::loadPosts(Room& r)
{
    if (!historyStored() || m_session.stateDir().isEmpty())
        return;
    QByteArray blob = readBlob(QDir(roomsDir()).filePath(postsFile(r.room)));
    if (blob.isEmpty())
        return;
    if (sealedRoom(r)) {
        auto key = postsKey(r.room, false);
        auto plain = key ? openPosts(*key, r.room, blob) : std::nullopt;
        if (key)
            wipe(std::span<std::uint8_t>{*key});
        wipe(blob);
        if (!plain) {
            // key lost or file damaged: history forgotten, next write overwrites
            logEd3kWarning(QStringLiteral("ed3k: room %1: stored posts not readable").arg(roomHex(r.room)));
            return;
        }
        blob = std::move(*plain);
    }
    const QCborArray list = QCborValue::fromCbor(blob).toArray();
    wipe(blob);
    const std::size_t max = historyMax();
    const qsizetype from = std::max<qsizetype>(0, list.size() - qsizetype(max));
    bool merged = false;
    for (qsizetype i = from; i < list.size(); ++i) {
        const QCborMap m = list.at(i).toMap();
        const auto id = arrayFrom<16>(m.value(QStringLiteral("id")).toByteArray());
        const auto author = arrayFrom<32>(m.value(QStringLiteral("author")).toByteArray());
        const auto authorId = arrayFrom<16>(m.value(QStringLiteral("authorId")).toByteArray());
        if (!id || !author || !authorId || !r.postIds.insert(*id).second)
            continue;
        Post post;
        post.id = *id;
        post.author = *author;
        post.authorId = *authorId;
        post.nick = m.value(QStringLiteral("nick")).toString();
        post.moderator = m.value(QStringLiteral("moderator")).toBool();
        post.sent = std::uint64_t(m.value(QStringLiteral("sent")).toInteger());
        post.at = std::uint64_t(m.value(QStringLiteral("at")).toInteger(qint64(post.sent)));
        post.text = m.value(QStringLiteral("text")).toString();
        post.replyTo = arrayFrom<16>(m.value(QStringLiteral("replyTo")).toByteArray());
        post.edits = arrayFrom<16>(m.value(QStringLiteral("edits")).toByteArray());
        post.retract = post.edits && m.value(QStringLiteral("retract")).toBool();
        post.counted = post.edits && m.value(QStringLiteral("counted")).toBool();
        if (const QCborMap md = m.value(QStringLiteral("media")).toMap(); !md.isEmpty())
            if (const auto root = arrayFrom<32>(md.value(QStringLiteral("root")).toByteArray())) {
                Ed3kRoomMedia::Media x;
                x.root = *root;
                x.size = std::uint64_t(md.value(QStringLiteral("size")).toInteger());
                x.type = md.value(QStringLiteral("type")).toString();
                x.name = md.value(QStringLiteral("name")).toString();
                x.key = arrayFrom<32>(md.value(QStringLiteral("key")).toByteArray());
                x.width = std::uint32_t(md.value(QStringLiteral("width")).toInteger());
                x.height = std::uint32_t(md.value(QStringLiteral("height")).toInteger());
                post.media = x;
                m_media->onPost(r.room, r.key, x, post.sent);
            }
        // ToDo: remove once all clients use the new post id formula (see renamePost)
        // stored twice by the formula change: one line, the later (new) id, the nick known
        if (const auto same = std::ranges::find_if(r.posts, [&](const Post& q) { return samePost(q, post); }); same != r.posts.end()) {
            renamePost(r, *same, post.id);
            if (same->nick.isEmpty())
                same->nick = post.nick;
            merged = true;
            continue;
        }
        r.posts.push_back(std::move(post));
    }
    // answers read before or after the post they name
    for (Post& q : r.posts) {
        if (q.replyTo)
            if (const auto now = r.renamed.find(*q.replyTo); now != r.renamed.end())
                q.replyTo = now->second;
        if (q.edits)
            if (const auto now = r.renamed.find(*q.edits); now != r.renamed.end())
                q.edits = now->second;
        r.unconfirmed.insert(q.id);
    }
    if (merged)
        postsChanged(r.room);
    logEd3kDebug([&] { return QStringLiteral("ed3k: room %1: %2 stored posts").arg(roomHex(r.room)).arg(r.posts.size()); });
}

bool Ed3kRooms::samePost(const Post& a, const Post& b)
{
    return a.author == b.author && a.sent == b.sent && a.text == b.text && a.edits == b.edits && a.media.has_value() == b.media.has_value()
        && (!a.media || a.media->root == b.media->root);
}

void Ed3kRooms::renamePost(Room& r, Post& post, const ffi::PostId& id)
{
    const ffi::PostId old = post.id;
    r.postIds.erase(old);
    r.postIds.insert(id);
    r.unconfirmed.erase(old);
    post.id = id;
    for (auto& [was, now] : r.renamed)
        if (now == old)
            now = id;
    r.renamed[old] = id;
    for (Post& q : r.posts) {
        if (q.replyTo == old)
            q.replyTo = id;
        if (q.edits == old)
            q.edits = id;
    }
}

void Ed3kRooms::postsChanged(const ffi::Room& room)
{
    if (!historyStored())
        return;
    m_dirtyPosts.insert(room);
    if (!m_postsTimer->isActive())
        m_postsTimer->start();
}

void Ed3kRooms::writeDirtyPosts()
{
    m_postsTimer->stop();
    const auto dirty = std::exchange(m_dirtyPosts, {});
    if (!historyStored())
        return;
    for (const auto& room : dirty)
        if (const Room* r = find(room))
            writePosts(*r);
}

void Ed3kRooms::writePosts(const Room& r) const
{
    if (m_session.stateDir().isEmpty() || !QDir().mkpath(roomsDir()))
        return;
    const QString path = QDir(roomsDir()).filePath(postsFile(r.room));
    if (r.posts.empty()) {
        removePostsFile(r.room);
        return;
    }
    QCborArray list;
    for (const Post& p : r.posts) {
        QCborMap m{
            {QStringLiteral("id"), bytesOf(p.id)},
            {QStringLiteral("author"), bytesOf(p.author)},
            {QStringLiteral("authorId"), bytesOf(p.authorId)},
            {QStringLiteral("nick"), p.nick},
            {QStringLiteral("sent"), qint64(p.sent)},
            {QStringLiteral("text"), p.text},
        };
        if (p.moderator)
            m.insert(QStringLiteral("moderator"), true);
        if (p.at != p.sent)
            m.insert(QStringLiteral("at"), qint64(p.at));
        if (p.replyTo)
            m.insert(QStringLiteral("replyTo"), bytesOf(*p.replyTo));
        if (p.edits) {
            m.insert(QStringLiteral("edits"), bytesOf(*p.edits));
            m.insert(QStringLiteral("retract"), p.retract);
            m.insert(QStringLiteral("counted"), p.counted);
        }
        if (p.media) {
            // the file key only in a sealed posts file (a room with a secret)
            QCborMap md{
                {QStringLiteral("root"), bytesOf(p.media->root)},
                {QStringLiteral("size"), qint64(p.media->size)},
                {QStringLiteral("type"), p.media->type},
                {QStringLiteral("name"), p.media->name},
                {QStringLiteral("width"), qint64(p.media->width)},
                {QStringLiteral("height"), qint64(p.media->height)},
            };
            if (p.media->key && sealedRoom(r))
                md.insert(QStringLiteral("key"), bytesOf(*p.media->key));
            m.insert(QStringLiteral("media"), md);
        }
        list.append(m);
    }
    QByteArray blob = list.toCborValue().toCbor();
    if (sealedRoom(r)) {
        auto key = postsKey(r.room, true);
        QByteArray sealed = key ? sealPosts(*key, r.room, blob) : QByteArray{};
        if (key)
            wipe(std::span<std::uint8_t>{*key});
        wipe(blob);
        if (sealed.isEmpty()) {
            // never plain for a private room
            logEd3kWarning(QStringLiteral("ed3k: room %1: posts not sealed, not stored").arg(roomHex(r.room)));
            removePostsFile(r.room);
            return;
        }
        blob = std::move(sealed);
    }
    writeBlobLater(path, std::as_bytes(std::span{blob.constData(), std::size_t(blob.size())}));
    wipe(blob);
}

bool Ed3kRooms::sealedRoom(const Room& r)
{
    return r.isPrivate || r.closed;
}

std::optional<Seed> Ed3kRooms::postsKey(const ffi::Room& room, bool create) const
{
    auto master = create ? loadOrCreateSecret(roomsDir(), kPostsKeyFile, nullptr) : loadSecret(roomsDir(), kPostsKeyFile);
    if (!master)
        return std::nullopt;
    auto key = postsSubkey(*master, room);
    wipe(std::span<std::uint8_t>{*master});
    return key;
}

void Ed3kRooms::removePostsFile(const ffi::Room& room) const
{
    if (m_session.stateDir().isEmpty())
        return;
    const QString path = QDir(roomsDir()).filePath(postsFile(room));
    forgetBlobWrites(path);
    QFile::remove(path);
}

QString Ed3kRooms::postsFile(const ffi::Room& room)
{
    return roomHex(room) + kPostsSuffix;
}

void Ed3kRooms::loadSaved()
{
    m_saved.clear();
    QByteArray blob = readBlob(QDir(roomsDir()).filePath(kJoinedFile));
    const QCborArray list = QCborValue::fromCbor(blob).toArray();
    wipe(blob);
    for (const QCborValue& v : list) {
        const QCborMap m = v.toMap();
        const auto room = roomFrom(m.value(QStringLiteral("room")).toString());
        const QString link = m.value(QStringLiteral("link")).toString();
        if (!room || !link.startsWith(QLatin1String("ed3k:room?"), Qt::CaseInsensitive))
            continue;
        Saved saved{link, m.value(QStringLiteral("nick")).toString(), m.value(QStringLiteral("info")).toMap(), {},
                    m.value(QStringLiteral("key")).toString() == QLatin1String("anon") ? ffi::KeyKind::Anon : ffi::KeyKind::Node};
        for (const QCborValue& id : m.value(QStringLiteral("muted")).toArray()) {
            const QByteArray raw = QByteArray::fromHex(id.toString().toLatin1());
            std::array<std::uint8_t, 16> mid{};
            if (raw.size() != qsizetype(mid.size()))
                continue;
            std::copy(raw.cbegin(), raw.cend(), reinterpret_cast<char*>(mid.data()));
            saved.muted.insert(mid);
        }
        saved.listWanted = m.value(QStringLiteral("listed")).toBool();
        saved.recommended = m.value(QStringLiteral("recommended")).toBool();
        saved.chatPeer = m.value(QStringLiteral("chatPeer")).toString();
        saved.chatFrom = m.value(QStringLiteral("chatFrom")).toString();
        saved.admit = m.value(QStringLiteral("admit")).toByteArray();
        m_saved[*room] = std::move(saved);
        // was: m_saved[*room] = Saved{link, nick, info};
    }
}

void Ed3kRooms::save() const
{
    if (m_session.stateDir().isEmpty() || !QDir().mkpath(roomsDir()))
        return;
    QCborArray list;
    for (const auto& [room, s] : m_saved) {
        QCborMap info = s.info;
        if (const Room* r = find(room); r && !r->title.isEmpty()) {
            QCborArray mods;
            for (const auto& k : r->mods)
                mods.append(keyText(k));
            info = QCborMap{{QStringLiteral("title"), r->title}, {QStringLiteral("about"), r->about}, {QStringLiteral("seq"), qint64(r->infoSeq)},
                            {QStringLiteral("closed"), r->closed}, {QStringLiteral("moderated"), r->moderated},
                            {QStringLiteral("mods"), mods}};
        }
        QCborArray muted;
        for (const auto& id : s.muted)
            muted.append(QString::fromLatin1(bytesOf(id).toHex()));
        QCborMap m{
            {QStringLiteral("room"), roomHex(room)},
            {QStringLiteral("link"), s.link},
            {QStringLiteral("nick"), s.nick},
            {QStringLiteral("info"), info},
            {QStringLiteral("muted"), muted},
        };
        if (s.key == ffi::KeyKind::Anon)
            m.insert(QStringLiteral("key"), QStringLiteral("anon"));
        if (s.listWanted)
            m.insert(QStringLiteral("listed"), true);
        if (s.recommended)
            m.insert(QStringLiteral("recommended"), true);
        if (!s.chatPeer.isEmpty()) {
            m.insert(QStringLiteral("chatPeer"), s.chatPeer);
            m.insert(QStringLiteral("chatFrom"), s.chatFrom);
        }
        if (!s.admit.isEmpty())
            m.insert(QStringLiteral("admit"), s.admit);
        list.append(m);
    }
    QByteArray blob = list.toCborValue().toCbor();
    if (!writeBlob(QDir(roomsDir()).filePath(kJoinedFile), std::as_bytes(std::span{blob.constData(), std::size_t(blob.size())})))
        logEd3kWarning(QStringLiteral("ed3k: cannot write the joined rooms"));
    wipe(blob);
}

QString Ed3kRooms::roomsDir() const
{
    return QDir(m_session.stateDir()).filePath(kRoomsDir);
}

QString Ed3kRooms::memberFile(const ffi::Room& room)
{
    return roomHex(room) + QStringLiteral(".member");
}

QString Ed3kRooms::ownerFile(const ffi::Key32& roomKey)
{
    return QStringLiteral("owner-%1.key").arg(QString::fromLatin1(bytesOf(roomKey).toHex()));
}

std::optional<Seed> Ed3kRooms::newSecret(const QString& name) const
{
    // loadOrCreateSecret makes it from the CSPRNG; the caller stores it under its own name
    QFile::remove(QDir(roomsDir()).filePath(name));
    QString err;
    auto seed = loadOrCreateSecret(roomsDir(), name, {}, &err);
    if (!seed)
        logEd3kWarning(QStringLiteral("ed3k: no room secret (%1)").arg(err));
    return seed;
}

QString Ed3kRooms::linkWithName(const QString& link, const QString& title)
{
    return roomLinkWithName(link, title);
}

bool Ed3kRooms::sameRoomLink(const QString& a, const QString& b)
{
    const auto ident = [](const QString& link) {
        const QUrlQuery query = ed3kLinkQuery(link);
        return std::pair{query.queryItemValue(QStringLiteral("key")).toLower(), query.queryItemValue(QStringLiteral("id")).toLower()};
    };
    const auto x = ident(a);
    return !x.first.isEmpty() && !x.second.isEmpty() && x == ident(b);
}

std::optional<ffi::Key32> Ed3kRooms::linkKey(const QString& link)
{
    return keyFromText(ed3kLinkQuery(link).queryItemValue(QStringLiteral("key")));
}

void Ed3kRooms::dialDevPeer()
{
    // <id hex>@<port> (127.0.0.1) or <id hex>@<v4>:<port> (a node bound to one interface)
    const QStringList parts = qEnvironmentVariable("EMULE_ED3K_ROOM_PEER").split(u'@');
    const QByteArray id = QByteArray::fromHex(parts.value(0).toLatin1());
    const QStringList at = parts.value(1).split(u':');
    const QHostAddress ip(at.size() == 2 ? at[0] : QStringLiteral("127.0.0.1"));
    const int port = at.last().toInt();
    if (parts.size() != 2 || id.size() != 16 || ip.protocol() != QAbstractSocket::IPv4Protocol || port <= 0
        || port > 65535 || !m_session.engine())
        return;
    ffi::NodeId node;
    std::memcpy(node.bytes.data(), id.constData(), 16);
    const quint32 v4 = ip.toIPv4Address();
    const ffi::Source peer{node, false,
                           ffi::Address::v4(std::uint8_t(v4 >> 24), std::uint8_t(v4 >> 16), std::uint8_t(v4 >> 8),
                                            std::uint8_t(v4), std::uint16_t(port)),
                           std::nullopt, {}};
    for (const auto& [room, r] : m_rooms)
        if (r.neighbours == 0)
            (void)connectPeer(room, peer);
}


void Ed3kRooms::reModSelf(const ffi::Room& room)
{
    auto it = m_rooms.find(room);
    if (it == m_rooms.end() || !it->second.reModSelf)
        return;
    Room& r = it->second;
    if (r.title.isEmpty() && r.mods.empty())
        return;   // no info held yet: waits for RoomInfo
    r.reModSelf = false;
    if (!r.owner || r.isModerator(r.memberKey))
        return;
    std::vector<ffi::Key32> mods = r.mods;
    mods.push_back(r.memberKey);
    const std::uint32_t flags = (r.closed ? ED3K_ROOM_CLOSED : 0u) | (r.moderated ? ED3K_ROOM_MODERATED : 0u);
    if (auto ok = setInfo(room, r.title, r.about, flags, mods); !ok)
        logEd3kWarning(QStringLiteral("ed3k: room %1: own new member key not made moderator").arg(roomHex(room)));
    else
        logEd3k(QStringLiteral("ed3k: room %1: own new member key made moderator").arg(roomHex(room)));
}

} // namespace eMule::ed3k
