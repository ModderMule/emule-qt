/// @file Ed3kUploadsBridge.cpp
/// @brief The ed3k upload queue in GetUploads — implementation.

#include "Ed3kUploadsBridge.h"

#include <QCborArray>
#include <QCborMap>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QHash>
#include <QDateTime>
#include <QHostAddress>
#include <QRegularExpression>

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <utility>

#include "BtBridge.h"
#include "Ed3kHosterBridge.h"
#include "UsenetBridge.h"
#include "app/AppContext.h"
#include "client/ClientList.h"
#include "files/PartFile.h"
#include "geo/IP2Country.h"
#include "prefs/Preferences.h"
#include "transfer/DownloadQueue.h"

#ifdef EMULE_HAVE_ED3K
#include "Ed3kHide.h"
#include "Ed3kJoinBase.h"
#include "Ed3kPlumbing.h"
#include "Ed3kSession.h"
#include "Ed3kUploads.h"
#endif

namespace eMule::Ed3kUploadsBridge {

namespace {

ed3k::Ed3kUploads* s_uploads = nullptr;

#ifdef EMULE_HAVE_ED3K
/// Hello.agent "eMuleQt 0.7.0" as eD2K software names read: "eMuleQt v0.7.0"
QString softwareOf(const QString& agent)
{
    if (agent.isEmpty())
        return QStringLiteral("ed3k");
    static const QRegularExpression versioned(QStringLiteral("^(.*\\S)\\s+(\\d[^\\s]*)$"));
    const auto m = versioned.match(agent);
    return m.hasMatch() ? QStringLiteral("%1 v%2").arg(m.captured(1), m.captured(2)) : agent;
}

// Hello.caps bits (Protocol.md §2)
constexpr std::uint64_t kCapRouter = 1u << 0;   // in routing tables: open and routing
constexpr std::uint64_t kCapIndex = 1u << 2;    // index node (§11)
constexpr std::uint64_t kCapEd2k = 1u << 6;     // speaks eD2K too

QString hexOf(std::span<const std::uint8_t> bytes)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size())).toHex());
}

constexpr std::uint64_t kPiece = 4 * 1024 * 1024;
constexpr std::uint64_t kBlock = 256 * 1024;   ///< ed3k block (§12.2)

/// The relay partners, read at most once a second (asked per row). By value (shared QHash):
/// a caller looping over it calls buddyOf() per row, whose refresh freed the hash under the loop.
ed3k::Ed3kBuddies buddies()
{
    static ed3k::Ed3kBuddies cached;
    static const ed3k::Ed3kUploads* of = nullptr;
    static QElapsedTimer age;
    if (!s_uploads) {
        cached = {};
        return {};
    }
    if (of != s_uploads || !age.isValid() || age.hasExpired(1000)) {
        cached = s_uploads->session().buddies();
        of = s_uploads;
        age.start();
    }
    return cached;
}

/// "served" (we relay for it; "served4" / "served6" / "served46": over which family), "ours" (we are reached through it); else empty. Node key only:
/// an anonymous row is no known node.
QString buddyOf(::ed3k::KeyKind key, const QString& node)
{
    if (key == ::ed3k::KeyKind::Anon)
        return {};
    const auto& b = buddies();
    if (b.served.contains(node)) {
        const quint8 over = b.servedOver.value(node);
        QString token = QStringLiteral("served");
        if (over & ed3k::Ed3kBuddies::kV4)
            token += u'4';
        if (over & ed3k::Ed3kBuddies::kV6)
            token += u'6';
        return token;
    }
    return b.ours.contains(node) ? QStringLiteral("ours") : QString();
}

QCborMap rowToCbor(const ed3k::Ed3kUploads::Row& r, qint64 nowMs)
{
    const QString node = hexOf(r.node.bytes);
    const qint64 held = std::max<qint64>(0, nowMs - r.since);
    QCborMap m{
        {QStringLiteral("network"), QStringLiteral("ed3k")},
        // Hello.nick: the peer's user name (its Options); else the node ID's start
        {QStringLiteral("userName"), r.nick.isEmpty() ? node.left(8) : r.nick},
        {QStringLiteral("nick"), r.nick},
        {QStringLiteral("userHash"), node},
        {QStringLiteral("software"), softwareOf(r.agent)},
        // Hello seen: caps and agent are known
        {QStringLiteral("helloKnown"), !r.agent.isEmpty() || r.caps != 0},
        {QStringLiteral("ed2k"), (r.caps & kCapEd2k) != 0},
        {QStringLiteral("router"), (r.caps & kCapRouter) != 0},
        {QStringLiteral("indexNode"), (r.caps & kCapIndex) != 0},
        {QStringLiteral("uploadState"), r.holding ? QStringLiteral("Transferring") : QStringLiteral("OnQueue")},
        {QStringLiteral("uploadFileName"), r.fileName},
        {QStringLiteral("uploadFileSize"), qint64(std::min<std::uint64_t>(r.fileSize, INT64_MAX))},
        {QStringLiteral("root"), hexOf(r.root.bytes)},
        {QStringLiteral("addr"), r.address},
        {QStringLiteral("port"), int(r.port)},
        {QStringLiteral("cc"), r.address.isEmpty() ? QString() : countryCodeOf(QHostAddress(r.address))},
        {QStringLiteral("sessionUp"), qint64(std::min<std::uint64_t>(r.bytes, INT64_MAX))},
        {QStringLiteral("upDatarate"), qint64(std::min<std::uint64_t>(r.rate, INT64_MAX))},
        {QStringLiteral("waitStartTime"), r.holding ? qint64(0) : held},
        {QStringLiteral("uploadStartDelay"), r.holding ? held : qint64(0)},
        {QStringLiteral("queueRank"), r.place},
        // was: {QStringLiteral("isConnected"), true},
        {QStringLiteral("isConnected"), r.connected},
        {QStringLiteral("lan"), r.lan},
        {QStringLiteral("due"), r.due},
        // hops.md §1: "Anonymous" rows have no address; the GUI shows them as anonymous
        {QStringLiteral("key"), ed3k::Ed3kHide::keyName(r.key)},
        // the root belongs to a torrent/usenet/hoster join: the GUI badges the node icon
        {QStringLiteral("join"), s_uploads ? ed3k::Ed3kJoinBase::networkJoinAt(s_uploads->session(), r.root) : QString()},
        {QStringLiteral("buddy"), buddyOf(r.key, node)},
        // hoster proxy stream (proxy.md): the GUI shows the hoster icon second
        {QStringLiteral("proxy"), r.proxy},
        {QStringLiteral("noCredits"), r.noCredits},
    };
    // Uploaded / Downloaded columns: file bytes with the node this daemon run, the running turn too
    if (s_uploads) {
        const auto [up, down] = s_uploads->peerBytes(r.key, r.node);
        m.insert(QStringLiteral("uploadedTotal"), qint64(std::min<std::uint64_t>(up + (r.holding ? r.bytes : 0), INT64_MAX)));
        m.insert(QStringLiteral("downloadedTotal"), qint64(std::min<std::uint64_t>(down, INT64_MAX)));
    }
    // Upload Status bar: the downloader's pieces (FileRequest.have), 4 MiB parts; a slot holder's
    // next and sent blocks as eD2K draws them
    const bool sending = r.holding && (r.nextOffset || !r.sent.empty());
    if ((r.haveKnown || sending) && r.fileSize > 0) {
        const auto pieces = qint64(std::min<std::uint64_t>((r.fileSize + kPiece - 1) / kPiece, INT32_MAX));
        QCborMap bar{
            {QStringLiteral("fileSize"), qint64(std::min<std::uint64_t>(r.fileSize, INT64_MAX))},
            {QStringLiteral("partSize"), qint64(kPiece)},
            {QStringLiteral("parts"), r.have},
        };
        if (sending) {
            // whole parts about to go out: the next block and the latest one sent
            QCborArray next;
            if (r.nextOffset)
                next.append(qint64(*r.nextOffset / kPiece));
            if (!r.sent.empty())
                next.append(qint64(r.sent.back() / kPiece));
            bar.insert(QStringLiteral("next"), next);
            // blocks of the stream, merged into inclusive byte ranges
            std::vector<std::uint64_t> offsets = r.sent;
            std::ranges::sort(offsets);
            QCborArray sent;
            std::uint64_t start = 0, end = 0;
            bool open = false;
            for (const std::uint64_t at : offsets) {
                if (at >= r.fileSize)
                    continue;
                const std::uint64_t last = std::min(at + kBlock, r.fileSize) - 1;
                if (open && at <= end + 1) {
                    end = std::max(end, last);
                    continue;
                }
                if (open)
                    sent.append(QCborArray{qint64(start), qint64(end)});
                start = at, end = last, open = true;
            }
            if (open)
                sent.append(QCborArray{qint64(start), qint64(end)});
            bar.insert(QStringLiteral("sent"), sent);
        }
        m.insert(QStringLiteral("upPartCount"), pieces);
        m.insert(QStringLiteral("upStatus"), bar);
    }
    return m;
}

/// Preview / Open File of the upload lists (ext controls): root, and the local copy once whole.
/// Not whole and an eD2K download: its md4 instead (GUI previews it as that download).
struct UploadFile {
    QString hash;
    QString path;
};

/// files: per list build, many queue rows ask for one root.
void addUploadFile(QCborMap& m, const ed3k::Ed3kUploads::Row& r, QHash<QByteArray, UploadFile>& files)
{
    if (r.proxy || !s_uploads)   // hoster proxy stream: no file of ours behind the root
        return;
    const QByteArray key(reinterpret_cast<const char*>(r.root.bytes.data()), qsizetype(r.root.bytes.size()));
    auto it = files.find(key);
    if (it == files.end()) {
        UploadFile f{hexOf(r.root.bytes), ed3k::Ed3kJoinBase::localCopyPath(s_uploads->session(), r.root, r.fileSize)};
        if (f.path.isEmpty())
            for (const auto& job : ed3k::Ed3kJoinBase::aliasJobsAt(s_uploads->session(), r.root))
                if (job.tag == QLatin1String("ed2k") && job.owner.size() == 32) {
                    f.hash = job.owner;   // Ed3kEd2kJoin::ownerOf: md4 hex
                    break;
                }
        it = files.insert(key, f);
    }
    m.insert(QStringLiteral("uploadFileHash"), it->hash);
    m.insert(QStringLiteral("uploadFilePartial"), it->path.isEmpty());
    if (!it->path.isEmpty())
        m.insert(QStringLiteral("uploadFilePath"), it->path);
}

/// rowToCbor plus what only the details show: key, node ID, totals, derived eD2K hash.
QCborMap detailsOf(const ed3k::Ed3kUploads::Row& r, qint64 nowMs)
{
    const bool anon = r.key == ::ed3k::KeyKind::Anon;
    QCborMap m = rowToCbor(r, nowMs);
    const QString node = m.value(QStringLiteral("userHash")).toString();
    m.insert(QStringLiteral("nodeId"), node);
    m.insert(QStringLiteral("userHash"), QString((anon ? QStringLiteral("ed3k:anon:") : QStringLiteral("ed3k:")) + node));
    m.insert(QStringLiteral("anonymous"), anon);
    // this daemon run: finished turns + the running one; blocks from it
    const auto [up, down] = s_uploads->peerBytes(r.key, r.node);
    const std::uint64_t sent = up + (r.holding ? r.bytes : 0);
    m.insert(QStringLiteral("sentTotal"), qint64(std::min<std::uint64_t>(sent, INT64_MAX)));
    m.insert(QStringLiteral("receivedTotal"), qint64(std::min<std::uint64_t>(down, INT64_MAX)));
    // §14.2: the eD2K user hash the peer has in compat mode; the anonymous node has none
    if (!anon)
        m.insert(QStringLiteral("ed2kUserHash"), hexOf(::ed3k::userHash(r.node)));
    return m;
}

using SourceInfo = ed3k::Ed3kJoinBase::SourceInfo;

QString keyOf(::ed3k::KeyKind key, const ::ed3k::NodeId& node)
{
    return (key == ::ed3k::KeyKind::Anon ? QStringLiteral("ed3k:anon:") : QStringLiteral("ed3k:")) + hexOf(node.bytes);
}

/// pieces of the file the source holds (FileStatus.have: a missing bit is held)
std::pair<int, int> piecesOf(const SourceInfo& s)
{
    const auto pieces = int(std::min<std::uint64_t>(s.size / kPiece + (s.size % kPiece != 0 ? 1 : 0), INT32_MAX));
    if (!s.haveKnown)
        return {0, pieces};
    int held = 0;
    for (int p = 0; p < pieces; ++p)
        if (std::size_t(p / 8) >= s.have.size() || ((s.have[std::size_t(p / 8)] >> (p % 8)) & 1u) != 0)
            ++held;
    return {held, pieces};
}

/// what the node told in its Hello, the address of a direct connection; the stream's endpoint first
struct Seen {
    QString agent, nick;
    std::uint64_t caps = 0;
    bool known = false;
    QString address;
    int port = 0;
};

Seen seenOf(const SourceInfo& s)
{
    Seen seen;
    auto* eng = s_uploads->session().engine();
    if (eng)
        if (const auto hello = eng->peerHello(s.node, s.key)) {
            seen.agent = QString::fromStdString(hello->agent);
            seen.nick = QString::fromStdString(hello->nick);
            seen.caps = hello->caps;
            seen.known = true;
            if (hello->remote && s.key == ::ed3k::KeyKind::Node) {
                seen.address = ed3k::toQHostAddress(*hello->remote).toString();
                seen.port = hello->remote->port;
            }
        }
    if (s.endpoint && s.key == ::ed3k::KeyKind::Node) {
        seen.address = ed3k::toQHostAddress(*s.endpoint).toString();
        seen.port = s.endpoint->port;
    }
    return seen;
}

QCborMap sourceToCbor(const SourceInfo& s)
{
    const Seen seen = seenOf(s);
    const QString node = hexOf(s.node.bytes);
    const auto [held, pieces] = piecesOf(s);
    const auto [up, down] = s_uploads->peerBytes(s.key, s.node);
    Q_UNUSED(up)
    QCborArray partMap;
    if (s.haveKnown) {   // was: !have.empty() (an empty bitmap is the complete file)
        // buildSourcePartMap's codes: 1 both have, 2 it has / we need, 3 asked, 4 receiving
        std::set<std::size_t> asked;
        for (const auto off : s.asked)
            asked.insert(std::size_t(off / kPiece));
        const std::size_t active = s.holding && !s.asked.empty() ? std::size_t(*std::ranges::min_element(s.asked) / kPiece)
                                                                 : SIZE_MAX;
        for (int p = 0; p < pieces; ++p) {
            const auto i = std::size_t(p);
            const bool has = i / 8 >= s.have.size() || ((s.have[i / 8] >> (i % 8)) & 1u) != 0;
            const bool ours = i < s.ownPieces.size() && s.ownPieces[i];
            // was: partMap.append(has ? 2 : 0) (our own pieces not told)
            partMap.append(!has ? 0 : ours ? 1 : i == active ? 4 : asked.contains(i) ? 3 : 2);
        }
    }
    QCborMap m{
        {QStringLiteral("network"), QStringLiteral("ed3k")},
        {QStringLiteral("userName"), seen.nick.isEmpty() ? node.left(8) : seen.nick},
        {QStringLiteral("software"), softwareOf(seen.agent)},
        {QStringLiteral("softwareId"), -1},
        {QStringLiteral("userHash"), keyOf(s.key, s.node)},
        {QStringLiteral("downloadState"), s.otherFile ? QStringLiteral("OnQueue")
                                          : s.holding ? QStringLiteral("Downloading") : QStringLiteral("OnQueue")},
        {QStringLiteral("a4af"), s.otherFile},
        {QStringLiteral("reqFileName"), s.otherName},
        {QStringLiteral("transferredDown"), qint64(std::min<std::uint64_t>(down, INT64_MAX))},
        {QStringLiteral("sessionDown"), qint64(std::min<std::uint64_t>(down, INT64_MAX))},
        // Completed of the row: this file only (transferredDown: all files, Client Details)
        {QStringLiteral("fileDown"), qint64(std::min<std::uint64_t>(s_uploads->peerFileDown(s.key, s.node, s.root), INT64_MAX))},
        // only a held slot moves bytes; the 10 s average lingers after it ends
        {QStringLiteral("datarate"), s.holding && !s.otherFile ? qint64(s_uploads->downRate(s.key, s.node)) : 0},
        {QStringLiteral("availPartCount"), held},
        {QStringLiteral("partCount"), pieces},
        {QStringLiteral("addr"), seen.address},
        {QStringLiteral("port"), seen.port},
        {QStringLiteral("cc"), seen.address.isEmpty() ? QString() : countryCodeOf(QHostAddress(seen.address))},
        {QStringLiteral("key"), ed3k::Ed3kHide::keyName(s.key)},
        {QStringLiteral("sourceFrom"), -1},   // no eD2K source kind ("?")
        {QStringLiteral("buddy"), buddyOf(s.key, node)},
    };
    if (s.join == QLatin1String("torrent") || s.join == QLatin1String("usenet") || s.join == QLatin1String("hoster"))
        m.insert(QStringLiteral("join"), s.join);
    if (!partMap.isEmpty())
        m.insert(QStringLiteral("sourcePartMap"), partMap);
    // as eD2K's: other files of ours wanting this node (A4AF mark + tooltip)
    if (!s.otherWants.isEmpty()) {
        m.insert(QStringLiteral("hasOtherRequests"), true);
        m.insert(QStringLiteral("a4afFiles"), QCborArray::fromStringList(s.otherWants));
    }
    return m;
}

/// details() of a download source that is not in our upload queue
QCborMap sourceDetailsOf(const SourceInfo& s)
{
    const Seen seen = seenOf(s);
    const bool anon = s.key == ::ed3k::KeyKind::Anon;
    const QString node = hexOf(s.node.bytes);
    const auto [up, down] = s_uploads->peerBytes(s.key, s.node);
    QCborMap m{
        {QStringLiteral("network"), QStringLiteral("ed3k")},
        {QStringLiteral("userName"), seen.nick.isEmpty() ? node.left(8) : seen.nick},
        {QStringLiteral("nick"), seen.nick},
        {QStringLiteral("userHash"), keyOf(s.key, s.node)},
        {QStringLiteral("nodeId"), node},
        {QStringLiteral("anonymous"), anon},
        {QStringLiteral("software"), softwareOf(seen.agent)},
        {QStringLiteral("helloKnown"), seen.known},
        {QStringLiteral("ed2k"), (seen.caps & kCapEd2k) != 0},
        {QStringLiteral("router"), (seen.caps & kCapRouter) != 0},
        {QStringLiteral("indexNode"), (seen.caps & kCapIndex) != 0},
        {QStringLiteral("addr"), seen.address},
        {QStringLiteral("port"), seen.port},
        {QStringLiteral("cc"), seen.address.isEmpty() ? QString() : countryCodeOf(QHostAddress(seen.address))},
        {QStringLiteral("isConnected"), seen.known},
        {QStringLiteral("key"), ed3k::Ed3kHide::keyName(s.key)},
        {QStringLiteral("sentTotal"), qint64(std::min<std::uint64_t>(up, INT64_MAX))},
        {QStringLiteral("receivedTotal"), qint64(std::min<std::uint64_t>(down, INT64_MAX))},
        {QStringLiteral("buddy"), buddyOf(s.key, node)},
    };
    if (!anon)
        m.insert(QStringLiteral("ed2kUserHash"), hexOf(::ed3k::userHash(s.node)));
    return m;
}

std::optional<::ed3k::NodeId> nodeIdOf(const QString& hex)
{
    const QByteArray raw = QByteArray::fromHex(hex.toLatin1());
    ::ed3k::NodeId node;
    if (raw.size() != qsizetype(node.bytes.size()))
        return std::nullopt;
    std::copy_n(reinterpret_cast<const std::uint8_t*>(raw.constData()), raw.size(), node.bytes.begin());
    return node;
}

/// A node as a client map: no file. @p endpoint "ip:port" when it is not connected.
QCborMap nodeRow(const ::ed3k::NodeId& node, const QString& endpoint = {},
                 ::ed3k::KeyKind key = ::ed3k::KeyKind::Node)
{
    SourceInfo s;
    s.key = key;
    s.node = node;
    const Seen seen = seenOf(s);
    const QString id = hexOf(node.bytes);
    QString addr = seen.address;
    int port = seen.port;
    if (addr.isEmpty() && !endpoint.isEmpty() && key == ::ed3k::KeyKind::Node) {
        const qsizetype colon = endpoint.lastIndexOf(u':');
        addr = endpoint.left(colon);
        if (addr.startsWith(u'[') && addr.endsWith(u']'))
            addr = addr.mid(1, addr.size() - 2);
        port = endpoint.mid(colon + 1).toInt();
    }
    const auto [up, down] = s_uploads->peerBytes(s.key, node);
    return QCborMap{
        {QStringLiteral("network"), QStringLiteral("ed3k")},
        {QStringLiteral("userName"), seen.nick.isEmpty() ? id.left(8) : seen.nick},
        {QStringLiteral("software"), softwareOf(seen.agent)},
        {QStringLiteral("softwareId"), -1},
        {QStringLiteral("userHash"), id},
        {QStringLiteral("addr"), addr},
        {QStringLiteral("port"), port},
        {QStringLiteral("cc"), addr.isEmpty() ? QString() : countryCodeOf(QHostAddress(addr))},
        {QStringLiteral("isConnected"), seen.known},
        {QStringLiteral("key"), ed3k::Ed3kHide::keyName(s.key)},
        {QStringLiteral("uploadedTotal"), qint64(std::min<std::uint64_t>(up, INT64_MAX))},
        {QStringLiteral("downloadedTotal"), qint64(std::min<std::uint64_t>(down, INT64_MAX))},
        {QStringLiteral("buddy"), buddyOf(s.key, id)},
    };
}

qint64 clampI64(std::uint64_t v)
{
    return qint64(std::min<std::uint64_t>(v, INT64_MAX));
}

const char* roleToken(std::uint8_t role)
{
    switch (role) {
    case ED3K_HOPS_ROLE_MIDDLE: return "middle";
    case ED3K_HOPS_ROLE_LAST:   return "last";
    case ED3K_HOPS_ROLE_GATE:   return "gate";
    default:                    return "";
    }
}

/// what details() shows of our download from the node
QCborMap sourcePart(const SourceInfo& s)
{
    const auto [held, pieces] = piecesOf(s);
    return QCborMap{
        {QStringLiteral("fileName"), s.fileName},
        {QStringLiteral("fileSize"), qint64(std::min<std::uint64_t>(s.size, INT64_MAX))},
        {QStringLiteral("root"), hexOf(s.root.bytes)},
        {QStringLiteral("state"), s.holding ? QStringLiteral("Downloading") : QStringLiteral("OnQueue")},
        {QStringLiteral("haveKnown"), s.haveKnown},
        {QStringLiteral("parts"), pieces},
        {QStringLiteral("availParts"), held},
    };
}
#endif

} // namespace

void setUploads(ed3k::Ed3kUploads* uploads)
{
    s_uploads = uploads;
}

QString nickOf(const QByteArray& node)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads || node.size() != 16)
        return {};
    const auto same = [&node](const ed3k::Ed3kUploads::Row& r) {
        return std::equal(r.node.bytes.begin(), r.node.bytes.end(), reinterpret_cast<const std::uint8_t*>(node.constData()));
    };
    for (const auto& list : {s_uploads->uploading(), s_uploads->waiting()})
        for (const auto& r : list)
            if (same(r) && !r.nick.isEmpty())
                return r.nick;
#else
    (void)node;
#endif
    return {};
}

bool fileOf([[maybe_unused]] const QString& hexRoot, [[maybe_unused]] QString& path, [[maybe_unused]] QString& name)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads || hexRoot.size() != 64)
        return false;
    for (const auto& list : {s_uploads->uploading(), s_uploads->waiting()})
        for (const auto& r : list) {
            if (r.proxy || hexOf(r.root.bytes) != hexRoot)
                continue;
            path = ed3k::Ed3kJoinBase::localCopyPath(s_uploads->session(), r.root, r.fileSize);
            name = r.fileName.isEmpty() ? QFileInfo(path).fileName() : r.fileName;
            return !path.isEmpty();
        }
#endif
    return false;
}

void appendRows(QCborArray& uploading, QCborArray& waiting, bool withWaiting)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // slots counted with eD2K's on one line (UploadQueue::setForeignSlots): numbered after them
    qint64 slot = 0;
    for (const auto& v : std::as_const(uploading))
        slot = std::max(slot, v.toMap().value(QStringLiteral("slot")).toInteger());
    QHash<QByteArray, UploadFile> files;
    for (const auto& r : s_uploads->uploading()) {
        QCborMap m = rowToCbor(r, now);
        m.insert(QStringLiteral("slot"), ++slot);
        addUploadFile(m, r, files);
        uploading.append(m);
    }
    if (!withWaiting)
        return;
    for (const auto& r : s_uploads->waiting()) {
        QCborMap m = rowToCbor(r, now);
        addUploadFile(m, r, files);
        waiting.append(m);
    }
#else
    (void)uploading;
    (void)waiting;
    (void)withWaiting;
#endif
}

bool isDetailsKey(const QString& key)
{
    return key.startsWith(QLatin1String("ed3k:"));
}

std::optional<QCborMap> details(const QString& key)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads || !isDetailsKey(key))
        return std::nullopt;
    QStringView rest = QStringView(key).mid(5);
    const bool anon = rest.startsWith(QLatin1String("anon:"));
    if (anon)
        rest = rest.mid(5);
    const QByteArray raw = QByteArray::fromHex(rest.toLatin1());
    if (raw.size() != 16)
        return std::nullopt;
    const auto wanted = anon ? ::ed3k::KeyKind::Anon : ::ed3k::KeyKind::Node;
    const auto match = [&](const ed3k::Ed3kUploads::Row& r) {
        // was: raw.begin(): signed char vs uint8, a node byte >= 0x80 never matched (Details empty)
        return r.key == wanted
            && std::equal(r.node.bytes.begin(), r.node.bytes.end(), reinterpret_cast<const std::uint8_t*>(raw.constData()));
    };
    ::ed3k::NodeId node;
    std::copy(raw.begin(), raw.end(), node.bytes.begin());
    // also a source of ours: what we fetch from it
    const auto source = ed3k::Ed3kJoinBase::sourceAt(s_uploads->session(), wanted, node);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (const auto& list : {s_uploads->uploading(), s_uploads->waiting()})
        for (const auto& r : list)
            if (match(r)) {
                QCborMap m = detailsOf(r, now);
                if (source)
                    m.insert(QStringLiteral("source"), sourcePart(*source));
                return m;
            }
    if (!source) {
        // no transfer: a relay partner or a neighbour (Known Clients, Forwarding)
        SourceInfo s;
        s.key = wanted;
        s.node = node;
        QCborMap m = sourceDetailsOf(s);
        if (anon || (!m.value(QStringLiteral("helloKnown")).toBool() && m.value(QStringLiteral("buddy")).toString().isEmpty()))
            return std::nullopt;
        return m;
    }
    QCborMap m = sourceDetailsOf(*source);
    m.insert(QStringLiteral("source"), sourcePart(*source));
    return m;
#else
    (void)key;
    return std::nullopt;
#endif
}

QCborArray downloadSources(const QByteArray& root)
{
    QCborArray out;
#ifdef EMULE_HAVE_ED3K
    ::ed3k::Root r;
    if (!s_uploads || root.size() != qsizetype(r.bytes.size()))
        return out;
    std::copy(root.begin(), root.end(), r.bytes.begin());
    for (const auto& s : ed3k::Ed3kJoinBase::sourcesAt(s_uploads->session(), r))
        out.append(sourceToCbor(s));
#else
    (void)root;
#endif
    return out;
}

std::uint64_t downloadRate(const QByteArray& root)
{
    std::uint64_t rate = 0;
#ifdef EMULE_HAVE_ED3K
    ::ed3k::Root r;
    if (!s_uploads || root.size() != qsizetype(r.bytes.size()))
        return rate;
    std::copy(root.begin(), root.end(), r.bytes.begin());
    // as sourceToCbor's datarate: only a held slot for this file moves bytes
    for (const auto& s : ed3k::Ed3kJoinBase::sourcesAt(s_uploads->session(), r))
        if (s.holding && !s.otherFile)
            rate += s_uploads->downRate(s.key, s.node);
#else
    (void)root;
#endif
    return rate;
}

void appendDownloading(QCborArray& out)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads)
        return;
    for (const auto& s : ed3k::Ed3kJoinBase::downloadingAt(s_uploads->session())) {
        QCborMap m = sourceToCbor(s);
        // GetDownloadClients rows: the plain node ID (parseClient adds the details prefix) and our file
        m.insert(QStringLiteral("userHash"), hexOf(s.node.bytes));
        m.insert(QStringLiteral("reqFileName"), s.fileName);
        m.insert(QStringLiteral("isConnected"), true);
        out.append(m);
    }
#else
    (void)out;
#endif
}

void appendKnown([[maybe_unused]] QCborArray& clients)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads)
        return;
    // was: the relay partners only; the peers of transfers were missing
    std::map<std::pair<::ed3k::KeyKind, ::ed3k::NodeId>, QCborMap> rows;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const auto addJoin = [](QCborMap& row, const QString& tag) {
        QCborArray joins = row.value(QStringLiteral("joins")).toArray();
        if (tag.isEmpty() || joins.contains(tag))
            return;
        joins.append(tag);
        row.insert(QStringLiteral("joins"), joins);
        if (row.value(QStringLiteral("join")).toString().isEmpty())
            row.insert(QStringLiteral("join"), tag);   // the icon's badge
    };
    for (const auto& list : {s_uploads->uploading(), s_uploads->waiting()})
        for (const auto& r : list) {
            QCborMap m = rowToCbor(r, now);
            m.remove(QStringLiteral("upStatus"));   // no bar in this list
            m.remove(QStringLiteral("upPartCount"));
            // one row per node: the joins of all its files
            QCborMap& row = rows.try_emplace({r.key, r.node}, std::move(m)).first->second;
            addJoin(row, ed3k::Ed3kJoinBase::networkJoinAt(s_uploads->session(), r.root));
        }
    for (const auto& s : ed3k::Ed3kJoinBase::sourceNodesAt(s_uploads->session())) {
        const auto it = rows.try_emplace({s.key, s.node}).first;
        if (it->second.isEmpty()) {
            it->second = nodeRow(s.node, {}, s.key);
            if (s.endpoint && it->second.value(QStringLiteral("addr")).toString().isEmpty()) {
                const QHostAddress address = ed3k::toQHostAddress(*s.endpoint);
                it->second.insert(QStringLiteral("addr"), address.toString());
                it->second.insert(QStringLiteral("port"), int(s.endpoint->port));
                it->second.insert(QStringLiteral("cc"), countryCodeOf(address));
            }
        }
        for (const QString& tag : s.joins)
            addJoin(it->second, tag);
        it->second.insert(QStringLiteral("downloadState"), s.holding ? QStringLiteral("Downloading") : QStringLiteral("OnQueue"));
    }
    const ed3k::Ed3kBuddies b = buddies();   // own copy: nodeRow() refreshes the cache
    for (const auto* nodes : {&b.served, &b.ours})
        for (const auto& [id, endpoint] : nodes->asKeyValueRange())
            if (const auto node = nodeIdOf(id); node && !rows.contains({::ed3k::KeyKind::Node, *node}))
                rows.emplace(std::pair{::ed3k::KeyKind::Node, *node}, nodeRow(*node, endpoint));
    for (const auto& [node, m] : rows)
        clients.append(m);
#endif
}

#ifdef EMULE_HAVE_ED3K
/// @p arr's maps by their "c" count, most first; equal counts keep their order
static QCborArray byCount(const QCborArray& arr)
{
    QList<QCborValue> sorted(arr.cbegin(), arr.cend());
    std::ranges::stable_sort(sorted, std::greater{}, [](const QCborValue& x) {
        return x.toMap().value(QStringLiteral("c")).toInteger();
    });
    QCborArray out;
    for (const auto& x : std::as_const(sorted))
        out.append(x);
    return out;
}
#endif

void addToClientStats([[maybe_unused]] QCborMap& stats)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads)
        return;
    QCborArray rows;
    appendKnown(rows);
    if (rows.isEmpty())
        return;
    const QString anon = ed3k::Ed3kHide::keyName(::ed3k::KeyKind::Anon);
    // software name -> version label -> count
    std::map<QString, std::map<QString, qint64>> added;
    qint64 total = 0;
    static const QRegularExpression versioned(QStringLiteral("^(.*\\S) (v\\d\\S*)$"));
    for (const auto& v : std::as_const(rows)) {
        const QCborMap row = v.toMap();
        if (row.value(QStringLiteral("key")).toString() != anon && theApp.clientList)
            if (const auto node = nodeIdOf(row.value(QStringLiteral("userHash")).toString())) {
                const auto hash = ::ed3k::userHash(*node);
                if (theApp.clientList->findByUserHash(hash.data()))
                    continue;   // same peer over eD2K: counted there
            }
        const QString software = row.value(QStringLiteral("software")).toString();
        const auto m = versioned.match(software);
        // no Hello seen ("ed3k"): Unknown, like an eD2K client without one
        const QString name = m.hasMatch() ? m.captured(1)
                             : software == QLatin1StringView("ed3k") || software.isEmpty() ? QStringLiteral("Unknown")
                                                                                           : software;
        ++added[name][m.hasMatch() ? m.captured(2) : QString()];
        ++total;
    }
    if (total == 0)
        return;

    QCborArray soft = stats.value(QStringLiteral("clientSoftwareStats")).toArray();
    for (const auto& [name, versions] : added) {
        qsizetype at = 0;
        while (at < soft.size() && soft.at(at).toMap().value(QStringLiteral("n")).toString() != name)
            ++at;
        QCborMap entry = at < soft.size() ? soft.at(at).toMap()
                                          : QCborMap{{QStringLiteral("n"), name}, {QStringLiteral("c"), 0}};
        QCborArray verArr = entry.value(QStringLiteral("v")).toArray();
        qint64 sum = 0;
        for (const auto& [label, count] : versions) {
            sum += count;
            if (label.isEmpty())
                continue;   // no version: counted on the software row only
            qsizetype vi = 0;
            while (vi < verArr.size() && verArr.at(vi).toMap().value(QStringLiteral("l")).toString() != label)
                ++vi;
            if (vi < verArr.size()) {
                QCborMap ver = verArr.at(vi).toMap();
                ver.insert(QStringLiteral("c"), ver.value(QStringLiteral("c")).toInteger() + count);
                verArr[vi] = ver;
            } else {
                verArr.append(QCborMap{{QStringLiteral("l"), label}, {QStringLiteral("c"), count}});
            }
        }
        entry.insert(QStringLiteral("v"), byCount(verArr));   // as the core sorts them
        entry.insert(QStringLiteral("c"), entry.value(QStringLiteral("c")).toInteger() + sum);
        if (at < soft.size())
            soft[at] = entry;
        else
            soft.append(entry);
    }
    stats.insert(QStringLiteral("clientSoftwareStats"), byCount(soft));   // web UI shows this order
    stats.insert(QStringLiteral("knownClients"), stats.value(QStringLiteral("knownClients")).toInteger() + total);
#endif
}

QCborMap forwarding()
{
    QCborMap out{{QStringLiteral("running"), false}};
#ifdef EMULE_HAVE_ED3K
    auto* eng = s_uploads ? s_uploads->session().engine() : nullptr;
    if (!eng)
        return out;
    const auto now = s_uploads->session().now();
    out.insert(QStringLiteral("running"), true);
    out.insert(QStringLiteral("forwarding"), s_uploads->session().hide().forwarding());
    if (const auto t = eng->hopsTotals(now))
        out.insert(QStringLiteral("totals"),
                   QCborMap{{QStringLiteral("paths"), qint64(t->paths)},
                            {QStringLiteral("streams"), qint64(t->streams)},
                            {QStringLiteral("neighbours"), qint64(t->neighbours)},
                            {QStringLiteral("bytes"), clampI64(t->bytes)},
                            {QStringLiteral("speed"), clampI64(t->speed)},
                            {QStringLiteral("refused"), clampI64(t->refused)}});

    QCborArray own;
    if (const auto paths = eng->hopsPaths())
        for (const auto& p : *paths) {
            QCborArray hops;
            for (const auto& h : p.hops)
                hops.append(hexOf(h.id.bytes).left(8));
            own.append(QCborMap{{QStringLiteral("path"), clampI64(p.path)},
                                {QStringLiteral("hops"), hops},
                                {QStringLiteral("answered"), qint64(p.answered)},
                                {QStringLiteral("built"), p.built},
                                {QStringLiteral("gate"), p.gate.has_value()},
                                {QStringLiteral("streams"), qint64(p.streams)},
                                {QStringLiteral("speed"), clampI64(p.rate)}});
        }
    out.insert(QStringLiteral("own"), own);

    // the paths through us, under the neighbour that asked
    QHash<QString, QCborArray> through;
    if (const auto paths = eng->hopsForwarded(now))
        for (const auto& p : *paths) {
            ::ed3k::NodeId next;
            std::copy(std::begin(p.next), std::end(p.next), next.bytes.begin());
            QCborMap m{{QStringLiteral("path"), clampI64(p.path)},
                       {QStringLiteral("role"), QLatin1String(roleToken(p.role))},
                       {QStringLiteral("open"), p.open != 0},
                       {QStringLiteral("streams"), qint64(p.streams)},
                       {QStringLiteral("out"), clampI64(p.sent_out)},
                       {QStringLiteral("in"), clampI64(p.sent_in)},
                       {QStringLiteral("speed"), clampI64(p.speed)},
                       {QStringLiteral("age"), clampI64(p.age_s)}};
            if (p.has_next) {
                const QCborMap row = nodeRow(next);
                m.insert(QStringLiteral("next"), hexOf(next.bytes).left(8));
                m.insert(QStringLiteral("nextName"), row.value(QStringLiteral("userName")));
            }
            through[hexOf(p.prev)].append(m);
        }
    QCborArray neighbours;
    if (const auto list = eng->hopsNeighbours(now))
        for (const auto& n : *list) {
            ::ed3k::NodeId id;
            std::copy(std::begin(n.id), std::end(n.id), id.bytes.begin());
            QCborMap m = nodeRow(id);
            m.insert(QStringLiteral("paths"), qint64(n.paths));
            m.insert(QStringLiteral("streams"), qint64(n.streams));
            m.insert(QStringLiteral("speed"), clampI64(n.speed));
            m.insert(QStringLiteral("given"), clampI64(n.given));
            m.insert(QStringLiteral("taken"), clampI64(n.taken));
            m.insert(QStringLiteral("limit"), clampI64(n.rate));
            m.insert(QStringLiteral("waiting"), n.waiting != 0);
            m.insert(QStringLiteral("forwarded"), through.value(hexOf(n.id)));
            neighbours.append(m);
        }
    out.insert(QStringLiteral("neighbours"), neighbours);
#endif
    return out;
}

#ifdef EMULE_HAVE_ED3K
namespace {

/// {network, name, id[, host]} of job @p owner of the join tagged @p tag; empty: unknown
QCborMap jobAlias(const QString& tag, const QString& owner)
{
    if (tag == QLatin1String("torrent"))
        return BtBridge::aliasOf(owner);
    if (tag == QLatin1String("usenet"))
        return UsenetBridge::aliasOf(owner);
    if (tag == QLatin1String("hoster"))
        return Ed3kHosterBridge::aliasOf(owner);
    if (tag != QLatin1String("ed2k"))
        return {};
    // owner: the eD2K hash (Ed3kEd2kJoin::ownerOf)
    QCborMap m{{QStringLiteral("network"), QStringLiteral("ed2k")}, {QStringLiteral("id"), owner}};
    const QByteArray md4 = QByteArray::fromHex(owner.toLatin1());
    if (theApp.downloadQueue && md4.size() == 16)
        if (const auto* pf = theApp.downloadQueue->fileByID(reinterpret_cast<const uint8*>(md4.constData())))
            m.insert(QStringLiteral("name"), pf->fileName());
    return m;
}

} // namespace
#endif

QCborArray aliasesOf([[maybe_unused]] const QByteArray& root)
{
    QCborArray out;
#ifdef EMULE_HAVE_ED3K
    ::ed3k::Root r;
    if (!s_uploads || root.size() != qsizetype(r.bytes.size()))
        return out;
    std::copy(root.begin(), root.end(), r.bytes.begin());
    for (const auto& job : ed3k::Ed3kJoinBase::aliasJobsAt(s_uploads->session(), r))
        if (const QCborMap m = jobAlias(job.tag, job.owner); !m.isEmpty())
            out.append(m);
#endif
    return out;
}

QCborArray joinsOf([[maybe_unused]] const QByteArray& root)
{
    QCborArray out;
#ifdef EMULE_HAVE_ED3K
    ::ed3k::Root r;
    if (!s_uploads || root.size() != qsizetype(r.bytes.size()))
        return out;
    std::copy(root.begin(), root.end(), r.bytes.begin());
    const auto states = ed3k::Ed3kJoinBase::joinStatesAt(s_uploads->session(), r);
    // every network, also one whose join does not run (BitTorrent off, not built)
    for (const QString& tag : {QStringLiteral("ed2k"), QStringLiteral("torrent"), QStringLiteral("usenet"), QStringLiteral("hoster")}) {
        using Kind = ed3k::Ed3kJoinBase::JoinState::Kind;
        QCborMap row{{QStringLiteral("network"), tag}};
        const auto st = std::ranges::find(states, tag, &ed3k::Ed3kJoinBase::JoinState::tag);
        if (st == states.end() || st->kind == Kind::Off) {
            row.insert(QStringLiteral("state"), QStringLiteral("off"));
            row.insert(QStringLiteral("reason"), QStringLiteral("notRunning"));
            out.append(row);
            continue;
        }
        static constexpr const char* kStates[] = {"joined", "skipped", "available", "off"};
        row.insert(QStringLiteral("state"), QString::fromLatin1(kStates[int(st->kind)]));
        if (!st->reason.isEmpty())
            row.insert(QStringLiteral("reason"), st->reason);
        if (st->anon)
            row.insert(QStringLiteral("key"), QStringLiteral("anon"));
        QCborArray jobs;
        for (const QString& owner : st->owners)
            if (const QCborMap m = jobAlias(tag, owner); !m.isEmpty())
                jobs.append(m);
        if (!jobs.isEmpty())
            row.insert(QStringLiteral("jobs"), jobs);
        out.append(row);
    }
#endif
    return out;
}

void appendNetworkDownloading([[maybe_unused]] QCborArray& out)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads)
        return;
    // single transfer mode: every job fetching now (unjoined ones get paused), also joined ones
    // whose ed3k member is not open yet (set still searched) — as appendNetworkUploading
    QStringList torrents = thePrefs.btSingleTransferOn() ? BtBridge::jobIds(true) : QStringList();
    const bool peers = thePrefs.btSingleTransferOn() || thePrefs.btPeersInTransfers();
    QStringList usenet = thePrefs.usenetSingleTransferOn() ? UsenetBridge::jobIds(true) : QStringList();
    QStringList hoster = thePrefs.hosterSingleTransferOn() ? Ed3kHosterBridge::owners() : QStringList();
    for (const auto& job : ed3k::Ed3kJoinBase::networkJobsAt(s_uploads->session())) {
        QStringList* ids = job.tag == QLatin1String("torrent") ? (peers ? &torrents : nullptr)
                         : job.tag == QLatin1String("usenet")  ? &usenet
                         : job.tag == QLatin1String("hoster")  ? &hoster
                                                               : nullptr;
        if (ids && !ids->contains(job.owner))
            *ids << job.owner;
    }
    for (const QString& id : std::as_const(torrents))
        BtBridge::appendDownloading(out, id);
    for (const QString& id : std::as_const(usenet))
        UsenetBridge::appendDownloading(out, id);
    for (const QString& id : std::as_const(hoster))
        Ed3kHosterBridge::appendDownloading(out, id);
#endif
}

void appendNetworkUploading([[maybe_unused]] QCborArray& uploading)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads)
        return;
    // joined torrents' peers only with btPeersInTransfers; all torrents in single transfer mode
    if (!thePrefs.btSingleTransferOn() && !thePrefs.btPeersInTransfers())
        return;
    QStringList ids = thePrefs.btSingleTransferOn() ? BtBridge::jobIds(false) : QStringList();
    for (const auto& job : ed3k::Ed3kJoinBase::networkJobsAt(s_uploads->session()))
        if (job.tag == QLatin1String("torrent") && !ids.contains(job.owner))
            ids << job.owner;
    const qsizetype first = uploading.size();
    for (const QString& id : std::as_const(ids))
        BtBridge::appendUploading(uploading, id);
    // numbered after eD2K's and ed3k's slots, as ed3k's after eD2K's
    qint64 slot = 0;
    for (qsizetype i = 0; i < first; ++i)
        slot = std::max(slot, uploading.at(i).toMap().value(QStringLiteral("slot")).toInteger());
    for (qsizetype i = first; i < uploading.size(); ++i) {
        QCborMap m = uploading.at(i).toMap();
        m.insert(QStringLiteral("slot"), ++slot);
        uploading[i] = m;
    }
#endif
}

QCborArray jobSources([[maybe_unused]] const QString& tag, [[maybe_unused]] const QString& owner)
{
    QCborArray out;
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads)
        return out;
    for (const auto& s : ed3k::Ed3kJoinBase::jobSourcesAt(s_uploads->session(), tag, owner)) {
        QCborMap m = sourceToCbor(s);
        m.insert(QStringLiteral("fileName"), s.fileName);
        out.append(m);
    }
#endif
    return out;
}

bool jobJoined([[maybe_unused]] const QString& tag, [[maybe_unused]] const QString& owner)
{
#ifdef EMULE_HAVE_ED3K
    if (s_uploads)
        return ed3k::Ed3kJoinBase::joinedAt(s_uploads->session(), tag, owner).value_or(false);
#endif
    return false;
}

QStringList otherNetworks([[maybe_unused]] const QString& tag, [[maybe_unused]] const QString& owner)
{
#ifdef EMULE_HAVE_ED3K
    static QHash<QString, QStringList> s_nets;
    static QElapsedTimer s_read;
    if (!s_uploads)
        return {};
    if (!s_read.isValid() || s_read.hasExpired(5000)) {
        s_nets = ed3k::Ed3kJoinBase::otherNetworksAt(s_uploads->session());
        s_read.start();
    }
    return s_nets.value(tag + u'|' + owner);
#else
    return {};
#endif
}

std::optional<QCborMap> detailsByEd2kHash(const QByteArray& userHash)
{
#ifdef EMULE_HAVE_ED3K
    if (!s_uploads || userHash.size() != 16)
        return std::nullopt;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (const auto& list : {s_uploads->uploading(), s_uploads->waiting()})
        for (const auto& r : list) {
            if (r.key != ::ed3k::KeyKind::Node)
                continue;
            const auto derived = ::ed3k::userHash(r.node);
            if (std::equal(derived.begin(), derived.end(), reinterpret_cast<const std::uint8_t*>(userHash.constData())))
                return detailsOf(r, now);
        }
    return std::nullopt;
#else
    (void)userHash;
    return std::nullopt;
#endif
}

} // namespace eMule::Ed3kUploadsBridge
