/// @file Ed3kOwnSetsBridge.cpp
/// @brief My ed3k Sets over IPC — implementation.

#include "Ed3kOwnSetsBridge.h"
#include "Ed3kOffGate.h"

#include <QCborArray>
#include <QCoreApplication>

#ifdef EMULE_HAVE_ED3K
#include "Ed3kNames.h"
#include "Ed3kOwnSets.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSets.h"
#include "Ed3kSiteServer.h"

#include <algorithm>

#include <QObject>
#include <QPointer>
#endif

namespace eMule::Ed3kOwnSetsBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

#ifdef EMULE_HAVE_ED3K
ed3k::Ed3kOwnSets* s_sets = nullptr;
QPointer<ed3k::Ed3kSiteServer> s_sites;
#endif

IpcMessage failure(int seqId, const QString& error)
{
    return IpcMessage::makeResult(seqId, false, QCborMap{{QStringLiteral("error"), error}});
}

#ifdef EMULE_HAVE_ED3K
using Own = ed3k::Ed3kOwnSets;

QString b32(const ::ed3k::Key32& k)
{
    return ed3k::base32(k);
}

/// a post waiting (§6.6), as GetEd3kSitePosts / PushEd3kSitePost carry it
QCborMap postToCbor(const ed3k::Ed3kSiteServer::Post& p)
{
    QCborArray files;
    for (const auto& [path, data] : p.files)
        files.append(QCborMap{{QStringLiteral("path"), path}, {QStringLiteral("size"), qint64(data.size())}});
    return QCborMap{{QStringLiteral("id"), qint64(p.id)},
                    {QStringLiteral("link"), ed3k::Ed3kSets::setLink(p.key, p.setId)},
                    {QStringLiteral("title"), p.title},
                    {QStringLiteral("files"), files},
                    {QStringLiteral("authorKey"), p.authorKey},
                    {QStringLiteral("certName"), p.certName}};
}

QCborMap openToCbor(const Own::OpenRules& o)
{
    QCborArray issuers;
    for (const auto& i : o.issuers)
        issuers.append(QCborMap{{QStringLiteral("key"), b32(i.key)},
                                {QStringLiteral("name"), i.name},
                                {QStringLiteral("maxSize"), qint64(i.maxSize)},
                                {QStringLiteral("maxFiles"), qint64(i.maxFiles)}});
    QCborArray changes;
    for (const auto& c : o.changes)
        changes.append(QCborMap{{QStringLiteral("author"), QString::fromLatin1(c.author.toHex())},
                                {QStringLiteral("banned"), c.banned},
                                {QStringLiteral("below"), qint64(c.below)},
                                {QStringLiteral("maxSize"), qint64(c.maxSize)},
                                {QStringLiteral("maxFiles"), qint64(c.maxFiles)}});
    return QCborMap{{QStringLiteral("dir"), o.dir},
                    {QStringLiteral("maxSize"), qint64(o.maxSize)},
                    {QStringLiteral("maxFiles"), qint64(o.maxFiles)},
                    {QStringLiteral("issuers"), issuers},
                    {QStringLiteral("changes"), changes}};
}

QCborArray mountsToCbor(const std::vector<Own::MountRule>& mounts)
{
    QCborArray out;
    for (const auto& m : mounts)
        out.append(QCborMap{{QStringLiteral("path"), m.path},
                            {QStringLiteral("link"), ed3k::Ed3kSets::setLink(m.key, m.id)},
                            {QStringLiteral("maxSize"), qint64(m.maxSize)},
                            {QStringLiteral("maxFiles"), qint64(m.maxFiles)}});
    return out;
}

/// {dir, …} of the GUI; nullopt with no dir (no open parts); @p error: a key that is none
std::optional<Own::OpenRules> openFromCbor(const QCborMap& m, QString* error)
{
    Own::OpenRules o;
    o.dir = m.value(QStringLiteral("dir")).toString().trimmed();
    if (o.dir.isEmpty())
        return std::nullopt;
    o.maxSize = std::uint64_t(std::max<qint64>(0, m.value(QStringLiteral("maxSize")).toInteger()));
    o.maxFiles = std::uint32_t(std::clamp<qint64>(m.value(QStringLiteral("maxFiles")).toInteger(), 0, UINT32_MAX));
    for (const auto& v : m.value(QStringLiteral("issuers")).toArray()) {
        const QCborMap i = v.toMap();
        const auto key = ed3k::Ed3kNames::keyFromText(i.value(QStringLiteral("key")).toString());
        if (!key) {
            *error = QCoreApplication::translate("eMule::Ed3kOwnSetsBridge", "An issuer key is no key.");
            return std::nullopt;
        }
        o.issuers.push_back(Own::IssuerRule{*key, i.value(QStringLiteral("name")).toString(),
                                            std::uint64_t(std::max<qint64>(0, i.value(QStringLiteral("maxSize")).toInteger())),
                                            std::uint32_t(std::clamp<qint64>(i.value(QStringLiteral("maxFiles")).toInteger(), 0, UINT32_MAX))});
    }
    for (const auto& v : m.value(QStringLiteral("changes")).toArray()) {
        const QCborMap c = v.toMap();
        Own::AuthorRule r;
        r.author = QByteArray::fromHex(c.value(QStringLiteral("author")).toString().trimmed().toLatin1());
        if (r.author.size() != 16) {
            *error = QCoreApplication::translate("eMule::Ed3kOwnSetsBridge", "An author is no node ID (32 hex digits).");
            return std::nullopt;
        }
        r.banned = c.value(QStringLiteral("banned")).toBool();
        r.below = std::uint64_t(std::max<qint64>(0, c.value(QStringLiteral("below")).toInteger()));
        r.maxSize = std::uint64_t(std::max<qint64>(0, c.value(QStringLiteral("maxSize")).toInteger()));
        r.maxFiles = std::uint32_t(std::clamp<qint64>(c.value(QStringLiteral("maxFiles")).toInteger(), 0, UINT32_MAX));
        o.changes.push_back(r);
    }
    return o;
}

QCborMap toCbor(const ed3k::Ed3kOwnSets::Info& i)
{
    return QCborMap{
        {QStringLiteral("id"), i.id},
        {QStringLiteral("title"), i.title},
        {QStringLiteral("folder"), i.folder},
        {QStringLiteral("files"), i.files},
        {QStringLiteral("size"), qint64(i.size)},
        {QStringLiteral("seq"), qint64(i.seq)},
        {QStringLiteral("kind"), int(i.kind)},
        {QStringLiteral("published"), i.published},
        {QStringLiteral("building"), i.building},
        {QStringLiteral("fixed"), i.fixed},
        {QStringLiteral("scope"), i.scope},
        {QStringLiteral("sold"), i.sold},
        {QStringLiteral("stopped"), i.stopped},
        // a hidden set's link is a credential: GetEd3kOwnSetLink only (i.link is empty)
        {QStringLiteral("link"), i.link},
        {QStringLiteral("error"), i.error},
        {QStringLiteral("key"), i.key},
        {QStringLiteral("offerKey"), i.offerKey},
        {QStringLiteral("exts"), QCborArray::fromStringList(i.exts)},
        {QStringLiteral("open"), i.open ? openToCbor(*i.open) : QCborValue()},
        {QStringLiteral("mounts"), mountsToCbor(i.mounts)},
        {QStringLiteral("coOwners"), QCborArray::fromStringList(i.coOwners)},
        {QStringLiteral("coOwned"), i.coOwned},
        {QStringLiteral("partOf"), i.partOf},
        {QStringLiteral("authorKey"), i.authorKey},
        {QStringLiteral("certName"), i.certName},
    };
}

void answer(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    const int seq = msg.seqId();
    const auto ok = [&](const QCborValue& data = {}) { reply(IpcMessage::makeResult(seq, true, data)); };
    auto& sets = *s_sets;
    switch (msg.type()) {
    case IpcMsgType::GetEd3kOwnSets:
        ok(ownSetsToCbor());
        break;
    case IpcMsgType::PublishEd3kOwnSet: {
        QStringList files;
        for (const auto& v : msg.fieldArray(1))
            files << v.toString();
        const qint64 kind = msg.fieldInt(3);
        if (kind == int(Own::Kind::Part)) {
            // a part of another's open set (multi-author-set.md §3.3)
            const QCborMap p = msg.fieldMap(5);
            auto r = sets.createPart(p.value(QStringLiteral("link")).toString(), msg.fieldString(2), msg.fieldString(0), files,
                                     p.value(QStringLiteral("cert")).toString());
            if (!r)
                reply(failure(seq, r.error()));
            else
                ok(QCborMap{{QStringLiteral("id"), *r}, {QStringLiteral("link"), QString()}});
            break;
        }
        if (kind < 1 || kind > 3) {
            reply(failure(seq, QCoreApplication::translate("eMule::Ed3kOwnSetsBridge", "Unknown kind of set.")));
            break;
        }
        // field 4: file types suggested to followers (file-set.md §5.3)
        QStringList exts;
        for (const auto& v : msg.fieldArray(4))
            exts << v.toString();
        auto r = sets.create(msg.fieldString(2), msg.fieldString(0), files, ed3k::Ed3kOwnSets::Kind(kind), exts,
                             msg.fieldMap(5).value(QStringLiteral("fixed")).toBool());
        if (!r) {
            reply(failure(seq, r.error()));
            break;
        }
        // a hidden set's link: GetEd3kOwnSetLink
        const auto i = sets.info(*r);
        ok(QCborMap{{QStringLiteral("id"), *r}, {QStringLiteral("link"), i ? i->link : QString()}});
        break;
    }
    case IpcMsgType::Ed3kOwnSetControl: {
        const QString id = msg.fieldString(1);
        std::expected<void, QString> r = std::unexpected(QCoreApplication::translate("eMule::Ed3kOwnSetsBridge", "Unknown action."));
        switch (msg.fieldInt(0)) {
        case 1:
            r = sets.publishNewVersion(id);
            break;
        case 2:
            r = sets.unpublish(id);
            break;
        case 3:
            r = sets.retitle(id, msg.fieldString(2));
            break;
        case 4:
            // hops.md §1: the set under its files' key (the user agreed)
            r = sets.shareUnderKey(id, msg.fieldString(2) == QLatin1String("Anonymous") ? ::ed3k::KeyKind::Anon : ::ed3k::KeyKind::Node);
            break;
        case 5: {
            // file types suggested to followers (file-set.md §5.3)
            QStringList exts;
            for (const auto& v : msg.fieldArray(2))
                exts << v.toString();
            r = sets.setExts(id, exts);
            break;
        }
        case 6: {
            // multi-author-set.md §3.1: the rules of open parts
            QString error;
            const auto rules = openFromCbor(msg.fieldMap(2), &error);
            r = error.isEmpty() ? sets.setOpen(id, rules) : std::expected<void, QString>(std::unexpected(error));
            break;
        }
        case 7: {
            // §1: co-owners, then the invitation for them
            QStringList keys;
            for (const auto& v : msg.fieldArray(2))
                keys << v.toString();
            r = sets.setCoOwners(id, keys);
            if (r) {
                const auto invite = sets.coOwnerInvite(id);
                ok(QCborMap{{QStringLiteral("invite"), invite ? *invite : QString()}});
                return;
            }
            break;
        }
        case 8: {
            // §2: a folder handed to another author's set
            const QCborMap m = msg.fieldMap(2);
            r = sets.addMount(id, m.value(QStringLiteral("path")).toString(), m.value(QStringLiteral("link")).toString(),
                              std::uint64_t(std::max<qint64>(0, m.value(QStringLiteral("maxSize")).toInteger())),
                              std::uint32_t(std::clamp<qint64>(m.value(QStringLiteral("maxFiles")).toInteger(), 0, UINT32_MAX)));
            break;
        }
        case 9:
            r = sets.removeMount(id, msg.fieldString(2));
            break;
        case 10:
            r = sets.setPartCert(id, msg.fieldString(2));
            break;
        case 11: {
            const auto invite = sets.coOwnerInvite(id);
            if (!invite) {
                reply(failure(seq, invite.error()));
                return;
            }
            ok(QCborMap{{QStringLiteral("invite"), *invite}});
            return;
        }
        default:
            break;
        }
        if (r)
            ok();
        else
            reply(failure(seq, r.error()));
        break;
    }
    case IpcMsgType::GetEd3kOwnSetFile:
        if (const auto file = sets.fileOf(msg.fieldString(0)))
            ok(QCborMap{{QStringLiteral("name"), file->first}, {QStringLiteral("data"), file->second}});
        else
            reply(failure(seq, file.error()));
        break;
    case IpcMsgType::GetEd3kAuthorKeys:
        ok(QCborMap{{QStringLiteral("coOwnerKey"), sets.coOwnerKey()}, {QStringLiteral("issuerKey"), sets.issuerKey()}});
        break;
    case IpcMsgType::IssueEd3kCert: {
        const auto cert = sets.issueCert(msg.fieldString(0), msg.fieldString(1), int(msg.fieldInt(2)));
        if (cert)
            ok(QCborMap{{QStringLiteral("cert"), *cert}});
        else
            reply(failure(seq, cert.error()));
        break;
    }
    case IpcMsgType::JoinEd3kCoOwner: {
        QStringList files;
        for (const auto& v : msg.fieldArray(3))
            files << v.toString();
        const auto r = sets.joinCoOwner(msg.fieldString(0), msg.fieldString(1), msg.fieldString(2), files);
        if (r)
            ok(QCborMap{{QStringLiteral("id"), *r}});
        else
            reply(failure(seq, r.error()));
        break;
    }
    case IpcMsgType::GetEd3kSitePosts: {
        QCborArray list;
        if (s_sites)
            for (const auto& p : s_sites->posts())
                list.append(postToCbor(p));
        ok(QCborMap{{QStringLiteral("posts"), list}});
        break;
    }
    case IpcMsgType::AnswerEd3kSitePost: {
        auto post = s_sites ? s_sites->takePost(quint64(msg.fieldInt(0))) : std::nullopt;
        if (!post) {
            reply(failure(seq, QCoreApplication::translate("eMule::Ed3kOwnSetsBridge", "This post is no longer waiting.")));
            break;
        }
        if (!msg.fieldBool(1)) {
            ok(QCborMap{{QStringLiteral("partId"), QString()}});
            break;
        }
        // name.md §6.6: the client signs and publishes after the user's yes
        const QString title = post->title.isEmpty() ? QCoreApplication::translate("eMule::Ed3kOwnSetsBridge", "My posts")
                                                    : QCoreApplication::translate("eMule::Ed3kOwnSetsBridge", "My posts on %1").arg(post->title);
        const auto r = sets.post(post->key, post->setId, title, post->files);
        if (r)
            ok(QCborMap{{QStringLiteral("partId"), *r}});
        else
            reply(failure(seq, r.error()));
        break;
    }
    case IpcMsgType::GetEd3kOwnSetLink: {
        // a hidden set's link is a credential: in this answer only, never logged
        const QString id = msg.fieldString(0);
        const auto i = sets.info(id);
        if (!i) {
            reply(failure(seq, QCoreApplication::translate("eMule::Ed3kOwnSetsBridge", "This set is not yours.")));
            break;
        }
        ok(QCborMap{{QStringLiteral("link"), sets.linkOf(id)}, {QStringLiteral("hidden"), i->kind == ed3k::Ed3kOwnSets::Kind::Hidden}});
        break;
    }
    default:
        reply(IpcMessage::makeError(seq, 400, QStringLiteral("Unknown ed3k request")));
        break;
    }
}
#endif

} // namespace

void setOwnSets(ed3k::Ed3kOwnSets* sets)
{
#ifdef EMULE_HAVE_ED3K
    s_sets = sets;
#else
    (void)sets;
#endif
}

bool isOwnSetsRequest(IpcMsgType type)
{
    return type == IpcMsgType::GetEd3kOwnSets || type == IpcMsgType::PublishEd3kOwnSet || type == IpcMsgType::Ed3kOwnSetControl
           || type == IpcMsgType::GetEd3kOwnSetLink || type == IpcMsgType::GetEd3kAuthorKeys || type == IpcMsgType::IssueEd3kCert
           || type == IpcMsgType::JoinEd3kCoOwner || type == IpcMsgType::GetEd3kSitePosts || type == IpcMsgType::AnswerEd3kSitePost
           || type == IpcMsgType::GetEd3kOwnSetFile;
}

bool handleRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    if (!isOwnSetsRequest(msg.type()))
        return false;
    // ed3k off: nothing under config/ed3k is written
    if (Ed3kBridge::refuseWhileOff(msg, {IpcMsgType::GetEd3kOwnSets}, reply))
        return true;
#ifdef EMULE_HAVE_ED3K
    if (s_sets) {
        answer(msg, reply);
        return true;
    }
#endif
    if (msg.type() == IpcMsgType::GetEd3kOwnSets)
        reply(IpcMessage::makeResult(msg.seqId(), true, ownSetsToCbor()));
    else
        reply(failure(msg.seqId(), QCoreApplication::translate("eMule::Ed3kOwnSetsBridge", "ed3k is not available.")));
    return true;
}

QCborMap ownSetsToCbor()
{
    QCborArray list;
    bool running = false;
#ifdef EMULE_HAVE_ED3K
    if (s_sets) {
        running = s_sets->isStarted();
        for (const auto& i : s_sets->list())
            list.append(toCbor(i));
    }
#endif
    return QCborMap{{QStringLiteral("running"), running}, {QStringLiteral("sets"), list}};
}

void setSites(ed3k::Ed3kSiteServer* sites)
{
#ifdef EMULE_HAVE_ED3K
    s_sites = sites;
#else
    (void)sites;
#endif
}

void connectPostPushes(ed3k::Ed3kSiteServer& sites, std::function<void(const IpcMessage&)> broadcast)
{
#ifdef EMULE_HAVE_ED3K
    QObject::connect(&sites, &ed3k::Ed3kSiteServer::postWaiting, &sites, [broadcast, s = &sites](quint64 id) {
        for (const auto& p : s->posts())
            if (p.id == id) {
                IpcMessage m(IpcMsgType::PushEd3kSitePost, 0);
                m.append(postToCbor(p));
                broadcast(m);
            }
    });
#else
    (void)sites;
    (void)broadcast;
#endif
}

void connectPushes(ed3k::Ed3kOwnSets& sets, std::function<void(const IpcMessage&)> broadcast)
{
#ifdef EMULE_HAVE_ED3K
    QObject::connect(&sets, &ed3k::Ed3kOwnSets::changed, &sets, [broadcast] {
        IpcMessage m(IpcMsgType::PushEd3kOwnSetsChanged, 0);
        m.append(ownSetsToCbor());
        broadcast(m);
    });
#else
    (void)sets;
    (void)broadcast;
#endif
}

} // namespace eMule::Ed3kOwnSetsBridge
