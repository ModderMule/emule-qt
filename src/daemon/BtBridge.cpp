#include "BtBridge.h"

#include "BandwidthCoordinator.h"
#include "BtCreateBridge.h"
#include "DownloadProgress.h"
#include "Ed3kBridge.h"
#include "Ed3kUploadsBridge.h"
#include "app/AppConfig.h"
#include "app/AppContext.h"
#include "files/DownloadHistory.h"
#include "geo/CdnRanges.h"
#include "geo/HostCountryResolver.h"
#include "geo/IP2Country.h"
#include "ipfilter/IPFilter.h"
#include "net/BindAddress.h"
#include "net/GuardedNetworkAccessManager.h"
#include "net/I2pRouter.h"
#include "net/PortTestApi.h"
#include "net/ProxySettings.h"
#include "prefs/Preferences.h"
#include "stats/NetworkCounters.h"
#include "stats/Statistics.h"
#include "utils/Log.h"
#include "utils/PathUtils.h"
#include "webserver/WebServer.h"

#include <QCborArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QHostAddress>
#include <QUrl>
#include <QUrlQuery>
#include <QStringList>

#include <algorithm>
#include <climits>
#include <map>
#include <optional>
#include <utility>


#ifdef EMULE_HAVE_BITTORRENT
#include "BtIds.h"
#include "BtSession.h"
#include "BtTypes.h"
#include "enodemeta/MetaHash.h"
#endif

namespace eMule::BtBridge {

using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

bt::BtSession* s_session = nullptr;

/// Torrents that left the list, by id: BT/history.met. Cancelled unfinished, or
/// downloaded (no known list keeps a torrent, unlike eD2K's known.met).
class BtHistory final : public DownloadHistory {
public:
    BtHistory() : DownloadHistory(5000) {}
    void add(const QString& id, bool complete) { record(id.toLatin1(), complete ? State::Downloaded : State::Cancelled); }
    [[nodiscard]] std::optional<State> of(const QString& id) const { return stateOf(id.toLatin1()); }
};

BtHistory& history()
{
    static BtHistory h;
    return h;
}

#ifdef EMULE_HAVE_BITTORRENT
/// History key of an enodemeta release (20 hex): its search rows outlive the torrent (#308)
QString releaseKey(const QString& release)
{
    return QStringLiteral("enodemeta:") + release;
}

/// enodemeta release of torrent @p id: fold10 of its v1 hash (hybrids too), else its v2 hash
QString metaReleaseOf(const QString& id)
{
    const auto hash = bt::BtIds::parse(id);
    if (!hash)
        return {};
    const QByteArray& identity = hash->v1.isEmpty() ? hash->v2 : hash->v1;
    return identity.isEmpty() ? QString() : enodemeta::digestHex(enodemeta::fold10(identity));
}
#endif

#ifdef EMULE_HAVE_BITTORRENT
/// "ip:port" / "[v6]:port" → host and port; I2P peers have none
std::pair<QString, int> splitPeerAddress(const QString& address, bool i2p)
{
    if (i2p)
        return {};
    const qsizetype colon = address.lastIndexOf(u':');
    QString host = colon > 0 ? address.left(colon) : address;
    const int port = colon > 0 ? address.mid(colon + 1).toInt() : 0;
    if (host.startsWith(u'[') && host.endsWith(u']'))
        host = host.mid(1, host.size() - 2);
    return {host, port};
}

QString peerCountry(const QString& host)
{
    return host.isEmpty() ? QString() : countryCodeOf(QHostAddress(host));
}

/// Tracker host's country. Behind a proxy names go by DoH through it (the proxy resolves
/// them for libtorrent, a local lookup would leak DNS); .i2p never; a CDN none.
QString trackerCountry(const QString& url)
{
    const QString host = QUrl(url).host();
    if (host.isEmpty() || GuardedNetworkAccessManager::isI2pHost(host))
        return {};
    if (QHostAddress literal(host); !literal.isNull())
        return isCdnAddress(literal) ? QString() : countryCodeOf(literal);
    return cachedHostCountry(host);
}
#endif
I2pRouter* s_router = nullptr;
bool s_connected = true;   // setConnected()
bool s_ownDisconnect = false;   // off by the Torrents window's button

IpcMessage unavailable(const IpcMessage& msg)
{
    return IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("BitTorrent engine unavailable"));
}

#ifdef EMULE_HAVE_BITTORRENT

// The bindAddress pref for libtorrent: the literal, or the bound interface's listen
// addresses (BindAddress::listenAddresses(): pinnable families, no link-local, no
// privacy address unless asked for), as the eD2K sockets (#190).
void applyBindSelection(bt::BtSettings& s)
{
    const BindAddress::Resolution r = BindAddress::current();
    if (r.state == BindAddress::State::Blocked) {
        s.networkBlocked = true;
        return;
    }
    if (r.state != BindAddress::State::Bound)
        return;
    for (const QHostAddress& a : BindAddress::listenAddresses())
        s.bindAddresses.append(a.toString());
    // bound, yet nothing libtorrent can use: never fall back to all interfaces
    if (s.bindAddresses.isEmpty())
        s.networkBlocked = true;
}

/// An optional bool field of AddTorrentFile/AddMagnet as picked; absent or null = the default.
std::optional<bool> optionalBool(const IpcMessage& msg, int index)
{
    const QCborValue v = msg.field(index);
    return v.isBool() ? std::optional(v.toBool()) : std::nullopt;
}

/// Field 3: "I2P only".
std::optional<bool> i2pOnlyOf(const IpcMessage& msg) { return optionalBool(msg, 3); }

/// Field 4: stop once the file list is known.
std::optional<bool> stopAfterMetadataOf(const IpcMessage& msg) { return optionalBool(msg, 4); }

/// AddTorrentFile field 5: file indices to download; absent or empty = all.
QList<int> wantedFilesOf(const IpcMessage& msg)
{
    QList<int> out;
    for (const QCborValue& v : msg.field(5).toArray())
        out.append(int(v.toInteger(-1)));
    return out;
}

QCborMap toCbor(const bt::BtTorrentRow& r)
{
    QCborMap m{
        {QStringLiteral("id"), r.id},
        {QStringLiteral("name"), r.name},
        {QStringLiteral("savePath"), r.savePath},
        {QStringLiteral("state"), static_cast<int>(r.state)},
        {QStringLiteral("size"), r.size},
        {QStringLiteral("done"), r.done},
        {QStringLiteral("progress"), r.progress},
        {QStringLiteral("rateDown"), r.rateDown},
        {QStringLiteral("rateUp"), r.rateUp},
        {QStringLiteral("peers"), r.peers},
        {QStringLiteral("seeds"), r.seeds},
        {QStringLiteral("peersTotal"), r.peersTotal},
        {QStringLiteral("seedsTotal"), r.seedsTotal},
        {QStringLiteral("downloaded"), r.downloaded},
        {QStringLiteral("uploaded"), r.uploaded},
        {QStringLiteral("sessionUploaded"), r.sessionUploaded},
        {QStringLiteral("failedBytes"), r.failedBytes},
        {QStringLiteral("error"), r.error},
        {QStringLiteral("hashV1"), r.hashV1},
        {QStringLiteral("hashV2"), r.hashV2},
        {QStringLiteral("paused"), r.paused},
        {QStringLiteral("hasMetadata"), r.hasMetadata},
        {QStringLiteral("private"), r.isPrivate},
        {QStringLiteral("addedAt"), r.addedAt},
        {QStringLiteral("completedAt"), r.completedAt},
        {QStringLiteral("seedingSeconds"), r.seedingSeconds},
        // since every wanted file was done: what the seed time limit counts (qBit API)
        {QStringLiteral("finishedSeconds"), r.finishedSeconds},
        {QStringLiteral("queuePosition"), r.queuePosition},
        {QStringLiteral("pieceMap"), r.pieceMap},
        {QStringLiteral("lackMap"), r.lackMap},
        {QStringLiteral("pieces"), r.pieces},
        {QStringLiteral("pieceLength"), r.pieceLength},
        {QStringLiteral("numFiles"), r.numFiles},
        {QStringLiteral("eta"), r.eta},
        {QStringLiteral("comment"), r.comment},
        {QStringLiteral("creator"), r.creator},
        {QStringLiteral("createdAt"), r.createdAt},
        {QStringLiteral("lastActivity"), r.lastActivity},
        {QStringLiteral("activeSeconds"), r.activeSeconds},
        {QStringLiteral("haveBytes"), r.haveBytes},
        {QStringLiteral("totalSize"), r.totalSize},
        {QStringLiteral("availability"), r.availability},
        {QStringLiteral("i2p"), r.i2p},
        // Networks column (#261): BtI2pMode, and whether ed3k serves it too
        {QStringLiteral("i2pMode"), r.i2pMode},
        {QStringLiteral("moveProgress"), r.moveProgress},
        {QStringLiteral("category"), r.category},
        {QStringLiteral("tracker"), r.tracker},
        {QStringLiteral("ed3kJoined"), Ed3kUploadsBridge::jobJoined(QStringLiteral("torrent"), r.id)},
        {QStringLiteral("ed3kNets"), QCborArray::fromStringList(Ed3kUploadsBridge::otherNetworks(QStringLiteral("torrent"), r.id))},
    };
    // #320: its files' candidate files (Networks column)
    Ed3kBridge::appendTorrentCandidates(m, r.id);
    return m;
}

/// What @p r's row shows, without what only counts time (seedingSeconds, activeSeconds):
/// the Details dialog has its own request.
size_t stampOf(const bt::BtTorrentRow& r)
{
    size_t h = qHashMulti(0, r.name, r.savePath, int(r.state), r.size, r.done, r.progress, r.rateDown, r.rateUp, r.peers,
                          r.seeds, r.peersTotal, r.seedsTotal, r.downloaded, r.uploaded, r.sessionUploaded);
    h = qHashMulti(h, r.failedBytes, r.error, r.hashV1, r.hashV2, r.paused, r.hasMetadata, r.isPrivate, r.addedAt,
                   r.completedAt, r.queuePosition, r.pieceMap, r.lackMap, r.pieces, r.pieceLength, r.numFiles);
    h = qHashMulti(h, r.eta, r.comment, r.creator, r.createdAt, r.lastActivity, r.haveBytes, r.totalSize, r.availability,
                   r.i2p, r.i2pMode, r.moveProgress, r.category, r.tracker);
    QCborMap candidates;
    Ed3kBridge::appendTorrentCandidates(candidates, r.id);
    return qHashMulti(h, Ed3kUploadsBridge::jobJoined(QStringLiteral("torrent"), r.id),
                      Ed3kUploadsBridge::otherNetworks(QStringLiteral("torrent"), r.id), candidates);
}

QCborMap optionsToCbor(const bt::BtTorrentOptions& o)
{
    return QCborMap{
        {QStringLiteral("downloadLimitKb"), o.downloadLimitKb},
        {QStringLiteral("uploadLimitKb"), o.uploadLimitKb},
        {QStringLiteral("maxPeers"), o.maxPeers},
        {QStringLiteral("maxUploads"), o.maxUploads},
        {QStringLiteral("ratioMode"), static_cast<int>(o.ratioMode)},
        {QStringLiteral("ratioPercent"), o.ratioPercent},
        {QStringLiteral("seedTimeMode"), static_cast<int>(o.seedTimeMode)},
        {QStringLiteral("seedTimeMinutes"), o.seedTimeMinutes},
        {QStringLiteral("minSeedsMode"), static_cast<int>(o.minSeedsMode)},
        {QStringLiteral("minSeeds"), o.minSeeds},
        {QStringLiteral("i2pMode"), static_cast<int>(o.i2pMode.value_or(bt::BtI2pMode::Direct))},
        // read only: the form greys "I2P only" while mixed, warns while the router is off
        {QStringLiteral("i2pEnabled"), thePrefs.btI2pMode() != Preferences::kBtI2pOff},
        {QStringLiteral("i2pMixed"), thePrefs.btI2pMixed()},
    };
}

bt::BtLimitMode limitModeOf(qint64 v)
{
    return v == 1 ? bt::BtLimitMode::Unlimited : v == 2 ? bt::BtLimitMode::Custom : bt::BtLimitMode::Global;
}

bt::BtTorrentOptions optionsFromCbor(const QCborMap& m)
{
    bt::BtTorrentOptions o;
    // Never above the global limits (0 = none), if they hold BitTorrent: the IPC and REST
    // paths both end here
    const bool limited = thePrefs.globalLimitBt();
    const auto perTorrent = [&m](const QString& key, uint32 globalKb) {
        const qint64 kb = std::max<qint64>(0, m.value(key).toInteger());
        return static_cast<int>(globalKb > 0 && kb > globalKb ? qint64(globalKb)
                                                              : std::min<qint64>(kb, INT_MAX / 1024));
    };
    o.downloadLimitKb = perTorrent(QStringLiteral("downloadLimitKb"), limited ? thePrefs.maxDownload() : 0);
    o.uploadLimitKb = perTorrent(QStringLiteral("uploadLimitKb"), limited ? thePrefs.maxUpload() : 0);
    o.maxPeers = static_cast<int>(std::max<qint64>(0, m.value(QStringLiteral("maxPeers")).toInteger()));
    o.maxUploads = static_cast<int>(std::clamp<qint64>(m.value(QStringLiteral("maxUploads")).toInteger(), 0, 65535));
    o.ratioMode = limitModeOf(m.value(QStringLiteral("ratioMode")).toInteger());
    o.ratioPercent = static_cast<int>(m.value(QStringLiteral("ratioPercent")).toInteger(100));
    o.seedTimeMode = limitModeOf(m.value(QStringLiteral("seedTimeMode")).toInteger());
    o.seedTimeMinutes = static_cast<int>(m.value(QStringLiteral("seedTimeMinutes")).toInteger(60));
    o.minSeedsMode = limitModeOf(m.value(QStringLiteral("minSeedsMode")).toInteger());
    o.minSeeds = static_cast<int>(std::clamp<qint64>(m.value(QStringLiteral("minSeeds")).toInteger(2), 0, 100000));
    if (const QCborValue v = m.value(QStringLiteral("i2pMode")); v.isInteger())
        o.i2pMode = static_cast<bt::BtI2pMode>(std::clamp<qint64>(v.toInteger(), 0, 2));
    return o;
}

/// @p base with the keys of @p m applied (same clamping as optionsFromCbor).
bt::BtTorrentOptions mergeOptions(const bt::BtTorrentOptions& base, const QCborMap& m)
{
    const bt::BtTorrentOptions sent = optionsFromCbor(m);
    bt::BtTorrentOptions o = base;
    const auto has = [&m](const char* key) { return m.contains(QString::fromLatin1(key)); };
    if (has("downloadLimitKb"))
        o.downloadLimitKb = sent.downloadLimitKb;
    if (has("uploadLimitKb"))
        o.uploadLimitKb = sent.uploadLimitKb;
    if (has("maxPeers"))
        o.maxPeers = sent.maxPeers;
    if (has("maxUploads"))
        o.maxUploads = sent.maxUploads;
    if (has("ratioMode"))
        o.ratioMode = sent.ratioMode;
    if (has("ratioPercent"))
        o.ratioPercent = sent.ratioPercent;
    if (has("seedTimeMode"))
        o.seedTimeMode = sent.seedTimeMode;
    if (has("seedTimeMinutes"))
        o.seedTimeMinutes = sent.seedTimeMinutes;
    if (has("minSeedsMode"))
        o.minSeedsMode = sent.minSeedsMode;
    if (has("minSeeds"))
        o.minSeeds = sent.minSeeds;
    if (sent.i2pMode)
        o.i2pMode = sent.i2pMode;
    return o;
}

QStringList stringsOf(const QCborArray& arr)
{
    QStringList out;
    for (const auto& v : arr)
        out.append(v.toString());
    return out;
}

QCborMap addResultToCbor(const bt::BtAddResult& r)
{
    return QCborMap{
        {QStringLiteral("outcome"), static_cast<int>(r.outcome)},
        {QStringLiteral("id"), r.id},
        {QStringLiteral("message"), r.message},
    };
}

/// Where an add goes: its category (@p category, else auto-category by @p name; 0 = none)
/// and the save path (@p savePath, else the category's own folder; empty = the engine's default)
struct AddPlace {
    int category = 0;
    QString savePath;
    bool ownRoot = true;   ///< no folder picked by the user: never in another torrent's folder
};

AddPlace placeOf(int category, const QString& name, const QString& savePath)
{
    AddPlace out;
    out.category = category > 0 && category < thePrefs.categoryCount() ? category : 0;
    // as an eD2K add: no category picked = the auto-category patterns decide
    if (out.category == 0 && !name.isEmpty())
        out.category = matchAutoCategory(thePrefs.categories(), name);
    out.savePath = savePath;
    out.ownRoot = savePath.isEmpty();
    if (out.savePath.isEmpty() && out.category > 0) {
        // a folder of its own only; none or gone = the BitTorrent download dir
        if (const QString dir = thePrefs.category(out.category).incomingPath; !dir.isEmpty()) {
            if (QDir(dir).exists())
                out.savePath = dir;
            else
                thePrefs.logCategoryFallback(out.category, thePrefs.btDownloadDir().isEmpty() ? thePrefs.incomingDir()
                                                                                            : thePrefs.btDownloadDir(),
                                             name);
        }
    }
    return out;
}

/// The name a .torrent adds under, for the auto-category; empty when unreadable.
QString torrentNameOf(const QByteArray& data)
{
    const auto preview = bt::BtSession::inspectTorrentFile(data);
    return preview ? preview->name : QString();
}

/// A magnet's dn; empty when it has none (the name comes with the metadata).
QString magnetNameOf(const QString& uri)
{
    return QUrlQuery(QUrl(uri)).queryItemValue(QStringLiteral("dn"), QUrl::FullyDecoded);
}

/// An Added result gets its category; a duplicate keeps the one it has.
QCborMap filed(const bt::BtAddResult& added, int category)
{
    if (added.outcome == bt::BtAddOutcome::Added && !added.id.isEmpty())
        (void)s_session->setCategory(added.id, category);
    return addResultToCbor(added);
}

/// AddTorrentFile / AddMagnet field 6: category index; absent or null = none picked.
int categoryOf(const IpcMessage& msg)
{
    const QCborValue v = msg.field(6);
    return v.isInteger() ? int(v.toInteger()) : 0;
}

QCborMap detailsToCbor(const QString& id, bool withPieces)
{
    QCborArray files;
    for (const auto& f : withPieces ? s_session->filesWithPieces(id) : s_session->files(id)) {
        QCborMap m{
            {QStringLiteral("index"), f.index},
            {QStringLiteral("path"), f.path},
            {QStringLiteral("size"), f.size},
            {QStringLiteral("done"), f.done},
            {QStringLiteral("priority"), f.priority},
            {QStringLiteral("pad"), f.pad},
            {QStringLiteral("availability"), f.availability},
            {QStringLiteral("lacking"), f.lacking},
        };
        if (!f.pieceMap.isEmpty())
            m.insert(QStringLiteral("pieceMap"), f.pieceMap);
        if (!f.lackMap.isEmpty())
            m.insert(QStringLiteral("lackMap"), f.lackMap);
        files.append(m);
    }
    QCborArray peers;
    for (const auto& p : s_session->peers(id))
        peers.append(QCborMap{
            {QStringLiteral("address"), p.address},
            {QStringLiteral("client"), p.client},
            {QStringLiteral("progress"), p.progress},
            {QStringLiteral("rateDown"), p.rateDown},
            {QStringLiteral("rateUp"), p.rateUp},
            {QStringLiteral("downloaded"), p.downloaded},
            {QStringLiteral("uploaded"), p.uploaded},
            {QStringLiteral("seed"), p.seed},
            {QStringLiteral("encrypted"), p.encrypted},
            {QStringLiteral("utp"), p.utp},
            {QStringLiteral("source"), p.source},
            {QStringLiteral("flags"), p.flags},
            {QStringLiteral("i2p"), p.i2p},
            {QStringLiteral("cc"), peerCountry(splitPeerAddress(p.address, p.i2p).first)},
        });
    QCborArray trackers;
    for (const auto& t : s_session->trackers(id))
        trackers.append(QCborMap{
            {QStringLiteral("url"), t.url},
            {QStringLiteral("tier"), t.tier},
            {QStringLiteral("working"), t.working},
            {QStringLiteral("message"), t.message},
            {QStringLiteral("seeds"), t.seeds},
            {QStringLiteral("peers"), t.peers},
            {QStringLiteral("downloaded"), t.downloaded},
            {QStringLiteral("nextAnnounce"), t.nextAnnounce},
            {QStringLiteral("updating"), t.updating},
            {QStringLiteral("fails"), t.fails},
            {QStringLiteral("hasError"), t.hasError},
            {QStringLiteral("cc"), trackerCountry(t.url)},
        });
    QCborMap out{
        {QStringLiteral("files"), files},
        {QStringLiteral("peers"), peers},
        // joined with ed3k: its ed3k sources (Ed3kUploadsBridge::jobSources rows)
        {QStringLiteral("ed3kPeers"), Ed3kUploadsBridge::jobSources(QStringLiteral("torrent"), id)},
        // #320: its files' candidate files as peers
        {QStringLiteral("candidates"), Ed3kBridge::torrentCandidateSources(id)},
        {QStringLiteral("trackers"), trackers},
        {QStringLiteral("availabilityMap"), s_session->availabilityMap(id)},
    };
    if (const auto o = s_session->options(id))
        out.insert(QStringLiteral("options"), optionsToCbor(*o));
    return out;
}

/// the request switch; handleRequest() guards it against exceptions
void dispatchRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply);

/// Upload Time of the uploading peers ("bt:<id>|<address>"): {started, last seen} in ms
std::map<QString, std::pair<qint64, qint64>> s_upSince;
/// a peer missing from the list this long: its upload ended
constexpr qint64 kUpSinceKeepMs = 30'000;

/// GetUploads "upStatus" of peer @p p: the pieces it has; empty: no bitfield, no metadata
QCborMap peerPieceBar(const bt::BtTorrentRow& t, const bt::BtPeerRow& p, qint64 size)
{
    if (t.pieces <= 0 || t.pieceLength <= 0 || size <= 0)
        return {};
    QByteArray have = p.have;
    if (have.isEmpty() && p.seed)   // have_all, no bitfield sent
        have = QByteArray((t.pieces + 7) / 8, '\xff');
    if (have.isEmpty())
        return {};
    return QCborMap{
        {QStringLiteral("fileSize"), size},
        {QStringLiteral("partSize"), t.pieceLength},
        {QStringLiteral("parts"), have},
    };
}

/// GetUploads/GetDownloadClients row of peer @p p of torrent @p id (network "bt")
QCborMap peerClientRow(const QString& id, const bt::BtPeerRow& p)
{
    // an I2P peer has no address to show
    const auto [host, port] = splitPeerAddress(p.address, p.i2p);
    const QString name = p.i2p ? QString(p.address.left(16) + QStringLiteral("….i2p")) : p.address;
    return QCborMap{
        {QStringLiteral("network"), QStringLiteral("bt")},
        {QStringLiteral("userName"), name},
        // the details key of the row: one per peer and torrent
        {QStringLiteral("userHash"), QString(QStringLiteral("bt:") + id + u'|' + p.address)},
        {QStringLiteral("software"), p.client},
        {QStringLiteral("softwareId"), -1},
        {QStringLiteral("datarate"), p.rateDown},
        {QStringLiteral("upDatarate"), p.rateUp},
        {QStringLiteral("sessionDown"), p.downloaded},
        {QStringLiteral("transferredDown"), p.downloaded},
        {QStringLiteral("sessionUp"), p.uploaded},
        {QStringLiteral("transferredUp"), p.uploaded},
        {QStringLiteral("addr"), host},
        {QStringLiteral("port"), port},
        {QStringLiteral("cc"), peerCountry(host)},
        {QStringLiteral("netSource"), p.source},
        {QStringLiteral("isConnected"), true},
        {QStringLiteral("noViewSharedFiles"), true},
    };
}

#endif // EMULE_HAVE_BITTORRENT

} // namespace

void setSession(bt::BtSession* session)
{
    s_session = session;
#ifdef EMULE_HAVE_BITTORRENT
    if (!session)
        return;
    history().load(QDir(thePrefs.configDir()).filePath(QStringLiteral("BT/history.met")));
    QObject::connect(session, &bt::BtSession::torrentLeft, session, [](const QString& id, bool complete) {
        history().add(id, complete);   // prefs gated there
        if (const QString release = metaReleaseOf(id); !release.isEmpty())
            history().add(releaseKey(release), complete);
        history().save();
    });
#endif
}

int knownTypeOf([[maybe_unused]] const QString& id)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (s_session && s_session->torrent(id))
        return 2;   // SearchFile::KnownType::Downloading
    if (const auto state = history().of(id))
        return *state == DownloadHistory::State::Downloaded ? 3 : 4;   // Downloaded / Cancelled
#endif
    return 0;
}

QSet<QString> liveMetaReleases()
{
    QSet<QString> releases;
#ifdef EMULE_HAVE_BITTORRENT
    if (s_session)
        s_session->forEachTorrent([&releases](const bt::BtTorrentRow& row) {
            if (const QString release = metaReleaseOf(row.id); !release.isEmpty())
                releases.insert(release);
        });
#endif
    return releases;
}

int removedMetaReleaseKnownType([[maybe_unused]] const QString& release)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (const auto state = history().of(releaseKey(release)))
        return *state == DownloadHistory::State::Downloaded ? 3 : 4;
#endif
    return 0;
}

bt::BtSession* session()
{
    return s_session;
}

QCborMap aliasOf(const QString& id)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session)
        return {};
    const auto t = s_session->torrent(id);
    if (!t)
        return {};
    const QString hash = !t->hashV1.isEmpty() ? QStringLiteral("btih:") + t->hashV1 : QStringLiteral("btmh:") + t->hashV2;
    return QCborMap{{QStringLiteral("network"), QStringLiteral("torrent")},
                    {QStringLiteral("name"), t->name},
                    {QStringLiteral("id"), hash}};
#else
    (void)id;
    return {};
#endif
}

void appendDownloading(QCborArray& out, const QString& id)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session)
        return;
    const auto t = s_session->torrent(id);
    // idle: no peer list asked of the network thread
    if (!t || t->paused || t->rateDown <= 0)
        return;
    for (const auto& p : s_session->peers(id))
        if (p.rateDown > 0) {
            QCborMap m = peerClientRow(id, p);
            m.insert(QStringLiteral("reqFileName"), t->name);
            m.insert(QStringLiteral("downloadState"), QStringLiteral("Downloading"));
            m.insert(QStringLiteral("sourceFrom"), -1);
            out.append(m);
        }
#else
    (void)out;
    (void)id;
#endif
}

void appendUploading(QCborArray& out, const QString& id)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session)
        return;
    const auto t = s_session->torrent(id);
    if (!t || t->paused)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // ended uploads: the next one of the same peer starts its Upload Time again
    for (auto it = s_upSince.begin(); it != s_upSince.end();)
        it = now - it->second.second > kUpSinceKeepMs ? s_upSince.erase(it) : std::next(it);
    if (t->rateUp <= 0)
        return;   // idle: no peer list asked of the network thread
    // the whole torrent as the file; the bar in pieces
    const qint64 size = t->totalSize > 0 ? t->totalSize : t->size;
    for (const auto& p : s_session->peers(id))
        if (p.rateUp > 0) {
            QCborMap m = peerClientRow(id, p);
            m.insert(QStringLiteral("uploadState"), QStringLiteral("Transferring"));
            m.insert(QStringLiteral("uploadFileName"), t->name);
            m.insert(QStringLiteral("uploadFileSize"), size);
            // this connection's bytes: what libtorrent counts per peer
            m.insert(QStringLiteral("uploadedTotal"), p.uploaded);
            m.insert(QStringLiteral("downloadedTotal"), p.downloaded);
            // Ratio / Session Ratio: the torrent's bytes sent to anyone
            m.insert(QStringLiteral("uploadFileAllTimeTransferred"), t->uploaded);
            m.insert(QStringLiteral("uploadFileTransferred"), t->sessionUploaded);
            auto& since = s_upSince[m.value(QStringLiteral("userHash")).toString()];
            if (since.first == 0)
                since.first = now;
            since.second = now;
            m.insert(QStringLiteral("uploadStartDelay"), now - since.first);
            if (const QCborMap bar = peerPieceBar(*t, p, size); !bar.isEmpty()) {
                m.insert(QStringLiteral("upPartCount"), t->pieces);
                m.insert(QStringLiteral("upStatus"), bar);
            }
            out.append(m);
        }
#else
    (void)out;
    (void)id;
#endif
}

#ifdef EMULE_HAVE_BITTORRENT
using bt::isComplete;
#endif

std::optional<SingleTransfer::Job> transferJob([[maybe_unused]] const QString& id)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session)
        return std::nullopt;
    const auto t = s_session->torrent(id);
    if (!t)
        return std::nullopt;
    using S = SingleTransfer::RowState;
    SingleTransfer::Job j;
    j.name = t->name;
    j.size = t->size;
    j.done = t->done;
    j.rate = t->paused ? 0 : t->rateDown;
    // the rate is an average: it outlasts the last peer by a moment
    j.sources = std::max(t->peers, j.rate > 0 ? 1 : 0);
    j.transferring = j.rate > 0 ? j.sources : 0;
    j.path = t->name.isEmpty() ? t->savePath : QDir(t->savePath).filePath(t->name);
    j.addedOn = t->addedAt;
    j.error = t->error;
    j.link = t->hashV1;
    j.category = t->category;
    if (t->state == bt::BtState::Error)
        j.state = S::Error;
    else if (isComplete(*t))
        j.state = S::Complete;
    else if (t->paused || t->state == bt::BtState::Paused)
        j.state = S::Paused;
    else if (t->state == bt::BtState::CheckingFiles || t->state == bt::BtState::CheckingResume
             || t->state == bt::BtState::Moving)
        j.state = S::Checking;
    return j;
#else
    return std::nullopt;
#endif
}

void addProgress([[maybe_unused]] DownloadProgress::Totals& totals)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session || !s_session->isRunning())
        return;
    // transferJob()'s states; a check reads 0 done: left out
    s_session->forEachTorrent([&totals](const bt::BtTorrentRow& t) {
        using B = bt::BtState;
        const bool error = t.state == B::Error;
        if (!error
            && (isComplete(t) || t.paused || t.state == B::Paused || t.state == B::CheckingFiles
                || t.state == B::CheckingResume || t.state == B::Moving))
            return;
        const qint64 size = std::max<qint64>(0, t.size);
        totals.size += size;
        totals.done += std::clamp<qint64>(t.done, 0, size);
        if (!t.paused && t.rateDown > 0)
            totals.transferring += std::max(t.peers, 1);
        if (error)
            ++totals.errors;
    });
#endif
}

bool transferControl([[maybe_unused]] const QString& id, [[maybe_unused]] int action, [[maybe_unused]] qint64 value)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session)
        return false;
    const auto t = s_session->torrent(id);
    if (!t)
        return false;
    switch (action) {
    case 0: return s_session->pause(id);
    case 1: return s_session->resume(id);
    // cancel as eD2K's: an unfinished download's data goes, a finished one's stays (7: goes)
    case 2: return s_session->remove(id, !isComplete(*t));
    case 7: return s_session->remove(id, true);
    case 4: return value >= 0 && value < thePrefs.categoryCount() && s_session->setCategory(id, int(value));
    default: return false;   // no priority for a torrent
    }
#else
    return false;
#endif
}

QStringList jobIds([[maybe_unused]] bool downloadingOnly)
{
    QStringList out;
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session || !s_session->isRunning())
        return out;
    for (const bt::BtTorrentRow& t : s_session->torrents())
        // checking reads progress 0: a complete torrent being checked is no download
        if (!downloadingOnly || (t.hasMetadata && !t.paused && t.state == bt::BtState::Downloading && !isComplete(t)))
            out << t.id;
#endif
    return out;
}

bool running()
{
#ifdef EMULE_HAVE_BITTORRENT
    return s_session && s_session->isRunning();
#else
    return false;
#endif
}

QString moveTo([[maybe_unused]] const QString& id, [[maybe_unused]] const QString& dir)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session)
        return QStringLiteral("BitTorrent is off");
    const QString target = QDir::cleanPath(QDir::fromNativeSeparators(dir));
    if (target.isEmpty() || QDir::isRelativePath(target))
        return QStringLiteral("not an absolute folder");
    return s_session->moveStorage(id, target) ? QString() : QStringLiteral("no such torrent or folder, or its files are being renamed");
#else
    return QStringLiteral("BitTorrent is off");
#endif
}

void fileDeleted([[maybe_unused]] const QString& path)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session || !s_session->isRunning())
        return;
    for (const QString& id : s_session->skipDeletedFile(path)) {
        if (!thePrefs.btRemoveEmptiedTorrent())
            continue;
        const auto row = s_session->torrent(id);
        logInfo(QStringLiteral("BitTorrent: last file of \"%1\" deleted, torrent removed")
                    .arg(row ? row->name : id));
        s_session->remove(id, false);
    }
#endif
}

UsenetStreamSource streamFrom([[maybe_unused]] const QString& id, [[maybe_unused]] int fileIndex,
                              [[maybe_unused]] qint64 offset, [[maybe_unused]] bool fetch)
{
    UsenetStreamSource src;
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session || offset < 0)
        return src;
    const auto span = s_session->streamFrom(id, fileIndex, offset, fetch);
    if (!span)
        return src;
    // had bytes (running or complete), file moved or deleted: 404, the GUI tells it.
    // Asked at each poll of a player: never wait for a slow drive here
    if (span->hasBytes && !cachedFileExists(span->path))
        return src;
    src.found = true;
    src.fileName = span->name;
    src.totalSize = span->size;
    src.complete = span->complete;
    src.availableEnd = span->availableEnd;
    src.pieces = {{span->path, 0, 0, span->size}};
    if (span->skipped)
        src.notSeekableReason = QCoreApplication::translate("BtBridge", "This file is not selected for download.");
#endif
    return src;
}

std::optional<ArchiveSource> archiveSource([[maybe_unused]] const QString& id, [[maybe_unused]] int fileIndex,
                                           [[maybe_unused]] bool fetch)
{
#ifdef EMULE_HAVE_BITTORRENT
    const auto p = s_session ? s_session->filePreview(id, fileIndex, fetch) : std::nullopt;
    if (!p)
        return std::nullopt;
    ArchiveSource s;
    s.index = p->index;
    s.name = p->name;
    s.size = p->size;
    s.complete = p->complete;
    s.skipped = p->skipped;
    ArchiveVolume file{p->path, p->size, {}};
    qint64 missing = 0;
    for (const auto& [from, to] : p->gaps) {
        file.gapPairs << from << to;
        missing += to - from + 1;
    }
    s.canRecover = !p->complete && !p->skipped && missing < p->size;
    s.volumes = {file};
    return s;
#else
    return std::nullopt;
#endif
}

void setI2pRouter(I2pRouter* router)
{
    s_router = router;
}

void remapCategories(const QHash<uint32, uint32>& oldToNew)
{
#ifdef EMULE_HAVE_BITTORRENT
    // by value: kept while the engine still reads its files
    const auto remap = [oldToNew](int category) { return remapCategoryIndex(category, oldToNew); };
    // a stopped engine reads the file again at its next start
    if (s_session && s_session->isRunning())
        s_session->remapCategories(remap);
    else
        bt::BtSession::remapCategoriesOnDisk(thePrefs.btStateDir(), remap);
#else
    Q_UNUSED(oldToNew)
#endif
}

bool available()
{
#ifdef EMULE_HAVE_BITTORRENT
    return true;
#else
    return false;
#endif
}

quint16 listenPort()
{
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session)
        return 0;
    const bt::BtStatus st = s_session->status();
    return st.running && st.listening ? st.listenPort : quint16(0);
#else
    return 0;
#endif
}

QCborArray listenSockets()
{
    QCborArray out;
#ifdef EMULE_HAVE_BITTORRENT
    if (s_session)
        for (const bt::BtListenEndpoint& e : s_session->listenSockets())
            out.append(PortTestApi::listener(QHostAddress(e.address), e.port, e.tcp));
#endif
    return out;
}

bool setConnected(bool on, bool own)
{
    s_ownDisconnect = !on && (own || s_ownDisconnect);
    return std::exchange(s_connected, on) != on;
}

bool resumeConnected()
{
    return !s_ownDisconnect && setConnected(true);
}

bool isBtRequest(IpcMsgType type)
{
    const int t = static_cast<int>(type);
    return t >= 800 && t <= 899;
}

bool handleRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    if (!isBtRequest(msg.type()))
        return false;
    // the torrent creator needs no running engine
    if (BtCreateBridge::handleRequest(msg, reply))
        return true;
#ifndef EMULE_HAVE_BITTORRENT
    reply(unavailable(msg));
    return true;
#else
    const int seq = msg.seqId();
    if (msg.type() == IpcMsgType::GetBtStatus) {
        reply(IpcMessage::makeResult(seq, true, statusToCbor()));
        return true;
    }
    if (msg.type() == IpcMsgType::GetBtStats) {
        reply(IpcMessage::makeResult(seq, true, statsToCbor()));
        return true;
    }
    if (msg.type() == IpcMsgType::GetTorrentKnownTypes) {
        // history works with the engine off too
        QCborArray types;
        for (const QCborValue& v : msg.fieldArray(0)) {
            const QString id = bt::BtSession::idOf(v.isByteArray() ? v.toByteArray() : v.toString().toUtf8());
            const int t = id.isEmpty() ? 0 : knownTypeOf(id);
            types.append(t != 0 ? t : 5);   // 5: SearchFile::KnownType::Unknown
        }
        reply(IpcMessage::makeResult(seq, true, types));
        return true;
    }
    if (msg.type() == IpcMsgType::InspectTorrentFile) {
        // a parse only, no engine needed
        QString error;
        const QCborMap info = inspectTorrent(msg.field(0).toByteArray(), error);
        reply(info.isEmpty() ? IpcMessage::makeResult(seq, false, QCborValue(error))
                             : IpcMessage::makeResult(seq, true, info));
        return true;
    }
    if (!s_session || !s_session->isRunning()) {
        // the list is empty, not an error, while BitTorrent is off
        if (msg.type() == IpcMsgType::GetTorrents)
            reply(IpcMessage::makeResult(seq, true, QCborArray{}));
        else
            reply(unavailable(msg));
        return true;
    }
    // libtorrent throws on a handle that went stale between check and call: one
    // failed request, not a core taken down by std::terminate (report 46)
    try {
        dispatchRequest(msg, reply);
    } catch (const std::exception& e) {
        logWarning(QStringLiteral("BitTorrent request %1 failed: %2")
                       .arg(static_cast<int>(msg.type()))
                       .arg(QString::fromLocal8Bit(e.what())));
        reply(IpcMessage::makeError(seq, 500, QString::fromLocal8Bit(e.what())));
    }
    return true;
#endif
}

QCborMap rowToCbor(const QString& id)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (s_session)
        if (auto row = s_session->torrent(id))
            return toCbor(*row);
#else
    Q_UNUSED(id);
#endif
    return {};
}

std::optional<QCborMap> changesToCbor(RowDelta<QString>& delta, uint64 since, qint64 nowMs)
{
    QCborArray rows;
#ifdef EMULE_HAVE_BITTORRENT
    QList<bt::BtTorrentRow> torrents;
    try {   // see handleRequest
        if (running())
            torrents = s_session->torrents();
    } catch (const std::exception& e) {
        logWarning(QStringLiteral("BitTorrent list failed: %1").arg(QString::fromLocal8Bit(e.what())));
        return std::nullopt;
    }
    delta.begin(since, nowMs);
    for (const auto& r : std::as_const(torrents))
        if (delta.wants(r.id, stampOf(r)))
            rows.append(toCbor(r));
#else
    delta.begin(since, nowMs);
#endif
    return delta.end(rows);
}

QCborMap statsToCbor()
{
    const Statistics* stats = theApp.statistics;
    QCborMap out;
    out.insert(QStringLiteral("session"), countersToCbor(stats ? stats->btSession() : BtCounters{}));
    out.insert(QStringLiteral("cumulative"),
               countersToCbor(stats ? stats->cumulativeBt() : thePrefs.cumBt()));

    QCborMap current;
    qint64 rateDown = 0, rateUp = 0, peers = 0;
    qint64 totalBytes = 0, doneBytes = 0;
    int downloading = 0, seeding = 0, paused = 0, checking = 0, queued = 0, error = 0;
    int count = 0;
    bool running = false;
    int dhtNodes = 0;
#ifdef EMULE_HAVE_BITTORRENT
    if (s_session && s_session->isRunning()) {
        running = true;
        dhtNodes = s_session->status().dhtNodes;
        for (const bt::BtTorrentRow& r : s_session->torrents()) {
            ++count;
            rateDown += r.rateDown;
            rateUp += r.rateUp;
            peers += r.peers;
            totalBytes += r.size;
            doneBytes += r.done;
            using S = bt::BtState;
            if (r.paused || r.state == S::Paused)
                ++paused;
            else if (r.state == S::Error)
                ++error;
            else if (r.state == S::CheckingFiles || r.state == S::CheckingResume)
                ++checking;
            else if (r.state == S::Queued)
                ++queued;
            else if (r.state == S::Downloading || r.state == S::DownloadingMetadata)
                ++downloading;
            else if (r.state == S::Seeding || r.state == S::Finished)
                ++seeding;
        }
    }
#endif
    const auto* coordinator = BandwidthCoordinator::instance();
    current.insert(QStringLiteral("running"), running);
    current.insert(QStringLiteral("downRate"), rateDown);
    current.insert(QStringLiteral("upRate"), rateUp);
    current.insert(QStringLiteral("downLimitKb"), coordinator ? coordinator->snapshot().btDownKb : qint64(0));
    current.insert(QStringLiteral("upLimitKb"), coordinator ? coordinator->snapshot().btUpKb : qint64(0));
    current.insert(QStringLiteral("peers"), peers);
    current.insert(QStringLiteral("dhtNodes"), dhtNodes);
    current.insert(QStringLiteral("torrents"), QCborMap{
        {QStringLiteral("count"),       count},
        {QStringLiteral("downloading"), downloading},
        {QStringLiteral("seeding"),     seeding},
        {QStringLiteral("paused"),      paused},
        {QStringLiteral("checking"),    checking},
        {QStringLiteral("queued"),      queued},
        {QStringLiteral("error"),       error},
        {QStringLiteral("totalBytes"),  totalBytes},
        {QStringLiteral("doneBytes"),   doneBytes},
        {QStringLiteral("leftBytes"),   std::max<qint64>(0, totalBytes - doneBytes)},
    });
    out.insert(QStringLiteral("current"), current);
    return out;
}

EngineRates ratesKb()
{
#ifdef EMULE_HAVE_BITTORRENT
    if (s_session && s_session->isRunning()) {
        const bt::BtStatus st = s_session->status();
        return {static_cast<float>(st.rateDown) / 1024.0f, static_cast<float>(st.rateUp) / 1024.0f};
    }
#endif
    return {};
}

void insertRates(QCborMap& stats)
{
    const EngineRates r = ratesKb();
    stats.insert(QStringLiteral("rateDownBt"), static_cast<double>(r.down));
    stats.insert(QStringLiteral("rateUpBt"), static_cast<double>(r.up));
}

QCborMap statusToCbor()
{
    QCborMap out{{QStringLiteral("available"), available()}, {QStringLiteral("running"), false}};
#ifdef EMULE_HAVE_BITTORRENT
    if (!s_session)
        return out;
    const bt::BtStatus s = s_session->status();
    out.insert(QStringLiteral("running"), s.running);
    out.insert(QStringLiteral("listenPort"), s.listenPort);
    out.insert(QStringLiteral("listening"), s.listening);
    out.insert(QStringLiteral("dhtNodes"), s.dhtNodes);
    out.insert(QStringLiteral("dhtNodesV4"), s.dhtNodesV4);
    out.insert(QStringLiteral("dhtNodesV6"), s.dhtNodesV6);
    out.insert(QStringLiteral("torrents"), s.torrents);
    out.insert(QStringLiteral("rateDown"), s.rateDown);
    out.insert(QStringLiteral("rateUp"), s.rateUp);
    out.insert(QStringLiteral("i2pEnabled"), s.i2pEnabled);
    out.insert(QStringLiteral("i2pSam"), s.i2pSam);
    out.insert(QStringLiteral("i2pError"), s.i2pError);
    out.insert(QStringLiteral("i2pSamHost"), s.i2pSamHost);
    out.insert(QStringLiteral("i2pSamPort"), s.i2pSamPort);
    out.insert(QStringLiteral("i2pMixed"), s.i2pMixed);
    out.insert(QStringLiteral("i2pTunnelLength"), s.i2pTunnelLength);
    out.insert(QStringLiteral("i2pTunnelQuantity"), s.i2pTunnelQuantity);
    out.insert(QStringLiteral("i2pTorrents"), s.i2pTorrents);
    out.insert(QStringLiteral("i2pPeers"), s.i2pPeers);
    out.insert(QStringLiteral("externalIPv4"), s.externalIPv4);
    out.insert(QStringLiteral("externalIPv6"), s.externalIPv6);
#endif
    out.insert(QStringLiteral("enabled"), thePrefs.btEnabled());
    out.insert(QStringLiteral("connected"), s_connected);
    // I2P mode (Preferences::kBtI2p*) and the bundled router's own settings
    out.insert(QStringLiteral("i2pMode"), thePrefs.btI2pMode());
    out.insert(QStringLiteral("i2pRouterPort"), thePrefs.btI2pRouterPort());
    out.insert(QStringLiteral("i2pShare"), thePrefs.btI2pShare());
    // the bundled router, also while the engine is off
    out.insert(QStringLiteral("i2pBundled"), s_router && s_router->available());
    out.insert(QStringLiteral("i2pRouter"), s_router ? static_cast<int>(s_router->state()) : 0);
    out.insert(QStringLiteral("i2pRouterError"), s_router ? s_router->lastError() : QString());
    out.insert(QStringLiteral("i2pRouterProgress"), s_router ? s_router->downloadProgress() : 0);
    return out;
}

QCborMap addTorrentData(const QByteArray& data, bool paused, const QList<int>& wantedFiles, int category)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (s_session && s_session->isRunning()) {
        const AddPlace place = placeOf(category, torrentNameOf(data), {});
        return filed(s_session->addTorrentFile(data, place.savePath, paused, std::nullopt, std::nullopt, wantedFiles, place.ownRoot),
                     place.category);
    }
#else
    Q_UNUSED(data)
    Q_UNUSED(paused)
    Q_UNUSED(wantedFiles)
    Q_UNUSED(category)
#endif
    return QCborMap{{QStringLiteral("outcome"), 3},   // BtAddOutcome::NotRunning
                    {QStringLiteral("message"), QStringLiteral("The BitTorrent engine is not running.")}};
}

QCborMap addMagnetUri(const QString& uri, bool paused, int category)
{
#ifdef EMULE_HAVE_BITTORRENT
    if (s_session && s_session->isRunning()) {
        const AddPlace place = placeOf(category, magnetNameOf(uri), {});
        return filed(s_session->addMagnet(uri, place.savePath, paused, std::nullopt, std::nullopt, place.ownRoot), place.category);
    }
#else
    Q_UNUSED(uri)
    Q_UNUSED(paused)
    Q_UNUSED(category)
#endif
    return QCborMap{{QStringLiteral("outcome"), 3},   // BtAddOutcome::NotRunning
                    {QStringLiteral("message"), QStringLiteral("The BitTorrent engine is not running.")}};
}

QCborMap inspectTorrent(const QByteArray& data, QString& error)
{
#ifdef EMULE_HAVE_BITTORRENT
    const auto preview = bt::BtSession::inspectTorrentFile(data);
    if (!preview) {
        error = preview.error();
        return {};
    }
    QCborArray files;
    for (const auto& f : preview->files)
        files.append(QCborMap{
            {QStringLiteral("index"), f.index},
            {QStringLiteral("path"), f.path},
            {QStringLiteral("size"), f.size},
            {QStringLiteral("pad"), f.pad},
        });
    QCborArray trackers;
    for (const auto& t : preview->trackers)
        trackers.append(QCborMap{{QStringLiteral("url"), t.url}, {QStringLiteral("tier"), t.tier}});
    QCborArray webSeeds;
    for (const auto& url : preview->webSeeds)
        webSeeds.append(url);
    return QCborMap{
        {QStringLiteral("id"), preview->id},
        {QStringLiteral("name"), preview->name},
        {QStringLiteral("infoHashV1"), preview->hashV1},
        {QStringLiteral("infoHashV2"), preview->hashV2},
        {QStringLiteral("totalSize"), preview->totalSize},
        {QStringLiteral("pieceLength"), preview->pieceLength},
        {QStringLiteral("pieceCount"), preview->pieces},
        {QStringLiteral("private"), preview->isPrivate},
        {QStringLiteral("comment"), preview->comment},
        {QStringLiteral("creator"), preview->creator},
        {QStringLiteral("creationDate"), preview->createdAt},
        {QStringLiteral("files"), files},
        {QStringLiteral("trackers"), trackers},
        {QStringLiteral("webSeeds"), webSeeds},
    };
#else
    Q_UNUSED(data)
    error = QStringLiteral("BitTorrent is not built into this daemon.");
    return {};
#endif
}

std::size_t ipFilterBytes()
{
#ifdef EMULE_HAVE_BITTORRENT
    return s_session ? s_session->ipFilterBytes() : 0;
#else
    return 0;
#endif
}

std::size_t torrentCount()
{
    std::size_t n = 0;
#ifdef EMULE_HAVE_BITTORRENT
    if (s_session)
        s_session->forEachTorrent([&n](const bt::BtTorrentRow&) { ++n; });
#endif
    return n;
}

void applyIpFilter(bool onlyIfLevelChanged)
{
#ifdef EMULE_HAVE_BITTORRENT
    static std::optional<qint64> appliedLevel;
    if (!s_session || !theApp.ipFilter)
        return;
    const uint32 level = thePrefs.ipFilterLevel();
    const bool on = thePrefs.ipFilterEnabled();
    // -1: switched off, empty filter
    const qint64 key = on ? qint64(level) : -1;
    if (onlyIfLevelChanged && appliedLevel == key)
        return;
    appliedLevel = key;
    // already merged into disjoint segments, strictest level per segment
    std::vector<bt::BtIpRange4> v4;
    std::vector<bt::BtIpRange6> v6;
    if (on) {
        for (const IPFilterEntry& e : theApp.ipFilter->entries())
            if (e.level < level)
                v4.push_back({e.start, e.end});
        for (const IPFilterEntry6& e : theApp.ipFilter->entries6())
            if (e.level < level)
                v6.push_back({e.start, e.end});
    }
    s_session->setIpFilter(v4, v6);
#else
    Q_UNUSED(onlyIfLevelChanged)
#endif
}

#ifdef EMULE_HAVE_BITTORRENT
bt::BtSettings settingsFromPrefs()
{
    bt::BtSettings s;
    s.listenPort = thePrefs.btListenPort();
    applyBindSelection(s);
    // internet down (ConnectionChecker): pause the session like a lost interface
    if (theApp.connectionOffline)
        s.networkBlocked = true;
    s.downloadDir = thePrefs.btDownloadDir().isEmpty() ? thePrefs.incomingDir() : thePrefs.btDownloadDir();
    s.stateDir = thePrefs.btStateDir();
    s.maxDownloadKb = thePrefs.btMaxDownloadKb();
    s.maxUploadKb = thePrefs.btMaxUploadKb();
    s.dht = thePrefs.btDht() && s_connected;
    s.holdTrackers = !s_connected;
    s.dhtNodesMaxAgeDays = thePrefs.btDhtNodesMaxAgeDays();
    s.lsd = thePrefs.btLsd();
    s.lsdWhenBound = thePrefs.btLsdWhenBound();
    s.pex = thePrefs.btPex();
    s.announceToAll = thePrefs.btAnnounceToAll();
    s.encryption = thePrefs.btEncryption();
    s.maxActiveDownloads = thePrefs.btMaxActiveDownloads();
    s.maxActiveSeeds = thePrefs.btMaxActiveSeeds();
    s.maxConnections = thePrefs.btMaxConnections();
    s.maxConnectionsPerTorrent = thePrefs.btMaxConnectionsPerTorrent();
    s.maxUploads = thePrefs.btMaxUploads();
    s.maxUploadsPerTorrent = thePrefs.btMaxUploadsPerTorrent();
    s.seedChokingAlgorithm = thePrefs.btSeedChokingAlgorithm();
    s.mixedModeAlgorithm = thePrefs.btMixedModeAlgorithm();
    s.stopTrackerTimeoutSecs = thePrefs.btStopTrackerTimeoutSecs();
    s.antiLeech = thePrefs.btAntiLeech();
    s.banLeecherClients = thePrefs.btBanLeecherClients();
    s.antiLeechSkipPrivate = thePrefs.btAntiLeechSkipPrivate();
    s.seedRatioPercent = thePrefs.btSeedRatioPercent();
    s.seedTimeLimitMinutes = thePrefs.btSeedTimeLimitMinutes();
    s.seedMinSeeds = thePrefs.btSeedMinSeeds();
    s.stopAfterMetadata = thePrefs.btStopAfterMetadata();
    s.userAgent = QStringLiteral("eMuleQt/") + kAppVersion;
    s.versionMajor = EMULE_VERSION_MAJOR;
    s.versionMinor = EMULE_VERSION_MINOR;
    s.versionRevision = EMULE_VERSION_PATCH;

    // the Proxy page covers BitTorrent too (report 34)
    if (const ProxySettings p = thePrefs.proxySettings(); p.useProxy && !p.host.isEmpty()) {
        using K = bt::BtSettings::ProxyKind;
        switch (p.type) {
        case PROXYTYPE_SOCKS4:
        case PROXYTYPE_SOCKS4A:
            s.proxyKind = K::Socks4;
            break;
        case PROXYTYPE_SOCKS5:
            s.proxyKind = K::Socks5;
            break;
        case PROXYTYPE_HTTP10:
        case PROXYTYPE_HTTP11:
            s.proxyKind = K::Http;
            break;
        default:
            break;
        }
        s.proxyHost = p.host;
        s.proxyPort = p.port;
        if (p.enablePassword) {
            s.proxyUser = p.user;
            s.proxyPassword = p.password;
        }
    }

    const int mode = thePrefs.btI2pMode();
    s.i2pEnabled = mode != Preferences::kBtI2pOff;
    if (mode == Preferences::kBtI2pExternal) {
        s.i2pSamHost = thePrefs.btI2pHost();
        s.i2pSamPort = thePrefs.btI2pPort();
    } else if (mode == Preferences::kBtI2pBundled && s_router && s_router->samOpen()) {
        // SAM only once it answers: else libtorrent logs a failed open per retry. Its
        // session waits for tunnels itself
        s.i2pSamHost = QStringLiteral("127.0.0.1");
        s.i2pSamPort = s_router->samPort();
    }
    s.i2pMixed = thePrefs.btI2pMixed();
    s.i2pOnlyNew = thePrefs.btI2pOnlyNew();
    s.i2pTunnelLength = thePrefs.btI2pTunnelLength();
    s.i2pTunnelQuantity = thePrefs.btI2pTunnelQuantity();
    s.i2pTrackers = thePrefs.btI2pTrackers();
    s.defaultTrackers = thePrefs.btDefaultTrackers();
    s.peerConnectLog = thePrefs.btVerboseLog() && thePrefs.btPeerConnectLog();
    s.previewPiecesFirst = thePrefs.previewPrio();
    return s;
}

bool wantsI2pRouter(const bt::BtSettings& s, bool enginesHeld)
{
    return thePrefs.btI2pMode() == Preferences::kBtI2pBundled && thePrefs.btEnabled() && !enginesHeld
           && !s.networkBlocked;
}
#endif

#ifdef EMULE_HAVE_BITTORRENT
namespace {

void dispatchRequest(const IpcMessage& msg, const std::function<void(const IpcMessage&)>& reply)
{
    const int seq = msg.seqId();
    const QString id = msg.fieldString(0);
    auto boolResult = [&](bool ok) {
        reply(ok ? IpcMessage::makeResult(seq, true, true) : IpcMessage::makeError(seq, 404, QStringLiteral("Torrent not found")));
    };
    switch (msg.type()) {
    case IpcMsgType::GetTorrents: {
        QCborArray rows;
        for (const auto& r : s_session->torrents())
            rows.append(toCbor(r));
        reply(IpcMessage::makeResult(seq, true, rows));
        break;
    }
    case IpcMsgType::AddTorrentFile: {
        const QByteArray data = msg.field(0).toByteArray();
        const AddPlace place = placeOf(categoryOf(msg), torrentNameOf(data), msg.fieldString(1));
        const auto added = s_session->addTorrentFile(data, place.savePath, msg.fieldBool(2), i2pOnlyOf(msg),
                                                     stopAfterMetadataOf(msg), wantedFilesOf(msg), place.ownRoot);
        reply(IpcMessage::makeResult(seq, true, filed(added, place.category)));
        break;
    }
    case IpcMsgType::AddMagnet: {
        const AddPlace place = placeOf(categoryOf(msg), magnetNameOf(id), msg.fieldString(1));
        const auto added = s_session->addMagnet(id, place.savePath, msg.fieldBool(2), i2pOnlyOf(msg),
                                                stopAfterMetadataOf(msg), place.ownRoot);
        reply(IpcMessage::makeResult(seq, true, filed(added, place.category)));
        break;
    }
    case IpcMsgType::SetTorrentCategory: {
        const qint64 category = msg.fieldInt(1);
        if (category < 0 || category >= thePrefs.categoryCount()) {
            reply(IpcMessage::makeError(seq, 400, QStringLiteral("Unknown category")));
            break;
        }
        int changed = 0;
        for (const QString& tid : stringsOf(msg.fieldArray(0))) {
            const auto row = s_session->torrent(tid);
            if (row && row->category != category && s_session->setCategory(tid, int(category)))
                ++changed;
        }
        reply(IpcMessage::makeResult(seq, true, changed));
        break;
    }
    case IpcMsgType::RemoveTorrent: boolResult(s_session->remove(id, msg.fieldBool(1))); break;
    case IpcMsgType::PauseTorrent: boolResult(s_session->pause(id)); break;
    case IpcMsgType::ResumeTorrent: boolResult(s_session->resume(id)); break;
    case IpcMsgType::RecheckTorrent: boolResult(s_session->recheck(id)); break;
    case IpcMsgType::LocateTorrentFiles:
        s_session->locateFiles(id, stringsOf(msg.fieldArray(1)), [seq, reply](std::optional<bt::BtLocateReport> r) {
            if (!r) {
                reply(IpcMessage::makeError(seq, 409, QStringLiteral("Torrent not found or busy")));
                return;
            }
            reply(IpcMessage::makeResult(seq, true, QCborMap{{QStringLiteral("files"), r->files},
                                                             {QStringLiteral("candidates"), r->candidates},
                                                             {QStringLiteral("hashed"), r->hashed},
                                                             {QStringLiteral("linked"), r->linked},
                                                             {QStringLiteral("partial"), r->partial},
                                                             {QStringLiteral("copied"), r->copied},
                                                             {QStringLiteral("failed"), r->failed}}));
        });
        break;
    case IpcMsgType::RenameTorrent:
        s_session->renameRoot(id, msg.fieldString(1).trimmed(), [seq, reply](const QString& error) {
            reply(error.isEmpty() ? IpcMessage::makeResult(seq, true, true) : IpcMessage::makeError(seq, 409, error));
        });
        break;
    case IpcMsgType::GetTorrentFilePreview: {
        const auto source = archiveSource(id, int(msg.fieldInt(1)), msg.fieldBool(2));
        if (source)
            reply(IpcMessage::makeResult(seq, true, source->toCbor()));
        else
            boolResult(false);
        break;
    }
    case IpcMsgType::ReannounceTorrent: boolResult(s_session->reannounce(id)); break;
    case IpcMsgType::GetTorrentDetails:
        if (const auto t = s_session->torrent(id)) {
            QCborMap details = detailsToCbor(id, msg.fieldBool(1));
            details.insert(QStringLiteral("paused"), t->paused);
            reply(IpcMessage::makeResult(seq, true, details));
        } else {
            boolResult(false);
        }
        break;
    case IpcMsgType::SetTorrentFilePriorities: {
        QList<int> prio;
        for (const auto& v : msg.fieldArray(1))
            prio.append(static_cast<int>(v.toInteger()));
        boolResult(s_session->setFilePriorities(id, prio));
        break;
    }
    case IpcMsgType::SetTorrentOptions:
        boolResult(s_session->setOptions(id, optionsFromCbor(msg.fieldMap(1))));
        break;
    case IpcMsgType::AddTorrentTrackers:
        boolResult(s_session->addTrackers(id, stringsOf(msg.fieldArray(1))));
        break;
    case IpcMsgType::RemoveTorrentTrackers:
        boolResult(s_session->removeTrackers(id, stringsOf(msg.fieldArray(1))));
        break;
    case IpcMsgType::ExportTorrent: {
        const QString tid = msg.fieldString(0);
        const auto row = s_session->torrent(tid);
        if (!row) {
            reply(IpcMessage::makeError(seq, 404, QStringLiteral("Torrent not found")));
            break;
        }
        const auto data = s_session->exportTorrent(tid);
        if (!data) {
            reply(IpcMessage::makeError(seq, 409, data.error()));
            break;
        }
        reply(IpcMessage::makeResult(seq, true,
                                     QCborMap{{QStringLiteral("data"), *data}, {QStringLiteral("name"), row->name}}));
        break;
    }
    case IpcMsgType::GetTorrentOptionsMany: {
        QCborMap all;
        for (const QString& tid : stringsOf(msg.fieldArray(0)))
            if (const auto o = s_session->options(tid))
                all.insert(tid, optionsToCbor(*o));
        reply(IpcMessage::makeResult(seq, true, all));
        break;
    }
    case IpcMsgType::SetTorrentOptionsMany: {
        const QCborMap sent = msg.fieldMap(1);
        int changed = 0;
        for (const QString& tid : stringsOf(msg.fieldArray(0))) {
            const auto cur = s_session->options(tid);
            if (!cur)
                continue;
            const bt::BtTorrentOptions next = mergeOptions(*cur, sent);
            if (next != *cur && s_session->setOptions(tid, next))
                ++changed;
        }
        reply(IpcMessage::makeResult(seq, true, changed));
        break;
    }
    case IpcMsgType::GetTorrentTrackerUrls: {
        QCborMap lists;
        for (const QString& tid : stringsOf(msg.fieldArray(0))) {
            if (!s_session->torrent(tid))
                continue;
            QCborArray urls;
            for (const auto& t : s_session->trackers(tid))
                urls.append(t.url);
            lists.insert(tid, urls);
        }
        reply(IpcMessage::makeResult(seq, true, lists));
        break;
    }
    case IpcMsgType::EditTorrentTrackers: {
        const bt::BtTrackerEdit edit{stringsOf(msg.fieldArray(1)), stringsOf(msg.fieldArray(2)),
                                     msg.fieldBool(3)};
        int changed = 0;
        for (const QString& tid : stringsOf(msg.fieldArray(0)))
            if (s_session->editTrackers(tid, edit).value_or(false))
                ++changed;
        reply(IpcMessage::makeResult(seq, true, changed));
        break;
    }
    default:
        reply(IpcMessage::makeError(seq, 400, QStringLiteral("Unknown BitTorrent request")));
        break;
    }
}

} // namespace
#endif // EMULE_HAVE_BITTORRENT

} // namespace eMule::BtBridge
