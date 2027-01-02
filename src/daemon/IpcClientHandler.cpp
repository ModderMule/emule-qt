/// @file IpcClientHandler.cpp
/// @brief Per-connection IPC request handler — implementation.

#include "IpcClientHandler.h"
#include "AutoUpdater.h"
#include "KnownClientRows.h"
#include "utils/RowSerial.h"
#include "BandwidthCoordinator.h"
#include "BtBridge.h"
#include "DownloadInsight.h"
#include "DownloadProgress.h"
#include "Ed3kBridge.h"
#include "DownloadMover.h"
#include "Ed3kDownloadsBridge.h"
#include "Ed3kFriendsBridge.h"
#include "Ed3kRoomsBridge.h"
#include "Ed3kUploadsBridge.h"
#include "Ed3kCreditBridge.h"
#include "Ed3kHosterBridge.h"
#include "Ed3kHideBridge.h"
#include "PortTestRunner.h"
#include "ArchiveContentsBridge.h"
#include "UsenetBridge.h"
#include "CoreNotifierBridge.h"
#include "LandedCategories.h"
#include "SharedFileRows.h"
#include "DaemonApp.h"
#include "Ed3kTunnelBridge.h"
#include "IpcStreamBridge.h"
#include "ArchiveListingBridge.h"
#include "IpcServer.h"
#include "net/OwnAddress.h"
#ifdef EMULE_HAVE_ED3K
#include "Ed3kStore.h"
#endif

#include "ipc/CborSerializers.h"
#include "transfer/ImportParts.h"
#include "transfer/LocalCopyScan.h"
#include "nntp/NntpSocket.h"
#include "UsenetSession.h"
#include "IndexerCapsStore.h"
#include "IndexerClient.h"
#include "IndexerFeedList.h"
#include "IndexerGrab.h"
#include "IndexerQuery.h"
#include "IndexerSearch.h"
#include "IndexerSearchList.h"
#include "nzb/NzbUrlFetch.h"
#include "queue/UsenetQueue.h"
#include "queue/UsenetQueueItem.h"
#include "webserver/ArrSearchBridge.h"
#include "webserver/ArrWanted.h"
#include "webserver/WebServer.h"
#include "enodemeta/MetaHash.h"

#include <QtEndian>
#include <QDir>
#include <QTemporaryDir>
#include <QHostInfo>

#include "app/AppConfig.h"
#include "app/AppContext.h"
#include "net/ReachabilityWatch.h"
#include "app/CoreInfo.h"
#include "app/CoreOps.h"
#include "app/CoreSession.h"
#include "files/Collection.h"
#include "files/CollectionFile.h"
#include "files/CollectionKeys.h"
#include "ipfilter/IPFilter.h"
#include "geo/GeoIpUpdater.h"
#include "ipfilter/IpFilterUpdater.h"
#include "geo/HostCountryResolver.h"
#include "geo/IP2Country.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/KnownFileList.h"
#include "files/PartFileConvert.h"
#include "files/PartFile.h"
#include "media/MediaInfo.h"
#include "files/SharedFileList.h"
#include "friends/Friend.h"
#include "friends/FriendList.h"
#include "client/ClientCensus.h"
#include "stats/RouteCensus.h"
#include "client/DlpLoader.h"
#include "kademlia/KadNodeCensus.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadContact.h"
#include "kademlia/KadUDPListener.h"
#include "kademlia/KadRoutingZone.h"
#include "kademlia/KadLookupHistory.h"
#include "kademlia/KadSearch.h"
#include "kademlia/KadSearchManager.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadIndexed.h"
#include "kademlia/KadMiscUtils.h"
#include "httpcache/HttpCacheServerProbe.h"
#include "media/ContainerSniffer.h"
#include "portmap/PortMapper.h"
#include "kademlia/KadPrefs.h"
#include "net/LastCommonRouteFinder.h"
#include "net/IPv6SourcePin.h"
#include "net/ClientUDPSocket.h"
#include "net/ListenSocket.h"
#include "net/LocalIPv6.h"
#include "net/ProxySettings.h"
#include "net/BindAddress.h"
#include "net/DefaultGateway.h"
#include "prefs/LegacyConfigImport.h"
#include "prefs/PreferenceSchema.h"
#include "prefs/Preferences.h"
#include "app/ConfigBackup.h"
#include "utils/DiskPool.h"
#include "utils/DriveWatch.h"
#include "files/ShareScan.h"
#include "utils/BackgroundFileWriter.h"
#include "utils/OwnerOnly.h"
#include "net/Packet.h"
#include "protocol/ED2KLink.h"
#include "search/GlobalSearchScheduler.h"
#include "search/SearchExpr.h"
#include "search/SearchExprParser.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "search/SearchParams.h"
#include "search/SearchStarter.h"
#include "search/SeenFileIndex.h"
#include "server/Server.h"
#include "server/ServerConnect.h"
#include "server/ServerList.h"
#include "stats/Statistics.h"
#include "stats/StatsHistory.h"
#include "stats/StatsSnapshot.h"
#include "transfer/DownloadQueue.h"
#include "transfer/Scheduler.h"
#include "transfer/QueuePositions.h"
#include "transfer/PowerShare.h"
#include "transfer/UploadQueue.h"
#include "utils/FolderList.h"
#include "utils/OpenLocalPath.h"
#include "utils/PathUtils.h"
#include "utils/FileTypeNames.h"
#include "utils/Log.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QDate>
#include <QFileInfo>
#include <QHostAddress>
#include <QNetworkInterface>
#include <QPointer>
#include <QScopeGuard>
#include <QSet>
#include <QStorageInfo>
#include <QThreadPool>

#include <optional>
#include <utility>

#include <openssl/crypto.h>
#include <zlib.h>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace eMule {

using namespace Ipc;

namespace {

/// Runs @p work on the pool and hands its result to @p reply on the core thread, if the
/// handler still exists then. Folder reads off the core thread (#84).
template <typename Work, typename Reply>
void offCoreThread(IpcClientHandler* handler, Work work, Reply reply)
{
    diskPool().start([self = QPointer<IpcClientHandler>(handler), work, reply] {
        auto result = work();
        postToMainThread([self, reply, result = std::move(result)] {
            if (self)
                reply(*self, result);
        });
    });
}

/// As above; @p land takes the result on the core thread first even when the handler is gone
/// (a GUI that disconnects mid-scan must not drop the work found).
template <typename Work, typename Land, typename Reply>
void offCoreThread(IpcClientHandler* handler, Work work, Land land, Reply reply)
{
    diskPool().start([self = QPointer<IpcClientHandler>(handler), work, land, reply] {
        auto result = work();
        postToMainThread([self, land, reply, result = std::move(result)]() mutable {
            land(result);   // may note what it did in the result
            if (self)
                reply(*self, result);
        });
    });
}

/// Makes a folder of the options; on another drive on a worker: a settings save must not hang
/// on a dead one.
void makePrefFolder(const QString& dir, const QString& what)
{
    const auto make = [dir, what] {
        if (!QDir().mkpath(dir))
            logWarning(QStringLiteral("Can't create %1 folder %2").arg(what, dir));
    };
    if (onSlowVolume(dir))
        diskPool().start(make);
    else
        make();
}

/// GetUploads: `nextPos` on every waiting row, one estimated order over eD2K and both ed3k
/// queues (node, anonymous). eD2K's rank is its score's place (UploadQueue::waitingPosition),
/// ed3k's the engine's; each queue moves by the slots it holds (mergedQueuePositions).
/// @p ed2kScores: the eD2K rows' scores, they lead @p waiting in that order.
void addQueuePositions(const QCborArray& uploading, QCborArray& waiting, const std::vector<uint64>& ed2kScores)
{
    enum Queue { Ed2k, Ed3kNode, Ed3kAnon, QueueCount };
    const auto queueOf = [](const QCborMap& m) -> int {
        const QString net = m.value(QStringLiteral("network")).toString();
        if (net.isEmpty() || net == QLatin1String("ed2k"))
            return Ed2k;
        if (net == QLatin1String("ed3k"))
            return m.value(QStringLiteral("key")).toString() == QLatin1String("Anonymous") ? Ed3kAnon : Ed3kNode;
        return -1;   // BitTorrent peers: no queue here
    };
    std::vector<int> slotCounts(QueueCount, 0);
    for (const auto& v : uploading)
        if (const int q = queueOf(v.toMap()); q >= 0)
            ++slotCounts[size_t(q)];

    std::vector<uint64> sorted = ed2kScores;
    std::ranges::sort(sorted, std::greater{});
    std::vector<QueueWaiter> waiters;
    waiters.reserve(size_t(waiting.size()));
    for (qsizetype i = 0; i < waiting.size(); ++i) {
        const QCborMap m = waiting.at(i).toMap();
        QueueWaiter w{queueOf(m), 0, m.value(QStringLiteral("waitStartTime")).toInteger()};
        if (w.queue == Ed2k && std::cmp_less(i, ed2kScores.size())) {
            // 1 + how many score higher (waitingPosition)
            const auto higher = std::ranges::lower_bound(sorted, ed2kScores[size_t(i)], std::greater{}) - sorted.begin();
            w.rank = int(higher) + 1;
        } else if (w.queue != Ed2k) {
            w.rank = int(m.value(QStringLiteral("queueRank")).toInteger());
        }
        waiters.push_back(w);
    }
    const auto pos = mergedQueuePositions(waiters, slotCounts);
    for (qsizetype i = 0; i < waiting.size(); ++i) {
        QCborMap m = waiting.at(i).toMap();
        m.insert(QStringLiteral("nextPos"), pos[size_t(i)]);
        waiting[i] = m;
    }
}

/// GetUploads: the source counts of the requested file on every row of it, for the
/// PowerShare columns. @p counts is kept over both lists: one walk per file.
using SourceCountsByFile = std::unordered_map<const KnownFile*, QCborMap>;
void addSourceCounts(QCborMap& row, const KnownFile* file, SourceCountsByFile& counts)
{
    if (!file)
        return;
    const auto [it, isNew] = counts.try_emplace(file);
    if (isNew)
        it->second = powerShareSourceCounts(*file);
    for (const auto& [key, value] : std::as_const(it->second))
        row.insert(key, value);
}

/// The same for the ed3k rows, their files by root.
void addEd3kSourceCounts(QCborArray& rows, const PowerShare& power, SourceCountsByFile& counts)
{
    for (qsizetype i = 0; i < rows.size(); ++i) {
        QCborMap m = rows.at(i).toMap();
        const QByteArray root = QByteArray::fromHex(m.value(QStringLiteral("root")).toString().toLatin1());
        if (const KnownFile* file = root.isEmpty() ? nullptr : power.ed3kFile(root)) {
            addSourceCounts(m, file, counts);
            rows[i] = m;
        }
    }
}

/// Opens @p path, or the folder it is in, and answers request @p seqId. Looked for on the
/// pool: a sleeping NAS must not hold up the core.
void openWhenOnDisk(IpcClientHandler* client, int seqId, const QString& path, bool folder)
{
    diskPool().start([self = QPointer<IpcClientHandler>(client), seqId, path, folder] {
        const bool there = !path.isEmpty() && QFileInfo::exists(path);
        postToMainThread([self, seqId, path, folder, there] {
            if (!self)
                return;
            if (!there) {
                self->sendMessage(IpcMessage::makeError(seqId, 404, QStringLiteral("File not found on disk")));
                return;
            }
            const QString target = folder ? QFileInfo(path).absolutePath() : path;
            openLocalPath(target, self, [self, seqId, folder](bool opened) {
                self->sendMessage(opened ? IpcMessage::makeResult(seqId, true)
                                         : IpcMessage::makeError(seqId, 500, folder ? QStringLiteral("Failed to launch file manager")
                                                                                    : QStringLiteral("Failed to launch default application")));
            });
        });
    });
}

/// Resolve the server a request refers to. Server-keyed requests carry the numeric IP in
/// field @p ipField and the port in @p ipField+1; newer clients append the literal address
/// at @p addrField, which is the only form that can identify an IPv6 server (its uint32
/// projection is 0). Returns nullptr when the server is unknown or the list is unavailable.
Server* resolveServerFromMsg(const IpcMessage& msg, int ipField, int addrField)
{
    if (!theApp.serverList)
        return nullptr;

    const auto port = static_cast<uint16>(msg.fieldInt(ipField + 1));

    if (addrField >= 0) {
        const QString addrStr = msg.fieldString(addrField);
        const Address addr = Address::fromString(addrStr);
        if (!addr.isNull())
            return theApp.serverList->findByIPTcp(addr, port);
        // Not a literal: a dynIP server identified by its hostname.
        if (!addrStr.isEmpty()) {
            if (Server* srv = theApp.serverList->findByAddress(addrStr, port))
                return srv;
        }
    }
    return theApp.serverList->findByIPTcp(static_cast<uint32>(msg.fieldInt(ipField)), port);
}

/// Determine the KnownType for a search result by checking live subsystems.
SearchFile::KnownType determineKnownType(const uint8* hash)
{
    return static_cast<SearchFile::KnownType>(ops::knownTypeOf(hash));
}

/// KnownType of eNode meta rows naming a torrent, web link set or container, by release
/// digest (#308); NZB rows go by title (GetUsenetKnownTypes). The lists are read on the
/// first ask, once per reply.
class MetaKnownTypes {
public:
    /// nullopt: not such a row
    [[nodiscard]] std::optional<SearchFile::KnownType> of(const uint8* hash16)
    {
        const auto parsed = enodemeta::parse(hash16);
        if (!parsed || !(parsed->isTorrent() || parsed->isWeb() || parsed->isContainer()))
            return std::nullopt;
        const QString release = enodemeta::digestHex(parsed->digest);
        int t = 0;
        if (parsed->isTorrent()) {
            if (!m_bt)
                m_bt = BtBridge::liveMetaReleases();
            t = m_bt->contains(release) ? static_cast<int>(SearchFile::KnownType::Downloading)
                                        : BtBridge::removedMetaReleaseKnownType(release);
        } else {
            if (!m_hoster)
                m_hoster = Ed3kHosterBridge::metaReleaseKnownTypes();
            t = m_hoster->value(release);
            if (t == 0)
                t = Ed3kHosterBridge::removedMetaReleaseKnownType(release);
        }
        return t != 0 ? static_cast<SearchFile::KnownType>(t) : SearchFile::KnownType::Unknown;
    }

private:
    std::optional<QSet<QString>> m_bt;
    std::optional<QHash<QString, int>> m_hoster;
};

using ops::localFolderOf;

/// determineKnownType() for an ed3k row: its 16 B hash is half the root, no MD4. An ed3k
/// download of the root, else the MD4 (the row's alias, or a shared file hashed to that
/// root) through the eD2K lists, else ed3k's own cancelled list. @p sharedRoots: Ed3kBridge::sharedRootIndex(), built lazily.
SearchFile::KnownType determineEd3kKnownType(const QByteArray& root, QByteArray md4,
                                             std::optional<QHash<QByteArray, QByteArray>>& sharedRoots,
                                             QString& folder)
{
    bool inProgress = false;
    QString dlFolder;
    const bool downloaded = Ed3kDownloadsBridge::downloadOf(root, inProgress, dlFolder);
    if (downloaded && inProgress) {
        folder = dlFolder;
        return SearchFile::KnownType::Downloading;
    }
    if (md4.size() != 16) {
        if (!sharedRoots)
            sharedRoots = Ed3kBridge::sharedRootIndex();
        md4 = sharedRoots->value(root);
    }
    if (md4.size() == 16) {
        const auto* h = reinterpret_cast<const uint8*>(md4.constData());
        if (const auto t = determineKnownType(h); t != SearchFile::KnownType::Unknown) {
            folder = localFolderOf(h);
            return t;
        }
    }
    if (downloaded) {
        folder = dlFolder;
        return SearchFile::KnownType::Downloaded;
    }
    if (Ed3kDownloadsBridge::wasCancelled(root))
        return SearchFile::KnownType::Cancelled;
    return SearchFile::KnownType::Unknown;
}

/// Helper: decode a hex hash string to a 16-byte array, returns false on error.
bool hexToHash(const QString& hex, uint8* out)
{
    return decodeBase16(hex, out, 16) == 16;
}

/// Host shown in the web interface URL. MFC: YourHostname if it looks like a
/// FQDN, else the local IP (srchybrid/NetworkInfoDlg.cpp:320).
QString webInterfaceHost()
{
    const QString hostname = thePrefs.ed2kHostname().trimmed();
    if (hostname.contains(u'.'))
        return hostname;

    const QHostAddress listen(thePrefs.webServerListenAddress());
    if (!listen.isNull() && listen != QHostAddress::Any && listen != QHostAddress::AnyIPv4
        && listen != QHostAddress::AnyIPv6)
        return listen.toString();

    if (theApp.serverConnect && theApp.serverConnect->localIP() != 0)
        return ipstr(theApp.serverConnect->localIP());

    // Not on a server yet: first non-loopback IPv4 of this host
    for (const QHostAddress& addr : QNetworkInterface::allAddresses()) {
        if (addr.protocol() == QAbstractSocket::IPv4Protocol && !addr.isLoopback()
            && !addr.isLinkLocal())
            return addr.toString();
    }
    return QStringLiteral("127.0.0.1");
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

IpcClientHandler::IpcClientHandler(QTcpSocket* socket, bool isLocal, QObject* parent)
    : QObject(parent)
    , m_connection(std::make_unique<IpcConnection>(socket, this))
    , m_isLocal(isLocal)
    , m_peerKey(socket->peerAddress().toString())
{
    connect(m_connection.get(), &IpcConnection::messageReceived,
            this, &IpcClientHandler::onMessageReceived);
    connect(m_connection.get(), &IpcConnection::disconnected,
            this, &IpcClientHandler::onConnectionLost);
    connect(m_connection.get(), &IpcConnection::protocolError,
            this, [this](const QString& reason) {
                logWarning(QStringLiteral("IPC protocol error: %1").arg(reason));
                m_connection->close();
            });

    // A GUI that stopped reading must not grow this process without bound
    m_connection->setWriteLimits(Ipc::PushHoldBacklog, Ipc::MaxWriteBacklog);

    // Not authenticated yet: little is taken, and not for long
    m_connection->setInputLimit(kPreHandshakeInput);
    m_connection->setMaxQueuedMessages(kPreHandshakeMessages);
    m_handshakeTimer.setSingleShot(true);
    connect(&m_handshakeTimer, &QTimer::timeout, this, [this] {
        if (m_handshaked)
            return;
        if (!m_stopped && m_connection->hasPendingInput() && ++m_handshakeWaits <= kHandshakeWaitsMax) {   // we are behind, not the peer
            m_handshakeTimer.start();
            return;
        }
        logWarning(QStringLiteral("IPC client dropped: no handshake"));
        m_connection->abort();   // a close() may wait for a peer that does not read
    });
    m_handshakeTimer.start(kHandshakeTimeoutMs);
}

IpcClientHandler::~IpcClientHandler()
{
    // a GUI gone with its IP Filter dialog open: a filter switched off leaves memory
    if (m_ipFilterHeld && theApp.ipFilter)
        theApp.ipFilter->releaseEdit();
}

void IpcClientHandler::sendMessage(const IpcMessage& msg)
{
    if (m_connection->sendMessage(msg) == IpcConnection::SendResult::TooLarge) {
        logWarning(QStringLiteral("IPC: message %1 above %2 bytes not sent")
                       .arg(argStr(int(msg.type())), argStr(Ipc::MaxMessageSize)));
        // the GUI waits for a reply: a refusal instead
        if (msg.type() == IpcMsgType::Result && msg.seqId() != 0)
            m_connection->sendMessage(IpcMessage::makeResult(msg.seqId(), false, QStringLiteral("reply too large")));
    }
    // Older identical reads held while loading: same answer, their own seqId
    if (!m_sharedReplies.isEmpty() && msg.seqId() != 0) {
        if (const auto it = m_sharedReplies.constFind(msg.seqId()); it != m_sharedReplies.constEnd()) {
            const std::vector<int> sharers = *it;
            m_sharedReplies.erase(it);
            for (const int seq : sharers)
                m_connection->sendMessage(msg.withSeqId(seq));
        }
    }
    if (auto* sock = m_connection->socket())
        sock->flush();
}

namespace {

/// For the refresh turns of the change lists.
qint64 monotonicMs()
{
    static const QElapsedTimer clock = [] { QElapsedTimer t; t.start(); return t; }();
    return clock.elapsed();
}

/// StartSearch / StartIndexerSearch: [audioLanguages, allAudioLanguages, subtitleLanguages, videoQuality] from @p first.
MediaFilter mediaFilterFrom(const IpcMessage& msg, int first)
{
    const auto list = [&msg](int field) {
        QStringList out;
        for (const auto& value : msg.fieldArray(field))
            out.append(value.toString());
        return out;
    };
    MediaFilter f;
    f.audioLanguages = list(first);
    f.allAudioLanguages = msg.fieldBool(first + 1);
    f.subtitleLanguages = list(first + 2);
    f.videoQuality = list(first + 3);
    f.normalize();
    return f;
}

/// The serial of the client's last reply in @p field; 0: none.
uint64 sinceOf(const IpcMessage& msg, int field)
{
    return static_cast<uint64>(std::max<qint64>(0, msg.fieldInt(field)));
}

} // namespace

void IpcClientHandler::sendPush(const IpcMessage& msg)
{
    // Row updates of a list the client is not showing: it refetches on show
    if (const int group = pushGroupOf(msg.type()); group && !(m_subscriptionMask & group))
        return;
    // ed3k downloads: a GUI asks for the changes itself, the others (phones) get the list
    if (msg.type() == IpcMsgType::PushEd3kDownloads && msg.fieldCount() == 0) {
        IpcMessage push(IpcMsgType::PushEd3kDownloads, 0);
        push.append(m_isGui ? QCborMap{{QStringLiteral("states"), Ed3kDownloadsBridge::statesStamp()}}
                            : Ed3kDownloadsBridge::listToCbor());
        m_connection->sendPush(push);
        return;
    }
    m_connection->sendPush(msg);
}

void IpcClientHandler::sendLogs(const std::vector<Ipc::LogEntry>& entries)
{
    for (const IpcMessage& msg : m_logFeed.frames(entries))
        sendPush(msg);
}

bool IpcClientHandler::isHandshaked() const
{
    return m_handshaked;
}

void IpcClientHandler::replayDeferred()
{
    for (auto& held : m_deferred.take()) {
        if (!held.alsoAnswers.empty())
            m_sharedReplies.insert(held.msg.seqId(), std::move(held.alsoAnswers));
        onMessageReceived(held.msg);
    }
}

// ---------------------------------------------------------------------------
// Private slots
// ---------------------------------------------------------------------------

void IpcClientHandler::onMessageReceived(const IpcMessage& msg)
{
    if (m_stopped)
        return;
    // Require handshake first for all non-handshake messages
    if (!m_handshaked && msg.type() != IpcMsgType::Handshake) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 401,
            QStringLiteral("Handshake required")));
        stopReading();   // every client opens with the handshake: no more from this one
        m_connection->close();
        return;
    }

    // A download added now could duplicate a part file not read yet, and a list
    // fetched now is partial: held, and answered by replayDeferred().
    if (theApp.loading && !Ipc::answeredWhileLoading(msg.type())) {
        // Identical reads run once when loading ends and all get that answer; only a
        // client asking the same thing past DeferredRequests::kMaxSharers is refused.
        if (const auto refused = m_deferred.hold(msg))
            sendMessage(IpcMessage::makeError(refused->seqId(), Ipc::ErrSuperseded,
                                              QStringLiteral("Core is loading")));
        return;
    }

    // BitTorrent (800-899): BtBridge answers every request of the block
    if (msg.type() == IpcMsgType::GetTorrents && msg.fieldCount() > 0) {
        const auto changes = BtBridge::changesToCbor(m_torrentsDelta, sinceOf(msg, 0), monotonicMs());
        sendMessage(changes ? IpcMessage::makeResult(msg.seqId(), true, QCborValue(*changes))
                            : IpcMessage::makeError(msg.seqId(), 500, QStringLiteral("Torrent list unavailable")));
        return;
    }
    // some answers come minutes later: the client may be gone by then
    const auto reply = [self = QPointer<IpcClientHandler>(this)](const IpcMessage& r) {
        if (self)
            self->sendMessage(r);
    };
    if (msg.type() == IpcMsgType::SetBtConnected) {
        if (BtBridge::setConnected(msg.fieldBool(0), msg.fieldBool(1)))
            emit btConfigChanged();
        sendMessage(IpcMessage::makeResult(msg.seqId(), true));
        return;
    }
    if (BtBridge::handleRequest(msg, reply))
        return;
    // ed3k (1000-1049, 1100-1149): Ed3kBridge. The credit key (a secret) only to a GUI on this machine
    if (Ed3kCreditBridge::carriesKey(msg.type()) && !m_isLocal) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 403, QStringLiteral("The credit key is not sent to a remote client")));
        return;
    }
    if (Ed3kRoomsBridge::carriesKey(msg.type()) && !m_isLocal) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 403, QStringLiteral("A room identity is not sent to a remote client")));
        return;
    }
    // a hoster password, like the credit key, only from a GUI on this machine
    if (Ed3kHosterBridge::carriesSecret(msg.type()) && !m_isLocal) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 403, QStringLiteral("A hoster password is not taken from a remote client")));
        return;
    }
    // hiding (1047-1048, batch 15): before the rest of the ed3k block
    if (Ed3kHideBridge::handleRequest(msg, reply))
        return;
    // toolbar Connect / Disconnect of the node: the daemon starts or stops it
    if (msg.type() == IpcMsgType::SetEd3kConnected) {
        if (!thePrefs.ed3kEnabled() || !Ed3kBridge::available()) {
            sendMessage(IpcMessage::makeResult(msg.seqId(), false,
                                               QCborMap{{QStringLiteral("error"), QStringLiteral("ed3k is off.")}}));
            return;
        }
        Ed3kBridge::setConnectWanted(msg.fieldBool(0));
        if (msg.fieldBool(0))
            resumeBt();
        emit ed3kConfigChanged();
        sendMessage(IpcMessage::makeResult(msg.seqId(), true));
        return;
    }
    if (msg.type() == IpcMsgType::GetEd3kDownloads && msg.fieldCount() > 0) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(
            Ed3kDownloadsBridge::changesToCbor(m_ed3kDownloadsDelta, sinceOf(msg, 0), monotonicMs(), msg.fieldBool(1)))));
        return;
    }
    if (Ed3kBridge::handleRequest(msg, reply))
        return;
    // remote streaming + pairing (1230-1232): a phone reads file bytes over this link
    if (IpcStreamBridge::handleRequest(msg, this, reply))
        return;
    // Archive Preview of every network (1236-1238)
    if (ArchiveListingBridge::handleRequest(msg, this, reply))
        return;
    if (msg.type() == IpcMsgType::GetMediaInfo) {
        handleGetMediaInfo(msg);
        return;
    }
    // phones paired for the ed3k tunnel (1233-1235)
    if (Ed3kTunnelBridge::handleRequest(msg, reply))
        return;

    switch (msg.type()) {
    case IpcMsgType::Handshake:            handleHandshake(msg); break;
    case IpcMsgType::Ping:
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue{}));
        break;
    case IpcMsgType::GetDownloads:         handleGetDownloads(msg); break;
    case IpcMsgType::GetDownload:          handleGetDownload(msg); break;
    case IpcMsgType::PauseDownload:        handlePauseDownload(msg); break;
    case IpcMsgType::ResumeDownload:       handleResumeDownload(msg); break;
    case IpcMsgType::CancelDownload:       handleCancelDownload(msg); break;
    case IpcMsgType::GetUploads:           handleGetUploads(msg); break;
    case IpcMsgType::GetDownloadClients:   handleGetDownloadClients(msg); break;
    case IpcMsgType::GetKnownClients:      handleGetKnownClients(msg); break;
    case IpcMsgType::GetEd3kForwarding:
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(Ed3kUploadsBridge::forwarding())));
        break;
    case IpcMsgType::SetDownloadPriority:  handleSetDownloadPriority(msg); break;
    case IpcMsgType::ClearCompleted:       handleClearCompleted(msg); break;
    case IpcMsgType::RenameDownload:       handleRenameDownload(msg); break;
    case IpcMsgType::RenameFiles:          handleRenameFiles(msg); break;
    case IpcMsgType::MoveDownloads:        handleMoveDownloads(msg); break;
    case IpcMsgType::GetDownloadSources:   handleGetDownloadSources(msg); break;
    case IpcMsgType::GetDownloadInsight:   handleGetDownloadInsight(msg); break;
    case IpcMsgType::GetServers:           handleGetServers(msg); break;
    case IpcMsgType::RemoveServer:         handleRemoveServer(msg); break;
    case IpcMsgType::RemoveAllServers:     handleRemoveAllServers(msg); break;
    case IpcMsgType::SetServerPriority:    handleSetServerPriority(msg); break;
    case IpcMsgType::SetServerStatic:      handleSetServerStatic(msg); break;
    case IpcMsgType::AddServer:            handleAddServer(msg); break;
    case IpcMsgType::SetServerOrder:       handleSetServerOrder(msg); break;
    case IpcMsgType::SetServerEnabled:     handleSetServerEnabled(msg); break;
    case IpcMsgType::GetConnection:        handleGetConnection(msg); break;
    case IpcMsgType::ConnectToServer:      handleConnectToServer(msg); break;
    case IpcMsgType::DisconnectFromServer: handleDisconnectFromServer(msg); break;
    case IpcMsgType::ReleaseConnectHold:
        if (theApp.releaseConnectHold)
            theApp.releaseConnectHold();
        sendMessage(IpcMessage::makeResult(msg.seqId(), true));
        break;
    case IpcMsgType::StartSearch:          handleStartSearch(msg); break;
    case IpcMsgType::GetSearchResults:     handleGetSearchResults(msg); break;
    case IpcMsgType::StopSearch:           handleStopSearch(msg); break;
    case IpcMsgType::SearchMore:           handleSearchMore(msg); break;
    case IpcMsgType::RemoveSearch:         handleRemoveSearch(msg); break;
    case IpcMsgType::RemoveSearchResult:   handleRemoveSearchResult(msg); break;
    case IpcMsgType::ClearAllSearches:     handleClearAllSearches(msg); break;
    case IpcMsgType::DownloadSearchFile:   handleDownloadSearchFile(msg); break;
    case IpcMsgType::GetKnownTypes:        handleGetKnownTypes(msg); break;
    case IpcMsgType::FindSimilarFiles:     handleFindSimilarFiles(msg); break;
    case IpcMsgType::GetSharedFiles:       handleGetSharedFiles(msg); break;
    case IpcMsgType::SetSharedFilePriority: handleSetSharedFilePriority(msg); break;
    case IpcMsgType::SetPowerShareMode: handleSetPowerShareMode(msg); break;
    case IpcMsgType::SetSharedFileCategory: handleSetSharedFileCategory(msg); break;
    case IpcMsgType::ReloadSharedFiles: handleReloadSharedFiles(msg); break;
    case IpcMsgType::RetryFailedHashes: handleRetryFailedHashes(msg); break;
    case IpcMsgType::GetHashingFiles: handleGetHashingFiles(msg); break;
    case IpcMsgType::RehashAllSharedFiles: handleRehashAllSharedFiles(msg); break;
    case IpcMsgType::MigrateEd2kCompat:    handleMigrateEd2kCompat(msg); break;
    case IpcMsgType::GetEd2kLink:       handleGetEd2kLink(msg); break;
    case IpcMsgType::GetFriends:           handleGetFriends(msg); break;
    case IpcMsgType::AddFriend:            handleAddFriend(msg); break;
    case IpcMsgType::RemoveFriend:         handleRemoveFriend(msg); break;
    case IpcMsgType::SendChatMessage:      handleSendChatMessage(msg); break;
    case IpcMsgType::SendFriendMessage:    handleSendFriendMessage(msg); break;
    case IpcMsgType::SetFriendSlot:        handleSetFriendSlot(msg); break;
    case IpcMsgType::RenameFriend:         handleRenameFriend(msg); break;
    case IpcMsgType::EndChatSession:       handleEndChatSession(msg); break;
    case IpcMsgType::UnbanClient:          handleUnbanClient(msg); break;
    case IpcMsgType::AddDownloadSource:    handleAddDownloadSource(msg); break;
    case IpcMsgType::SetDownloadSourceLimit: handleSetDownloadSourceLimit(msg); break;
    case IpcMsgType::SwapA4AFToFile:       handleSwapA4AFToFile(msg); break;
    case IpcMsgType::SetDownloadPreviewFlags: handleSetDownloadPreviewFlags(msg); break;
    case IpcMsgType::ImportDownloadParts:  handleImportDownloadParts(msg); break;
    case IpcMsgType::FlushDownload:        handleFlushDownload(msg); break;
    case IpcMsgType::GetStats:             handleGetStats(msg); break;
    case IpcMsgType::GetSpeedHistory:      handleGetSpeedHistory(msg); break;
    case IpcMsgType::GetStatsHistory:      handleGetStatsHistory(msg); break;
    case IpcMsgType::GetKnownFiles:        handleGetKnownFiles(msg); break;
    case IpcMsgType::GetPreferences:       handleGetPreferences(msg); break;
    case IpcMsgType::SetPreferences:       handleSetPreferences(msg); break;
    case IpcMsgType::ReloadPreferences:    handleReloadPreferences(msg); break;
    case IpcMsgType::ReadConfigFile:       handleReadConfigFile(msg); break;
    case IpcMsgType::WriteConfigFile:      handleWriteConfigFile(msg); break;
    case IpcMsgType::Subscribe:            handleSubscribe(msg); break;
    case IpcMsgType::GetKadContacts:       handleGetKadContacts(msg); break;
    case IpcMsgType::GetKadStatus:         handleGetKadStatus(msg); break;
    case IpcMsgType::GetKadStats:          handleGetKadStats(msg); break;
    case IpcMsgType::GetClientStats:       handleGetClientStats(msg); break;
    case IpcMsgType::BootstrapKad:         handleBootstrapKad(msg); break;
    case IpcMsgType::ImportKadNodes:       handleImportKadNodes(msg); break;
    case IpcMsgType::DisconnectKad:        handleDisconnectKad(msg); break;
    case IpcMsgType::GetKadSearches:       handleGetKadSearches(msg); break;
    case IpcMsgType::GetKadIncoming:       handleGetKadIncoming(msg); break;
    case IpcMsgType::GetKadIncomingGraph:  handleGetKadIncomingGraph(msg); break;
    case IpcMsgType::GetKadLookupHistory:  handleGetKadLookupHistory(msg); break;
    case IpcMsgType::GetNetworkInfo:       handleGetNetworkInfo(msg); break;
    case IpcMsgType::TestPorts:            handleTestPorts(msg); break;
    case IpcMsgType::GetNetworkInterfaces: handleGetNetworkInterfaces(msg); break;
    case IpcMsgType::RecheckFirewall:      handleRecheckFirewall(msg); break;
    case IpcMsgType::SyncLogs:             handleSyncLogs(msg); break;
    case IpcMsgType::Shutdown:             handleShutdown(msg); break;
    case IpcMsgType::ReloadIPFilter:       handleReloadIPFilter(msg); break;
    case IpcMsgType::UpdateIpFilterNow:    handleUpdateIpFilterNow(msg); break;
    case IpcMsgType::GetIPFilter:          handleGetIPFilter(msg); break;
    case IpcMsgType::RemoveIPFilters:      handleRemoveIPFilters(msg); break;
    case IpcMsgType::AppendIPFilter:       handleAppendIPFilter(msg); break;
    case IpcMsgType::SaveIPFilter:         handleSaveIPFilter(msg); break;
    case IpcMsgType::ReleaseIPFilter:      handleReleaseIPFilter(msg); break;
    case IpcMsgType::GetSchedules:         handleGetSchedules(msg); break;
    case IpcMsgType::SaveSchedules:        handleSaveSchedules(msg); break;
    case IpcMsgType::ScanImportFolder:     handleScanImportFolder(msg); break;
    case IpcMsgType::GetConvertJobs:       handleGetConvertJobs(msg); break;
    case IpcMsgType::FindLegacyProfiles:   handleFindLegacyProfiles(msg); break;
    case IpcMsgType::ImportLegacyProfile:  handleImportLegacyProfile(msg); break;
    case IpcMsgType::BackupConfig:         handleBackupConfig(msg); break;
    case IpcMsgType::InspectConfigBackup:  handleInspectConfigBackup(msg); break;
    case IpcMsgType::RestoreConfig:        handleRestoreConfig(msg); break;
    case IpcMsgType::GetRestoreResult:     handleGetRestoreResult(msg); break;
    case IpcMsgType::RemoveConvertJob:     handleRemoveConvertJob(msg); break;
    case IpcMsgType::RetryConvertJob:      handleRetryConvertJob(msg); break;
    case IpcMsgType::StopDownload:         handleStopDownload(msg); break;
    case IpcMsgType::OpenDownloadFile:     handleOpenDownloadFile(msg); break;
    case IpcMsgType::OpenDownloadFolder:   handleOpenDownloadFolder(msg); break;
    case IpcMsgType::MarkSearchSpam:       handleMarkSearchSpam(msg); break;
    case IpcMsgType::ResetStats:           handleResetStats(msg); break;
    case IpcMsgType::ReloadWebTemplate:    handleReloadWebTemplate(msg); break;
    case IpcMsgType::GetGeoIpStatus:       handleGetGeoIpStatus(msg); break;
    case IpcMsgType::UpdateGeoIpDatabase:  handleUpdateGeoIpDatabase(msg); break;
    case IpcMsgType::LookupHostCountries:  handleLookupHostCountries(msg); break;
    case IpcMsgType::RestoreStats:         handleRestoreStats(msg); break;
    case IpcMsgType::ProbeHttpCacheServer: handleProbeHttpCacheServer(msg); break;
    case IpcMsgType::ApplyHttpCacheConfig: handleApplyHttpCacheConfig(msg); break;
    case IpcMsgType::RenameSharedFile:     handleRenameSharedFile(msg); break;
    case IpcMsgType::DeleteSharedFile:     handleDeleteSharedFile(msg); break;
    case IpcMsgType::UnshareFile:          handleUnshareFile(msg); break;
    case IpcMsgType::SetFileShared:        handleSetFileShared(msg); break;
    case IpcMsgType::BrowseDirectory:      handleBrowseDirectory(msg); break;
    case IpcMsgType::ListFolders:          handleListFolders(msg); break;
    case IpcMsgType::CheckFolders:         handleCheckFolders(msg); break;
    case IpcMsgType::ScanShareFolders:     handleScanShareFolders(msg); break;
    case IpcMsgType::ListenIpcAddress:     handleListenIpcAddress(msg); break;
    case IpcMsgType::GetSharedDirState:    handleGetSharedDirState(msg); break;
    case IpcMsgType::GetCategories:        handleGetCategories(msg); break;
    case IpcMsgType::SetCategories:        handleSetCategories(msg); break;
    case IpcMsgType::SetCategoryStatus:    handleSetCategoryStatus(msg); break;

    case IpcMsgType::GetIndexers:          handleGetIndexers(msg); break;
    case IpcMsgType::SetIndexers:          handleSetIndexers(msg); break;
    case IpcMsgType::TestIndexer:          handleTestIndexer(msg); break;
    case IpcMsgType::GetIndexerCaps:       handleGetIndexerCaps(msg); break;
    case IpcMsgType::StartIndexerSearch:   handleStartIndexerSearch(msg); break;
    case IpcMsgType::StopIndexerSearch:    handleStopIndexerSearch(msg); break;
    case IpcMsgType::RemoveIndexerSearch:  handleRemoveIndexerSearch(msg); break;
    case IpcMsgType::GrabIndexerResult:    handleGrabIndexerResult(msg); break;
    case IpcMsgType::GetIndexerFeeds:      handleGetIndexerFeeds(msg); break;
    case IpcMsgType::SetIndexerFeeds:      handleSetIndexerFeeds(msg); break;
    case IpcMsgType::PollIndexerFeedNow:   handlePollIndexerFeedNow(msg); break;
    case IpcMsgType::ShowIndexerFeed:      handleShowIndexerFeed(msg); break;
    case IpcMsgType::GetArrFeedStatus:     handleGetArrFeedStatus(msg); break;
    case IpcMsgType::PollArrWanted:        handlePollArrWanted(msg); break;
    case IpcMsgType::InspectIndexerResult: handleInspectIndexerResult(msg); break;

    case IpcMsgType::GetNewsServers:       handleGetNewsServers(msg); break;
    case IpcMsgType::SetNewsServers:       handleSetNewsServers(msg); break;
    case IpcMsgType::TestNewsServer:       handleTestNewsServer(msg); break;
    case IpcMsgType::SetNewsServerUsage:   handleSetNewsServerUsage(msg); break;
    case IpcMsgType::GetUsenetStats:       handleGetUsenetStats(msg); break;
    case IpcMsgType::GetUsenetQueue:      handleGetUsenetQueue(msg); break;
    case IpcMsgType::AddNzb:              handleAddNzb(msg); break;
    case IpcMsgType::AddNzbUrl:           handleAddNzbUrl(msg); break;
    case IpcMsgType::CheckUsenetItem:     handleCheckUsenetItem(msg); break;
    case IpcMsgType::GetUsenetKnownTypes: handleGetUsenetKnownTypes(msg); break;
    case IpcMsgType::RemoveUsenetItem:    handleRemoveUsenetItem(msg); break;
    case IpcMsgType::PauseUsenetItem:     handlePauseUsenetItem(msg); break;
    case IpcMsgType::ResumeUsenetItem:    handleResumeUsenetItem(msg); break;
    case IpcMsgType::SetUsenetItemPriority: handleSetUsenetItemPriority(msg); break;
    case IpcMsgType::SetUsenetItemCategory: handleSetUsenetItemCategory(msg); break;
    case IpcMsgType::SetUsenetCategoryStatus: handleSetUsenetCategoryStatus(msg); break;
    case IpcMsgType::SetUsenetPaused:     handleSetUsenetPaused(msg); break;
    case IpcMsgType::SetUsenetFilesSkipped: handleSetUsenetFilesSkipped(msg); break;
    case IpcMsgType::InspectNzb:          handleInspectNzb(msg); break;
    case IpcMsgType::ClearUsenetCompleted: handleClearUsenetCompleted(msg); break;
    case IpcMsgType::FetchNzbImages:      handleFetchNzbImages(msg); break;
    case IpcMsgType::FetchNzbNfo:         handleFetchNzbNfo(msg); break;
    case IpcMsgType::LookupArchiveContents: handleLookupArchiveContents(msg); break;
    case IpcMsgType::DownloadArchiveEntries: handleDownloadArchiveEntries(msg); break;
    case IpcMsgType::SetArchiveEntries: handleSetArchiveEntries(msg); break;
    case IpcMsgType::TakeArchiveFromDisk: handleTakeArchiveFromDisk(msg); break;
    case IpcMsgType::LocateLocalCopies: handleLocateLocalCopies(msg); break;
    case IpcMsgType::FetchMetaFile:       handleFetchMetaFile(msg); break;
    case IpcMsgType::DownloadMetaResult:  handleDownloadMetaResult(msg); break;
    case IpcMsgType::GetMetaAuthStatus:   handleGetMetaAuthStatus(msg); break;
    case IpcMsgType::MetaLogin:           handleMetaLogin(msg); break;
    case IpcMsgType::MetaLogout:          handleMetaLogout(msg); break;
    case IpcMsgType::SetUsenetItemPassword: handleSetUsenetItemPassword(msg); break;
    case IpcMsgType::ListUsenetArchiveEntries: handleListUsenetArchiveEntries(msg); break;
    case IpcMsgType::GetUsenetItemDetails:     handleGetUsenetItemDetails(msg);     break;
    case IpcMsgType::SetDownloadCategory:  handleSetDownloadCategory(msg); break;
    case IpcMsgType::GetDownloadDetails:   handleGetDownloadDetails(msg); break;
    case IpcMsgType::PreviewDownload:      handlePreviewDownload(msg); break;
    case IpcMsgType::RequestClientSharedFiles: handleRequestClientSharedFiles(msg); break;
    case IpcMsgType::RequestSearchPreview: handleRequestSearchPreview(msg); break;
    case IpcMsgType::GetClientDetails:   handleGetClientDetails(msg); break;
    case IpcMsgType::GetSharedFileDetails: handleGetSharedFileDetails(msg); break;
    case IpcMsgType::GetSearchResultDetails: handleGetSearchResultDetails(msg); break;
    case IpcMsgType::GetServerState:      handleGetServerState(msg); break;
    case IpcMsgType::GetServerMessages:   handleGetServerMessages(msg); break;
    case IpcMsgType::SearchKadNotes:      handleSearchKadNotes(msg); break;
    case IpcMsgType::SetFileComment:      handleSetFileComment(msg); break;
    case IpcMsgType::GetCollectionInfo:  handleGetCollectionInfo(msg); break;
    case IpcMsgType::SaveCollection:     handleSaveCollection(msg); break;
    default:
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
            QStringLiteral("Unknown message type: %1").arg(static_cast<int>(msg.type()))));
        break;
    }
}

bool IpcClientHandler::isReopenableGui() const
{
    return isLocalGui()
        && AutoUpdater::isOwnGui(QCoreApplication::applicationDirPath(), m_guiPid, m_guiRelaunch);
}

void IpcClientHandler::onConnectionLost()
{
    m_handshaked = false;  // Prevent broadcast() from writing to this dying connection
    emit disconnected(this);
}

// ---------------------------------------------------------------------------
// Request handlers
// ---------------------------------------------------------------------------

void IpcClientHandler::handleHandshake(const IpcMessage& msg)
{
    const QString version = msg.fieldString(0);
    logInfo(QStringLiteral("IPC handshake from client, version: %1").arg(version));

    // Authenticate: required for remote clients, optional for localhost. A remote
    // client only gets here over TLS (IpcTlsServer); checked again anyway.
    if (!m_isLocal && !m_isTunnel && !m_connection->isEncrypted()) {
        logWarning(QStringLiteral("IPC auth refused — remote client without TLS"));
        stopReading();   // no further tries on this connection
        m_connection->close();
        return;
    }

    struct AuthFailRecord {
        int failures = 0;
        qint64 windowStartMs = 0;
        qint64 blockedUntilMs = 0;
    };
    static QHash<QString, AuthFailRecord> s_authFailures;
    constexpr int kAuthMaxFailures = 5;
    constexpr qint64 kAuthWindowMs = 60'000;
    constexpr qint64 kAuthBaseBackoffMs = 5'000;
    constexpr qint64 kAuthMaxBackoffMs = 300'000;
    constexpr int kAuthMapCap = 1024;

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!m_isLocal && !m_peerKey.isEmpty()) {
        const auto it = s_authFailures.constFind(m_peerKey);
        if (it != s_authFailures.constEnd() && nowMs < it->blockedUntilMs) {
            logWarning(QStringLiteral("IPC auth rate-limited for %1").arg(m_peerKey));
            sendMessage(IpcMessage::makeError(msg.seqId(), 429,
                QStringLiteral("Too many failed authentication attempts")));
            stopReading();   // no further tries on this connection
            m_connection->close();
            return;
        }
    }

    // Require a valid token for all remote clients, and for local clients when
    // they present a token (local clients may connect without one).
    const QString clientToken = msg.fieldString(1);
    const QStringList tokens = thePrefs.ipcTokens();
    if (!m_isLocal || !clientToken.isEmpty()) {
        const QByteArray given = clientToken.toUtf8();
        const bool ok = !given.isEmpty() && std::ranges::any_of(tokens, [&given](const QString& t) {
            const QByteArray want = t.toUtf8();
            return want.size() == given.size()
                && CRYPTO_memcmp(want.constData(), given.constData(),
                                 static_cast<size_t>(want.size())) == 0;
        });
        if (!ok) {
            if (!m_isLocal && !m_peerKey.isEmpty()) {
                if (s_authFailures.size() >= kAuthMapCap && !s_authFailures.contains(m_peerKey)) {
                    for (auto it = s_authFailures.begin(); it != s_authFailures.end(); ) {
                        if (nowMs - it->windowStartMs > kAuthWindowMs && nowMs >= it->blockedUntilMs)
                            it = s_authFailures.erase(it);
                        else
                            ++it;
                    }
                    if (s_authFailures.size() >= kAuthMapCap) {
                        auto oldest = s_authFailures.begin();
                        auto evictKey = [nowMs](const AuthFailRecord& r) {
                            return std::pair<qint64, qint64>{
                                r.blockedUntilMs > nowMs ? r.blockedUntilMs : 0,
                                r.windowStartMs};
                        };
                        for (auto it = oldest; ++it != s_authFailures.end(); ) {
                            if (evictKey(*it) < evictKey(*oldest))
                                oldest = it;
                        }
                        s_authFailures.erase(oldest);
                    }
                }
                auto& rec = s_authFailures[m_peerKey];
                if (nowMs - rec.windowStartMs > kAuthWindowMs && nowMs >= rec.blockedUntilMs) {
                    rec.failures = 0;
                    rec.windowStartMs = nowMs;
                }
                ++rec.failures;
                if (rec.failures >= kAuthMaxFailures) {
                    const int exp = std::min(rec.failures - kAuthMaxFailures, 6);
                    const qint64 backoff = std::min(kAuthBaseBackoffMs << exp, kAuthMaxBackoffMs);
                    rec.blockedUntilMs = nowMs + backoff;
                }
            }
            logWarning(QStringLiteral("IPC auth failed — invalid token"));
            sendMessage(IpcMessage::makeError(msg.seqId(), 403,
                QStringLiteral("Authentication failed")));
            stopReading();   // no further tries on this connection
            m_connection->close();
            return;
        }
    }
    if (!m_isLocal)
        s_authFailures.remove(m_peerKey);

    m_handshaked = true;
    m_handshakeTimer.stop();
    m_connection->setInputLimit(Ipc::MaxClientInput);
    m_connection->setMaxQueuedMessages(65536);
    // Fields 2-4: a GUI names itself, so the auto-updater can start it again
    m_isGui = msg.fieldString(2) == QStringLiteral("gui");
    m_guiPid = msg.fieldInt(3);
    m_guiRelaunch.clear();
    for (const QCborValue& v : msg.fieldArray(4))
        m_guiRelaunch.append(v.toString());

    IpcMessage reply(IpcMsgType::HandshakeOk, msg.seqId());
    reply.append(QString::fromLatin1(ProtocolVersion));
    reply.append(QStringLiteral("eMule Core Daemon"));
    // Field 2: daemon session token — random UUID per daemon process lifetime.
    // GUI uses this to detect daemon restarts and reset its per-type log checkpoints.
    reply.append(DaemonApp::sessionToken());
    // Fields 3, 4: list requests are held until the load is over — say so, and
    // which stage it is in, or the GUI shows empty lists with no explanation.
    reply.append(static_cast<bool>(theApp.loading));
    reply.append(DaemonApp::loadStage());
    // Field 5: our pid. A restart on Windows is a new process, and the GUI that
    // launched us watches the pid to tell a crash from a slow start.
    reply.append(QCoreApplication::applicationPid());
    // Field 6: --autoupdate is on
    reply.append(DaemonApp::autoUpdateEnabled());
    // Field 7: app version (field 0 is the IPC protocol); bug reports name it
    reply.append(QCoreApplication::applicationVersion());
    // Field 8: that update replaces this GUI too; it then skips its "new version" box
    reply.append(DaemonApp::autoUpdateEnabled() && isReopenableGui());
    // Field 9: the token, to pair a phone. A local GUI with its own prefs (Docker) can't
    // read it from ours; never sent to a remote client
    reply.append(isLocalGui() && !tokens.isEmpty() ? tokens.first() : QString());
    sendMessage(reply);
    emit handshakeCompleted();
}

void IpcClientHandler::handleGetDownloads(const IpcMessage& msg)
{
    // slim: the row fields a list shows, no part maps or source lists
    static const QStringList kSlimKeys{
        QStringLiteral("hash"), QStringLiteral("fileName"), QStringLiteral("fileSize"),
        QStringLiteral("completedSize"), QStringLiteral("percentCompleted"), QStringLiteral("datarate"),
        QStringLiteral("sourceCount"), QStringLiteral("transferringSrcCount"), QStringLiteral("status"),
        QStringLiteral("isPaused"), QStringLiteral("isStopped"), QStringLiteral("downPriority"),
        QStringLiteral("isAutoDownPriority"), QStringLiteral("category"), QStringLiteral("completionError"),
        QStringLiteral("timeRemaining"), QStringLiteral("addedOn"), QStringLiteral("fileType"),
        QStringLiteral("ed3kJoined"), QStringLiteral("ed3kNets")};
    const bool slim = msg.fieldCount() > 0 && msg.fieldBool(0);
    const auto md4Of = [](const PartFile& f) {
        return QByteArray(reinterpret_cast<const char*>(f.fileHash()), 16);
    };
    const auto fullRow = [&md4Of](const PartFile& f) {
        QCborMap row = toCbor(f);
        // joint download: its ed3k peers need the expand arrow too
        Ed3kBridge::appendJointCounts(row, md4Of(f));
        // #320: its candidate files (Networks column)
        Ed3kBridge::appendCandidates(row, md4Of(f));
        return row;
    };
    if (!slim && msg.fieldCount() > 1 && theApp.downloadQueue) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(m_downloadDelta.reply(
            *theApp.downloadQueue, sinceOf(msg, 1), monotonicMs(), fullRow,
            [&md4Of](const PartFile& f) { return Ed3kBridge::feedsDownload(md4Of(f)); }))));
        return;
    }
    QCborArray files;
    if (theApp.downloadQueue) {
        for (const auto* pf : theApp.downloadQueue->files()) {
            QCborMap row;
            if (slim) {
                row = toCbor(*pf);
                Ed3kBridge::appendJointCounts(row, md4Of(*pf));   // its networks
                QCborMap kept;
                for (const QString& key : kSlimKeys)
                    if (const QCborValue v = row.value(key); !v.isUndefined())
                        kept.insert(key, v);
                row = std::move(kept);
            } else {
                row = fullRow(*pf);
            }
            files.append(row);
        }
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(files)));
}

void IpcClientHandler::handleGetMediaInfo(const Ipc::IpcMessage& msg)
{
    const int seq = msg.seqId();
    auto* daemon = DaemonApp::instance();
    WebServer* server = daemon ? daemon->webServer() : nullptr;   // there with the web interface off too
    if (!server) {
        sendMessage(IpcMessage::makeError(seq, 503, QStringLiteral("The core is still loading")));
        return;
    }
    server->mediaInfo(msg.fieldString(0), msg.fieldString(1), static_cast<int>(msg.fieldInt(2)), msg.fieldBool(3))
        .then(this, [this, seq](const api::Result& result) {
            const QJsonObject body = result.body.toObject();
            if (result.ok())
                sendMessage(IpcMessage::makeResult(seq, true, QCborMap::fromJsonObject(body)));
            else
                sendMessage(IpcMessage::makeError(seq, result.status, body.value(QLatin1StringView("error"))
                                                                          .toObject().value(QLatin1StringView("message")).toString()));
        });
}

void IpcClientHandler::handleGetDownload(const IpcMessage& msg)
{
    const QString hash = msg.fieldString(0);
    if (!theApp.downloadQueue) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Download queue unavailable")));
        return;
    }

    uint8 hashBuf[16]{};
    if (!hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    const auto* pf = theApp.downloadQueue->fileByID(hashBuf);
    if (!pf) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Download not found")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(toCbor(*pf))));
}

void IpcClientHandler::handlePauseDownload(const IpcMessage& msg)
{
    sendStatus(msg, ops::pauseDownload(msg.fieldString(0)));
}

void IpcClientHandler::handleResumeDownload(const IpcMessage& msg)
{
    sendStatus(msg, ops::resumeDownload(msg.fieldString(0)));
}

void IpcClientHandler::handleCancelDownload(const IpcMessage& msg)
{
    sendStatus(msg, ops::cancelDownload(msg.fieldString(0)));
}

void IpcClientHandler::handleGetUploads(const IpcMessage& msg)
{
    // [skipWaiting]: On Queue is off screen. A popular share has thousands waiting.
    const bool withWaiting = !msg.fieldBool(0);
    QCborArray uploading;
    QCborArray waiting;
    std::vector<uint64> ed2kScores;   // per eD2K waiting row, for its rank
    SourceCountsByFile sourceCounts;
    if (theApp.uploadQueue) {
        // A slot past the active count draws its bar greyed (MFC UploadClient.cpp:57-70).
        const auto activeSlots = static_cast<uint32>(theApp.uploadQueue->maxActiveClientsShortTime());
        theApp.uploadQueue->forEachUploading([&](UpDownClient* c) {
            QCborMap m = toCbor(*c);
            const bool sending = c->uploadState() == UploadState::Uploading
                              || c->uploadState() == UploadState::Connecting;
            m.insert(QStringLiteral("upBarGreyed"), sending && c->slotNumber() > activeSlots);
            m.insert(QStringLiteral("slot"), static_cast<qint64>(c->slotNumber()));
            addSourceCounts(m, c->uploadFile(), sourceCounts);
            uploading.append(m);
        });
        if (withWaiting) {
            theApp.uploadQueue->forEachWaiting([&](UpDownClient* c) {
                QCborMap m = toCbor(*c);
                addSourceCounts(m, c->uploadFile(), sourceCounts);
                waiting.append(m);
                ed2kScores.push_back(c->queueScore());
            });
        }
    }
    // the ed3k upload queue next to eD2K's (network "ed3k")
    Ed3kUploadsBridge::appendRows(uploading, waiting, withWaiting);
    const auto* da = DaemonApp::instance();
    if (const PowerShare* power = da && da->coreSession() ? da->coreSession()->powerShare() : nullptr) {
        addEd3kSourceCounts(uploading, *power, sourceCounts);
        addEd3kSourceCounts(waiting, *power, sourceCounts);
    }
    if (withWaiting)
        addQueuePositions(uploading, waiting, ed2kScores);
    // BitTorrent peers of joined torrents (btPeersInTransfers), all torrents in single transfer mode
    Ed3kUploadsBridge::appendNetworkUploading(uploading);
    QCborMap result;
    result.insert(QStringLiteral("uploading"), uploading);
    result.insert(QStringLiteral("waiting"), waiting);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(result)));
}

void IpcClientHandler::handleGetDownloadClients(const IpcMessage& msg)
{
    // Only the sources we are receiving from: MFC's list is m_downloadingSourceList
    // (PartFile.cpp:2159-2174), not every known source.
    QCborArray clients;
    if (theApp.downloadQueue) {
        for (const auto* pf : theApp.downloadQueue->files()) {
            for (const auto* c : pf->downloadingSources())
                clients.append(toCbor(*c));
        }
    }
    Ed3kUploadsBridge::appendDownloading(clients);
    // torrent/usenet/hoster jobs joined with ed3k: their own network's clients beside the ed3k ones
    Ed3kUploadsBridge::appendNetworkDownloading(clients);
    // #320: candidate files of other networks feeding a download
    Ed3kBridge::appendCandidateDownloading(clients);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(clients)));
}

void IpcClientHandler::handleGetDownloadSources(const IpcMessage& msg)
{
    const QString key = msg.fieldString(0);
    int code = 0;
    const auto rows = DownloadInsight::sourcesOf(key, code);
    if (!rows) {
        sendMessage(IpcMessage::makeError(msg.seqId(), code,
                                          code == 503   ? QStringLiteral("Download queue unavailable")
                                          : code == 404 ? QStringLiteral("Download not found")
                                                        : QStringLiteral("Invalid hash")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true,
                                       QCborValue(msg.fieldBool(1) ? DownloadInsight::withInfo(key, *rows) : *rows)));
}

void IpcClientHandler::handleGetDownloadInsight(const IpcMessage& msg)
{
    if (const auto insight = DownloadInsight::insightOf(msg.fieldString(0)))
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, *insight));
    else
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Download not found")));
}

void IpcClientHandler::handleGetKnownClients(const IpcMessage& msg)
{
    if (msg.fieldCount() > 0)
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(
            KnownClientRows::changes(theApp.clientList, m_knownClientsDelta, sinceOf(msg, 0), monotonicMs()))));
    else
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(KnownClientRows::all(theApp.clientList))));
}

void IpcClientHandler::handleSetDownloadPriority(const IpcMessage& msg)
{
    sendStatus(msg, ops::setDownloadPriority(msg.fieldString(0),
                                             static_cast<uint8>(msg.fieldInt(1)), msg.fieldBool(2)));
}

void IpcClientHandler::handleClearCompleted(const IpcMessage& msg)
{
    // Optional hash list: the download list's Del removes just the selected completed
    // rows (MFC MPG_DELETE, DownloadListCtrl.cpp:1262); no list = Clear Completed.
    QSet<QString> only;
    for (const QCborValue& v : msg.fieldArray(0))
        only.insert(v.toString());

    if (ops::clearCompletedDownloads(only) < 0) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Download queue unavailable")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleRenameDownload(const IpcMessage& msg)
{
    sendStatus(msg, ops::renameDownload(msg.fieldString(0), msg.fieldString(1)));
}

// Mass Rename: one result row per file, so the GUI can list what failed
void IpcClientHandler::handleRenameFiles(const IpcMessage& msg)
{
    QCborArray results;
    for (const QCborValue& v : msg.fieldArray(0)) {
        const QCborArray pair = v.toArray();
        const QString hash = pair.at(0).toString();
        if (hash.size() == 64) {   // an ed3k download's root
            const QString error = Ed3kDownloadsBridge::rename(hash, pair.at(1).toString());
            results.append(QCborArray{hash, error.isEmpty(), error});
            continue;
        }
        const ops::Status st = ops::renameFile(hash, pair.at(1).toString());
        results.append(QCborArray{hash, st.ok(), st.message});
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, results));
}

void IpcClientHandler::handleMoveDownloads(const IpcMessage& msg)
{
    QStringList ids;
    for (const QCborValue& v : msg.fieldArray(1))
        ids << v.toString();
    QCborArray results;
    for (const MovedDownload& r : moveDownloads(int(msg.fieldInt(0)), ids, msg.fieldString(2)))
        results.append(QCborArray{r.id, r.error.isEmpty(), r.error});
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, results));
}

void IpcClientHandler::handleGetServers(const IpcMessage& msg)
{
    QCborArray servers;
    if (theApp.serverList) {
        for (const auto& srv : theApp.serverList->servers())
            servers.append(toCbor(*srv));
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(servers)));
}

void IpcClientHandler::handleRemoveServer(const IpcMessage& msg)
{
    if (!theApp.serverList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("ServerList unavailable")));
        return;
    }
    auto* srv = resolveServerFromMsg(msg, 0, 2);
    if (!srv) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Server not found")));
        return;
    }
    theApp.serverList->removeServer(srv);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleRemoveAllServers(const IpcMessage& msg)
{
    if (!theApp.serverList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("ServerList unavailable")));
        return;
    }
    theApp.serverList->removeAllServers();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetServerPriority(const IpcMessage& msg)
{
    if (!theApp.serverList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("ServerList unavailable")));
        return;
    }
    const auto prio = static_cast<int>(msg.fieldInt(2));
    auto* srv = resolveServerFromMsg(msg, 0, 3);
    if (!srv) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Server not found")));
        return;
    }
    srv->setPreference(static_cast<ServerPriority>(prio));
    if (srv->isStaticMember())
        theApp.serverList->saveStaticServers(
            QDir(thePrefs.configDir()).filePath(QStringLiteral("staticservers.dat")));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetServerStatic(const IpcMessage& msg)
{
    if (!theApp.serverList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("ServerList unavailable")));
        return;
    }
    const bool isStatic = msg.fieldBool(2);
    auto* srv = resolveServerFromMsg(msg, 0, 3);
    if (!srv) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Server not found")));
        return;
    }
    srv->setStaticMember(isStatic);
    theApp.serverList->saveStaticServers(
        QDir(thePrefs.configDir()).filePath(QStringLiteral("staticservers.dat")));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetServerEnabled(const IpcMessage& msg)
{
    if (!theApp.serverList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("ServerList unavailable")));
        return;
    }
    auto* srv = resolveServerFromMsg(msg, 0, 3);
    if (!srv) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Server not found")));
        return;
    }
    if (msg.fieldBool(2))
        srv->resetFailedCount();   // a fresh start, or the next failure disables it again
    else
        srv->setDisabled(true);
    theApp.serverList->notifyServerUpdated(srv);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleAddServer(const IpcMessage& msg)
{
    // Optional 4th field: the other-family address of a dual-stack server.
    const ops::AddServerOutcome out = ops::addServer(
        msg.fieldString(0), static_cast<uint16>(msg.fieldInt(1)), msg.fieldString(2),
        msg.fieldString(3));
    if (!out.status.ok()) {
        sendMessage(IpcMessage::makeError(
            msg.seqId(), out.lanFiltered ? ErrServerLanFiltered : out.status.code,
            out.status.message));
        return;
    }
    // false: it was already listed
    sendMessage(IpcMessage::makeResult(msg.seqId(), out.added));
}

void IpcClientHandler::handleSetServerOrder(const IpcMessage& msg)
{
    if (!theApp.serverList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("ServerList unavailable")));
        return;
    }
    // Payload field 0: a CBOR array of [ip:int64, port:int64] pairs in the desired
    // display order (#24), each optionally followed by the literal address at index 2 —
    // the only form that identifies an IPv6 server. Reorder and persist immediately.
    const QCborArray entries = msg.fieldArray(0);
    std::vector<std::pair<Address, uint16>> order;
    order.reserve(static_cast<size_t>(entries.size()));
    for (const QCborValue& e : entries) {
        const QCborArray pair = e.toArray();
        if (pair.size() < 2)
            continue;
        Address addr;
        if (pair.size() >= 3)
            addr = Address::fromString(pair.at(2).toString());
        if (addr.isNull())
            addr = Address::fromNetworkOrder(static_cast<uint32>(pair.at(0).toInteger()));
        order.emplace_back(addr, static_cast<uint16>(pair.at(1).toInteger()));
    }
    theApp.serverList->applyUserOrder(order);
    theApp.serverList->saveServerMet(
        QDir(thePrefs.configDir()).filePath(QStringLiteral("server.met")));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleGetConnection(const IpcMessage& msg)
{
    QCborMap info;
    // ED2K-only: the GUI maps this onto its eD2K status indicator and the
    // Connect/Disconnect button — theApp.isConnected() is true for Kad too.
    info.insert(QStringLiteral("connected"),
                theApp.serverConnect && theApp.serverConnect->isConnected());
    info.insert(QStringLiteral("connecting"),
                theApp.serverConnect && theApp.serverConnect->isConnecting());
    info.insert(QStringLiteral("firewalled"), theApp.isFirewalled());
    // Per-network eD2K LowID — "firewalled" above is the combined ed2k+kad state and
    // goes false as soon as Kad is open, so it cannot drive the eD2K LowID indicators.
    info.insert(QStringLiteral("lowID"),
                theApp.serverConnect && theApp.serverConnect->isConnected()
                    && theApp.serverConnect->isLowID());
    info.insert(QStringLiteral("clientID"),   static_cast<qint64>(theApp.ed2kClientID()));
    insertBindState(info);
    ops::insertListenPorts(info);

    if (theApp.serverConnect) {
        const auto* srv = theApp.serverConnect->currentServer();
        if (srv)
            info.insert(QStringLiteral("server"), QCborValue(toCbor(*srv)));
    }

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(info)));
}

void IpcClientHandler::handleGetServerState(const IpcMessage& msg)
{
    QCborMap info;
    // ED2K-only — see handleGetConnection().
    bool connected = theApp.serverConnect && theApp.serverConnect->isConnected();
    info.insert(QStringLiteral("connected"),  connected);
    info.insert(QStringLiteral("connecting"),
                theApp.serverConnect && theApp.serverConnect->isConnecting());
    info.insert(QStringLiteral("firewalled"), theApp.isFirewalled());
    // Per-network eD2K LowID — see handleGetConnection().
    info.insert(QStringLiteral("lowID"),
                theApp.serverConnect && theApp.serverConnect->isConnected()
                    && theApp.serverConnect->isLowID());
    info.insert(QStringLiteral("clientID"),   static_cast<qint64>(theApp.ed2kClientID()));
    insertBindState(info);
    if (connected && theApp.serverConnect) {
        info.insert(QStringLiteral("publicIP"),
                    static_cast<qint64>(theApp.publicIP()));
        info.insert(QStringLiteral("publicIPv6"), theApp.publicIPv6().toString());
        ops::insertOwnCountries(info);
        info.insert(QStringLiteral("obfuscated"),
                    theApp.serverConnect->isConnectedObfuscated());
        if (const auto* srv = theApp.serverConnect->currentServer()) {
            info.insert(QStringLiteral("serverIP"), static_cast<qint64>(srv->ipAddress().toNetworkUint32()));
            info.insert(QStringLiteral("serverAddr"), srv->ipAddress().toString());
            info.insert(QStringLiteral("serverPort"), static_cast<qint64>(srv->port()));
            info.insert(QStringLiteral("serverId"), static_cast<qint64>(srv->serverId()));
            info.insert(QStringLiteral("serverName"), srv->name());
            info.insert(QStringLiteral("serverUsers"), static_cast<qint64>(srv->users()));
            info.insert(QStringLiteral("serverDescription"), srv->description());
            // "Search Related Files" is offered only on a server that answers it
            info.insert(QStringLiteral("serverRelatedSearch"), srv->supportsRelatedSearch());
            // The address this session dialed: a dual-stack server may be on its IPv6
            info.insert(QStringLiteral("serverAddress"),
                        srv->hasDynIP() ? srv->address()
                                        : theApp.serverConnect->sessionAddress().toString());
            info.insert(QStringLiteral("serverVersion"), srv->version());
            info.insert(QStringLiteral("serverUsers"), static_cast<qint64>(srv->users()));
            info.insert(QStringLiteral("serverFiles"), static_cast<qint64>(srv->files()));
        }
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(info)));
}

void IpcClientHandler::handleGetServerMessages(const IpcMessage& msg)
{
    // Replay for the Server Info pane: the daemon outlives the GUI, so a GUI that
    // starts against a running daemon would otherwise show an empty pane even
    // though the server greeting arrived long ago. fromId lets a GUI that merely
    // reconnected skip what it already displayed instead of duplicating it.
    const qint64 fromId = msg.fieldInt(0);

    QCborArray entries;
    for (const auto& [id, type, text] : CoreNotifierBridge::serverMessageHistory())
        if (id > fromId)
            entries.append(QCborArray{id, static_cast<qint64>(type), text});

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(entries)));
}

void IpcClientHandler::handleSearchKadNotes(const IpcMessage& msg)
{
    const QString hash = msg.fieldString(0);
    const QString fileName = msg.fieldString(1); // optional; shown in the Kad search list
    // an ed3k download's Details: its root (64 hex), NOTE records on ed3k Kad
    if (const QByteArray root = QByteArray::fromHex(hash.toLatin1()); hash.size() == 64 && root.size() == 32) {
        if (!theApp.ed3kConnected || !theApp.ed3kConnected()) {
            sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(tr("ed3k is not connected."))));
            return;
        }
        // was: theApp.ed3kSearchNotes(root) alone; a download also looks up its names and tags
        if (!Ed3kDownloadsBridge::searchKad(root) && (!theApp.ed3kSearchNotes || !theApp.ed3kSearchNotes(root))) {
            sendMessage(IpcMessage::makeResult(msg.seqId(), false,
                QCborValue(tr("Another search is already in progress. Please try again later!"))));
            return;
        }
        sendMessage(IpcMessage::makeResult(msg.seqId(), true));
        return;
    }
    if (hash.size() != 32) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }

    const QByteArray hashBytes = QByteArray::fromHex(hash.toLatin1());
    if (hashBytes.size() != 16) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }

    // an ed3k row: its NOTE records on ed3k Kad, not eD2K Kad (its hash is half its root)
    if (const QByteArray root = theApp.searchList
            ? theApp.searchList->ed3kRootOf(reinterpret_cast<const uint8*>(hashBytes.constData()))
            : QByteArray();
        !root.isEmpty()) {
        if (!theApp.ed3kConnected || !theApp.ed3kConnected()) {
            sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(tr("ed3k is not connected."))));
            return;
        }
        if (!theApp.ed3kSearchNotes || !theApp.ed3kSearchNotes(root)) {
            sendMessage(IpcMessage::makeResult(msg.seqId(), false,
                QCborValue(tr("Another search is already in progress. Please try again later!"))));
            return;
        }
        sendMessage(IpcMessage::makeResult(msg.seqId(), true));
        return;
    }

    if (rejectIfKadUnavailable(msg, /*requireConnected*/ true))
        return;

    kad::UInt128 target;
    target.setValueBE(reinterpret_cast<const uint8*>(hashBytes.constData()));

    // prepareLookup returns null when a notes lookup for this file is already running.
    if (kad::SearchManager::prepareLookup(kad::SearchType::Notes, true, target, fileName) == nullptr) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false,
            QCborValue(tr("Another search is already in progress. Please try again later!"))));
        return;
    }

    // Let any search result for this hash render "(Kad search in progress...)".
    // MFC does the same right after PrepareLookup (CommentDialogLst.cpp:174-177).
    if (theApp.searchList)
        theApp.searchList->setNotesSearchStatus(
            reinterpret_cast<const uint8*>(hashBytes.constData()), true);

    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetFileComment(const IpcMessage& msg)
{
    // Field 0 is one hash or a list of them (a multi-selection sheet, #123)
    QStringList hashes;
    if (const QCborValue first = msg.field(0); first.isArray()) {
        for (const QCborValue& v : first.toArray())
            hashes << v.toString();
    } else {
        hashes << first.toString();
    }
    const bool keepEmpty = msg.fieldCount() > 3 && msg.fieldBool(3);

    int applied = 0;
    const ops::Status st = ops::setFileComments(hashes, msg.fieldString(1),
                                                msg.fieldInt(2),
                                                keepEmpty, &applied);
    sendMessage(st.ok() ? IpcMessage::makeResult(msg.seqId(), true, applied)
                        : IpcMessage::makeError(msg.seqId(), st.code, st.message));
}

void IpcClientHandler::handleConnectToServer(const IpcMessage& msg)
{
    if (msg.fieldCount() >= 4 && msg.fieldBool(3)) {
        sendStatus(msg, ops::connectToIndexNode(resolveServerFromMsg(msg, 0, 2)));
        return;
    }
    // If IP and port fields are provided, connect to a specific server
    Server* srv = nullptr;
    if (msg.fieldCount() >= 2 && theApp.serverConnect && BindAddress::outboundAllowed()) {
        if (!theApp.serverList) {
            sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("ServerList unavailable")));
            return;
        }
        srv = resolveServerFromMsg(msg, 0, 2);
        if (!srv) {
            sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Server not found")));
            return;
        }
    }
    // No fields — connect to any server
    resumeBt();
    sendStatus(msg, ops::connectToServer(srv));
}

void IpcClientHandler::handleDisconnectFromServer(const IpcMessage& msg)
{
    // ip, port, addr as ConnectToServer: the server list's Disconnect of one server
    if (msg.fieldCount() >= 2 && theApp.serverList) {
        Server* srv = resolveServerFromMsg(msg, 0, 2);
        if (!srv) {
            sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Server not found")));
            return;
        }
        sendStatus(msg, ops::disconnectFromServer(srv));
        return;
    }
    sendStatus(msg, ops::disconnectFromServer());
}

void IpcClientHandler::handleStartSearch(const IpcMessage& msg)
{
    if (!theApp.searchList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("SearchList unavailable")));
        return;
    }

    SearchParams params;
    params.expression      = msg.fieldString(0);
    params.fileType        = msg.fieldString(1);
    params.type            = static_cast<SearchType>(msg.fieldInt(2));
    params.minSize         = static_cast<uint64>(msg.fieldInt(3));
    params.maxSize         = static_cast<uint64>(msg.fieldInt(4));
    params.availability    = static_cast<uint32>(msg.fieldInt(5));
    params.extension       = msg.fieldString(6);
    params.completeSources = static_cast<uint32>(msg.fieldInt(7));
    params.codec           = msg.fieldString(8);
    params.minBitrate      = static_cast<uint32>(msg.fieldInt(9));
    params.minLength       = static_cast<uint32>(msg.fieldInt(10));
    params.title           = msg.fieldString(11);
    params.album           = msg.fieldString(12);
    params.artist          = msg.fieldString(13);
    // Meta API networks asked beside an ED2K / Kad search (kBlendMeta* bits)
    if (canBlendMetaSearch(params.type))
        params.blendMeta = static_cast<uint8>(msg.fieldInt(14) & (kBlendMetaUsenet | kBlendMetaTorrent | kBlendMetaWeb));
    params.targetKeyword = msg.fieldString(15).trimmed();
    params.ed3kIndexOnly = isEd3kSearchType(params.type) && msg.fieldInt(16) != 0;
    static_cast<MediaFilter&>(params) = mediaFilterFrom(msg, 17);

    // Shared with REST and the web interface: search/SearchStarter.
    const SearchStartResult outcome = startSearch(*theApp.searchList, params);
    if (!outcome.ok) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(outcome.error)));
        return;
    }

    QCborMap result;
    result.insert(QStringLiteral("searchID"), static_cast<qint64>(outcome.searchID));
    result.insert(QStringLiteral("started"), outcome.started);
    // Not sent yet is not an error any more: it waits and goes out by itself.
    result.insert(QStringLiteral("state"), static_cast<int>(outcome.state));
    result.insert(QStringLiteral("reason"), outcome.reason);
    // The network actually used — Automatic has been resolved by now, and the GUI
    // needs it for the tab icon.
    result.insert(QStringLiteral("type"), static_cast<int>(outcome.type));
    if (!outcome.keyword.isEmpty()) {
        // Tells the GUI which keyword was used instead of the expression's first
        result.insert(QStringLiteral("keyword"), outcome.keyword);
        result.insert(QStringLiteral("primaryKeyword"), outcome.primaryKeyword);
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(result)));
}

void IpcClientHandler::handleGetSearchResults(const IpcMessage& msg)
{
    if (!theApp.searchList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("SearchList unavailable")));
        return;
    }

    const auto searchID = static_cast<uint32>(msg.fieldInt(0));
    // A running search is refetched several times a second: send only what changed
    // since the stamp the client holds. A stamp from before a restart is ahead of
    // ours and means "everything".
    const uint64 stampNow = theApp.searchList->changeSeq();
    auto since = static_cast<uint64>(std::max<qint64>(msg.fieldInt(1), 0));
    if (since > stampNow)
        since = 0;

    // A browsed peer's list has no cap: in parts, well inside Ipc::MaxPayloadSize
    constexpr size_t kMaxRowsPerReply = 4000;
    const auto page = theApp.searchList->resultsSince(searchID, since, kMaxRowsPerReply);

    QCborArray results;
    std::optional<QHash<QByteArray, QByteArray>> sharedRoots;
    MetaKnownTypes metaTypes;
    for (const SearchFile* sf : page.rows) {
        QCborMap m = toCbor(*sf);
        // what our own copy says goes before what others state
        const auto addLocalLanguages = [&m](const uint8* md4) {
            const auto add = [&](uint8 tag, const QString& key) {
                if (const QStringList own = ops::localLanguagesOf(md4, tag); !own.isEmpty()) {
                    m.insert(key, QCborArray::fromStringList(own));
                    m.insert(QString(key + QStringLiteral("Own")), true);
                }
            };
            add(FT_AUDIOLANGUAGES, QStringLiteral("audioLanguages"));
            add(FT_SUBTITLELANGUAGES, QStringLiteral("subtitleLanguages"));
        };
        if (sf->isEd3kResult()) {
            QString folder;
            const auto t = determineEd3kKnownType(sf->ed3kRoot(), sf->ed3kEd2k(), sharedRoots, folder);
            m.insert(QStringLiteral("knownType"), static_cast<int>(t));
            m.insert(QStringLiteral("localFolder"), folder);
            const QByteArray md4 = sf->ed3kEd2k().size() == 16 ? sf->ed3kEd2k()
                                 : sharedRoots ? sharedRoots->value(sf->ed3kRoot()) : QByteArray();
            if (md4.size() == 16)
                addLocalLanguages(reinterpret_cast<const uint8*>(md4.constData()));
        } else if (const auto t = sf->isMetaResult() ? metaTypes.of(sf->fileHash()) : std::nullopt) {
            m.insert(QStringLiteral("knownType"), static_cast<int>(*t));
        } else {
            m.insert(QStringLiteral("knownType"),
                     static_cast<int>(determineKnownType(sf->fileHash())));
            m.insert(QStringLiteral("localFolder"), localFolderOf(sf->fileHash()));
            addLocalLanguages(sf->fileHash());
        }
        results.append(m);
    }
    // total lets the client notice a row that left: a delta cannot say so
    IpcMessage reply = IpcMessage::makeResult(msg.seqId(), true, QCborValue(results));
    reply.append(static_cast<qint64>(page.stamp));
    reply.append(page.total);
    reply.append(page.more);
    sendMessage(reply);
}

void IpcClientHandler::handleSearchMore(const IpcMessage& msg)
{
    const bool asked = theApp.searchList
        && searchMore(*theApp.searchList, static_cast<uint32>(msg.fieldInt(0)));
    sendMessage(IpcMessage::makeResult(msg.seqId(), asked));
}

void IpcClientHandler::handleStopSearch(const IpcMessage& msg)
{
    if (theApp.searchList)
        stopSearch(*theApp.searchList, static_cast<uint32>(msg.fieldInt(0)));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleRemoveSearch(const IpcMessage& msg)
{
    if (!theApp.searchList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("SearchList unavailable")));
        return;
    }
    removeSearch(*theApp.searchList, static_cast<uint32>(msg.fieldInt(0)));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// MFC CSearchList::RemoveResult: one list entry — a file, or one of its names.
void IpcClientHandler::handleRemoveSearchResult(const IpcMessage& msg)
{
    if (!theApp.searchList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("SearchList unavailable")));
        return;
    }
    uint8 hashBuf[16]{};
    if (!hexToHash(msg.fieldString(1), hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    SearchFile* file = theApp.searchList->searchFileByHash(hashBuf,
                                                           static_cast<uint32>(msg.fieldInt(0)));
    const QString name = msg.fieldString(2);
    if (file && !name.isEmpty()) {
        SearchFile* named = nullptr;
        for (SearchFile* child : file->listChildren()) {
            if (child->fileName() == name) {
                named = child;
                break;
            }
        }
        file = named;
    }
    // Already gone is fine: the GUI's row is what the user removed
    if (file)
        theApp.searchList->removeResult(file);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleClearAllSearches(const IpcMessage& msg)
{
    if (!theApp.searchList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("SearchList unavailable")));
        return;
    }
    clearAllSearches(*theApp.searchList);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

namespace {

/// The search file behind a GUI row. A tab restored from disk has no search any more
/// (searchID 0): its rows send themselves along (@p row, SearchResultRow::fileRef())
/// and are kept by hash, so the row can still be shown, commented on and marked.
SearchFile* searchFileForRow(const uint8* hash, uint32 searchID, const QCborValue& row)
{
    if (SearchFile* file = theApp.searchList->searchFileByHash(hash, searchID))
        return file;
    if (searchID != 0)
        return nullptr;
    if (SearchFile* file = theApp.searchList->restoredFile(hash))
        return file;

    const QCborMap ref = row.toMap();
    const QString name = ref.value(QLatin1StringView("name")).toString();
    if (name.isEmpty())
        return nullptr;

    auto file = std::make_unique<SearchFile>();
    file->setKadResult(ref.value(QLatin1StringView("isKad")).toBool());
    file->setFileHash(hash);
    file->setFileName(name, true);
    file->setFileSize(static_cast<uint64>(ref.value(QLatin1StringView("size")).toInteger()));
    if (const QString type = ref.value(QLatin1StringView("type")).toString(); !type.isEmpty())
        file->setFileType(type);
    file->addSources(static_cast<uint32>(ref.value(QLatin1StringView("sources")).toInteger()));
    file->addCompleteSources(
        static_cast<uint32>(ref.value(QLatin1StringView("completeSources")).toInteger()));
    if (ref.value(QLatin1StringView("isSpam")).toBool())
        file->setSpamRating(SEARCH_SPAM_THRESHOLD);
    file->setDirectory(ref.value(QLatin1StringView("directory")).toString());
    file->setPreviewPossible(ref.value(QLatin1StringView("previewPossible")).toBool());

    // What a download is seeded with (ipc toCbor: insertDownloadSeed)
    for (const QCborValue& value : ref.value(QLatin1StringView("clients")).toArray()) {
        const QCborArray c = value.toArray();
        const SearchFile::SClient client{static_cast<uint32>(c.at(0).toInteger()),
                                         static_cast<uint16>(c.at(1).toInteger()),
                                         static_cast<uint32>(c.at(2).toInteger()),
                                         static_cast<uint16>(c.at(3).toInteger())};
        if (client.ip != 0 && client.port != 0)
            file->addClient(client);
    }
    std::array<uint8, kAICHHashSize> aich{};
    if (decodeBase32(ref.value(QLatin1StringView("aichSeed")).toString(), aich.data(), aich.size())
            == aich.size()) {
        file->fileIdentifier().setAICHHash(AICHHash(aich.data()));
        if (ref.value(QLatin1StringView("aichVouched")).toBool())
            file->setAICHVouchedDirectly();
        for (const QCborValue& voter : ref.value(QLatin1StringView("aichVoters")).toArray())
            file->addAICHVoter(Address::fromString(voter.toString()));
    }

    // The media tags are all a result's tag list holds once name, size, type and the
    // counts are taken out of it.
    static constexpr std::pair<QLatin1StringView, uint8> strTags[] = {
        {QLatin1StringView("artist"), FT_MEDIA_ARTIST},
        {QLatin1StringView("album"), FT_MEDIA_ALBUM},
        {QLatin1StringView("title"), FT_MEDIA_TITLE},
        {QLatin1StringView("codec"), FT_MEDIA_CODEC}};
    for (const auto& [key, tagId] : strTags) {
        if (const QString value = ref.value(key).toString(); !value.isEmpty())
            file->setStrTagValue(tagId, value);
    }
    static constexpr std::pair<QLatin1StringView, uint8> intTags[] = {
        {QLatin1StringView("length"), FT_MEDIA_LENGTH},
        {QLatin1StringView("bitrate"), FT_MEDIA_BITRATE}};
    for (const auto& [key, tagId] : intTags) {
        if (const qint64 value = ref.value(key).toInteger(); value > 0)
            file->setIntTagValue(tagId, static_cast<uint32>(value));
    }
    // an ed3k row (SearchResultRow::fileRef): its root keys the notes and the details
    const QByteArray ed3kRoot = QByteArray::fromHex(ref.value(QLatin1StringView("ed3kRoot")).toString().toLatin1());
    if (ed3kRoot.size() == 32 && ed3kRoot.left(16) == QByteArray(reinterpret_cast<const char*>(hash), 16)) {
        const QByteArray md4 = QByteArray::fromHex(ref.value(QLatin1StringView("ed3kEd2k")).toString().toLatin1());
        file->setEd3k(ed3kRoot, md4.size() == 16 ? md4 : QByteArray());
        file->setEd3kSet(static_cast<uint32>(std::max<qint64>(0, ref.value(QLatin1StringView("ed3kSetFiles")).toInteger())),
                         static_cast<uint64>(std::max<qint64>(0, ref.value(QLatin1StringView("ed3kSetSize")).toInteger())));
    }
    return theApp.searchList->adoptRestoredFile(std::move(file));
}

/// A download started from a restored tab's row: the sources and the AICH root the
/// row kept, as a live search result would hand them over.
void seedFromRestoredRow(const QString& hashHex, uint32 searchID, const QCborValue& row)
{
    uint8 hash[16]{};
    if (searchID != 0 || !row.isMap() || !theApp.searchList || !hexToHash(hashHex, hash))
        return;
    PartFile* file = theApp.downloadQueue->fileByID(hash);
    const SearchFile* result = searchFileForRow(hash, 0, row);
    if (!file || !result)
        return;
    theApp.downloadQueue->seedFromSearchResult(file, *result);
    // The names it was found under; the kept file has no child rows to carry them
    QStringList names;
    for (const QCborValue& name : row.toMap().value(QLatin1StringView("names")).toArray())
        names.push_back(name.toString());
    file->addObservedNames(names);
}

} // namespace

void IpcClientHandler::handleDownloadSearchFile(const IpcMessage& msg)
{
    // Field 4: the search window's "->" category (MFC SearchResultsWnd.cpp:542); field 5:
    // the search the row belongs to, 0 from link senders and restored tabs; field 6:
    // start paused, absent or null = the "add new files paused" option decides; field 7:
    // the row itself, from a restored tab (see searchFileForRow).
    const std::optional<bool> paused = msg.field(6).isBool()
        ? std::optional<bool>(msg.fieldBool(6)) : std::nullopt;
    const ops::AddOutcome out = ops::addDownloadFromSearch(
        msg.fieldString(0), msg.fieldString(1), static_cast<uint64>(msg.fieldInt(2)),
        msg.fieldString(3), msg.fieldInt(4), static_cast<uint32>(msg.fieldInt(5)), paused);
    if (!out.status.ok()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), out.status.code, out.status.message));
        return;
    }
    seedFromRestoredRow(msg.fieldString(0), static_cast<uint32>(msg.fieldInt(5)), msg.field(7));
    sendMessage(IpcMessage::makeResult(msg.seqId(), out.added));
}

void IpcClientHandler::handleGetKnownTypes(const IpcMessage& msg)
{
    QStringList keys;
    for (const auto& val : msg.fieldArray(0))
        keys.append(val.toString());
    QStringList folders;
    QCborArray types;
    for (const int t : knownTypesOf(keys, &folders))
        types.append(t);
    IpcMessage reply = IpcMessage::makeResult(msg.seqId(), true, QCborValue(types));
    reply.append(QCborValue(QCborArray::fromStringList(folders)));
    sendMessage(reply);
}

QList<int> IpcClientHandler::knownTypesOf(const QStringList& keys, QStringList* folders)
{
    QList<int> types;
    types.reserve(keys.size());
    uint8 hashBuf[16]{};
    std::optional<QHash<QByteArray, QByteArray>> sharedRoots;
    MetaKnownTypes metaTypes;
    for (const QString& key : keys) {
        int type = 0;
        QString folder;
        // ed3k row: "<root hex>" or "<root hex>:<MD4 hex>"
        if (key.size() == 64 || (key.size() == 97 && key.at(64) == u':')) {
            const QByteArray root = QByteArray::fromHex(key.left(64).toLatin1());
            const QByteArray md4 = key.size() == 97 ? QByteArray::fromHex(key.mid(65).toLatin1()) : QByteArray();
            type = static_cast<int>(determineEd3kKnownType(root, md4, sharedRoots, folder));
        } else if (key.startsWith(QStringLiteral("bt:"))) {
            // torrent id: in the list, or its history (BtBridge::knownTypeOf)
            const int t = BtBridge::knownTypeOf(key);
            type = t != 0 ? t : static_cast<int>(SearchFile::KnownType::Unknown);
        } else if (hexToHash(key, hashBuf)) {
            if (const auto t = metaTypes.of(hashBuf)) {
                type = static_cast<int>(*t);
            } else {
                type = static_cast<int>(determineKnownType(hashBuf));
                if (folders)
                    folder = localFolderOf(hashBuf);
            }
        }
        types.append(type);
        if (folders)
            folders->append(folder);
    }
    return types;
}

void IpcClientHandler::handleFindSimilarFiles(const IpcMessage& msg)
{
    // [name, hash?, excludeSame?]: Similar Files tab
    ops::findSimilarFiles(msg.fieldString(0), msg.fieldString(1), msg.fieldBool(2), this,
                          [this, seqId = msg.seqId()](const std::vector<ops::SimilarFile>& found) {
        QCborArray rows;
        for (const ops::SimilarFile& f : found)
            rows.append(QCborMap{{QStringLiteral("name"), f.name},
                                 {QStringLiteral("hash"), f.hash},
                                 {QStringLiteral("size"), static_cast<qint64>(f.size)},
                                 {QStringLiteral("folder"), f.folder},
                                 {QStringLiteral("status"), f.knownType},
                                 {QStringLiteral("score"), f.score}});
        sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(rows)));
    });
}

void IpcClientHandler::handleGetSharedFiles(const IpcMessage& msg)
{
    // [afterHash, limit] — a page of the list in hash order, starting behind afterHash.
    // A share of some ten thousand files does not fit one IPC frame, so a client that
    // wants all of it asks page by page; the hash cursor stays right while files come
    // and go between the pages. No fields: everything in one reply, as before.
    // Third field: a filtered window by name with few fields (the phone app).
    const bool window = msg.fieldCount() > 2;
    uint8 afterHash[16]{};
    const bool hasCursor = !window && hexToHash(msg.fieldString(0), afterHash);
    const qint64 limit = std::max<qint64>(msg.fieldInt(1), 0);

    const auto less = [](const uint8* a, const uint8* b) { return std::memcmp(a, b, 16) < 0; };

    // Collected under the map lock, built outside it. Only what lies behind the cursor:
    // was: every page gathered, deduplicated and sorted the whole share.
    std::vector<KnownFile*> rest;
    qint64 total = 0;
    const auto collect = [&](KnownFile* kf) {
        ++total;
        if (!hasCursor || less(afterHash, kf->fileHash()))
            rest.push_back(kf);
    };
    if (theApp.sharedFileList)
        theApp.sharedFileList->forEachFile(collect);
    // Also include PartFiles with at least some completed data
    if (theApp.downloadQueue) {
        for (auto* pf : theApp.downloadQueue->files()) {
            // a shared one was in the map walk already
            if (static_cast<uint64>(pf->completedSize()) > 0
                && !(theApp.sharedFileList && theApp.sharedFileList->getFileByID(pf->fileHash())))
                collect(pf);
        }
    }

    if (window) {
        constexpr qint64 kMaxWindow = 5000;
        const QCborMap q = msg.fieldMap(2);
        const SharedFilesQuery query{
            q.value(QStringLiteral("text")).toString().split(u' ', Qt::SkipEmptyParts),
            q.value(QStringLiteral("type")).toString(),
            q.value(QStringLiteral("offset")).toInteger(), std::min(limit, kMaxWindow)};
        QCborMap reply = sharedFilesWindow(std::move(rest), query, sharedFileLoads());
        reply.insert(QStringLiteral("total"), total);
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(reply)));
        return;
    }

    const auto byHash = [&](const KnownFile* a, const KnownFile* b) { return less(a->fileHash(), b->fileHash()); };
    const auto remaining = static_cast<qint64>(rest.size());
    const qint64 count = limit > 0 ? std::min(limit, remaining) : remaining;
    if (count < remaining)
        std::ranges::nth_element(rest, rest.begin() + count, byHash);
    std::ranges::sort(rest.begin(), rest.begin() + count, byHash);

    // One pass over the upload queue and one resolution of the share rules for the
    // whole reply, not one of each per file.
    const auto loads = sharedFileLoads();
    const SharedFileList::ShareRules rules = theApp.sharedFileList
        ? theApp.sharedFileList->shareRules() : SharedFileList::ShareRules{};

    QCborArray files;
    for (auto it = rest.begin(); it != rest.begin() + count; ++it) {
        const auto loadIt = loads.find(MD4Key((*it)->fileHash()));
        files.append(sharedFileRow(*it, rules, loadIt != loads.end() ? loadIt->second : SharedFileLoad{}));
    }

    QCborMap result;
    result.insert(QStringLiteral("files"), files);
    result.insert(QStringLiteral("more"), count < remaining);
    result.insert(QStringLiteral("total"), total);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(result)));
}

void IpcClientHandler::handleSetPowerShareMode(const IpcMessage& msg)
{
    const ops::Status st = ops::setPowerShareMode(msg.fieldString(0), static_cast<int>(msg.fieldInt(1)));
    sendMessage(st.ok() ? IpcMessage::makeResult(msg.seqId(), true)
                        : IpcMessage::makeError(msg.seqId(), st.code, st.message));
}

void IpcClientHandler::handleSetSharedFileCategory(const IpcMessage& msg)
{
    const ops::Status st = ops::setSharedFileCategory(msg.fieldString(0), static_cast<int>(msg.fieldInt(1)));
    sendMessage(st.ok() ? IpcMessage::makeResult(msg.seqId(), true)
                        : IpcMessage::makeError(msg.seqId(), st.code, st.message));
}

void IpcClientHandler::handleSetSharedFilePriority(const IpcMessage& msg)
{
    const ops::Status st = ops::setSharedFilePriority(
        msg.fieldString(0), static_cast<uint8>(msg.fieldInt(1)), msg.fieldBool(2));
    sendMessage(st.ok() ? IpcMessage::makeResult(msg.seqId(), true)
                        : IpcMessage::makeError(msg.seqId(), st.code, st.message));
}

void IpcClientHandler::handleReloadSharedFiles(const IpcMessage& msg)
{
    // Field 0 set: re-read the media tags instead of rescanning (MFC Ctrl+Reload).
    if (theApp.sharedFileList) {
        if (msg.fieldCount() > 0 && msg.fieldBool(0))
            theApp.sharedFileList->rebuildMetaData();
        else
            theApp.sharedFileList->reload();
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleRetryFailedHashes(const IpcMessage& msg)
{
    const int count = theApp.sharedFileList ? theApp.sharedFileList->retryFailedHashes() : 0;
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, count));
}

void IpcClientHandler::handleGetHashingFiles(const IpcMessage& msg)
{
    // the list is for a view: a share of 100k new files sends the head only
    constexpr qint64 kDefaultLimit = 2000;
    constexpr qint64 kMaxLimit = 10000;
    const qint64 asked = msg.fieldCount() > 0 ? msg.fieldInt(0) : kDefaultLimit;
    const auto limit = static_cast<size_t>(std::clamp<qint64>(asked > 0 ? asked : kDefaultLimit, 1, kMaxLimit));
    QCborMap reply;
    QCborArray rows;
    if (theApp.sharedFileList) {
        for (const auto& row : theApp.sharedFileList->hashQueue(limit)) {
            QCborMap m;
            m.insert(QStringLiteral("path"), row.path);
            m.insert(QStringLiteral("size"), static_cast<qint64>(row.size));
            m.insert(QStringLiteral("done"), static_cast<qint64>(row.done));
            m.insert(QStringLiteral("state"), static_cast<int>(row.state));
            rows.append(m);
        }
    }
    // ed3k hashes the files eD2K knows already in its own queue; rows `net` 1
    qint64 total = theApp.sharedFileList ? theApp.sharedFileList->getHashingCount() : 0;
    Ed3kBridge::appendHashQueue(rows, static_cast<qsizetype>(limit) - rows.size(), total);
    reply.insert(QStringLiteral("total"), total);
    reply.insert(QStringLiteral("rows"), rows);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, reply));
}

void IpcClientHandler::handleRehashAllSharedFiles(const IpcMessage& msg)
{
    if (!theApp.sharedFileList) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false));
        return;
    }
    const int queued = theApp.sharedFileList->rehashAllFiles();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(queued)));
}

void IpcClientHandler::handleMigrateEd2kCompat(const IpcMessage& msg)
{
#ifdef EMULE_HAVE_ED3K
    const bool apply = msg.fieldBool(0);
    QString error;
    const auto derived = ed3k::derivedUserHash(thePrefs.configDir(), &error);
    if (!derived) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborMap{{QStringLiteral("error"), error}}));
        return;
    }
    // §14.1: ed3k UDP on the eD2K TCP port number; eD2K UDP too, so the two share a socket
    const uint16 port = static_cast<uint16>(thePrefs.port());
    const uint16 udpFrom = static_cast<uint16>(thePrefs.udpPort());
    const uint16 ed3kFrom = thePrefs.ed3kUdpPort();
    const bool hashChange = *derived != thePrefs.userHash();
    // held by another program, or by BitTorrent's UDP; ours (eD2K or ed3k) moves over
    const bool busy = (udpFrom != port && ed3kFrom != port && !Preferences::udpPortFree(port))
                      || (thePrefs.btEnabled() && thePrefs.btListenPort() == port);
    const bool restart = apply && !busy && hashChange;
    QCborMap plan{{QStringLiteral("hashChange"), hashChange},
                  {QStringLiteral("port"), port},
                  {QStringLiteral("udpFrom"), udpFrom},
                  {QStringLiteral("ed3kFrom"), ed3kFrom},
                  {QStringLiteral("busy"), busy},
                  {QStringLiteral("restart"), restart}};
    if (!apply || busy) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, plan));
        return;
    }

    if (hashChange) {
        logInfo(QStringLiteral("eD2K compat: user hash %1 replaces %2 (derived from the ed3k node ID)")
                    .arg(encodeBase16(std::span<const uint8>(derived->data(), derived->size())),
                         encodeBase16(std::span<const uint8>(thePrefs.userHash().data(), 16))));
        thePrefs.setUserHash(*derived);
    }
    PrefChanges changes;
    changes.append({QStringLiteral("udpPort"), static_cast<qint64>(port)});
    changes.append({QStringLiteral("ed3kUdpPort"), static_cast<qint64>(port)});
    // saves, the user hash too; moves the sockets unless the core restarts anyway
    const PrefApplyOutcome outcome = applyPreferenceChanges(changes);
    if (!outcome.saved) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false,
                                           QCborMap{{QStringLiteral("error"), QStringLiteral("preferences not saved")}}));
        return;
    }
    if (outcome.ed3kChanged)
        emit ed3kConfigChanged();
    logInfo(QStringLiteral("eD2K compat: TCP, UDP and ed3k on port %1 (UDP was %2, ed3k %3)")
                .arg(port).arg(udpFrom).arg(ed3kFrom));
    // no restart of our own: the sockets may wait for one (connected), the GUI offers it
    if (!restart)
        insertApplyResult(plan, outcome);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, plan));
    // the new user hash from the start of every session (server login, Kad, obfuscation keys)
    if (restart)
        DaemonApp::requestRestart();
#else
    sendMessage(IpcMessage::makeResult(msg.seqId(), false,
                                       QCborMap{{QStringLiteral("error"), QStringLiteral("no ed3k in this build")}}));
#endif
}

void IpcClientHandler::handleGetEd2kLink(const IpcMessage& msg)
{
    const QCborArray hashes = msg.fieldArray(0);
    const bool hashset    = msg.fieldBool(1);
    const bool sourceHint = msg.fieldBool(2);
    const bool html       = msg.fieldBool(3);
    // Optional, newer GUIs: a line of media info under each HTML link
    const bool mediaInfo  = html && msg.fieldCount() > 4 && msg.fieldBool(4);
    constexpr qsizetype kMediaLineReserve = 1024;   // bytes of the reply kept for one
    int mediaBudget = 100;   // files read for it; each read is bounded (kMediaReadBudget)

    // One entry per requested hash, empty for anything we cannot resolve: the selection
    // moves under the GUI between its poll and this reply, and failing the whole batch over
    // one stale row would blank a list of otherwise good links.
    QStringList links;
    QList<std::pair<qsizetype, QString>> mediaFiles;   // link index, path
    qsizetype budget = 8 * 1024 * 1024;   // hard stop well inside Ipc::MaxPayloadSize
    int taken = 0;

    for (const auto& value : hashes) {
        if (taken >= Ipc::MaxEd2kLinkBatch || budget <= 0) {
            logWarning(QStringLiteral("GetEd2kLink: truncated at %1 of %2 links")
                           .arg(taken).arg(hashes.size()));
            break;
        }
        ++taken;

        // The link grammar and the "what may we advertise" policy both live in the core:
        // the GUI process cannot see our public IPv6, which is runtime state, not a pref.
        const AbstractFile* file = nullptr;
        uint8 hash[16]{};
        if (hexToHash(value.toString(), hash)) {
            if (theApp.sharedFileList)
                file = theApp.sharedFileList->getFileByID(hash);
            if (!file && theApp.downloadQueue)
                file = theApp.downloadQueue->fileByID(hash);
        }

        QString link = file ? file->getED2kLink(hashset, html, sourceHint) : QString{};
        // Complete files only: a .part is laid out in parts, not as the media file
        if (mediaInfo && file && mediaBudget > 0) {
            const auto* known = dynamic_cast<const KnownFile*>(file);
            if (known && !dynamic_cast<const PartFile*>(file)) {
                --mediaBudget;
                mediaFiles.append({links.size(), known->filePath()});
                budget -= kMediaLineReserve;
            }
        }
        budget -= link.size();
        links.append(link);
    }

    const bool hints = !ownLinkSourceHints().empty();   // global state — one answer per batch
    const auto answer = [seqId = msg.seqId(), hints](IpcClientHandler& self, const QStringList& all) {
        self.sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(QCborArray{QCborArray::fromStringList(all), hints})));
    };
    if (mediaFiles.isEmpty()) {
        answer(*this, links);
        return;
    }
    // was: up to 100 files read on the core thread
    offCoreThread(this,
        [links, mediaFiles] {
            QStringList all = links;
            for (const auto& [index, path] : mediaFiles) {
                MediaInfo mi;
                if (!extractMediaInfo(path, mi))
                    continue;
                if (const QString summary = mediaInfoSummary(mi); !summary.isEmpty())
                    all[index] += QStringLiteral("<br><small>%1</small>").arg(summary.toHtmlEscaped());
            }
            return all;
        },
        answer);
}

void IpcClientHandler::handleReloadIPFilter(const IpcMessage& msg)
{
    const bool bt = msg.fieldBool(0);
    IPFilter* filter = bt ? theApp.btIpFilter : theApp.ipFilter;
    if (!filter) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(qint64{0})));
        return;
    }
    // a big list takes a while to parse: on a worker
    filter->loadFromDefaultFileAsync(bt ? thePrefs.btStateDir() : thePrefs.configDir(),
        [self = QPointer<IpcClientHandler>(this), seqId = msg.seqId(), filter](int entries) {
            if (!self)
                return;
            if (const uint64 refused = filter->refusedBytes()) {   // it calls us, so it lives
                IpcMessage err = IpcMessage::makeError(seqId, 413, filter->refusedText());
                err.append(QCborMap{{QStringLiteral("sizeMB"), qint64(IPFilter::refusedMB(refused))},
                                    {QStringLiteral("limitMB"), qint64(filter->listLimit() >> 20)},
                                    {QStringLiteral("entries"), entries}});
                self->sendMessage(err);
                return;
            }
            self->sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(qint64(entries))));
        });
}

void IpcClientHandler::handleUpdateIpFilterNow(const IpcMessage& msg)
{
    IpFilterUpdater* updater = msg.fieldBool(1) ? theApp.btIpFilterUpdater : theApp.ipFilterUpdater;
    if (!updater) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("IP filter not running")));
        return;
    }
    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    updater->updateNow(msg.fieldString(0),
        [self, seqId](bool ok, int entries, const QString& message) {
            if (!self)
                return;
            QCborArray out{ok, static_cast<qint64>(entries), message};
            self->sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(out)));
        });
}

void IpcClientHandler::handleGetIPFilter(const IpcMessage& msg)
{
    // dialog opens: a filter switched off is read for it (local and remote GUIs alike)
    if (msg.fieldBool(0) && !m_ipFilterHeld && theApp.ipFilter) {
        m_ipFilterHeld = true;
        theApp.ipFilter->holdForEdit(thePrefs.configDir(),
            [self = QPointer<IpcClientHandler>(this), seqId = msg.seqId()](int) {
                if (self)
                    self->sendIPFilterList(seqId);
            });
        return;
    }
    sendIPFilterList(msg.seqId());
}

void IpcClientHandler::handleReleaseIPFilter(const IpcMessage& msg)
{
    if (m_ipFilterHeld && theApp.ipFilter)
        theApp.ipFilter->releaseEdit();
    m_ipFilterHeld = false;
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleRemoveIPFilters(const IpcMessage& msg)
{
    IPFilter* filter = theApp.ipFilter;
    if (!filter) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("IP filter not running")));
        return;
    }
    int removed = 0;
    if (msg.fieldBool(0)) {
        removed = filter->entryCount();
        filter->removeAllFilters();
    } else {
        const QByteArray v4 = msg.field(1).toByteArray();
        const QByteArray v6 = msg.field(2).toByteArray();
        std::vector<uint32> starts4;
        starts4.reserve(static_cast<size_t>(v4.size() / 4));
        for (qsizetype i = 0; i + 4 <= v4.size(); i += 4)
            starts4.push_back(qFromBigEndian<quint32>(v4.constData() + i));
        std::vector<std::array<uint8, 16>> starts6;
        for (qsizetype i = 0; i + 16 <= v6.size(); i += 16) {
            std::array<uint8, 16> a{};
            std::memcpy(a.data(), v6.constData() + i, 16);
            starts6.push_back(a);
        }
        removed = filter->removeRanges(std::move(starts4), std::move(starts6));
    }
    QCborMap out;
    out[QStringLiteral("removed")] = removed;
    out[QStringLiteral("entries")] = filter->entryCount();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, out));
}

void IpcClientHandler::handleAppendIPFilter(const IpcMessage& msg)
{
    IPFilter* filter = theApp.ipFilter;
    const auto fail = [&](const QString& error) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(error)));
    };
    if (!filter)
        return fail(QStringLiteral("IP filter not running"));

    // The format is told by file name, so the copy keeps it
    const QString name = QFileInfo(msg.fieldString(0)).fileName();
    const QByteArray content = msg.field(1).toByteArray();
    if (name.isEmpty() || content.isEmpty())
        return fail(QStringLiteral("empty file"));
    if (static_cast<uint64>(content.size()) > IPFilter::maxListBytes())
        return fail(QStringLiteral("the file is too large"));
    QTemporaryDir dir;
    if (!dir.isValid())
        return fail(dir.errorString());
    const QString path = dir.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(content) != content.size())
        return fail(file.errorString());
    file.close();

    const int before = filter->entryCount();
    filter->loadFromFile(path);   // 0 on a bad file, so count again
    const int after = filter->entryCount();
    QCborMap out;
    out[QStringLiteral("added")] = after - before;
    out[QStringLiteral("entries")] = after;
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, out));
}

void IpcClientHandler::handleSaveIPFilter(const IpcMessage& msg)
{
    const bool ok = theApp.ipFilter
        && theApp.ipFilter->saveToFile(QDir(thePrefs.configDir())
                                           .filePath(QString::fromLatin1(kDefaultIPFilterFilename)));
    sendMessage(IpcMessage::makeResult(msg.seqId(), ok));
}

void IpcClientHandler::handleGetFriends(const IpcMessage& msg)
{
    QCborArray friends;
    if (theApp.friendList) {
        for (const auto& f : theApp.friendList->friends())
            friends.append(toCbor(*f));
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(friends)));
}

void IpcClientHandler::handleAddFriend(const IpcMessage& msg)
{
    if (!theApp.friendList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("FriendList unavailable")));
        return;
    }

    const QString hashStr = msg.fieldString(0);
    const QString name = msg.fieldString(1);
    const auto ip = static_cast<uint32>(msg.fieldInt(2));
    const auto port = static_cast<uint16>(msg.fieldInt(3));
    // Field 4 (optional, added for IPv6): the literal address. Older clients omit it and
    // fall back to the uint32, which is 0 for an IPv6 peer.
    const QString addrStr = msg.fieldString(4);

    Address addr = Address::fromString(addrStr);
    if (addr.isNull())
        addr = Address::fromNetworkOrder(ip);

    uint8 hashBuf[16]{};
    const bool hasHash = hexToHash(hashStr, hashBuf);
    // Only a hash, as a chat tab gives: the known client supplies the rest
    // (MFC CFriendList::AddFriend(CUpDownClient*)).
    Address addr2 = addr;
    uint16 port2 = port;
    QString name2 = name;
    if (hasHash && addr.isNull() && theApp.clientList) {
        if (const UpDownClient* client = theApp.clientList->findByUserHash(hashBuf)) {
            addr2 = client->userAddress();
            port2 = client->userPort();
            if (name2.isEmpty())
                name2 = client->userName();
        }
    }
    // Null for an invalid entry and for a duplicate; the caller is told
    // (MFC CAddFriend shows IDS_WRN_FRIENDDUPLIPPORT).
    const bool added = theApp.friendList->addFriend(hashBuf, addr2, port2, name2, hasHash) != nullptr;
    if (added)
        theApp.friendList->save(thePrefs.configDir());
    sendMessage(IpcMessage::makeResult(msg.seqId(), added));
}

void IpcClientHandler::handleRemoveFriend(const IpcMessage& msg)
{
    if (!theApp.friendList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("FriendList unavailable")));
        return;
    }

    // Fields 1/2: address + port, the only key of a friend added by IP (#72)
    bool bad = false;
    Friend* target = friendOf(msg.fieldString(0), msg.fieldString(1), int(msg.fieldInt(2)), &bad);
    if (bad) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    if (target) {
        theApp.friendList->removeFriend(target);
        theApp.friendList->save(thePrefs.configDir());
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSendChatMessage(const IpcMessage& msg)
{
    const QString hashStr = msg.fieldString(0);
    const QString message = msg.fieldString(1);
    const ops::Status st = ops::sendChatMessage(hashStr, message);
    if (!st.ok()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), st.code, st.message));
        return;
    }
    // the web UI's Messages page shows both sides of the conversation
    if (auto* da = DaemonApp::instance(); da && da->webServer()) {
        QString name;
        uint8 hashBuf[16]{};
        if (theApp.clientList && hexToHash(hashStr, hashBuf))
            if (const auto* client = theApp.clientList->findByUserHash(hashBuf, 0, 0))
                name = client->userName();
        da->webServer()->noteChatMessage(hashStr.toUpper(), name, message, /*incoming*/ false);
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSendFriendMessage(const IpcMessage& msg)
{
    // Not noted for the web UI: its chats go by hash
    bool bad = false;
    Friend* target = friendOf({}, msg.fieldString(0), int(msg.fieldInt(1)), &bad);
    const QString message = msg.fieldString(2);
    if (bad || message.isEmpty())
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid address or message")));
    else if (!target || !target->sendOrQueueChatMessage(message))
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Friend not found or not reachable")));
    else
        sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// Download menu, advanced entries
// ---------------------------------------------------------------------------

namespace {

/// The unfinished download a hex hash names, or nullptr.
PartFile* partFileFor(const QString& hashHex)
{
    uint8 hash[16]{};
    if (!theApp.downloadQueue || !hexToHash(hashHex, hash))
        return nullptr;
    PartFile* file = theApp.downloadQueue->fileByID(hash);
    return file && file->status() != PartFileStatus::Complete ? file : nullptr;
}

} // namespace

void IpcClientHandler::handleAddDownloadSource(const IpcMessage& msg)
{
    // an ed3k download (64 hex root): a URL source alone, as ws= (no address:port of a node)
    if (msg.fieldString(0).size() == 64) {
        if (msg.fieldBool(1) && Ed3kDownloadsBridge::addWebSource(msg.fieldString(0), msg.fieldString(2)))
            sendMessage(IpcMessage::makeResult(msg.seqId(), true));
        else
            sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("The source was not accepted")));
        return;
    }
    PartFile* file = partFileFor(msg.fieldString(0));
    if (!file || file->isStopped()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Download not found or stopped")));
        return;
    }

    bool added = false;
    QString why;
    if (msg.fieldBool(1)) {
        added = theApp.downloadQueue->addUserUrlSource(file, msg.fieldString(2));
    } else {
        // "address:port" in the address field wins over the port field (MFC AddSourceDlg);
        // a bare IPv6 literal has more than one colon and no port in it.
        QString host = msg.fieldString(2).trimmed();
        auto port = static_cast<uint16>(msg.fieldInt(3));
        if (host.count(u':') == 1) {
            port = host.section(u':', 1).toUShort();
            host = host.section(u':', 0, 0);
        } else if (host.startsWith(u'[') && host.contains(QStringLiteral("]:"))) {
            port = host.mid(host.lastIndexOf(u':') + 1).toUShort();
            host = host.mid(1, host.indexOf(u']') - 1);
        }
        added = theApp.downloadQueue->addUserSource(file, host, port, &why);
    }

    if (added)
        sendMessage(IpcMessage::makeResult(msg.seqId(), true));
    else
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
            why.isEmpty() ? QStringLiteral("The source was not accepted") : why));
}

void IpcClientHandler::handleSetDownloadSourceLimit(const IpcMessage& msg)
{
    const auto limit = static_cast<uint32>(std::max<qint64>(msg.fieldInt(1), 0));
    for (const auto& hash : msg.fieldArray(0)) {
        if (const QString h = hash.toString(); h.size() == 64) {   // an ed3k download's root
            (void)Ed3kDownloadsBridge::setSourceLimit(h, int(std::min<uint32>(limit, 65535)));
            continue;
        }
        if (PartFile* file = partFileFor(hash.toString())) {
            file->setPrivateMaxSources(limit);
            file->savePartFile();
        }
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSwapA4AFToFile(const IpcMessage& msg)
{
    int swapped = 0;
    if (const QString h = msg.fieldString(0); h.size() == 64) {   // an ed3k download's root
        const auto n = Ed3kDownloadsBridge::swapA4af(h);
        if (!n) {
            sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("No such download")));
            return;
        }
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, static_cast<qint64>(*n)));
        return;
    }
    const ops::Status st = ops::swapA4AFToDownload(msg.fieldString(0), &swapped);
    if (!st.ok()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), st.code, st.message));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, static_cast<qint64>(swapped)));
}

void IpcClientHandler::handleSetDownloadPreviewFlags(const IpcMessage& msg)
{
    const qint64 previewPrio = msg.fieldInt(1);
    const qint64 pauseOnPreview = msg.fieldInt(2);
    for (const auto& hash : msg.fieldArray(0)) {
        PartFile* file = partFileFor(hash.toString());
        if (!file)
            continue;
        if (previewPrio >= 0)
            file->setPreviewPrio(previewPrio != 0);
        if (pauseOnPreview >= 0)
            file->setPauseOnPreview(pauseOnPreview != 0);
        file->savePartFile();
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleImportDownloadParts(const IpcMessage& msg)
{
    const QString hashHex = msg.fieldString(0).toUpper();
    const QString path = msg.fieldString(1);
    PartFile* file = partFileFor(hashHex);
    if (!file) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Download not found")));
        return;
    }

    // An empty path stops a running import; the parts already taken stay
    if (path.isEmpty()) {
        (void)stopPartImport(file);
        sendMessage(IpcMessage::makeResult(msg.seqId(), true));
        return;
    }

    if (partImportRunning(file)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 409, QStringLiteral("An import is already running")));
        return;
    }
    // Parts are checked against the hash set, so without one nothing can be taken
    if (file->partCount() > 1 && file->isMD4HashsetNeeded()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 409,
            QStringLiteral("The download has no hash set yet")));
        return;
    }
    if (!canImportParts(file, path)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
            QStringLiteral("Not a file of this download's size on the core's machine")));
        return;
    }

    (void)startPartImport(file, path);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleFlushDownload(const IpcMessage& msg)
{
    PartFile* file = partFileFor(msg.fieldString(0));
    // ed3k holds nothing back (its writer lands blocks in moments): just its part file
    if (QString path, name; !file && Ed3kDownloadsBridge::fileOf(msg.fieldString(0), path, name)) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(path)));
        return;
    }
    if (!file) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Download not found")));
        return;
    }
    // was: flushBuffer(true), the write and the part checks on this thread; the answer
    // now once the disk worker is done
    QPointer<IpcClientHandler> self(this);
    file->whenFlushed([self, hash = msg.fieldString(0), seq = msg.seqId()] {
        if (!self)
            return;
        if (PartFile* file = partFileFor(hash))
            self->sendMessage(IpcMessage::makeResult(seq, true, QCborValue(file->dataFilePath())));
        else
            self->sendMessage(IpcMessage::makeError(seq, 404, QStringLiteral("Download not found")));
    });
}

void IpcClientHandler::handleUnbanClient(const IpcMessage& msg)
{
    uint8 hashBuf[16]{};
    if (!hexToHash(msg.fieldString(0), hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }

    auto* client = theApp.clientList ? theApp.clientList->findByUserHash(hashBuf, 0, 0) : nullptr;
    if (!client) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Client not found")));
        return;
    }
    if (client->isBanned())
        client->unBan();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleEndChatSession(const IpcMessage& msg)
{
    const QString hashStr = msg.fieldString(0);

    uint8 hashBuf[16]{};
    if (!hexToHash(hashStr, hashBuf)) {
        // a friend added by IP: address + port
        bool bad = false;
        Friend* target = friendOf({}, msg.fieldString(1), int(msg.fieldInt(2)), &bad);
        if (bad) {
            sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
            return;
        }
        if (target)
            target->endChatSession();
        sendMessage(IpcMessage::makeResult(msg.seqId(), target != nullptr));
        return;
    }

    bool ended = false;

    // Both sides, not the first hit: for a friend we are still dialling, the chat client
    // is already in the client list, so stopping at it would leave the attempt running —
    // and a dial that lands re-opens the session and sends the abandoned text.
    if (theApp.clientList) {
        if (auto* client = theApp.clientList->findByUserHash(hashBuf, 0, 0)) {
            client->endChatSession();
            ended = true;
        }
    }

    if (theApp.friendList) {
        if (Friend* f = theApp.friendList->searchFriend(hashBuf)) {
            f->endChatSession();
            ended = true;
        }
    }

    sendMessage(IpcMessage::makeResult(msg.seqId(), ended));
}

void IpcClientHandler::handleSetFriendSlot(const IpcMessage& msg)
{
    if (!theApp.friendList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("FriendList unavailable")));
        return;
    }

    // [hash, enabled, addr, port]: addr + port for a friend added by IP — MFC grants the
    // slot to any friend (srchybrid/FriendListCtrl.cpp:218-224)
    const bool enabled = msg.fieldBool(1);
    bool bad = false;
    Friend* target = friendOf(msg.fieldString(0), msg.fieldString(2), int(msg.fieldInt(3)), &bad);
    if (bad) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }

    // Only one friend slot at a time — MFC srchybrid/FriendListCtrl.cpp:218-224.
    //
    // removeAllFriendSlots() propagates through Friend::setFriendSlot() to each entry's
    // linked client, which is what actually enforces the rule: the flag the upload queue
    // scores lives on UpDownClient, and clearing it only on the Friend objects (as this used
    // to) left every previously-slotted client holding a slot forever.
    theApp.friendList->removeAllFriendSlots();

    // Propagates to its linked client if the peer is connected; if it is not, the flag is
    // carried across by Friend::setLinkedClient() when it next says hello.
    if (target)
        target->setFriendSlot(enabled);
    // one friend slot for both networks
    if (target && enabled)
        Ed3kFriendsBridge::clearFriendSlot();

    theApp.friendList->save(thePrefs.configDir());
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleRenameFriend(const IpcMessage& msg)
{
    bool bad = false;
    Friend* target = friendOf(msg.fieldString(0), msg.fieldString(2), int(msg.fieldInt(3)), &bad);
    if (bad || !target) {
        sendMessage(IpcMessage::makeError(msg.seqId(), bad ? 400 : 404,
                                          bad ? QStringLiteral("Invalid hash") : QStringLiteral("No such friend")));
        return;
    }
    target->setAlias(msg.fieldString(1).simplified().left(kFriendNameMax));
    theApp.friendList->save(thePrefs.configDir());
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

namespace {

/// Payload bytes this session per network, {down, up}: status bar totals (#223)
QCborMap sessionTotals()
{
    const auto* s = theApp.statistics;
    if (!s)
        return {};
    const auto clamp = [](uint64 v) { return static_cast<qint64>(std::min<uint64>(v, INT64_MAX)); };
    const auto pair = [&](uint64 down, uint64 up) {
        return QCborArray{clamp(down), clamp(up)};
    };
    QCborMap out;
    out.insert(QStringLiteral("ed2k"), pair(s->sessionReceivedBytes(), s->sessionSentBytes()));
    out.insert(QStringLiteral("ed3k"), pair(s->ed3kSession().recvFile, s->ed3kSession().sentFile));
    out.insert(QStringLiteral("bt"), pair(s->btSession().payloadDownBytes, s->btSession().payloadUpBytes));
    out.insert(QStringLiteral("usenet"), pair(s->usenetSession().decodedBytes, 0));
    // peerBytes came from ed3k peers: already in ed3k's recvFile
    // was: hosterBytes only; + fetched for proxy peers. Proxy pieces to/from peers are
    // ed3k file bytes (recvFile/sentFile) already
    const HosterCounters& h = s->hosterSession();
    // up: lockerup uploads to hosters
    const uint64 hosterUp = theApp.statsHistory ? theApp.statsHistory->hosterUpBytes() : 0;
    out.insert(QStringLiteral("hoster"), pair(h.hosterBytes + h.proxyFetchedBytes, hosterUp));
    return out;
}

} // namespace

void IpcClientHandler::handleGetStats(const IpcMessage& msg)
{
    QCborMap stats = toCborMap(collectStatsSnapshot());
    // ed3k nodes (relay partners, queue, sources) in Clients › Software too
    Ed3kUploadsBridge::addToClientStats(stats);
    stats.insert(QStringLiteral("sessionTotals"), sessionTotals());
    // hoster fetches (own, for proxy peers), KB/s: added to rateDown by the GUI
    stats.insert(QStringLiteral("rateDownHoster"),
                 theApp.statsHistory ? static_cast<double>(theApp.statsHistory->hosterDownRate()) : 0.0);
    // hoster uploads (lockerup), KB/s: added to rateUp by the GUI
    stats.insert(QStringLiteral("rateUpHoster"),
                 theApp.statsHistory ? static_cast<double>(theApp.statsHistory->hosterUpRate()) : 0.0);

    // Upload SpeedSense, for the status bar pane (MFC CemuleDlg::ShowPing)
    // Also after it gave up and switched the option off: the pane then says why.
    const USSStatus uss = theApp.lastCommonRouteFinder
        ? theApp.lastCommonRouteFinder->currentStatus() : USSStatus{};
    if (theApp.lastCommonRouteFinder
        && (thePrefs.isDynUpEnabled() || uss.phase == UssState::Error)) {
        QCborMap m;
        m.insert(QStringLiteral("state"), static_cast<int>(uss.phase));
        m.insert(QStringLiteral("limit"), static_cast<qint64>(uss.currentLimit));
        m.insert(QStringLiteral("latency"), static_cast<qint64>(uss.latency));
        m.insert(QStringLiteral("lowest"), static_cast<qint64>(uss.lowest));
        m.insert(QStringLiteral("msTolerance"), thePrefs.dynUpUseMillisecondPingTolerance());
        stats.insert(QStringLiteral("uss"), m);
    }

    // Not part of the core snapshot: the stream token belongs to the web server this
    // daemon runs, which core has no handle on.
    if (auto* da = DaemonApp::instance()) {
        // A server that failed to bind sends an empty token: the GUI then says preview
        // is unavailable instead of handing the player a dead URL
        const WebServer* ws = da->webServer();
        const bool running = ws && ws->isRunning();
        stats.insert(QStringLiteral("streamToken"), running ? ws->streamToken() : QString());
        if (running) {
            // what is actually served: preview-only mode is plain HTTP on loopback
            // whatever the HTTPS option says
            stats.insert(QStringLiteral("streamHttps"), ws->isHttps());
            stats.insert(QStringLiteral("streamLocalHost"), ws->localHost());
            // preview-only may sit on a free port instead of webServerPort
            stats.insert(QStringLiteral("streamPort"), ws->port());
        }
    }

    // Likewise daemon-only: the split is Usenet's, and core must not know Usenet.
    UsenetBridge::insertDownloadSplit(stats);
    BtBridge::insertRates(stats);
    // Statistics > Memory: every list walk behind these is cached for a minute
    if (const auto bt = static_cast<qint64>(BtBridge::ipFilterBytes()); bt > 0) {
        const QString key = QStringLiteral("memIpFilter");   // BitTorrent has its own copy
        stats.insert(key, stats.value(key).toInteger() + bt);
    }
    Ed3kBridge::insertMemory(stats);
    Ed3kHosterBridge::insertMemory(stats);
    std::size_t lists = theApp.sharedFileList ? theApp.sharedFileList->memoryBytes() : 0;
    if (const auto* da = DaemonApp::instance())
        lists += da->landedListBytes();
    stats.insert(QStringLiteral("memShareList"), static_cast<qint64>(lists));
    // taskbar / Dock progress over every network (the totalDown* keys are eD2K's alone)
    DownloadProgress::insert(stats);

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(stats)));
}

// ---------------------------------------------------------------------------
// Graph history — replay whatever the caller is missing
// ---------------------------------------------------------------------------
//
// Same shape as handleGetServerMessages' fromId replay: the daemon outlives the
// GUI, so a GUI that starts against a running daemon would otherwise draw an empty
// graph even though core has been sampling all along. `epoch` tells a caller its
// buffer is no longer a prefix of ours (daemon restarted, or statistics were reset);
// `oldestSeq` tells it samples aged out while it wasn't looking. Either way it drops
// what it has and takes the reply whole.

void IpcClientHandler::handleGetSpeedHistory(const IpcMessage& msg)
{
    const auto fromSeq = static_cast<uint32>(msg.fieldInt(0));

    QCborMap out;
    QCborArray samples;
    if (auto* hist = theApp.statsHistory) {
        for (const auto& s : hist->speedSince(fromSeq))
            samples.append(QCborArray{static_cast<qint64>(s.seq),
                                      static_cast<double>(s.down),
                                      static_cast<double>(s.up)});
        out.insert(QStringLiteral("epoch"), static_cast<qint64>(hist->epoch()));
        out.insert(QStringLiteral("oldestSeq"), static_cast<qint64>(hist->oldestSpeedSeq()));
    }
    out.insert(QStringLiteral("samples"), samples);

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(out)));
}

void IpcClientHandler::handleGetStatsHistory(const IpcMessage& msg)
{
    const auto fromSeq = static_cast<uint32>(msg.fieldInt(0));

    QCborMap out;
    QCborArray samples;
    if (auto* hist = theApp.statsHistory) {
        // Field order is StatsGraphSample's, which is MFC's scope order plus the
        // appended Usenet, BitTorrent and ed3k rates — the GUI unpacks it positionally into the
        // download/upload/connection graphs (statsSampleToCbor / statsSampleFromCbor).
        for (const auto& s : hist->statsSince(fromSeq))
            samples.append(statsSampleToCbor(s));
        // replaced by statsSampleToCbor (shared with the GUI's parser and the test):
        // samples.append(QCborArray{static_cast<qint64>(s.seq), static_cast<qint64>(s.timestamp),
        //     static_cast<double>(s.downAvgSession), static_cast<double>(s.downAvgTime),
        //     static_cast<double>(s.downCurrent), static_cast<double>(s.upAvgSession),
        //     static_cast<double>(s.upAvgTime), static_cast<double>(s.upCurrent),
        //     static_cast<double>(s.upNoOverhead), static_cast<double>(s.upFriend),
        //     static_cast<qint64>(s.connActive), static_cast<qint64>(s.upActive),
        //     static_cast<qint64>(s.upTotal), static_cast<qint64>(s.downTransferring),
        //     static_cast<double>(s.usenetDown), static_cast<double>(s.btDown),
        //     static_cast<double>(s.btUp)});
        out.insert(QStringLiteral("epoch"), static_cast<qint64>(hist->epoch()));
        out.insert(QStringLiteral("oldestSeq"), static_cast<qint64>(hist->oldestStatsSeq()));
    }
    out.insert(QStringLiteral("intervalSec"), static_cast<qint64>(thePrefs.graphsUpdateSec()));
    out.insert(QStringLiteral("samples"), samples);

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(out)));
}

void IpcClientHandler::handleGetPreferences(const IpcMessage& msg)
{
    QCborMap prefs = thePrefs.toIpcMap();
    // Read-only status for the Security page: 0 = specialdlp not loaded
    prefs.insert(QStringLiteral("antiLeecherDlpVersion"),
                 theApp.dlp ? static_cast<qint64>(theApp.dlp->rulesVersion()) : 0);
    // Read-only: the engine state now, a scheduled pause included (usenetPaused = saved)
    prefs.insert(QStringLiteral("usenetEnginePaused"), UsenetBridge::enginePaused());
    // Read-only: the core's own file, for Extended > Open preferences.yml
    prefs.insert(QStringLiteral("preferencesFile"), thePrefs.filePath());
    // Read-only: YAML only
    prefs.insert(QStringLiteral("newerPeersNotice"), thePrefs.newerPeersNotice());
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(prefs)));
}

void IpcClientHandler::handleSetPreferences(const IpcMessage& msg)
{
    // Fields come in key-value pairs: [key1, val1, key2, val2, ...]
    PrefChanges changes;
    for (int i = 0; i + 1 < msg.fieldCount(); i += 2)
        changes.append({msg.fieldString(i), msg.field(i + 1)});

    const PrefApplyOutcome outcome = applyPreferenceChanges(changes);
    emitPrefOutcome(outcome);

    QCborMap result;
    insertApplyResult(result, outcome);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, result));
}

void IpcClientHandler::handleReloadPreferences(const IpcMessage& msg)
{
    // preferences.yml edited by hand while the core runs: read it into a scratch
    // copy and apply what differs, so the side effects of SetPreferences fire and
    // the next save no longer overwrites the edit. YAML-only keys need a restart.
    const QString path = thePrefs.filePath();
    if (path.isEmpty() || !QFile::exists(path)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 1,
                                          QStringLiteral("Preferences file not found: %1").arg(path)));
        return;
    }
    Preferences fromFile;
    if (!fromFile.peek(path)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 2,
                                          QStringLiteral("Preferences file could not be parsed: %1").arg(path)));
        return;
    }

    // Stamps the core moves on its own: the file copy is only older
    static const QSet<QString> kSkip = {
        QStringLiteral("ipFilterLastUpdate"), QStringLiteral("geoIpLastCheck"),
        QStringLiteral("btIpFilterLastUpdate"),
        QStringLiteral("webServerAdminPasswordSet"), QStringLiteral("webServerGuestPasswordSet"),
    };
    // a port the file leaves unset was drawn at random by peek(): not an edit
    const QStringList autoPicked = fromFile.autoPickedKeys();
    const QCborMap current = thePrefs.toIpcMap();
    const QCborMap wanted = fromFile.toIpcMap();
    PrefChanges changes;
    QCborArray changedKeys;
    for (auto it = wanted.cbegin(); it != wanted.cend(); ++it) {
        const QString key = it.key().toString();
        if (kSkip.contains(key) || autoPicked.contains(key) || current.value(key) == it.value())
            continue;
        changes.append({key, it.value()});
        changedKeys.append(key);
    }

    PrefApplyOutcome outcome;
    if (!changes.isEmpty()) {
        outcome = applyPreferenceChanges(changes);
        emitPrefOutcome(outcome);
    }
    logInfo(QStringLiteral("Preferences reloaded from %1: %2 changed")
                .arg(argStr(path), argStr(changes.size())));

    QCborMap result;
    insertApplyResult(result, outcome);
    result.insert(QStringLiteral("path"), path);
    result.insert(QStringLiteral("changed"), changedKeys);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, result));
}

namespace {

/// ReadConfigFile/WriteConfigFile name -> path; empty: not one of them
QString configFilePath(const QString& name)
{
    namespace F = Ipc::ConfigFileName;
    if (name == QLatin1String(F::IpFilter))
        return QDir(thePrefs.configDir()).filePath(QStringLiteral("ipfilter.dat"));
    if (name == QLatin1String(F::BtIpFilter))
        return QDir(thePrefs.btStateDir()).filePath(QStringLiteral("ipfilter.dat"));
    if (name == QLatin1String(F::Preferences))
        return thePrefs.filePath();
    if (name == QLatin1String(F::WebServices))
        return QDir(thePrefs.configDir()).filePath(QStringLiteral("webservices.dat"));
    return {};
}

/// Room left in a reply frame for the text
constexpr qsizetype kMaxConfigText = qsizetype(Ipc::MaxPayloadSize) - 64 * 1024;
/// Uncompressed cap of a written file (qCompress header = size, big-endian)
constexpr quint32 kMaxConfigFileSize = 256u * 1024 * 1024;

/// What ReadConfigFile/WriteConfigFile take for @p name: an IP list above its own limit
/// would not load
quint64 configFileLimit(const QString& name)
{
    namespace F = Ipc::ConfigFileName;
    if (name == QLatin1String(F::IpFilter) || name == QLatin1String(F::BtIpFilter))
        return std::min<quint64>(kMaxConfigFileSize, IPFilter::maxListBytes());
    return kMaxConfigFileSize;
}

/// qUncompress() with a cap: that one takes the header's size as a hint only and grows as
/// far as the stream goes. Empty: bad, or past @p limit.
std::optional<QByteArray> uncompressCapped(const QByteArray& packed, quint64 limit)
{
    constexpr qsizetype kHeader = 4;
    if (packed.size() < kHeader)
        return std::nullopt;
    const quint32 size = qFromBigEndian<quint32>(packed.constData());
    if (size > limit)
        return std::nullopt;
    if (packed.size() == kHeader)   // what qCompress gives for no text
        return size == 0 ? std::optional(QByteArray("")) : std::nullopt;

    z_stream z{};
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(packed.constData() + kHeader));
    z.avail_in = static_cast<uInt>(packed.size() - kHeader);
    if (inflateInit(&z) != Z_OK)
        return std::nullopt;
    const auto end = qScopeGuard([&z] { inflateEnd(&z); });
    QByteArray out;
    QByteArray chunk(256 * 1024, Qt::Uninitialized);
    for (;;) {
        z.next_out = reinterpret_cast<Bytef*>(chunk.data());
        z.avail_out = static_cast<uInt>(chunk.size());
        const int rc = inflate(&z, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END)
            return std::nullopt;   // damaged, or cut short (Z_BUF_ERROR)
        const qsizetype got = chunk.size() - qsizetype(z.avail_out);
        if (quint64(out.size()) + quint64(got) > limit)
            return std::nullopt;
        out.append(chunk.constData(), got);
        if (rc == Z_STREAM_END)
            return out;
    }
}

} // namespace

// Remote clients too, preferences.yml with its secrets included: intentional (user decision
// 2026-12-22). A login gives full access; the GUI's editor works on a remote core.
void IpcClientHandler::handleReadConfigFile(const IpcMessage& msg)
{
    const QString name = msg.fieldString(0);
    const QString path = configFilePath(name);
    if (path.isEmpty()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Unknown config file: %1").arg(name)));
        return;
    }
    // webservices.dat not seeded yet: the shipped copy, saved as the user's
    QString shipped;
    if (name == QLatin1String(Ipc::ConfigFileName::WebServices))
        if (const QString dir = AppConfig::bundledDataDir(); !dir.isEmpty())
            shipped = QDir(dir).filePath(QStringLiteral("webservices.dat"));

    // off the main thread: lists run to MBs, the folder may be on a NAS
    diskPool().start([self = QPointer<IpcClientHandler>(this), seqId = msg.seqId(), path, shipped] {
        const bool exists = QFileInfo::exists(path) || BackgroundFileWriter::instance().pending(path);
        const QString from = exists || shipped.isEmpty() ? path : shipped;
        // put there by hand, so of any size: not read into memory first
        if (QFileInfo(from).size() > qint64(kMaxConfigFileSize)) {
            postToMainThread([self, seqId, path] {
                if (self)
                    self->sendMessage(IpcMessage::makeError(seqId, 413,
                        QStringLiteral("%1 is too large to edit over IPC").arg(path)));
            });
            return;
        }
        const std::optional<QByteArray> data = BackgroundFileWriter::readFile(from);
        const bool unreadable = !data && QFileInfo::exists(from);
        const QByteArray packed = qCompress(data.value_or(QByteArray()));
        postToMainThread([self, seqId, path, exists, unreadable, packed] {
            if (!self)
                return;
            if (unreadable) {
                self->sendMessage(IpcMessage::makeError(seqId, 500, QStringLiteral("Cannot read %1").arg(path)));
                return;
            }
            if (packed.size() > kMaxConfigText) {
                self->sendMessage(IpcMessage::makeError(seqId, 413,
                    QStringLiteral("%1 is too large to edit over IPC").arg(path)));
                return;
            }
            QCborMap out;
            out[QStringLiteral("path")] = path;
            out[QStringLiteral("text")] = packed;
            out[QStringLiteral("exists")] = exists;
            self->sendMessage(IpcMessage::makeResult(seqId, true, out));
        });
    });
}

// Open to remote clients on purpose, as handleReadConfigFile()
void IpcClientHandler::handleWriteConfigFile(const IpcMessage& msg)
{
    const QString name = msg.fieldString(0);
    const QString path = configFilePath(name);
    if (path.isEmpty()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Unknown config file: %1").arg(name)));
        return;
    }
    const QByteArray packed = msg.field(1).toByteArray();
    if (packed.size() < 4 || qFromBigEndian<quint32>(packed.constData()) > configFileLimit(name)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Bad or too large text")));
        return;
    }
    const bool ownerOnly = name == QLatin1String(Ipc::ConfigFileName::Preferences);   // holds secrets

    // the global pool: the exit waits for a save under way
    QThreadPool::globalInstance()->start([self = QPointer<IpcClientHandler>(this), seqId = msg.seqId(),
                                          path, packed, ownerOnly, limit = configFileLimit(name)] {
        const std::optional<QByteArray> text = uncompressCapped(packed, limit);
        bool ok = text.has_value();
        QString error = ok ? QString() : QStringLiteral("Bad compressed text");
        if (ok) {
            // the user's text wins over a save the core still has queued
            BackgroundFileWriter::instance().discard(path);
            QDir().mkpath(QFileInfo(path).absolutePath());
            ok = BackgroundFileWriter::saveFile(path, *text);
            if (!ok)
                error = QStringLiteral("Cannot write %1").arg(path);
            else if (ownerOnly)
                makeOwnerOnly(path);
        }
        postToMainThread([self, seqId, path, ok, error] {
            if (ok)
                logInfo(QStringLiteral("Config file saved by the GUI: %1").arg(path));
            else
                logWarning(error);
            if (!self)
                return;
            if (!ok) {
                self->sendMessage(IpcMessage::makeError(seqId, 500, error));
                return;
            }
            QCborMap out;
            out[QStringLiteral("path")] = path;
            self->sendMessage(IpcMessage::makeResult(seqId, true, out));
        });
    });
}

void IpcClientHandler::emitPrefOutcome(const PrefApplyOutcome& outcome)
{
    if (outcome.categoriesChanged)
        emit categoriesChanged();
    if (outcome.usenetChanged)
        emit usenetConfigChanged();
    if (outcome.btChanged)
        emit btConfigChanged();
    if (outcome.ed3kChanged)
        emit ed3kConfigChanged();

    // Notify web server config changes
    emit webServerConfigChanged();
    if (outcome.standbyChanged)
        emit standbyConfigChanged();
}

void IpcClientHandler::insertApplyResult(QCborMap& map, const PrefApplyOutcome& outcome)
{
    // Written to disk? Otherwise the change is gone with the core (PrefSaveNotice)
    map.insert(QStringLiteral("saved"), outcome.saved);
    map.insert(QStringLiteral("preferencesFile"), thePrefs.filePath());
    // What became of a port change, and where the sockets are now
    map.insert(QStringLiteral("ports"), static_cast<int>(outcome.ports));
    map.insert(QStringLiteral("network"), static_cast<int>(outcome.network));
    map.insert(QStringLiteral("tcpPort"),
               theApp.listenSocket && theApp.listenSocket->isListening()
                   ? theApp.listenSocket->connectedPort() : 0);
    map.insert(QStringLiteral("udpPort"),
               theApp.clientUDP && theApp.clientUDP->isBound()
                   ? theApp.clientUDP->connectedPort() : 0);
}

IpcClientHandler::PrefApplyOutcome IpcClientHandler::applyPreferenceChanges(const PrefChanges& changes)
{
    PrefApplyOutcome outcome;
    // Download rows depend on some of them: every GUI gets the whole list next
    if (theApp.downloadQueue)
        theApp.downloadQueue->resyncRows();
    RowSerial::resyncAll();

    // Captured before the apply loop: moving the incoming directory has to move
    // the category folders that lived inside it (see below).
    const QString oldIncomingDir = thePrefs.incomingDir();
    const QString oldBind = thePrefs.bindAddress().trimmed();
    const bool oldFilterServers = thePrefs.filterServerByIP();
    const uint32 oldFilterLevel = thePrefs.ipFilterLevel();
    const bool oldFilterOn = thePrefs.ipFilterEnabled();
    // Usenet switches are copied into the session: tell it only when one moved
    const QCborMap before = thePrefs.toIpcMap();

    // Detect whether shared directory / standby settings changed before saving
    bool sharedDirsChanged = false;
    for (const auto& [key, rawValue] : changes) {
        QCborValue val = rawValue;
        // A key the schema knows is held to it: a wrong type is dropped, a number
        // out of range is pulled back in. The setters themselves check nothing.
        if (const PrefSpec* spec = findPreferenceSpec(key)) {
            if (spec->kind == PrefSpec::Kind::Int && (val.isInteger() || val.isDouble())) {
                const double asked = val.isInteger() ? double(val.toInteger()) : val.toDouble();
                const double held = std::clamp(asked, spec->min.value_or(asked),
                                               spec->max.value_or(asked));
                if (held != asked) {
                    logWarning(QStringLiteral("Preference %1: %2 is out of range, using %3")
                                   .arg(key).arg(asked, 0, 'f', 0).arg(held, 0, 'f', 0));
                    val = static_cast<qint64>(held);
                }
            } else if (const QString problem = preferenceProblem(*spec, val); !problem.isEmpty()) {
                logWarning(QStringLiteral("Preference not stored: %1").arg(problem));
                continue;
            }
        }

        if (!applyPreferenceA(key, val) && !applyPreferenceB(key, val)
            && !applyPreferenceBt(key, val) && !applyPreferenceEd3k(key, val))
            applyPreferenceC(key, val);

        if (key == QStringLiteral("incomingDir")
            || key == QStringLiteral("sharedDirs")
            || key == QStringLiteral("sharedDirsEdit")
            || key == QStringLiteral("tempDirs"))
            sharedDirsChanged = true;
        else if (key == QStringLiteral("preventStandby"))
            outcome.standbyChanged = true;
    }

    outcome.categoriesChanged = rebaseCategoryDirs(oldIncomingDir);
    // a share root like incoming: rescan only when it moved
    if (before.value(QStringLiteral("usenetDownloadDir")).toString() != thePrefs.usenetDownloadDir())
        sharedDirsChanged = true;

    const QCborMap after = thePrefs.toIpcMap();
    // The BitTorrent session caches its default save folder. With no override it
    // must also pick up changes to the common incoming folder (#359).
    const auto btDefaultDir = [](const QCborMap& prefs) {
        const QString dir = prefs.value(QStringLiteral("btDownloadDir")).toString();
        return dir.isEmpty() ? prefs.value(QStringLiteral("incomingDir")).toString() : dir;
    };
    if (btDefaultDir(before) != btDefaultDir(after))
        outcome.btChanged = true;
    // ed3k downloads, sets and hoster downloads keep a copy too
    for (const QString& key : {QStringLiteral("incomingDir"), QStringLiteral("tempDirs")})
        if (before.value(key) != after.value(key))
            outcome.ed3kChanged = true;
    for (const auto& [key, val] : changes) {
        if (key.startsWith(QLatin1StringView("usenet")) && before.value(key) != after.value(key))
            outcome.usenetChanged = true;
        // "bt" + uppercase: the BitTorrent keys only
        if (key.size() > 2 && key.startsWith(QLatin1StringView("bt")) && key.at(2).isUpper()
            && before.value(key) != after.value(key))
            outcome.btChanged = true;
        if (key.startsWith(QLatin1StringView("ed3k")) && before.value(key) != after.value(key))
            outcome.ed3kChanged = true;
        // the filter level also shapes BitTorrent's IP filter; preview parts its pieces
        if ((key == QLatin1StringView("ipFilterLevel") || key == QLatin1StringView("ipFilterEnabled")
             || key == QLatin1StringView("previewPrio"))
            && before.value(key) != after.value(key))
            outcome.btChanged = true;
        // the proxy covers every network: each engine picks the new one up (report 34)
        if (key.startsWith(QLatin1StringView("proxy")) && before.value(key) != after.value(key)) {
            outcome.usenetChanged = true;
            outcome.btChanged = true;
            outcome.ed3kChanged = true;
        }
    }

    // MFC PPgSecurity::OnApply: a stricter server filter prunes the list at once
    if (thePrefs.filterServerByIP() && thePrefs.ipFilterEnabled() && theApp.serverList
        && (!oldFilterServers || !oldFilterOn || oldFilterLevel != thePrefs.ipFilterLevel()))
        theApp.serverList->removeFilteredServers();
    // off: the list leaves memory; on: read again (the server prune follows filterLoaded)
    if (oldFilterOn != thePrefs.ipFilterEnabled() && theApp.ipFilter)
        theApp.ipFilter->loadFromDefaultFileAsync(thePrefs.configDir());

    if (auto* da = DaemonApp::instance())
        da->applyMemoryLog();
    outcome.saved = thePrefs.save();

    // eD2K UDP onto the ed3k port: ed3k moves to the shared socket (§14.1)
    const uint16 newUdp = static_cast<uint16>(thePrefs.udpPort());
    if (newUdp != 0 && before.value(QStringLiteral("udpPort")).toInteger() != newUdp) {
        if (theApp.yieldEd3kUdpPort)
            theApp.yieldEd3kUdpPort(newUdp);
        outcome.ed3kChanged = true;
    }
    // Before the ServerConnect config below reads the bound port. A new bind
    // selection closes every socket and reopens it on the new interface; done after
    // the loop, so the ports of the same patch come along whatever the key order.
    if (thePrefs.bindAddress().trimmed() != oldBind && theApp.onBindSelectionChanged) {
        const BindApplyReport bind = theApp.onBindSelectionChanged();
        outcome.network = bind.network;
        outcome.ports = bind.ports;
    }
    // Unchanged: no reopen, or blocked (suspended: applyListenPorts() records them)
    if (outcome.ports == PortApplyResult::Unchanged && theApp.applyListenPorts) {
        const PortApplyResult rest = theApp.applyListenPorts();
        if (rest != PortApplyResult::Unchanged)
            outcome.ports = rest;
    }
    // eD2K UDP moved (or failed to after ed3k let go): ed3k starts again, shared or its own
    if (outcome.ports == PortApplyResult::Applied || outcome.ports == PortApplyResult::BindFailed)
        outcome.ed3kChanged = true;

    // Propagate config changes to running ServerConnect
    if (theApp.serverConnect) {
        auto cfg = theApp.serverConnect->config();
        cfg.userNick               = thePrefs.nick();
        cfg.reconnectOnDisconnect  = thePrefs.reconnect();
        cfg.safeServerConnect      = thePrefs.safeServerConnect();
        cfg.natTraversal           = thePrefs.natTraversal();
        cfg.cryptLayerPreferred    = thePrefs.cryptLayerRequested();
        cfg.cryptLayerRequired     = thePrefs.cryptLayerRequired();
        cfg.cryptLayerEnabled      = thePrefs.cryptLayerSupported();
        cfg.autoConnectStaticOnly   = thePrefs.autoConnectStaticOnly();
        cfg.useServerPriorities    = thePrefs.useServerPriorities();
        cfg.addServersFromServer   = thePrefs.addServersFromServer();
        cfg.serverKeepAliveTimeout = thePrefs.serverKeepAliveTimeout();
        // Bound port, not the pref: a pending restart must not advertise the new one
        cfg.listenPort             = theApp.listeningTcpPort();
        cfg.smartLowIdCheck        = thePrefs.smartLowIdCheck();
        cfg.preferIPv6OnLowID      = thePrefs.serverPreferIPv6();
        cfg.bindAddress            = BindAddress::ipv4Literal();
        theApp.serverConnect->setConfig(cfg);
    }
    if (theApp.reachabilityWatch)
        theApp.reachabilityWatch->setEnabled(thePrefs.reachabilityWatch());
    // every save: the switch, or ed3k moving on or off the eD2K UDP port while it is on
    if (theApp.applyEd2kDisabled)
        theApp.applyEd2kDisabled();

    // Rescan shared files only if directory settings actually changed
    if (sharedDirsChanged && theApp.sharedFileList)
        theApp.sharedFileList->reload();

    return outcome;
}

void IpcClientHandler::handleSubscribe(const IpcMessage& msg)
{
    // PushGroup bits, applied in sendPush(). The GUI narrows it to the lists on
    // screen — none while it sits in the tray.
    m_subscriptionMask = static_cast<int>(msg.fieldInt(0));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleGetKadContacts(const IpcMessage& msg)
{
    const QCborArray contacts = ops::kadContacts();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(contacts)));
}

void IpcClientHandler::handleGetKadStatus(const IpcMessage& msg)
{
    const QCborMap status = ops::kadStatus();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(status)));
}

void IpcClientHandler::handleGetKadStats(const IpcMessage& msg)
{
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(ops::kadStats())));
}

void IpcClientHandler::handleGetClientStats(const IpcMessage& msg)
{
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(ops::clientStats())));
}

void IpcClientHandler::resumeBt()
{
    if (BtBridge::resumeConnected())
        emit btConfigChanged();
}

void IpcClientHandler::handleBootstrapKad(const IpcMessage& msg)
{
    resumeBt();
    sendStatus(msg, ops::startKad(msg.fieldString(0), static_cast<uint16>(msg.fieldInt(1))));
}

void IpcClientHandler::handleImportKadNodes(const IpcMessage& msg)
{
    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    ops::importKadNodesFromUrl(msg.fieldString(0), [self, seqId](const ops::Status& st) {
        if (!self)
            return;
        self->sendMessage(st.ok() ? IpcMessage::makeResult(seqId, true)
                                  : IpcMessage::makeError(seqId, st.code, st.message));
    });
}

void IpcClientHandler::handleDisconnectKad(const IpcMessage& msg)
{
    sendStatus(msg, ops::stopKad());
}

void IpcClientHandler::handleRecheckFirewall(const IpcMessage& msg)
{
    // Re-race the port-mapping backends too: "am I reachable" and "is my port
    // forwarded" are the same question to a user, and a stale mapping is a very
    // common reason a firewall re-check keeps coming back negative. No new IPC
    // opcode needed.
    if (theApp.portMapper)
        theApp.portMapper->reprobe();

    if (rejectIfKadUnavailable(msg, /*requireConnected*/ false))
        return;

    switch (kad::Kademlia::instance()->recheckFirewalled()) {
    case kad::RecheckFirewallResult::Started:
        sendMessage(IpcMessage::makeResult(msg.seqId(), true));
        break;
    case kad::RecheckFirewallResult::AlreadyRunning:
        sendMessage(IpcMessage::makeResult(msg.seqId(), false,
            QCborValue(tr("A firewall re-check is already in progress.\n\n"
                          "Please wait for the current check to finish."))));
        break;
    case kad::RecheckFirewallResult::LanMode:
        sendMessage(IpcMessage::makeResult(msg.seqId(), false,
            QCborValue(tr("Kad is running in LAN mode — firewall checks are disabled."))));
        break;
    case kad::RecheckFirewallResult::NotRunning:
        sendMessage(IpcMessage::makeResult(msg.seqId(), false,
            QCborValue(tr("Kad is not running.\n\nConnect to the Kad network first."))));
        break;
    }
}

void IpcClientHandler::handleGetKadSearches(const IpcMessage& msg)
{
    QCborArray searches;
    auto* kad = kad::Kademlia::instance();
    if (kad) {
        for (const auto& [id, search] : kad::SearchManager::getSearches()) {
            QCborMap m;
            m.insert(QStringLiteral("searchId"), static_cast<qint64>(search->getSearchID()));
            m.insert(QStringLiteral("key"), search->getTarget().toHexString());
            m.insert(QStringLiteral("type"), kad::Search::getTypeName(search->getSearchType()));
            // What the GUI shows: it maps the id to MFC's name and icon
            m.insert(QStringLiteral("typeId"), static_cast<qint64>(search->getSearchType()));
            m.insert(QStringLiteral("stopping"), search->stopping());
            m.insert(QStringLiteral("name"), search->getGUIName());
            m.insert(QStringLiteral("status"),
                     search->stopping() ? QStringLiteral("Stopping") : QStringLiteral("Active"));
            // MFC shows "load (responses|total)" — KadSearchListCtrl.cpp:168-169
            m.insert(QStringLiteral("load"), static_cast<qint64>(search->getNodeLoad()));
            m.insert(QStringLiteral("loadResponses"), static_cast<qint64>(search->getNodeLoadResponse()));
            m.insert(QStringLiteral("loadTotal"), static_cast<qint64>(search->getNodeLoadTotal()));
            m.insert(QStringLiteral("packetsSent"), static_cast<qint64>(search->getKadPacketSent()));
            m.insert(QStringLiteral("requestAnswers"), static_cast<qint64>(search->getRequestAnswer()));
            m.insert(QStringLiteral("responses"), static_cast<qint64>(search->getAnswers()));
            searches.append(m);
        }
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(searches)));
}

void IpcClientHandler::handleGetKadIncoming(const IpcMessage& msg)
{
    if (msg.fieldBool(0))   // count only: the tab is hidden
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(ops::kadIncomingCount())));
    else
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(ops::kadIncoming())));
}

void IpcClientHandler::handleGetKadIncomingGraph(const IpcMessage& msg)
{
    sendMessage(IpcMessage::makeResult(msg.seqId(), true,
                                       QCborValue(ops::kadIncomingGraph(static_cast<quint64>(msg.fieldInt(0))))));
}

void IpcClientHandler::handleGetKadLookupHistory(const IpcMessage& msg)
{
    // Reply: [true, entries, meta{found, stopped, type, name}]. Ask times go out as
    // ages in ms (-1 = never asked): GUI and core may not share a clock.
    const uint32_t searchId = static_cast<uint32_t>(msg.fieldInt(0));
    QCborArray entries;
    QCborMap meta;
    meta.insert(QStringLiteral("found"), false);

    const auto ageOf = [now = getTickCount()](uint64_t stamp) -> qint64 {
        return stamp == 0 ? -1 : static_cast<qint64>(now - std::min(stamp, now));
    };

    if (kad::Kademlia::instance()) {
        for (const auto& [id, search] : kad::SearchManager::getSearches()) {
            if (search->getSearchID() != searchId)
                continue;
            meta.insert(QStringLiteral("found"), true);
            meta.insert(QStringLiteral("stopped"), search->stopping());
            meta.insert(QStringLiteral("type"), kad::Search::getTypeName(search->getSearchType()));
            meta.insert(QStringLiteral("typeId"), static_cast<qint64>(search->getSearchType()));
            meta.insert(QStringLiteral("name"), search->getGUIName());
            const auto* history = search->getLookupHistory();
            if (!history)
                break;
            for (const auto* e : history->getHistoryEntries()) {
                QCborMap m;
                m.insert(QStringLiteral("contactID"), e->contactID.toHexString());
                m.insert(QStringLiteral("distance"), e->distance.toHexString());
                m.insert(QStringLiteral("contactVersion"), static_cast<qint64>(e->contactVersion));
                if (const Address addr = Address::fromHostOrder(e->ip); !addr.isNull()) {
                    m.insert(QStringLiteral("addr"), QStringLiteral("%1:%2").arg(addr.toString()).arg(e->port));
                    m.insert(QStringLiteral("cc"), countryCodeOf(addr));
                }
                m.insert(QStringLiteral("tcpPort"), static_cast<qint64>(e->tcpPort));
                m.insert(QStringLiteral("askedContactsAge"), ageOf(e->askedContactsTime));
                m.insert(QStringLiteral("respondedContact"), static_cast<qint64>(e->respondedContact));
                m.insert(QStringLiteral("askedSearchItemAge"), ageOf(e->askedSearchItemTime));
                m.insert(QStringLiteral("respondedSearchItem"), static_cast<qint64>(e->respondedSearchItem));
                m.insert(QStringLiteral("providedCloser"), e->providedCloser);
                m.insert(QStringLiteral("forcedInteresting"), e->forcedInteresting);

                QCborArray fromArr;
                for (int idx : e->receivedFromIdx)
                    fromArr.append(static_cast<qint64>(idx));
                m.insert(QStringLiteral("receivedFromIdx"), fromArr);

                // 128-bit distance as 4x uint32 chunks for scaling
                m.insert(QStringLiteral("dist0"), static_cast<qint64>(e->distance.get32BitChunk(0)));
                m.insert(QStringLiteral("dist1"), static_cast<qint64>(e->distance.get32BitChunk(1)));
                m.insert(QStringLiteral("dist2"), static_cast<qint64>(e->distance.get32BitChunk(2)));
                m.insert(QStringLiteral("dist3"), static_cast<qint64>(e->distance.get32BitChunk(3)));
                entries.append(m);
            }
            break;
        }
    }
    auto reply = IpcMessage::makeResult(msg.seqId(), true, QCborValue(entries));
    reply.append(meta);
    sendMessage(reply);
}

void IpcClientHandler::handleGetNetworkInterfaces(const IpcMessage& msg)
{
    QCborArray list;
    for (const BindAddress::LocalInterface& nif : BindAddress::localInterfaces()) {
        QCborMap m;
        m.insert(QStringLiteral("name"), nif.name);
        m.insert(QStringLiteral("friendlyName"), nif.friendlyName);
        m.insert(QStringLiteral("index"), nif.index);
        QCborArray addresses;
        for (const QHostAddress& a : nif.addresses)
            addresses.append(a.toString());
        m.insert(QStringLiteral("addresses"), addresses);
        if (const auto covers = interfaceCoversInternet(nif.index))
            m.insert(QStringLiteral("internetRoute"), *covers);
        list.append(m);
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(list)));
}

void IpcClientHandler::handleGetNetworkInfo(const IpcMessage& msg)
{
    QCborMap info = ops::networkInfo();

    // -- Web interface (MFC NetworkInfoDlg "Web Interface") ------------------
    QCborMap webInfo;
    const WebServer* ws = DaemonApp::instance() ? DaemonApp::instance()->webServer() : nullptr;
    const bool wsRunning = ws && ws->isRunning();
    webInfo.insert(QStringLiteral("enabled"), thePrefs.webServerEnabled());
    webInfo.insert(QStringLiteral("running"), wsRunning);
    if (wsRunning) {
        webInfo.insert(QStringLiteral("sessions"), ws->sessionCount());
        webInfo.insert(QStringLiteral("https"), ws->isHttps());
        webInfo.insert(QStringLiteral("port"), ws->port());
        webInfo.insert(QStringLiteral("host"), webInterfaceHost());
    }
    info.insert(QStringLiteral("web"), webInfo);

    // -- BitTorrent (external IPs, I2P) and the ed3k node: no MFC original -----
    // own addresses' countries, for the flags
    QCborMap bt = BtBridge::statusToCbor();
    for (const auto& key : {QStringLiteral("externalIPv4"), QStringLiteral("externalIPv6")})
        bt.insert(key + QStringLiteral("CC"), countryCodeOf(QHostAddress(bt.value(key).toString())));
    info.insert(QStringLiteral("bt"), bt);
    QCborMap ed3k = Ed3kBridge::statusToCbor();
    for (const auto& key : {QStringLiteral("endpoint4"), QStringLiteral("endpoint6")}) {
        const QString host = QUrl(QStringLiteral("//") + ed3k.value(key).toString()).host();   // ip:port, [v6]:port
        ed3k.insert(key + QStringLiteral("CC"), countryCodeOf(QHostAddress(host)));
    }
    ed3k.insert(QStringLiteral("enabled"), thePrefs.ed3kEnabled());
    // counters and sub-blocks the dialog does not show; of "stats" only Connections/Indexed
    const QCborMap stats = ed3k.value(QStringLiteral("stats")).toMap();
    for (const auto* key : {"stats", "session", "cumulative", "queue", "credit", "chain", "hoster", "hide"})
        ed3k.remove(QString::fromLatin1(key));
    if (!stats.isEmpty()) {
        QCborMap shown;
        for (const auto* key : {"connections", "records", "recordBytes"})
            shown.insert(QString::fromLatin1(key), stats.value(QString::fromLatin1(key)));
        ed3k.insert(QStringLiteral("stats"), shown);
    }
    info.insert(QStringLiteral("ed3k"), ed3k);
    QCborMap shared = info.value(QStringLiteral("shared")).toMap();
    Ed3kBridge::appendSharedCounts(shared);
    info.insert(QStringLiteral("shared"), shared);

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(info)));
}

void IpcClientHandler::handleTestPorts(const IpcMessage& msg)
{
    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    PortTestRunner::run(static_cast<int>(msg.fieldInt(0)),
                        [self, seqId](bool ok, const QCborMap& result, int failure, const QString& detail) {
        if (!self)
            return;
        IpcMessage reply = ok ? IpcMessage::makeResult(seqId, true, QCborValue(result))
                              : IpcMessage::makeError(seqId, failure, detail);
        if (!ok)
            reply.append(result);   // what the core listens on
        self->sendMessage(reply);
    });
}

void IpcClientHandler::handleSyncLogs(const IpcMessage& msg)
{
    // Both masks or none: a client that sends only the id keeps getting every line
    const bool masked = msg.fieldCount() >= 3;
    const int fetch = masked ? static_cast<int>(msg.fieldInt(1)) : Ipc::kAllLogChannels;
    if (masked)
        m_logFeed.setChannels(static_cast<int>(msg.fieldInt(2)));

    QCborArray newest;
    for (const int64_t id : DaemonApp::newestLogIds())
        newest.append(static_cast<qint64>(id));
    IpcMessage reply = IpcMessage::makeResult(
        msg.seqId(), true, QCborValue(Ipc::LogRelay::toRows(DaemonApp::logsSince(msg.fieldInt(0), fetch))));
    reply.append(newest);
    sendMessage(reply);
}

void IpcClientHandler::handleShutdown(const IpcMessage& msg)
{
    const bool restart = msg.fieldBool(0);
    logInfo(restart ? QStringLiteral("Restart requested by IPC client")
                    : QStringLiteral("Shutdown requested by IPC client"));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
    if (restart) {
        DaemonApp::requestRestart();
        return;
    }

    // Schedule graceful quit on the next event loop iteration so the
    // response frame is flushed to the socket before we tear down.
    QMetaObject::invokeMethod(QCoreApplication::instance(),
                              &QCoreApplication::quit, Qt::QueuedConnection);
}

// ---------------------------------------------------------------------------
// handleGetSchedules — return scheduler enabled flag + all schedule entries
// ---------------------------------------------------------------------------

void IpcClientHandler::handleGetSchedules(const IpcMessage& msg)
{
    QCborMap result;
    result.insert(QStringLiteral("enabled"), thePrefs.schedulerEnabled());

    QCborArray schedArr;
    if (theApp.scheduler) {
        for (int i = 0; i < theApp.scheduler->count(); ++i) {
            auto* entry = theApp.scheduler->schedule(i);
            if (!entry) continue;

            QCborMap sched;
            sched.insert(QStringLiteral("title"), entry->title);
            sched.insert(QStringLiteral("startTime"), static_cast<qint64>(entry->startTime));
            sched.insert(QStringLiteral("endTime"), static_cast<qint64>(entry->endTime));
            sched.insert(QStringLiteral("day"), static_cast<int>(entry->day));
            sched.insert(QStringLiteral("enabled"), entry->enabled);

            QCborArray actArr;
            for (size_t a = 0; a < 16; ++a) {
                if (entry->actions[a] == ScheduleAction::None)
                    break;
                QCborMap actMap;
                actMap.insert(QStringLiteral("action"), static_cast<int>(entry->actions[a]));
                actMap.insert(QStringLiteral("value"), entry->values[a]);
                actArr.append(actMap);
            }
            sched.insert(QStringLiteral("actions"), actArr);
            schedArr.append(sched);
        }
    }
    result.insert(QStringLiteral("schedules"), schedArr);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(result)));
}

// ---------------------------------------------------------------------------
// handleSaveSchedules — replace all schedules from GUI data
// ---------------------------------------------------------------------------

void IpcClientHandler::handleSaveSchedules(const IpcMessage& msg)
{
    bool enabled = msg.fieldBool(0);
    thePrefs.setSchedulerEnabled(enabled);

    if (theApp.scheduler) {
        theApp.scheduler->stop();
        theApp.scheduler->removeAll();

        const QCborArray schedArr = msg.fieldArray(1);
        for (const auto& item : schedArr) {
            const QCborMap m = item.toMap();
            auto entry = std::make_unique<ScheduleEntry>();
            entry->title = m.value(QStringLiteral("title")).toString();
            entry->startTime = static_cast<time_t>(m.value(QStringLiteral("startTime")).toInteger());
            entry->endTime = static_cast<time_t>(m.value(QStringLiteral("endTime")).toInteger());
            entry->day = static_cast<ScheduleDay>(m.value(QStringLiteral("day")).toInteger());
            entry->enabled = m.value(QStringLiteral("enabled")).toBool();

            const QCborArray actArr = m.value(QStringLiteral("actions")).toArray();
            size_t slot = 0;   // unknown ids dropped; the first None ends the list
            for (qsizetype a = 0; a < actArr.size() && slot < entry->actions.size(); ++a) {
                const QCborMap actMap = actArr.at(a).toMap();
                const int id = static_cast<int>(actMap.value(QStringLiteral("action")).toInteger());
                if (!isKnownScheduleAction(id))
                    continue;
                entry->actions[slot] = static_cast<ScheduleAction>(id);
                entry->values[slot] = actMap.value(QStringLiteral("value")).toString();
                ++slot;
            }
            theApp.scheduler->addSchedule(std::move(entry));
        }

        theApp.scheduler->saveToFile(thePrefs.configDir());

        if (enabled)
            theApp.scheduler->check(true);
    }

    thePrefs.saveInBackground();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleScanImportFolder — scan folder for convertible files and return jobs
// ---------------------------------------------------------------------------

void IpcClientHandler::handleScanImportFolder(const IpcMessage& msg)
{
    const QString folder = msg.fieldString(0);
    const bool removeSource = msg.fieldBool(1);
    const int seqId = msg.seqId();

    offCoreThread(this,
        [folder, removeSource] { return PartFileConvert::findJobs(folder, /*recursive=*/true, removeSource); },
        [](const std::vector<ConvertJob>& found) {
            PartFileConvert::addJobs(found);
            PartFileConvert::processQueue();
        },
        [seqId](IpcClientHandler& self, const std::vector<ConvertJob>&) {
            // Return the full job list
            QCborArray arr;
            const int count = PartFileConvert::jobCount();
            for (int i = 0; i < count; ++i) {
                const auto job = PartFileConvert::jobAt(i);
                QCborMap m;
                m.insert(QStringLiteral("filename"), job.filename);
                m.insert(QStringLiteral("folder"), job.folder);
                m.insert(QStringLiteral("state"), static_cast<int>(job.state));
                m.insert(QStringLiteral("size"), static_cast<qint64>(job.size));
                m.insert(QStringLiteral("fileHash"), job.fileHash);
                m.insert(QStringLiteral("format"), job.format);
                arr.append(QCborValue(m));
            }
            self.sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(arr)));
        });
}

// ---------------------------------------------------------------------------
// handleFindLegacyProfiles / handleImportLegacyProfile — first start wizard import
// ---------------------------------------------------------------------------

namespace {

QCborMap legacySourceMap(const LegacyConfigImport::Source& src)
{
    QCborArray temps;
    for (const QString& dir : src.tempDirs)
        temps.append(dir);
    QCborMap m;
    m.insert(QStringLiteral("kind"), static_cast<int>(src.kind));
    m.insert(QStringLiteral("dir"), src.configDir);
    if (!src.winePrefix.isEmpty())
        m.insert(QStringLiteral("wine"), src.winePrefix);
    m.insert(QStringLiteral("nick"), src.nick);
    m.insert(QStringLiteral("tempDirs"), temps);
    m.insert(QStringLiteral("partFiles"), src.partFiles);
    return m;
}

} // namespace

void IpcClientHandler::handleFindLegacyProfiles(const IpcMessage& msg)
{
    const int seqId = msg.seqId();
    offCoreThread(this,
        [dir = msg.fieldString(0)] {
            QCborArray arr;
            if (!dir.isEmpty()) {
                if (const auto src = LegacyConfigImport::probe(dir))
                    arr.append(legacySourceMap(*src));
            } else {
                for (const auto& src : LegacyConfigImport::discover())
                    arr.append(legacySourceMap(src));
            }
            return arr;
        },
        [seqId](IpcClientHandler& self, const QCborArray& arr) {
            self.sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(arr)));
        });
}

void IpcClientHandler::handleImportLegacyProfile(const IpcMessage& msg)
{
    const bool settings = msg.fieldBool(1);
    const bool parts = msg.fieldBool(2);
    QStringList typedTemps;   // download folders the user typed in place of the detected ones
    const bool hasTypedTemps = msg.field(3).isArray();
    if (hasTypedTemps)
        for (const QCborValue& v : msg.field(3).toArray())
            typedTemps.append(QDir::cleanPath(QDir::fromNativeSeparators(v.toString().trimmed())));

    // The probe, the folder checks, the request file and the part.met scan touch disk
    struct Outcome {
        QString error;
        bool restart = false;
        QString configDir;
        std::vector<ConvertJob> jobs;
        int queued = 0;   ///< jobs added (land step)
    };
    const int seqId = msg.seqId();
    offCoreThread(this,
        [dir = msg.fieldString(0), settings, parts, typedTemps, hasTypedTemps,
         configDir = thePrefs.configDir()] {
            Outcome out;
            auto src = LegacyConfigImport::probe(dir);
            if (!src && settings) {
                out.error = QStringLiteral("no eMule or aMule configuration in this folder");
                return out;
            }
            if (!src)
                src.emplace();
            if (hasTypedTemps) {
                src->tempDirs.clear();
                for (const QString& temp : typedTemps) {
                    if (temp.isEmpty())
                        continue;
                    if (!QDir(temp).exists()) {
                        out.error = QStringLiteral("download folder not found: %1").arg(QDir::toNativeSeparators(temp));
                        return out;
                    }
                    if (!src->tempDirs.contains(temp))
                        src->tempDirs.append(temp);
                }
            }

            if (settings) {
                // Carried out before the core reads its config dir: known.met, credits and
                // the user hash load as copied
                if (!LegacyConfigImport::writeRequest(configDir, *src, parts))
                    out.error = QStringLiteral("could not write the import request");
                out.restart = out.error.isEmpty();
                out.configDir = src->configDir;
                return out;
            }

            if (parts) {
                for (const QString& temp : src->tempDirs) {
                    logInfo(QStringLiteral("Importing unfinished downloads from %1").arg(temp));
                    // Moved: the old client must not run the same download
                    auto found = PartFileConvert::findJobs(temp, /*recursive=*/false, /*removeSource=*/true);
                    std::ranges::move(found, std::back_inserter(out.jobs));
                }
            }
            return out;
        },
        // the jobs are queued (moved sources!) even when the GUI went away meanwhile
        [](Outcome& out) {
            if (out.error.isEmpty() && !out.restart) {
                const int before = PartFileConvert::jobCount();
                PartFileConvert::addJobs(out.jobs);
                PartFileConvert::processQueue();
                out.queued = PartFileConvert::jobCount() - before;
            }
        },
        [seqId](IpcClientHandler& self, const Outcome& out) {
            if (!out.error.isEmpty()) {
                self.sendMessage(IpcMessage::makeResult(seqId, false, out.error));
                return;
            }
            if (out.restart) {
                logInfo(QStringLiteral("Import of %1 requested, restarting").arg(out.configDir));
                self.sendMessage(IpcMessage::makeResult(seqId, true,
                                                        QCborMap{{QStringLiteral("restart"), true}}));
                DaemonApp::requestRestart();
                return;
            }
            self.sendMessage(IpcMessage::makeResult(seqId, true,
                                                    QCborMap{{QStringLiteral("restart"), false},
                                                             {QStringLiteral("queued"), out.queued}}));
        });
}

// ---------------------------------------------------------------------------
// handleBackupConfig — copy of the config folder (#268)
// ---------------------------------------------------------------------------

void IpcClientHandler::handleBackupConfig(const IpcMessage& msg)
{
    ops::backupConfig(msg.fieldString(0), msg.fieldBool(1), this,
                      [this, seqId = msg.seqId()](const ops::BackupOutcome& out) {
        if (!out.error.isEmpty()) {
            IpcMessage resp = IpcMessage::makeResult(seqId, false, out.error);
            resp.append(out.readable);
            sendMessage(std::move(resp));
            return;
        }
        sendMessage(IpcMessage::makeResult(seqId, true,
                                           QCborMap{{QStringLiteral("folder"), out.folder},
                                                    {QStringLiteral("files"), out.files},
                                                    {QStringLiteral("bytes"), out.bytes},
                                                    {QStringLiteral("failed"), out.failed}}));
    });
}

// ---------------------------------------------------------------------------
// handleInspectConfigBackup / handleRestoreConfig / handleGetRestoreResult (#371)
// ---------------------------------------------------------------------------

void IpcClientHandler::handleInspectConfigBackup(const IpcMessage& msg)
{
    ops::inspectConfigBackup(msg.fieldString(0), this,
                             [this, seqId = msg.seqId()](const std::expected<ConfigBackupInfo, QString>& info) {
        if (!info) {
            sendMessage(IpcMessage::makeResult(seqId, false, info.error()));
            return;
        }
        sendMessage(IpcMessage::makeResult(seqId, true,
            QCborMap{{QStringLiteral("folder"), info->folder},
                     {QStringLiteral("version"), info->version},
                     {QStringLiteral("newer"), info->newer},
                     {QStringLiteral("created"), info->created.toSecsSinceEpoch()},
                     {QStringLiteral("files"), info->files},
                     {QStringLiteral("bytes"), static_cast<qint64>(info->bytes)},
                     {QStringLiteral("failed"), info->failed},
                     {QStringLiteral("nick"), info->nick},
                     {QStringLiteral("parts"), QCborArray::fromStringList(info->parts)},
                     {QStringLiteral("missing"), QCborArray::fromStringList(info->missingFolders)}}));
    });
}

void IpcClientHandler::handleRestoreConfig(const IpcMessage& msg)
{
    logInfo(QStringLiteral("Config restore from %1 requested").arg(msg.fieldString(0)));
    ops::stageConfigRestore(msg.fieldString(0),
                            [self = QPointer(this), seqId = msg.seqId()](const QString& error) {
        if (!error.isEmpty()) {
            logWarning(QStringLiteral("Config restore: %1").arg(error));
            if (self)
                self->sendMessage(IpcMessage::makeResult(seqId, false, error));
            return;
        }
        if (self)
            self->sendMessage(IpcMessage::makeResult(
                seqId, true, QCborMap{{QStringLiteral("configDir"), thePrefs.configDir()}}));
        DaemonApp::requestRestart();
    });
}

void IpcClientHandler::handleGetRestoreResult(const IpcMessage& msg)
{
    const auto done = ConfigBackup::lastRestore();
    const ConfigRestoreResult r = done.value_or(ConfigRestoreResult{});
    sendMessage(IpcMessage::makeResult(msg.seqId(), true,
                                       QCborMap{{QStringLiteral("done"), done.has_value()},
                                                {QStringLiteral("error"), r.error},
                                                {QStringLiteral("undoFolder"), r.undoFolder},
                                                {QStringLiteral("files"), r.files}}));
}

// ---------------------------------------------------------------------------
// handleGetConvertJobs — return snapshot of all conversion jobs
// ---------------------------------------------------------------------------

void IpcClientHandler::handleGetConvertJobs(const IpcMessage& msg)
{
    QCborArray arr;
    const int count = PartFileConvert::jobCount();
    for (int i = 0; i < count; ++i) {
        const auto job = PartFileConvert::jobAt(i);
        QCborMap m;
        m.insert(QStringLiteral("filename"), job.filename);
        m.insert(QStringLiteral("folder"), job.folder);
        m.insert(QStringLiteral("state"), static_cast<int>(job.state));
        m.insert(QStringLiteral("size"), static_cast<qint64>(job.size));
        m.insert(QStringLiteral("fileHash"), job.fileHash);
        m.insert(QStringLiteral("format"), job.format);
        arr.append(QCborValue(m));
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(arr)));
}

// ---------------------------------------------------------------------------
// handleRemoveConvertJob — remove a non-in-progress job by index
// ---------------------------------------------------------------------------

void IpcClientHandler::handleRemoveConvertJob(const IpcMessage& msg)
{
    const int index = static_cast<int>(msg.fieldInt(0));
    if (index < 0 || index >= PartFileConvert::jobCount()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
            QStringLiteral("Invalid job index: %1").arg(index)));
        return;
    }

    const auto job = PartFileConvert::jobAt(index);
    if (job.state == ConvertStatus::InProgress) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
            QStringLiteral("Cannot remove in-progress job")));
        return;
    }

    PartFileConvert::removeJob(index);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleRetryConvertJob — re-queue a failed/completed job by index
// ---------------------------------------------------------------------------

void IpcClientHandler::handleRetryConvertJob(const IpcMessage& msg)
{
    const int index = static_cast<int>(msg.fieldInt(0));
    if (index < 0 || index >= PartFileConvert::jobCount()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
            QStringLiteral("Invalid job index: %1").arg(index)));
        return;
    }

    PartFileConvert::retryJob(index);
    PartFileConvert::processQueue();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleStopDownload — stop (not pause) a download
// ---------------------------------------------------------------------------

void IpcClientHandler::handleStopDownload(const IpcMessage& msg)
{
    sendStatus(msg, ops::stopDownload(msg.fieldString(0)));
}

// ---------------------------------------------------------------------------
// handleOpenDownloadFile — open a completed/partial file on daemon host
// ---------------------------------------------------------------------------

void IpcClientHandler::handleOpenDownloadFile(const IpcMessage& msg)
{
    if (!m_isLocal) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 403,
            QStringLiteral("Opening files is only allowed for local clients")));
        return;
    }
    const QString hash = msg.fieldString(0);
    if (!theApp.downloadQueue) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Download queue unavailable")));
        return;
    }

    uint8 hashBuf[16]{};
    if (!hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    const auto* pf = theApp.downloadQueue->fileByID(hashBuf);
    if (!pf) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Download not found")));
        return;
    }
    const QString path = pf->filePath().isEmpty() ? pf->fullName() : pf->filePath();
    openWhenOnDisk(this, msg.seqId(), path, false);
}

// ---------------------------------------------------------------------------
// handleOpenDownloadFolder — open folder containing a download
// ---------------------------------------------------------------------------

void IpcClientHandler::handleOpenDownloadFolder(const IpcMessage& msg)
{
    if (!m_isLocal) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 403,
            QStringLiteral("Opening folders is only allowed for local clients")));
        return;
    }
    const QString hash = msg.fieldString(0);
    if (!theApp.downloadQueue) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Download queue unavailable")));
        return;
    }

    uint8 hashBuf[16]{};
    if (!hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    const auto* pf = theApp.downloadQueue->fileByID(hashBuf);
    if (!pf) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Download not found")));
        return;
    }
    const QString path = pf->filePath().isEmpty() ? pf->fullName() : pf->filePath();
    // the file moved or deleted: no folder either, the GUI tells it
    openWhenOnDisk(this, msg.seqId(), path, true);
}

// ---------------------------------------------------------------------------
// handleMarkSearchSpam — mark a search result as spam
// ---------------------------------------------------------------------------

void IpcClientHandler::handleMarkSearchSpam(const IpcMessage& msg)
{
    const auto searchID = static_cast<uint32>(msg.fieldInt(0));
    const QString hash = msg.fieldString(1);

    if (!theApp.searchList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Search list unavailable")));
        return;
    }

    uint8 hashBuf[16]{};
    if (!hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    // Field 3: the row itself, from a restored tab (see searchFileForRow).
    auto* file = searchFileForRow(hashBuf, searchID, msg.field(3));
    if (!file) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Search file not found")));
        return;
    }

    // Field 2 is the direction, so the GUI can offer MFC's "Mark as not Spam".
    // Absent (older sender) means mark-as-spam, the only behaviour there used to be.
    const bool isSpam = (msg.fieldCount() < 3) || msg.fieldBool(2);
    if (isSpam)
        theApp.searchList->markFileAsSpam(file, true);
    else
        theApp.searchList->markFileAsNotSpam(file, true);

    // MFC re-scores the whole tab afterwards (SearchListCtrl.cpp:845-866): a file
    // moving in or out of the filter changes the ratings of its neighbours.
    theApp.searchList->recalculateSpamRatings(searchID);
    // Written now, not only at shutdown: a mark is a deliberate act and the daemon is
    // as often killed as quit.
    theApp.searchList->saveSpamFilter(thePrefs.configDir());
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleReloadWebTemplate — re-read the web template from disk
// ---------------------------------------------------------------------------

void IpcClientHandler::handleReloadWebTemplate(const IpcMessage& msg)
{
    // The handler owns no back-pointer to the web server, so it takes the same
    // route webServerConfigChanged does.
    emit webTemplateReloadRequested();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(true)));
}

// ---------------------------------------------------------------------------
// IP2Country — GeoLite2 status, manual update, hostname lookup
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] QCborMap geoIpStatus()
{
    QCborMap st;
    const IP2Country* db = theApp.ip2Country;
    st[QStringLiteral("loaded")] = db && db->isLoaded();
    st[QStringLiteral("buildDate")] =
        (db && db->isLoaded()) ? db->buildDate().toSecsSinceEpoch() : qint64(0);
    st[QStringLiteral("type")] = (db && db->isLoaded()) ? db->databaseType() : QString();
    st[QStringLiteral("source")] = thePrefs.geoIpSource();
    st[QStringLiteral("lastCheck")] = thePrefs.geoIpLastCheck();
    st[QStringLiteral("updating")] = theApp.geoIpUpdater && theApp.geoIpUpdater->isRunning();
    return st;
}

} // namespace

void IpcClientHandler::handleGetGeoIpStatus(const IpcMessage& msg)
{
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(geoIpStatus())));
}

void IpcClientHandler::handleUpdateGeoIpDatabase(const IpcMessage& msg)
{
    if (!theApp.geoIpUpdater) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("IP2Country not running")));
        return;
    }
    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    theApp.geoIpUpdater->updateNow([self, seqId](bool ok, const QString& message) {
        if (!self)
            return;
        QCborArray out{ok, message, geoIpStatus()};
        self->sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(out)));
    });
}

void IpcClientHandler::handleLookupHostCountries(const IpcMessage& msg)
{
    QStringList hosts;
    for (const QCborValue& v : msg.fieldArray(0))
        hosts.append(v.toString());

    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    resolveHostCountries(hosts, this, [self, seqId](const QHash<QString, QString>& result) {
        if (!self)
            return;
        QCborMap out;
        for (auto it = result.cbegin(); it != result.cend(); ++it)
            out[it.key()] = it.value();
        self->sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(out)));
    });
}

// ---------------------------------------------------------------------------
// handleResetStats — reset session statistics
// ---------------------------------------------------------------------------

void IpcClientHandler::handleResetStats(const IpcMessage& msg)
{
    // Bank the session before backing up, so the backup holds the totals the user
    // was looking at rather than the last flush's. The flush is idempotent, so
    // this costs nothing (MFC's SaveStats(1) likewise writes cum + session).
    flushCumulativeStats(thePrefs);
    thePrefs.backupCumulativeStats();

    // MFC's reset zeroes the whole cumulative block and stamps the time
    // (CPreferences::ResetCumulativeStatistics, srchybrid/Preferences.cpp:1095-1168).
    // The session counters are deliberately left running, as they are there too.
    thePrefs.resetCumulativeStats(static_cast<uint64>(QDateTime::currentSecsSinceEpoch()));
    thePrefs.save();
    if (theApp.kadNodeCensus)
        theApp.kadNodeCensus->reset();
    if (theApp.clientCensus)
        theApp.clientCensus->reset();
    if (theApp.routeCensus)
        theApp.routeCensus->reset();

    if (theApp.statistics) {
        theApp.statistics->resetDownDatarateOverhead();
        theApp.statistics->resetUpDatarateOverhead();
        // Re-read the now-zero cumulative baseline and rate records. Without this
        // the next flush would write the pre-reset totals straight back.
        theApp.statistics->init(thePrefs);
    }
    // Clears the traces in every attached GUI: reset() bumps the epoch, which is
    // what tells a viewer to drop its buffer instead of appending to it.
    if (theApp.statsHistory)
        theApp.statsHistory->reset();

    logInfo(QStringLiteral("Statistics have been reset!"));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleRestoreStats — put back the cumulative totals a reset saved
// ---------------------------------------------------------------------------

void IpcClientHandler::handleRestoreStats(const IpcMessage& msg)
{
    // The current totals become the new backup (Preferences swaps the two files),
    // so this has to bank the session first for the same reason the reset does.
    flushCumulativeStats(thePrefs);

    if (!thePrefs.restoreCumulativeStats()) {
        logError(QStringLiteral("ERROR: The backup statistics file was not found..."));
        sendMessage(IpcMessage::makeError(msg.seqId(), 404,
                                          QStringLiteral("No statistics backup to restore")));
        return;
    }
    thePrefs.save();
    // No backup of its own (one from before the census existed) is not an error.
    if (theApp.kadNodeCensus)
        theApp.kadNodeCensus->restore();
    if (theApp.clientCensus)
        theApp.clientCensus->restore();
    if (theApp.routeCensus)
        theApp.routeCensus->restore();

    // Rebase onto the restored totals, or the next flush writes the pre-restore
    // ones straight back — the same trap handleResetStats documents. The graphs
    // and the session counters are left alone: MFC's restore only ever touches
    // the cumulative branch (srchybrid/StatisticsTree.cpp:175-185).
    if (theApp.statistics)
        theApp.statistics->init(thePrefs);

    logInfo(QStringLiteral("Loaded backed up statistical data..."));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// HTTP Cache configuration links
//
// Both handlers below answer only once GET /v1/info has come back, which makes
// them the only asynchronous ones in this file. Everything they touch afterwards
// is reached through a QPointer to `this`: the handler is destroyed with its
// connection, and a user who closes the GUI mid-probe must not take the daemon
// with them.
//
// The secret never appears in a log line, an error string or a reply. See
// docs/protocol/http-cache-spec.md §8.1.
// ---------------------------------------------------------------------------

void IpcClientHandler::handleProbeHttpCacheServer(const IpcMessage& msg)
{
    const QString baseUrl = msg.fieldString(0);
    const QString secret  = msg.fieldString(1);

    // Answered from the stored configuration, not from the server: what this link
    // would do to the list is a local question, and asking it here is what lets the
    // clipboard watcher stay quiet about a link that is already applied.
    const HttpCacheServerAction action = thePrefs.httpCacheServerAction(baseUrl, secret);

    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    const auto servers = thePrefs.httpCacheServers();

    HttpCacheServerProbe::probe(baseUrl, this,
        [self, seqId, action, count = servers.size()](const HttpCacheServerInfo& info) {
            if (!self)
                return;

            QCborMap out;
            out[QStringLiteral("ok")]                 = info.ok;
            out[QStringLiteral("error")]              = info.error;
            out[QStringLiteral("service")]            = info.service;
            out[QStringLiteral("version")]            = info.version;
            out[QStringLiteral("implementation")]     = info.implementation;
            out[QStringLiteral("uploadRequiresAuth")] = info.uploadRequiresAuth;
            out[QStringLiteral("maxChunkSize")]       = static_cast<qint64>(info.maxChunkSize);
            out[QStringLiteral("action")]             = static_cast<int>(action);
            out[QStringLiteral("serverCount")]        = count;

            self->sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(out)));
        });
}

void IpcClientHandler::handleApplyHttpCacheConfig(const IpcMessage& msg)
{
    const QString baseUrl = msg.fieldString(0);
    const QString secret  = msg.fieldString(1);
    // Display-only labels, so the YAML entry is identifiable by whoever has to
    // read it. Absent from an older caller's message, which costs nothing.
    const QString name    = msg.fieldString(2);
    const QString keyId   = msg.fieldString(3);

    if (baseUrl.isEmpty() || secret.isEmpty()) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false,
            QCborValue(QStringLiteral("Incomplete HTTP Cache configuration"))));
        return;
    }

    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();

    // Probed again here even when the caller just probed. This is the handler
    // that writes, so this is where "handshake before you store anything" has to
    // hold — and --add-link reaches it without probing at all.
    HttpCacheServerProbe::probe(baseUrl, this,
        [self, seqId, baseUrl, secret, name, keyId](const HttpCacheServerInfo& info) {
            if (!self)
                return;

            if (!info.ok) {
                self->sendMessage(IpcMessage::makeResult(seqId, false, QCborValue(info.error)));
                return;
            }

            HttpCacheServerConfig server;
            server.name = name;
            server.baseUrl = baseUrl;
            server.apiKey = secret;
            server.keyId = keyId;

            // Appends, or re-stores the entry that already has this base URL. The
            // only refusal is a full list, and it has to be said out loud: silently
            // dropping the ninth link would look exactly like it having worked.
            if (!thePrefs.addOrUpdateHttpCacheServer(server)) {
                self->sendMessage(IpcMessage::makeResult(
                    seqId, false,
                    QCborValue(tr("You already have %1 HTTP Cache servers configured. Remove one "
                                  "from preferences.yml before adding another.")
                                   .arg(Preferences::kMaxHttpCacheServers))));
                return;
            }

            thePrefs.setHttpCacheEnabled(true);
            thePrefs.setHttpCacheAllowUpload(true);
            thePrefs.saveInBackground();

            // No restart needed: HttpCacheManager is always constructed and reads
            // the list every tick (CoreSession.cpp), and a changed credential
            // clears that server's publish backoff on its own.
            logInfo(QStringLiteral("HTTP Cache: server %1 (%2) configured, uploads enabled "
                                   "(%3 in the rotation)")
                        .arg(argStr(QUrl(baseUrl).host()),
                             argStr(info.implementation.isEmpty() ? QStringLiteral("v%1").arg(info.version)
                                                           : info.implementation),
                             argStr(thePrefs.httpCacheServers().size())));

            self->sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(QString())));
        });
}

// ---------------------------------------------------------------------------
// handleRenameSharedFile — rename a shared file on disk
// ---------------------------------------------------------------------------

void IpcClientHandler::handleRenameSharedFile(const IpcMessage& msg)
{
    sendStatus(msg, ops::renameSharedFile(msg.fieldString(0), msg.fieldString(1)));
}

// ---------------------------------------------------------------------------
// handleDeleteSharedFile — delete a shared file from disk
// ---------------------------------------------------------------------------

void IpcClientHandler::handleDeleteSharedFile(const IpcMessage& msg)
{
    QString path;
    const ops::Status st = ops::deleteSharedFile(msg.fieldString(0), &path);
    if (!st.ok()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), st.code, st.message));
        return;
    }
    // a torrent's file: skipped there, else a recheck or restart downloads it again
    BtBridge::fileDeleted(path);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleUnshareFile — remove from shared list but keep on disk
// ---------------------------------------------------------------------------

void IpcClientHandler::handleUnshareFile(const IpcMessage& msg)
{
    const QString hash = msg.fieldString(0);

    if (!theApp.sharedFileList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Shared files unavailable")));
        return;
    }

    uint8 hashBuf[16]{};
    if (!hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    auto* file = theApp.sharedFileList->getFileByID(hashBuf);
    if (!file) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Shared file not found")));
        return;
    }

    // Through excludeFile(), not removeFile(): dropping it from the map alone lasts
    // only until the next directory scan puts it straight back.
    if (!theApp.sharedFileList->excludeFile(file->filePath())) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 403,
            QStringLiteral("This file cannot be unshared")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleSetFileShared — share/unshare one file by path
// ---------------------------------------------------------------------------

void IpcClientHandler::handleSetFileShared(const IpcMessage& msg)
{
    const QString path = msg.fieldString(0);
    const bool shared = msg.fieldBool(1);

    if (!theApp.sharedFileList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Shared files unavailable")));
        return;
    }
    if (path.isEmpty() || !QFileInfo(path).isFile()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid file path")));
        return;
    }

    const bool ok = shared ? theApp.sharedFileList->addSingleSharedFile(path)
                           : theApp.sharedFileList->excludeFile(path);
    if (!ok) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 403,
            shared ? QStringLiteral("This file cannot be shared")
                   : QStringLiteral("This file cannot be unshared")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleGetSharedDirState — what the folder tree marks shared folders from
// ---------------------------------------------------------------------------

void IpcClientHandler::handleGetSharedDirState(const IpcMessage& msg)
{
    QCborArray sharedDirs;
    for (const QString& dir : thePrefs.sharedDirs())
        sharedDirs.append(dir);

    QCborArray singleDirs;
    if (theApp.sharedFileList)
        for (const QString& dir : theApp.sharedFileList->singleSharedDirs())
            singleDirs.append(dir);

    QCborMap state;
    state.insert(QStringLiteral("sharedDirs"), sharedDirs);
    state.insert(QStringLiteral("sharedDirsRecursive"), QCborArray::fromStringList(thePrefs.sharedDirsRecursive()));
    state.insert(QStringLiteral("singleSharedDirs"), singleDirs);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, state));
}

// ---------------------------------------------------------------------------
// handleListFolders — the core's folders for a picker on another host
// ---------------------------------------------------------------------------

void IpcClientHandler::handleListFolders(const IpcMessage& msg)
{
    const QString path = msg.fieldString(0);
    const bool tree = msg.fieldBool(1);
    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    // off the core thread: a NAS folder can take a while (#84)
    diskPool().start([self, seqId, path, tree] {
        QCborArray rows;
        bool found = true;
        if (path.isEmpty()) {
            for (const FolderEntry& e : folderRoots())
                rows.append(QCborArray{e.label, e.path, e.hasSubfolders, e.server});
        } else if (!QFileInfo(path).isDir()) {
            found = false;
        } else if (tree) {
            for (const QString& p : folderTree(path))
                rows.append(QCborArray{QString(), p, false});
        } else {
            for (const FolderEntry& e : subfolders(path))
                rows.append(QCborArray{e.label, e.path, e.hasSubfolders});
        }
        postToMainThread([self, seqId, found, rows = std::move(rows)] {
            if (!self)
                return;
            if (!found) {
                self->sendMessage(IpcMessage::makeResult(seqId, false, QStringLiteral("Folder not found")));
                return;
            }
            IpcMessage resp = IpcMessage::makeResult(seqId, true, rows);
            resp.append(QDir::homePath());
            self->sendMessage(resp);
        });
    });
}

// ---------------------------------------------------------------------------
// handleCheckFolders — which shared/incoming folders are there, for a GUI anywhere
// ---------------------------------------------------------------------------

void IpcClientHandler::handleCheckFolders(const IpcMessage& msg)
{
    QStringList paths;
    for (const QCborValue& v : msg.fieldArray(0))
        paths.append(v.toString());
    const bool details = msg.fieldBool(1);
    // on a lost drive: known, and a stat may hang
    QSet<QString> lost;
    if (const auto* daemon = DaemonApp::instance(); daemon && daemon->driveWatch())
        for (const QString& p : std::as_const(paths))
            if (daemon->driveWatch()->isLost(p))
                lost.insert(p);
    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    // off the core thread: a sleeping disk takes seconds
    diskPool().start([self, seqId, paths, details, lost] {
        QCborArray states;
        for (const QString& p : paths) {
            FolderStatus s;
            if (lost.contains(p))
                s.state = PathState::Offline;
            else if (details)
                s = folderStatus(p);
            else if (s.state = pathState(p); s.state == PathState::Missing && volumeMissing(p))
                s.state = PathState::Offline;
            if (details)
                states.append(QCborArray{static_cast<int>(s.state), s.readable, s.writable, s.free.value_or(-1)});
            else
                states.append(static_cast<int>(s.state));
        }
        postToMainThread([self, seqId, states = std::move(states)] {
            if (self)
                self->sendMessage(IpcMessage::makeResult(seqId, true, states));
        });
    });
}

// ---------------------------------------------------------------------------
// handleScanShareFolders — file count and suspicious names, before folders are shared
// ---------------------------------------------------------------------------

void IpcClientHandler::handleScanShareFolders(const IpcMessage& msg)
{
    QStringList dirs;
    for (const QCborValue& v : msg.fieldArray(0))
        dirs.append(v.toString());
    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    diskPool().start([self, seqId, dirs, skipped = thePrefs.skippedShareExtensions(), configDir = thePrefs.configDir()] {
        const ShareScan scan = scanShareFolders(dirs, skipped, configDir);
        postToMainThread([self, seqId, scan] {
            if (!self)
                return;
            IpcMessage resp = IpcMessage::makeResult(seqId, true, scan.files);
            resp.append(static_cast<qint64>(scan.sensitive));
            resp.append(QCborArray::fromStringList(scan.listed));
            resp.append(scan.cut);
            self->sendMessage(resp);
        });
    });
}

// ---------------------------------------------------------------------------
// handleListenIpcAddress — where the IPC server listens; move it now
// ---------------------------------------------------------------------------

void IpcClientHandler::handleListenIpcAddress(const IpcMessage& msg)
{
    QString value = msg.fieldString(0).trimmed();
    if (value.startsWith(u'[') && value.endsWith(u']'))
        value = value.mid(1, value.size() - 2);
    auto* server = qobject_cast<IpcServer*>(parent());
    const int seqId = msg.seqId();
    const auto reply = [this, server, seqId](bool ok, const QString& error, bool notOwn) {
        QCborArray addrs;
        if (server)
            for (const QHostAddress& a : server->listenAddresses())   // dual stack reads "0.0.0.0"
                addrs.append(a == QHostAddress(QHostAddress::Any) ? QStringLiteral("*") : a.toString());
        IpcMessage resp = IpcMessage::makeResult(seqId, ok, error);
        resp.append(thePrefs.ipcListenAddress());
        resp.append(addrs);
        resp.append(notOwn);
        sendMessage(resp);
    };
    if (value.isEmpty() || !server) {
        reply(server != nullptr, QString(), false);
        return;
    }
    if (!m_isLocal) {
        reply(false, QStringLiteral("Only a GUI on the core's computer can change this"), false);
        return;
    }
    const auto apply = [server, value, reply](const QList<QHostAddress>& addrs) {
        QString error;
        if (!server->switchListen(addrs, &error)) {
            reply(false, error, false);
            return;
        }
        thePrefs.setIpcListenAddress(value);
        thePrefs.save();
        logInfo(QStringLiteral("IPC listen address now %1").arg(value));
        emit server->listenHostChanged(value);
        reply(true, QString(), false);
    };
    const QHostAddress addr(value);
    if (value == u'*' || !addr.isNull()) {
        if (!addr.isNull() && !addr.isLoopback() && addr != QHostAddress::AnyIPv4
            && addr != QHostAddress::AnyIPv6 && !OwnAddress::isOwn(addr)) {
            reply(false, QStringLiteral("%1 is no address of this computer").arg(value), true);
            return;
        }
        apply({Preferences::ipcBindAddressOf(value)});
        return;
    }
    // A name: its own addresses plus loopback, as at start. DNS off the core thread.
    const QPointer<IpcClientHandler> self(this);
    diskPool().start([self, value, apply, reply, temporary = thePrefs.ipcListenTemporaryIpv6()] {
        const auto own = OwnAddress::ownBindAddressesOf(value, temporary);
        postToMainThread([self, value, own, apply, reply] {
            if (!self)
                return;
            if (!own)
                reply(false, QStringLiteral("%1 did not resolve in time").arg(value), false);
            else if (own->isEmpty())
                reply(false, QStringLiteral("%1 is no address of this computer").arg(value), true);
            else
                apply(QList{QHostAddress(QHostAddress::LocalHost)} + *own);
        });
    });
}

// ---------------------------------------------------------------------------
// handleBrowseDirectory — one directory's files with their share state
// ---------------------------------------------------------------------------

void IpcClientHandler::handleBrowseDirectory(const IpcMessage& msg)
{
    const QString dirPath = msg.fieldString(0);

    if (!theApp.sharedFileList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Shared files unavailable")));
        return;
    }
    if (dirPath.isEmpty()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Directory not found")));
        return;
    }

    // The folder and the file heads are read off the core thread: a folder on a NAS
    // held up every client while it answered (#84).
    struct Row {
        QString name;
        QString path;
        qint64 size = 0;
        ContainerCheck check;
    };
    const QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    diskPool().start([self, seqId, dirPath] {
        std::optional<QList<Row>> rows;   // none: no such folder
        if (const QDir dir(dirPath); dir.exists()) {
            rows.emplace();
            for (const QFileInfo& fi : dir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot)) {
                const QString name = fi.fileName();
                if (fi.size() == 0
                    || name.endsWith(QStringLiteral(".part"), Qt::CaseInsensitive)
                    || name.endsWith(QStringLiteral(".part.met"), Qt::CaseInsensitive)
                    || name.endsWith(Preferences::kUsenetPartSuffix, Qt::CaseInsensitive)
                    || name.endsWith(Preferences::kCompletingSuffix, Qt::CaseInsensitive))
                    continue;
                // The fake-file mark. Read here and now rather than from the background
                // sweep: a browsed row may not be shared at all, so there is often no
                // KnownFile to ask, and one directory is bounded.
                const QString path = fi.absoluteFilePath();
                rows->append({name, path, fi.size(), checkFile(path, name)});
            }
        }
        postToMainThread([self, seqId, dirPath, rows = std::move(rows)] {
            if (!self)
                return;
            if (!rows || !theApp.sharedFileList) {
                self->sendMessage(IpcMessage::makeError(seqId, 404, QStringLiteral("Directory not found")));
                return;
            }

            // A directory eMule uses for its own storage can hold no shared file at all, so
            // every row in it is unshared and locked (MFC's CBS_UNCHECKEDDISABLED). The
            // Usenet scratch tree is the same case: SharedFileList refuses it outright, so
            // offering a checkbox there would be a control that silently does nothing.
            const bool dirShareable = thePrefs.isShareableDirectory(dirPath)
                                      && !thePrefs.isUsenetTempPath(dirPath);

            // One pass over the share, not one per file: the browsed directory can hold
            // thousands of entries and forEachFile() holds the map lock for its duration.
            QHash<QString, QString> hashByPath;
            QHash<QString, uint32> categoryByPath;
            theApp.sharedFileList->forEachFile([&](KnownFile* f) {
                if (!f->filePath().isEmpty()) {
                    hashByPath.insert(f->filePath().toLower(), md4str(f->fileHash()));
                    if (f->category() != 0)
                        categoryByPath.insert(f->filePath().toLower(), f->category());
                }
            });

            const SharedFileList::ShareRules rules = theApp.sharedFileList->shareRules();

            QCborArray files;
            for (const Row& row : *rows) {
                const bool isShared = theApp.sharedFileList->shouldBeShared(rules, dirPath, row.path, false);
                // Forced on for the incoming directory, forced off where sharing is impossible.
                const bool forcedOn = theApp.sharedFileList->shouldBeShared(rules, dirPath, row.path, true);
                const bool canToggle = !forcedOn && dirShareable;

                // Only known once the file has been hashed and shared; the GUI uses it to line
                // a browsed row up with the shared-files list.
                const QString hash = hashByPath.value(row.path.toLower());

                QCborMap file{
                    {QStringLiteral("name"),      row.name},
                    {QStringLiteral("path"),      row.path},
                    {QStringLiteral("size"),      row.size},
                    {QStringLiteral("shared"),    isShared},
                    {QStringLiteral("canToggle"), canToggle},
                    {QStringLiteral("hash"),      hash},
                    {QStringLiteral("containerSuspect"),  row.check.isSuspect()},
                    {QStringLiteral("containerMislabelled"), row.check.isMislabelled()},
                    {QStringLiteral("containerExpected"), row.check.expected},
                    {QStringLiteral("containerActual"),   row.check.actual},
                };
                insertSharedFileOrigin(file, row.path, QByteArray::fromHex(hash.toLatin1()));
                if (const uint32 category = categoryByPath.value(row.path.toLower()))
                    file.insert(QStringLiteral("category"), static_cast<qint64>(category));
                files.append(file);
            }
            self->sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(files)));
        });
    });
}

// ---------------------------------------------------------------------------
// handleSetDownloadCategory — assign a download to a category
// ---------------------------------------------------------------------------

void IpcClientHandler::handleSetDownloadCategory(const IpcMessage& msg)
{
    sendStatus(msg, ops::setDownloadCategory(msg.fieldString(0),
                                             static_cast<uint32>(msg.fieldInt(1))));
}

// ---------------------------------------------------------------------------
// handleGetDownloadDetails — return extended download info
// ---------------------------------------------------------------------------

namespace {

/// Merge a file's cached Kad notes-search results (filenames + comments) into the
/// File Names (name→count) and Comments aggregates shared by the detail handlers.
/// The "count" for a name is the number of distinct note publishers reporting it.
void mergeKadNotes(const KnownFile& file,
                   std::unordered_map<QString, int>& nameCounts,
                   QCborArray& comments)
{
    for (const auto& [publisherId, info] : file.kadNotes()) {
        if (!info.fileName.isEmpty())
            nameCounts[info.fileName]++;
        if (!info.comment.isEmpty() || info.rating > 0)
            comments.append(QCborMap{
                {QLatin1StringView("userName"), QStringLiteral("Kad")},
                {QLatin1StringView("rating"), info.rating},
                {QLatin1StringView("comment"), info.comment}});
    }
}

/// Comments aggregate for a file whose only note source is the Kad notes cache
/// on AbstractFile — a search result, which has no local sources and no .met
/// record to merge in. The search detail sheet has no File Names page, so unlike
/// mergeKadNotes() this collects comments only.
/// @p source: who the notes came from, shown as their user name (an ed3k row's are ed3k NOTE records)
QCborArray searchKadComments(const AbstractFile& file, const QString& source = QStringLiteral("Kad"))
{
    QCborArray comments;
    for (const auto& [publisherId, note] : file.kadNotesCache()) {
        if (note.comment.isEmpty() && note.rating == 0)
            continue;
        comments.append(QCborMap{
            {QLatin1StringView("userName"), note.name.isEmpty() ? source : note.name},
            {QLatin1StringView("rating"), note.rating},
            {QLatin1StringView("comment"), note.comment}});
    }
    return comments;
}

} // namespace

void IpcClientHandler::handleGetDownloadDetails(const IpcMessage& msg)
{
    const QString hash = msg.fieldString(0);
    // an ed3k download (its root, 64 hex): the General page's fields
    if (hash.size() == 64) {
        Ed3kDownloadsBridge::detailsOf(hash, msg.fieldCount() > 1 && msg.fieldBool(1), this,
            [this, seqId = msg.seqId()](const std::optional<QCborMap>& details) {
                if (details)
                    sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(*details)));
                else
                    sendMessage(IpcMessage::makeError(seqId, 404, QStringLiteral("Download not found")));
            });
        return;
    }
    if (!theApp.downloadQueue) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Download queue unavailable")));
        return;
    }

    uint8 hashBuf[16]{};
    if (!hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    auto* pf = theApp.downloadQueue->fileByID(hashBuf);
    if (!pf) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Download not found")));
        return;
    }
    // Field 1: the General page's live refresh, which needs no names, comments, link or tags
    const bool generalOnly = msg.fieldCount() > 1 && msg.fieldBool(1);

    // The archive preview reads the .part: a range counts as there as soon as it is
    // buffered, so what is buffered goes to disk first.
    if (const QString type = pf->fileType();
        !generalOnly
        && (type.compare(QLatin1StringView("Arc"), Qt::CaseInsensitive) == 0
            || type.compare(QLatin1StringView("Iso"), Qt::CaseInsensitive) == 0))
        pf->flushBufferAsync();   // was: flushBuffer(), inline; archiveGaps leave out what is still buffered

    QCborMap details = toCbor(*pf);
    // Add extended fields
    const QString path = pf->filePath().isEmpty() ? pf->fullName() : pf->filePath();
    details.insert(QLatin1StringView("filePath"), path);
    details.insert(QLatin1StringView("fullName"), pf->fullName());
    // The bytes themselves, for the archive preview: fullName() is the .part.met
    details.insert(QLatin1StringView("dataPath"),
        pf->filePath().isEmpty() ? pf->partDataPath() : pf->filePath());
    details.insert(QLatin1StringView("a4afSourceCount"), static_cast<qint64>(pf->a4afSourceCount()));
    // The rest of MFC's General page (FileDetailDialogInfo.cpp:132-320)
    // sizeOnDisk: added off the core thread below, a stat can wait for a sleeping disk
    const QString dataPath = pf->filePath().isEmpty() ? pf->partDataPath() : pf->filePath();
    details.insert(QLatin1StringView("partCount"),          static_cast<qint64>(pf->partCount()));
    details.insert(QLatin1StringView("availablePartCount"), static_cast<qint64>(pf->availablePartCount()));
    details.insert(QLatin1StringView("md4HashsetAvailable"),  pf->fileIdentifier().hasExpectedMD4HashCount());
    details.insert(QLatin1StringView("aichHashsetAvailable"), pf->fileIdentifier().hasExpectedAICHHashCount());
    details.insert(QLatin1StringView("validSourceCount"),   static_cast<qint64>(pf->validSourcesCount()));
    details.insert(QLatin1StringView("nnpSourceCount"),     static_cast<qint64>(pf->nnpSourceCount()));
    details.insert(QLatin1StringView("compressionGain"),    static_cast<qint64>(pf->compressionGain()));
    details.insert(QLatin1StringView("corruptionLoss"),     static_cast<qint64>(pf->corruptionLoss()));
    details.insert(QLatin1StringView("recoveredParts"),     static_cast<qint64>(pf->ichPartsSaved()));
    details.insert(QLatin1StringView("dlActiveTime"),       static_cast<qint64>(pf->dlActiveTime()));
    details.insert(QLatin1StringView("containerVerdict"),
        static_cast<int>(pf->requestContainerCheck().verdict));
    details.insert(QLatin1StringView("isComplete"),
        pf->status() == PartFileStatus::Complete);
    Ed3kBridge::appendDownloadInfo(details, QByteArray(reinterpret_cast<const char*>(pf->fileHash()), 16));
    if (pf->aichRecoveryHashSet().hasValidMasterHash())
        details.insert(QLatin1StringView("aichHash"),
            pf->aichRecoveryHashSet().getMasterHash().getString());
    if (generalOnly) {
        offCoreThread(this, [dataPath] { return diskFileSize(dataPath); },
            [seqId = msg.seqId(), details](IpcClientHandler& self, uint64 onDisk) {
                QCborMap reply = details;
                reply.insert(QLatin1StringView("sizeOnDisk"), static_cast<qint64>(onDisk));
                self.sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(reply)));
            });
        return;
    }

    // The archive preview: the exact missing ranges (the bar's "gaps" are merged past
    // a cap), and whether "Create preview file" has anything to work with
    // (MFC ArchivePreviewDlg.cpp:1003-1005).
    {
        QCborArray exact;
        for (const Gap& gap : pf->missingOnDisk()) {
            exact.append(static_cast<qint64>(gap.start));
            exact.append(static_cast<qint64>(gap.end));
        }
        details.insert(QLatin1StringView("archiveGaps"), exact);
        details.insert(QLatin1StringView("canRecoverArchive"),
            pf->status() != PartFileStatus::Complete && pf->status() != PartFileStatus::Completing
                && pf->completedSize() > 0 && !pf->isRecoveringArchive());
    }
    // What ops::renameDownload accepts (MFC CFileDetailDialogName::CanRenameFile)
    details.insert(QLatin1StringView("canRename"),
        pf->status() != PartFileStatus::Complete && pf->status() != PartFileStatus::Completing);

    // Source names: unique filenames with count, from live sources...
    std::unordered_map<QString, int> nameMap;
    for (const auto& [name, count] : pf->sourceNameCounts(false))
        nameMap[name] = count;

    // Comments: from live sources...
    QCborArray comments;
    for (const auto* client : pf->srcList()) {
        if (!client->fileComment().isEmpty() || client->fileRating() > 0)
            comments.append(QCborMap{
                {QLatin1StringView("userName"), client->userName()},
                {QLatin1StringView("rating"), client->fileRating()},
                {QLatin1StringView("comment"), client->fileComment()}});
    }

    // ...augmented with cached Kad notes (filenames + comments by file hash).
    mergeKadNotes(*pf, nameMap, comments);

    QCborArray sourceNames;
    for (const auto& [name, count] : nameMap)
        sourceNames.append(QCborMap{
            {QLatin1StringView("name"), name},
            {QLatin1StringView("count"), count}});
    details.insert(QLatin1StringView("sourceNames"), sourceNames);
    details.insert(QLatin1StringView("comments"), comments);
    details.insert(QLatin1StringView("notesSearchRunning"), pf->isKadCommentSearchRunning());
    details.insert(QLatin1StringView("kadConnected"), kadIsConnected());

    // The user's own comment/rating, and whether posting one is allowed. MFC's gate is
    // "is it in the shared list" — it greys its comment page out for anything else,
    // because a comment on an unshared file is published nowhere
    // (srchybrid/CommentDialog.cpp:117-121). Looked up through the shared list rather
    // than through `pf` because the lazy getters are non-const.
    auto* ownFile = theApp.sharedFileList ? theApp.sharedFileList->getFileByID(hashBuf) : nullptr;
    details.insert(QLatin1StringView("canComment"), ownFile != nullptr);
    details.insert(QLatin1StringView("myComment"),
                   ownFile ? ownFile->getFileComment() : QString{});
    details.insert(QLatin1StringView("myRating"),
                   static_cast<qint64>(ownFile ? ownFile->getFileRating() : 0u));

    // Plain ED2K link. Flag combinations are served on demand by GetEd2kLink, which
    // can express e.g. "hashset + hostname" — picking between pre-generated variants
    // could not.
    details.insert(QLatin1StringView("ed2kLink"),          pf->getED2kLink(false, false, false));

    // Media metadata
    details.insert(QLatin1StringView("mediaArtist"),  pf->getStrTagValue(FT_MEDIA_ARTIST));
    details.insert(QLatin1StringView("mediaAlbum"),   pf->getStrTagValue(FT_MEDIA_ALBUM));
    details.insert(QLatin1StringView("mediaTitle"),   pf->getStrTagValue(FT_MEDIA_TITLE));
    details.insert(QLatin1StringView("mediaLength"),  static_cast<qint64>(pf->getIntTagValue(FT_MEDIA_LENGTH)));
    details.insert(QLatin1StringView("mediaBitrate"), static_cast<qint64>(pf->getIntTagValue(FT_MEDIA_BITRATE)));
    details.insert(QLatin1StringView("mediaCodec"),   pf->getStrTagValue(FT_MEDIA_CODEC));

    // All file tags for metadata tab
    QCborArray tagArr;
    for (const auto& tag : pf->tags()) {
        QCborMap t;
        if (tag.nameId())
            t.insert(QLatin1StringView("nameId"), tag.nameId());
        if (tag.hasName())
            t.insert(QLatin1StringView("name"), QString::fromLatin1(tag.name()));
        t.insert(QLatin1StringView("type"), tag.type());
        if (tag.isStr())
            t.insert(QLatin1StringView("strValue"), tag.strValue());
        else if (tag.isInt())
            t.insert(QLatin1StringView("intValue"), static_cast<qint64>(tag.int64Value()));
        else if (tag.isFloat())
            t.insert(QLatin1StringView("floatValue"), static_cast<double>(tag.floatValue()));
        else if (tag.isHash())
            t.insert(QLatin1StringView("hashValue"), encodeBase16({tag.hashValue(), 16}));
        tagArr.append(t);
    }
    details.insert(QLatin1StringView("tags"), tagArr);

    // Media Info from the .part itself once its head is on disk (MFC FileInfoDialog.cpp:801,
    // 16 KiB): the bytes sit at their file offsets, so the readers work on it. Off the core
    // thread, the .part may live on a slow disk (#235).
    const bool readMedia = pf->status() == PartFileStatus::Complete ? isPlayableMedia(pf->fileName())
                                                                    : pf->isCompleteBDSafe(0, 16 * 1024 - 1);
    sendWithMediaInfo(msg.seqId(), details, dataPath, static_cast<uint64>(pf->fileSize()), readMedia);
}

// ---------------------------------------------------------------------------
// handlePreviewDownload — deprecated, preview is now handled GUI-side via HTTP streaming
// ---------------------------------------------------------------------------

void IpcClientHandler::handlePreviewDownload(const IpcMessage& msg)
{
    sendMessage(IpcMessage::makeError(msg.seqId(), 410,
        QStringLiteral("Preview is handled GUI-side via HTTP streaming")));
}

// ---------------------------------------------------------------------------
// handleRequestClientSharedFiles — ask a client for its shared file list
// ---------------------------------------------------------------------------

void IpcClientHandler::handleRequestClientSharedFiles(const IpcMessage& msg)
{
    const QString hash = msg.fieldString(0);
    if (!theApp.clientList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Client list unavailable")));
        return;
    }

    UpDownClient* client = nullptr;
    uint8 hashBuf[16]{};
    if (hexToHash(hash, hashBuf)) {
        client = theApp.clientList->findByUserHash(hashBuf);
        // An offline friend has no client yet; dial one from its stored address (MFC
        // FriendListCtrl.cpp:206-215).
        if (!client && theApp.friendList) {
            if (Friend* f = theApp.friendList->searchFriend(hashBuf))
                client = f->ensureLinkedClient();
        }
    } else {
        // A friend added by IP: the hello of this dial teaches its hash, then the list is asked
        bool bad = !hash.isEmpty();
        Friend* f = bad ? nullptr : friendOf({}, msg.fieldString(1), int(msg.fieldInt(2)), &bad);
        if (bad) {
            logStatusWarning(QStringLiteral("Cannot view shared files: the client has no valid user hash"));
            sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash or address")));
            return;
        }
        if (f)
            client = f->ensureLinkedClient();
    }
    if (!client) {
        logStatusWarning(QStringLiteral("Cannot view shared files: client %1 not found")
                             .arg(hash.isEmpty() ? msg.fieldString(1) : hash));
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Client not found")));
        return;
    }
    // Refusals and failures are logged to the status channel by the client itself.
    client->requestSharedFileList();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleRequestSearchPreview — preview frames of a browsed peer's file
// (MFC SearchListCtrl.cpp:825-840)
// ---------------------------------------------------------------------------

void IpcClientHandler::handleRequestSearchPreview(const IpcMessage& msg)
{
    const auto searchID = static_cast<uint32>(msg.fieldInt(0));
    const QString hash = msg.fieldString(1);
    if (!theApp.searchList || !theApp.clientList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Search list unavailable")));
        return;
    }

    uint8 hashBuf[16]{};
    if (!hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    // Field 2: the row itself, from a restored tab (see searchFileForRow).
    SearchFile* file = searchFileForRow(hashBuf, searchID, msg.field(2));
    if (!file || !file->isPreviewPossible()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("No preview for this file")));
        return;
    }

    // The peer whose list this tab shows, if it is still known. Not for a restored
    // tab: 0 is every client that was never browsed.
    UpDownClient* client = nullptr;
    if (searchID != 0) {
        theApp.clientList->forEachClient([&](UpDownClient* c) {
            if (!client && c->searchID() == searchID)
                client = c;
        });
    }
    if (!client && !file->clients().empty()) {
        // Gone since: a new client from the address the result recorded.
        const SearchFile::SClient& src = file->clients().front();
        const uint32 ipHost = qFromBigEndian(src.ip);
        client = theApp.clientList->findByConnIP(src.ip, src.port);
        if (!client) {
            client = new UpDownClient(src.port, ipHost, 0, 0, nullptr);
            client->setConnectAddress(Address::fromHostOrder(ipHost));
            theApp.clientList->addClient(client);
        }
    }
    if (!client) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Client not found")));
        return;
    }

    if (!client->sendPreviewRequest(*file)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 409, QStringLiteral("Preview request not sent")));
        return;
    }
    logStatusInfo(QStringLiteral("Preview requested from %1 - please wait").arg(client->userName()));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// handleGetClientDetails — extended client info for the detail dialog
// ---------------------------------------------------------------------------

void IpcClientHandler::handleGetClientDetails(const IpcMessage& msg)
{
    const QString hash = msg.fieldString(0);
    // an ed3k upload queue row (Ed3kUploadsBridge key), not an eD2K client
    if (Ed3kUploadsBridge::isDetailsKey(hash)) {
        auto d = Ed3kUploadsBridge::details(hash);
        if (!d) {
            sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Client not found")));
            return;
        }
        // the same peer over eD2K (compat mode: derived user hash, §14.2)
        uint8 derived[16]{};
        if (theApp.clientList && hexToHash(d->value(QStringLiteral("ed2kUserHash")).toString(), derived))
            if (auto* c = theApp.clientList->findByUserHash(derived))
                d->insert(QStringLiteral("ed2kClient"), toCborDetailed(*c, theApp));
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(*d)));
        return;
    }
    if (!theApp.clientList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Client list unavailable")));
        return;
    }

    const bool byRow = hash.startsWith(kClientRowKeyPrefix);
    uint8 hashBuf[16]{};
    if (!byRow && !hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    // the all-zero hash fits every client without a hello: none of them is meant (#370)
    auto* client = byRow ? theApp.clientList->findByRowId(QStringView(hash).mid(kClientRowKeyPrefix.size()).toULongLong())
                 : isnulmd4(hashBuf) ? nullptr
                                     : theApp.clientList->findByUserHash(hashBuf);
    if (!client) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Client not found")));
        return;
    }

    QCborMap details = toCborDetailed(*client, theApp);
    // echoed: the dialog keeps its subject when the hello comes while it is open
    if (byRow)
        details.insert(QStringLiteral("detailsKey"), hash);
    // the same peer in the ed3k upload queue (its eD2K hash derived from the node ID)
    if (!isnulmd4(client->userHash()))
        if (auto ed3k = Ed3kUploadsBridge::detailsByEd2kHash(
                QByteArray(reinterpret_cast<const char*>(client->userHash()), 16)))
            details.insert(QStringLiteral("ed3kClient"), *ed3k);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(details)));
}

void IpcClientHandler::handleGetSharedFileDetails(const IpcMessage& msg)
{
    const QString hash = msg.fieldString(0);
    if (!theApp.sharedFileList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Shared file list unavailable")));
        return;
    }

    uint8 hashBuf[16]{};
    if (!hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    KnownFile* kf = theApp.sharedFileList->getFileByID(hashBuf);
    // The Shared Files list also shows downloads that have no complete part yet,
    // and those are not in the shared list.
    if (!kf && theApp.downloadQueue)
        kf = theApp.downloadQueue->fileByID(hashBuf);
    if (!kf) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Shared file not found")));
        return;
    }

    QCborMap details;
    // Basic info
    details.insert(QLatin1StringView("hash"), md4str(kf->fileHash()));
    details.insert(QLatin1StringView("fileName"), kf->fileName());
    details.insert(QLatin1StringView("fileSize"), static_cast<qint64>(kf->fileSize()));
    details.insert(QLatin1StringView("fileType"), kf->fileType());
    details.insert(QLatin1StringView("filePath"), kf->filePath());
    if (kf->isPartFile()) {
        // A download shown among the shared files: its .part, and what of it is missing.
        // Flushed first, as in handleGetDownloadDetails.
        auto* pf = static_cast<PartFile*>(kf);
        if (const QString type = pf->fileType();
            type.compare(QLatin1StringView("Arc"), Qt::CaseInsensitive) == 0
            || type.compare(QLatin1StringView("Iso"), Qt::CaseInsensitive) == 0)
            pf->flushBufferAsync();   // was: flushBuffer(), inline
        details.insert(QLatin1StringView("dataPath"), pf->partDataPath());
        QCborArray exact;
        for (const Gap& gap : pf->missingOnDisk()) {   // buffered bytes read as zeros
            exact.append(static_cast<qint64>(gap.start));
            exact.append(static_cast<qint64>(gap.end));
        }
        details.insert(QLatin1StringView("archiveGaps"), exact);
    } else {
        details.insert(QLatin1StringView("dataPath"), kf->filePath());
        Ed3kBridge::appendSharedInfo(details, QByteArray(reinterpret_cast<const char*>(kf->fileHash()), 16));
        if (kf->isEd3kOnly()) {   // no eD2K hash; its root known with ed3k off too
            details.insert(QLatin1StringView("ed3kOnly"), true);
            details.insert(QLatin1StringView("ed3kRoot"), QString::fromLatin1(kf->ed3kOnlyRoot().toHex()));
        }
    }
    details.insert(QLatin1StringView("path"), QFileInfo(kf->filePath()).absolutePath());

    // Statistics (session + all-time)
    details.insert(QLatin1StringView("requests"), static_cast<qint64>(kf->statistic.requests()));
    details.insert(QLatin1StringView("acceptedUploads"), static_cast<qint64>(kf->statistic.accepts()));
    details.insert(QLatin1StringView("transferred"), static_cast<qint64>(kf->statistic.transferred()));
    details.insert(QLatin1StringView("allTimeRequests"), static_cast<qint64>(kf->statistic.allTimeRequests()));
    details.insert(QLatin1StringView("allTimeAccepted"), static_cast<qint64>(kf->statistic.allTimeAccepts()));
    details.insert(QLatin1StringView("allTimeTransferred"), static_cast<qint64>(kf->statistic.allTimeTransferred()));
    details.insert(QLatin1StringView("completeSources"), static_cast<qint64>(kf->completeSourcesCount()));

    // Plain ED2K link — flag combinations come from GetEd2kLink on demand.
    details.insert(QLatin1StringView("ed2kLink"),          kf->getED2kLink(false, false, false));

    // Media metadata
    details.insert(QLatin1StringView("mediaArtist"),  kf->getStrTagValue(FT_MEDIA_ARTIST));
    details.insert(QLatin1StringView("mediaAlbum"),   kf->getStrTagValue(FT_MEDIA_ALBUM));
    details.insert(QLatin1StringView("mediaTitle"),   kf->getStrTagValue(FT_MEDIA_TITLE));
    details.insert(QLatin1StringView("mediaLength"),  static_cast<qint64>(kf->getIntTagValue(FT_MEDIA_LENGTH)));
    details.insert(QLatin1StringView("mediaBitrate"), static_cast<qint64>(kf->getIntTagValue(FT_MEDIA_BITRATE)));
    details.insert(QLatin1StringView("mediaCodec"),   kf->getStrTagValue(FT_MEDIA_CODEC));

    // All file tags for Metadata tab
    QCborArray tagArr;
    for (const auto& tag : kf->tags()) {
        QCborMap t;
        if (tag.nameId())
            t.insert(QLatin1StringView("nameId"), tag.nameId());
        if (tag.hasName())
            t.insert(QLatin1StringView("name"), QString::fromLatin1(tag.name()));
        t.insert(QLatin1StringView("type"), tag.type());
        if (tag.isStr())
            t.insert(QLatin1StringView("strValue"), tag.strValue());
        else if (tag.isInt())
            t.insert(QLatin1StringView("intValue"), static_cast<qint64>(tag.int64Value()));
        else if (tag.isFloat())
            t.insert(QLatin1StringView("floatValue"), static_cast<double>(tag.floatValue()));
        else if (tag.isHash())
            t.insert(QLatin1StringView("hashValue"), encodeBase16({tag.hashValue(), 16}));
        tagArr.append(t);
    }
    details.insert(QLatin1StringView("tags"), tagArr);

    // Completed/shared files have no live download sources, so File Names and
    // Comments come entirely from cached Kad notes-search results (if any).
    std::unordered_map<QString, int> nameMap;
    QCborArray comments;
    mergeKadNotes(*kf, nameMap, comments);

    QCborArray sourceNames;
    for (const auto& [name, count] : nameMap)
        sourceNames.append(QCborMap{
            {QLatin1StringView("name"), name},
            {QLatin1StringView("count"), count}});
    details.insert(QLatin1StringView("sourceNames"), sourceNames);
    details.insert(QLatin1StringView("comments"), comments);
    details.insert(QLatin1StringView("notesSearchRunning"), kf->isKadCommentSearchRunning());
    details.insert(QLatin1StringView("kadConnected"), kadIsConnected());

    // Reached through the shared list, so MFC's "is it shared" gate is satisfied by
    // construction — see handleGetDownloadDetails for what the flag means.
    details.insert(QLatin1StringView("canComment"), true);
    details.insert(QLatin1StringView("myComment"), kf->getFileComment());
    details.insert(QLatin1StringView("myRating"), static_cast<qint64>(kf->getFileRating()));

    // Tracks, languages and subtitles are in no tag: from the file, off the core thread
    if (!kf->isPartFile() && isPlayableMedia(kf->fileName()))
        sendWithMediaInfo(msg.seqId(), details, kf->filePath(), static_cast<uint64>(kf->fileSize()), true);
    else
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(details)));
}

// ---------------------------------------------------------------------------
// handleGetSearchResultDetails — comments + metadata for one search hit
// ---------------------------------------------------------------------------

void IpcClientHandler::handleGetSearchResultDetails(const IpcMessage& msg)
{
    const auto searchID = static_cast<uint32>(msg.fieldInt(0));
    const QString hash = msg.fieldString(1);

    if (!theApp.searchList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Search list unavailable")));
        return;
    }

    uint8 hashBuf[16]{};
    if (!hexToHash(hash, hashBuf)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }
    // Scoped to the tab: the same hash can appear in several searches, and the
    // lookup skips grouped child results, exactly as MarkSearchSpam does.
    // Field 2: the row itself, from a restored tab (see searchFileForRow).
    auto* sf = searchFileForRow(hashBuf, searchID, msg.field(2));
    if (!sf) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("Search result not found")));
        return;
    }

    // Same key names as GetSharedFileDetails, so the dialog and the shared
    // Kad-notes wiring need no special-casing for search results.
    QCborMap details;
    // an ed3k row: its hash is half its root, no MD4 (the `ed2k` alias its publisher named is)
    const bool ed3k = sf->isEd3kResult();
    details.insert(QLatin1StringView("hash"),     md4str(sf->fileHash()));
    details.insert(QLatin1StringView("fileName"), sf->fileName());
    details.insert(QLatin1StringView("fileSize"), static_cast<qint64>(sf->fileSize()));
    details.insert(QLatin1StringView("fileType"), sf->fileType());
    if (!ed3k)
        details.insert(QLatin1StringView("ed2kLink"), sf->getED2kLink(false, false, false));
    else if (sf->ed3kEd2k().size() == 16)
        details.insert(QLatin1StringView("ed2kLink"),
                       ed2kFileLink(sf->fileName(), static_cast<uint64>(sf->fileSize()),
                                    QString::fromLatin1(sf->ed3kEd2k().toHex())));
    details.insert(QLatin1StringView("searchID"), static_cast<qint64>(searchID));
    details.insert(QLatin1StringView("isSpam"),   sf->isConsideredSpam());

    // Drives the "(Kad search in progress...)" state of the Search Kad button. An ed3k
    // row's notes are searched on ed3k Kad (NOTE records, Protocol.md §10.7).
    details.insert(QLatin1StringView("notesSearchRunning"), sf->isKadCommentSearchRunning());
    details.insert(QLatin1StringView("kadConnected"),
                   ed3k ? (theApp.ed3kConnected && theApp.ed3kConnected()) : kadIsConnected());

    QCborArray tagArr;
    for (const auto& tag : sf->tags()) {
        QCborMap t;
        if (tag.nameId())
            t.insert(QLatin1StringView("nameId"), tag.nameId());
        if (tag.hasName())
            t.insert(QLatin1StringView("name"), QString::fromLatin1(tag.name()));
        t.insert(QLatin1StringView("type"), tag.type());
        if (tag.isStr())
            t.insert(QLatin1StringView("strValue"), tag.strValue());
        else if (tag.isInt())
            t.insert(QLatin1StringView("intValue"), static_cast<qint64>(tag.int64Value()));
        else if (tag.isFloat())
            t.insert(QLatin1StringView("floatValue"), static_cast<double>(tag.floatValue()));
        else if (tag.isHash())
            t.insert(QLatin1StringView("hashValue"), encodeBase16({tag.hashValue(), 16}));
        tagArr.append(t);
    }
    // ed3k: what the keyword record names besides length and bitrate (FileInfo, §5.4)
    if (ed3k) {
        const auto hexTag = [&tagArr](const QString& name, const QByteArray& bytes) {
            if (!bytes.isEmpty())
                tagArr.append(QCborMap{{QLatin1StringView("name"), name},
                                       {QLatin1StringView("type"), TAGTYPE_STRING},
                                       {QLatin1StringView("strValue"), QString::fromLatin1(bytes.toHex())}});
        };
        hexTag(QStringLiteral("ed3k root"), sf->ed3kRoot());
        hexTag(QStringLiteral("ed2k"), sf->ed3kEd2k());
        hexTag(QStringLiteral("ed3k publisher"), sf->ed3kPublisher());
        // a folder (a set's manifest): the dialog's Files tab
        if (sf->ed3kSetFiles() > 0) {
            details.insert(QLatin1StringView("ed3kRoot"), QString::fromLatin1(sf->ed3kRoot().toHex()));
            details.insert(QLatin1StringView("ed3kSetFiles"), static_cast<qint64>(sf->ed3kSetFiles()));
        }
    }
    details.insert(QLatin1StringView("tags"), tagArr);
    details.insert(QLatin1StringView("comments"),
                   ed3k ? searchKadComments(*sf, QStringLiteral("ed3k")) : searchKadComments(*sf));

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(details)));
}

void IpcClientHandler::sendWithMediaInfo(int seqId, const QCborMap& details, const QString& path, uint64 size, bool readMedia)
{
    offCoreThread(this,
        [path, size, readMedia] {
            std::optional<MediaInfo> mi;
            if (readMedia) {
                mi.emplace();
                if (!extractMediaInfo(path, *mi))
                    mi.reset();
                else
                    mi->fileSize = size;   // the .part on disk may be shorter
            }
            return std::pair(static_cast<qint64>(diskFileSize(path)), mi);
        },
        [seqId, details](IpcClientHandler& self, const std::pair<qint64, std::optional<MediaInfo>>& read) {
            QCborMap reply = details;
            reply.insert(QLatin1StringView("sizeOnDisk"), read.first);
            if (read.second)
                insertMediaInfoFields(reply, *read.second);
            self.sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(reply)));
        });
}

// --- Private preference helpers (split to avoid MSVC C1061 nesting limit) ---

bool IpcClientHandler::applyPreferenceA(const QString& key, const QCborValue& val)
{
    // General
    if (key == QStringLiteral("nick"))
        thePrefs.setNick(val.toString());
    else if (key == QStringLiteral("port"))
        thePrefs.setPort(static_cast<uint16>(val.toInteger()));
    else if (key == QStringLiteral("udpPort"))
        thePrefs.setUdpPort(static_cast<uint16>(val.toInteger()));
    else if (key == QStringLiteral("randomizePortsAtStart"))
        thePrefs.setRandomizePortsAtStart(val.toBool());
    else if (key == QStringLiteral("connectionChecker"))
        thePrefs.setConnectionChecker(val.toBool());   // CoreSession's tick picks it up
    else if (key == QStringLiteral("connectionCheckerUrl"))
        thePrefs.setConnectionCheckerUrl(val.toString());
    else if (key == QStringLiteral("randomPortMin"))
        thePrefs.setRandomPortMin(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 0, 65535)));
    else if (key == QStringLiteral("randomPortMax"))
        thePrefs.setRandomPortMax(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 0, 65535)));
    else if (key == QStringLiteral("bindAddress"))
        // Reopened once all keys are in: applyPreferenceChanges()
        thePrefs.setBindAddress(val.toString().trimmed());
    else if (key == QStringLiteral("maxUpload"))
        thePrefs.setMaxUpload(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("maxDownload"))
        thePrefs.setMaxDownload(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("altSpeed"))
        thePrefs.setAltSpeed(val.toBool());
    else if (key == QStringLiteral("altSpeedUp"))
        thePrefs.setAltSpeedUp(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("altSpeedDown"))
        thePrefs.setAltSpeedDown(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("globalLimitUsenet"))
        thePrefs.setGlobalLimitUsenet(val.toBool());
    else if (key == QStringLiteral("globalLimitBt"))
        thePrefs.setGlobalLimitBt(val.toBool());
    else if (key == QStringLiteral("globalLimitHoster"))
        thePrefs.setGlobalLimitHoster(val.toBool());
    else if (key == QStringLiteral("maxGraphDownloadRate"))
        thePrefs.setMaxGraphDownloadRate(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("maxGraphUploadRate"))
        thePrefs.setMaxGraphUploadRate(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("maxConnections"))
        thePrefs.setMaxConnections(static_cast<uint16>(val.toInteger()));
    else if (key == QStringLiteral("maxSourcesPerFile"))
        thePrefs.setMaxSourcesPerFile(static_cast<uint16>(val.toInteger()));
    else if (key == QStringLiteral("autoConnect"))
        thePrefs.setAutoConnect(val.toBool());
    else if (key == QStringLiteral("reconnect"))
        thePrefs.setReconnect(val.toBool());
    else if (key == QStringLiteral("showOverhead"))
        thePrefs.setShowOverhead(val.toBool());
    else if (key == QStringLiteral("networkED2K"))
        thePrefs.setNetworkED2K(val.toBool());
    else if (key == QStringLiteral("disableEd2k"))
        thePrefs.setDisableEd2k(val.toBool());
    else if (key == QStringLiteral("kadEnabled"))
        thePrefs.setKadEnabled(val.toBool());
    else if (key == QStringLiteral("schedulerEnabled"))
        thePrefs.setSchedulerEnabled(val.toBool());
    else if (key == QStringLiteral("enableUPnP"))
        thePrefs.setEnableUPnP(val.toBool());
    else if (key == QStringLiteral("separateIPv6Queue"))
        thePrefs.setSeparateIPv6Queue(val.toBool(false));
    else if (key == QStringLiteral("ipv6UsePrivacyAddress")) {
        const bool on = val.toBool(false);
        if (on != thePrefs.ipv6UsePrivacyAddress()) {
            thePrefs.setIpv6UsePrivacyAddress(on);
            // Re-pick the advertised address so it matches the new source choice.
            updatePublicIPv6(scanBoundIPv6());
            logInfo(on ? QStringLiteral("IPv6: using the temporary privacy address as source")
                       : QStringLiteral("IPv6: sending from the stable address %1")
                             .arg(IPv6SourcePin::pinAddress().toString()));
        }
    }
    // Proxy
    else if (key == QStringLiteral("proxyType"))
        thePrefs.setProxyType(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("proxyHost"))
        thePrefs.setProxyHost(val.toString());
    else if (key == QStringLiteral("proxyPort"))
        thePrefs.setProxyPort(static_cast<uint16>(val.toInteger()));
    else if (key == QStringLiteral("proxyEnablePassword"))
        thePrefs.setProxyEnablePassword(val.toBool());
    else if (key == QStringLiteral("proxyUser"))
        thePrefs.setProxyUser(val.toString());
    else if (key == QStringLiteral("proxyPassword"))
        thePrefs.setProxyPassword(val.toString());
    else if (key == QStringLiteral("proxyDohUrl"))
        thePrefs.setProxyDohUrl(val.toString());
    else if (key == QStringLiteral("proxyDohUrls")) {
        QStringList urls;
        for (const QCborValue& u : val.toArray())
            urls << u.toString();
        thePrefs.setProxyDohUrls(urls);
    }
    // Server
    else if (key == QStringLiteral("safeServerConnect"))
        thePrefs.setSafeServerConnect(val.toBool());
    else if (key == QStringLiteral("natTraversal"))
        thePrefs.setNatTraversal(val.toBool());
    else if (key == QStringLiteral("natDialUnlistedServers"))
        thePrefs.setNatDialUnlistedServers(val.toBool());
    else if (key == QStringLiteral("autoConnectStaticOnly"))
        thePrefs.setAutoConnectStaticOnly(val.toBool());
    else if (key == QStringLiteral("useServerPriorities"))
        thePrefs.setUseServerPriorities(val.toBool());
    else if (key == QStringLiteral("addServersFromServer"))
        thePrefs.setAddServersFromServer(val.toBool());
    else if (key == QStringLiteral("useUserSortedServerList"))
        thePrefs.setUseUserSortedServerList(val.toBool());
    else if (key == QStringLiteral("addServersFromClients"))
        thePrefs.setAddServersFromClients(val.toBool());
    else if (key == QStringLiteral("deadServerRetries"))
        thePrefs.setDeadServerRetries(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("removeDeadServers"))
        thePrefs.setRemoveDeadServers(val.toBool());
    else if (key == QStringLiteral("globalSearchMaxFiles"))
        thePrefs.setGlobalSearchMaxFiles(static_cast<uint32>(std::max<qint64>(val.toInteger(), 0)));
    else if (key == QStringLiteral("autoUpdateServerList"))
        thePrefs.setAutoUpdateServerList(val.toBool());
    else if (key == QStringLiteral("serverListURLs"))
        thePrefs.setServerListURLs(Preferences::rpcUrlList(val));
    else if (key == QStringLiteral("nodesDatURL"))
        thePrefs.setNodesDatURL(val.toString());
    else if (key == QStringLiteral("smartLowIdCheck"))
        thePrefs.setSmartLowIdCheck(val.toBool());
    else if (key == QStringLiteral("reachabilityWatch"))
        thePrefs.setReachabilityWatch(val.toBool());
    else if (key == QStringLiteral("serverPreferIPv6"))
        thePrefs.setServerPreferIPv6(val.toBool());
    else if (key == QStringLiteral("manualServerHighPriority"))
        thePrefs.setManualServerHighPriority(val.toBool());
    // Files page
    else if (key == QStringLiteral("addNewFilesPaused"))
        thePrefs.setAddNewFilesPaused(val.toBool());
    else if (key == QStringLiteral("useSaveLoadSources"))
        thePrefs.setUseSaveLoadSources(val.toBool());
    else if (key == QStringLiteral("autoDownloadPriority"))
        thePrefs.setAutoDownloadPriority(val.toBool());
    else if (key == QStringLiteral("autoSharedFilesPriority"))
        thePrefs.setAutoSharedFilesPriority(val.toBool());
    else if (key == QStringLiteral("transferFullChunks"))
        thePrefs.setTransferFullChunks(val.toBool());
    else if (key == QStringLiteral("previewPrio"))
        thePrefs.setPreviewPrio(val.toBool());
    else if (key == QStringLiteral("downloadSeeking"))
        thePrefs.setDownloadSeeking(val.toBool());
    else if (key == QStringLiteral("previewSkipsGaps"))
        thePrefs.setPreviewSkipsGaps(val.toBool());
    else if (key == QStringLiteral("startNextPausedFile"))
        thePrefs.setStartNextPausedFile(val.toBool());
    else if (key == QStringLiteral("startNextPausedFileSameCat"))
        thePrefs.setStartNextPausedFileSameCat(val.toBool());
    else if (key == QStringLiteral("startNextPausedFileOnlySameCat"))
        thePrefs.setStartNextPausedFileOnlySameCat(val.toBool());
    else if (key == QStringLiteral("rememberDownloadedFiles"))
        thePrefs.setRememberDownloadedFiles(val.toBool());
    else if (key == QStringLiteral("rememberCancelledFiles"))
        thePrefs.setRememberCancelledFiles(val.toBool());
    else if (key == QStringLiteral("autoRenameToMajorityName"))
        thePrefs.setAutoRenameToMajorityName(val.toBool());
    else if (key == QStringLiteral("watchSharedDirs")) {
        thePrefs.setWatchSharedDirs(val.toBool());
        if (theApp.sharedFileList && theApp.sharedFileList->watchingEnabled() != val.toBool()) {
            theApp.sharedFileList->setWatchingEnabled(val.toBool());
            if (val.toBool())
                theApp.sharedFileList->reload();   // catch what changed while off
        }
    }
    else if (key == QStringLiteral("sharedDirsPollMinutes")) {
        thePrefs.setSharedDirsPollMinutes(static_cast<int>(val.toInteger()));
        if (theApp.sharedFileList)
            theApp.sharedFileList->setPollMinutes(thePrefs.sharedDirsPollMinutes());
    }
    else if (key == QStringLiteral("seenFileIndex")) {
        thePrefs.setSeenFileIndex(val.toBool());
        if (theApp.seenFileIndex)
            theApp.seenFileIndex->setEnabled(val.toBool());   // at once, no restart
    }
    else if (key == QStringLiteral("archivePasswords")) {
        QStringList pws;
        for (const QCborValue& v : val.toArray())
            pws.append(v.toString());
        thePrefs.setArchivePasswords(pws);   // read when a job is built
    }
    else if (key == QStringLiteral("skippedShareExtensions")) {
        QStringList exts;
        for (const QCborValue& v : val.toArray())
            exts.append(v.toString());
        const QStringList before = thePrefs.skippedShareExtensions();
        thePrefs.setSkippedShareExtensions(exts);
        if (theApp.sharedFileList && thePrefs.skippedShareExtensions() != before)
            theApp.sharedFileList->reload();   // drop newly skipped, pick up freed ones
    }
    else if (key == QStringLiteral("archiveRecursiveExtract"))
        thePrefs.setArchiveRecursiveExtract(val.toBool());
    else
        return applyPreferenceNotify(key, val);   // split: MSVC C1061 nesting limit
    return true;
}

bool IpcClientHandler::applyPreferenceNotify(const QString& key, const QCborValue& val)
{
    // Notifications
    if (key == QStringLiteral("notifyOnLog"))
        thePrefs.setNotifyOnLog(val.toBool());
    else if (key == QStringLiteral("notifyOnChat"))
        thePrefs.setNotifyOnChat(val.toBool());
    else if (key == QStringLiteral("notifyOnChatMsg"))
        thePrefs.setNotifyOnChatMsg(val.toBool());
    else if (key == QStringLiteral("notifyOnDownloadAdded"))
        thePrefs.setNotifyOnDownloadAdded(val.toBool());
    else if (key == QStringLiteral("notifyOnDownloadFinished"))
        thePrefs.setNotifyOnDownloadFinished(val.toBool());
    else if (key == QStringLiteral("notifyOpenFinishedOnClick"))
        thePrefs.setNotifyOpenFinishedOnClick(val.toBool());
    else if (key == QStringLiteral("notifyOnNewVersion"))
        thePrefs.setNotifyOnNewVersion(val.toBool());
    else if (key == QStringLiteral("notifyOnUrgent"))
        thePrefs.setNotifyOnUrgent(val.toBool());
    else if (key == QStringLiteral("notifyEmailEnabled"))
        thePrefs.setNotifyEmailEnabled(val.toBool());
    else if (key == QStringLiteral("notifyEmailSmtpServer"))
        thePrefs.setNotifyEmailSmtpServer(val.toString());
    else if (key == QStringLiteral("notifyEmailSmtpPort"))
        thePrefs.setNotifyEmailSmtpPort(static_cast<uint16>(val.toInteger()));
    else if (key == QStringLiteral("notifyEmailSmtpAuth"))
        thePrefs.setNotifyEmailSmtpAuth(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("notifyEmailSmtpSecurity"))
        thePrefs.setNotifyEmailSmtpSecurity(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("notifyEmailSmtpUser"))
        thePrefs.setNotifyEmailSmtpUser(val.toString());
    else if (key == QStringLiteral("notifyEmailSmtpPassword"))
        thePrefs.setNotifyEmailSmtpPassword(val.toString());
    else if (key == QStringLiteral("notifyEmailRecipient"))
        thePrefs.setNotifyEmailRecipient(val.toString());
    else if (key == QStringLiteral("notifyEmailSender"))
        thePrefs.setNotifyEmailSender(val.toString());
    // Messages and Comments
    else if (key == QStringLiteral("msgOnlyFriends"))
        thePrefs.setMsgOnlyFriends(val.toBool());
    else if (key == QStringLiteral("enableSpamFilter"))
        thePrefs.setEnableSpamFilter(val.toBool());
    else if (key == QStringLiteral("useChatCaptchas"))
        thePrefs.setUseChatCaptchas(val.toBool());
    else if (key == QStringLiteral("messageFilter"))
        thePrefs.setMessageFilter(val.toString());
    else if (key == QStringLiteral("commentFilter"))
        thePrefs.setCommentFilter(val.toString());
    // Security
    else if (key == QStringLiteral("filterServerByIP"))
        thePrefs.setFilterServerByIP(val.toBool());
    else if (key == QStringLiteral("ipFilterLevel"))
        thePrefs.setIpFilterLevel(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("ipFilterEnabled")) {
        thePrefs.setIpFilterEnabled(val.toBool());
        // back on: an update missed while off is due now
        if (theApp.ipFilterUpdater)
            QTimer::singleShot(0, theApp.ipFilterUpdater, &IpFilterUpdater::checkSchedule);
    }
    else if (key == QStringLiteral("viewSharedFilesAccess"))
        thePrefs.setViewSharedFilesAccess(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("cryptLayerSupported"))
        thePrefs.setCryptLayerSupported(val.toBool());
    else if (key == QStringLiteral("cryptLayerRequested"))
        thePrefs.setCryptLayerRequested(val.toBool());
    else if (key == QStringLiteral("cryptLayerRequired"))
        thePrefs.setCryptLayerRequired(val.toBool());
    else if (key == QStringLiteral("natTraversalStrictObfuscation"))
        thePrefs.setNatTraversalStrictObfuscation(val.toBool());
    else if (key == QStringLiteral("useSecureIdent"))
        thePrefs.setUseSecureIdent(val.toBool());
    else if (key == QStringLiteral("antiLeecher"))
        thePrefs.setAntiLeecher(val.toBool());
    else if (key == QStringLiteral("antiLeecherLevel"))
        thePrefs.setAntiLeecherLevel(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("clientAnalyzer"))
        thePrefs.setClientAnalyzer(val.toBool());
    else if (key == QStringLiteral("enableSearchResultFilter"))
        thePrefs.setEnableSearchResultFilter(val.toBool());
    else if (key == QStringLiteral("ipFilterUpdateUrl"))
        thePrefs.setIpFilterUpdateUrl(val.toString());
    else if (key == QStringLiteral("ipFilterAutoUpdate") || key == QStringLiteral("ipFilterUpdateDays")) {
        if (key == QStringLiteral("ipFilterAutoUpdate"))
            thePrefs.setIpFilterAutoUpdate(val.toBool());
        else
            thePrefs.setIpFilterUpdateDays(static_cast<int>(val.toInteger()));
        // Turning it on shouldn't wait for the hourly tick
        if (theApp.ipFilterUpdater)
            QTimer::singleShot(0, theApp.ipFilterUpdater, &IpFilterUpdater::checkSchedule);
    }
    else if (key == QStringLiteral("geoIpSource")) {
        const int source = static_cast<int>(val.toInteger());
        if (source != thePrefs.geoIpSource()) {
            thePrefs.setGeoIpSource(source);
            // Open the new source's file now; download it if it's missing
            if (theApp.geoIpUpdater) {
                theApp.geoIpUpdater->reloadForSource();
                QTimer::singleShot(0, theApp.geoIpUpdater, &GeoIpUpdater::checkSchedule);
            }
        }
    }
    else if (key == QStringLiteral("geoIpAccountId") || key == QStringLiteral("geoIpLicenseKey")
             || key == QStringLiteral("geoIpAutoUpdate")) {
        if (key == QStringLiteral("geoIpAccountId"))
            thePrefs.setGeoIpAccountId(val.toString().trimmed());
        else if (key == QStringLiteral("geoIpLicenseKey"))
            thePrefs.setGeoIpLicenseKey(val.toString().trimmed());
        else
            thePrefs.setGeoIpAutoUpdate(val.toBool());
        // New credentials on a fresh install shouldn't wait for the hourly tick
        if (theApp.geoIpUpdater)
            QTimer::singleShot(0, theApp.geoIpUpdater, &GeoIpUpdater::checkSchedule);
    }
    else if (key == QStringLiteral("appToken"))
        thePrefs.setAppToken(val.toString());
    else if (key == QStringLiteral("usenetEnabled"))
        thePrefs.setUsenetEnabled(val.toBool());
    else if (key == QStringLiteral("usenetSingleTransfer"))
        thePrefs.setUsenetSingleTransfer(val.toBool());
    else if (key == QStringLiteral("usenetPaused"))   // the engine follows via usenetChanged
        thePrefs.setUsenetPaused(val.toBool());
    else if (key == QStringLiteral("usenetRetryIntervalSeconds"))
        thePrefs.setUsenetRetryIntervalSeconds(int(val.toInteger()));
    else if (key == QStringLiteral("usenetDownloadSharePercent"))
        thePrefs.setUsenetDownloadSharePercent(int(val.toInteger()));
    else if (key == QStringLiteral("usenetMaxDownloadKb"))
        thePrefs.setUsenetMaxDownloadKb(static_cast<uint32>(std::max<qint64>(0, val.toInteger())));
    else if (key == QStringLiteral("usenetPar2Repair"))
        thePrefs.setUsenetPar2Repair(val.toBool());
    else if (key == QStringLiteral("usenetPar2RenameFiles"))
        thePrefs.setUsenetPar2RenameFiles(val.toBool());
    else if (key == QStringLiteral("usenetUnpack"))
        thePrefs.setUsenetUnpack(val.toBool());
    else if (key == QStringLiteral("usenetCleanupAfterUnpack"))
        thePrefs.setUsenetCleanupAfterUnpack(val.toBool());
    else if (key == QStringLiteral("usenetDirectUnpack"))
        thePrefs.setUsenetDirectUnpack(val.toBool());
    else if (key == QStringLiteral("usenetUseProxy"))
        thePrefs.setUsenetUseProxy(val.toBool());
    else if (key == QStringLiteral("usenetSfvCheck"))
        thePrefs.setUsenetSfvCheck(val.toBool());
    else if (key == QStringLiteral("usenetDirect"))
        thePrefs.setUsenetDirect(val.toBool());
    else if (key == QStringLiteral("usenetShareFiles"))
        thePrefs.setUsenetShareFiles(val.toBool());
    else if (key == QStringLiteral("usenetUnrepairableAction"))
        thePrefs.setUsenetUnrepairableAction(int(val.toInteger()));
    else if (key == QStringLiteral("usenetDeobfuscateNames"))
        thePrefs.setUsenetDeobfuscateNames(val.toBool());
    else if (key == QStringLiteral("usenetPropagationDelayMinutes"))
        thePrefs.setUsenetPropagationDelayMinutes(int(val.toInteger()));
    else if (key == QStringLiteral("usenetRetryOtherNzb"))
        thePrefs.setUsenetRetryOtherNzb(val.toBool());
    else if (key == QStringLiteral("usenetEpisodeDupes"))
        thePrefs.setUsenetEpisodeDupes(int(val.toInteger()));
    else if (key == QStringLiteral("usenetUnwantedAction"))
        thePrefs.setUsenetUnwantedAction(int(val.toInteger()));
    else if (key == QStringLiteral("usenetUnwantedExtensions"))
        thePrefs.setUsenetUnwantedExtensions(val.toString());
    else if (key == QStringLiteral("usenetEncryptedPreview"))
        thePrefs.setUsenetEncryptedPreview(val.toBool());
    else if (key == QStringLiteral("usenetExternalUnpacker"))
        thePrefs.setUsenetExternalUnpacker(val.toString());
    else if (key == QStringLiteral("usenetHealthCheck"))
        thePrefs.setUsenetHealthCheck(int(val.toInteger()));
    else if (key == QStringLiteral("usenetHealthMinPercent"))
        thePrefs.setUsenetHealthMinPercent(int(val.toInteger()));
    else if (key == QStringLiteral("usenetAutoAddPaused"))
        thePrefs.setUsenetAutoAddPaused(val.toBool());
    else if (key == QStringLiteral("usenetMetaSelectedFileOnly"))
        thePrefs.setUsenetMetaSelectedFileOnly(val.toBool());
    else if (key == QStringLiteral("usenetWatchDir"))
        thePrefs.setUsenetWatchDir(val.toString());
    else if (key == QStringLiteral("usenetDownloadDir")) {
        // typed in by a GUI maybe remote: create it here (like incomingDir)
        const QString dir = val.toString().trimmed();
        if (!dir.isEmpty())
            makePrefFolder(dir, QStringLiteral("Usenet download"));
        thePrefs.setUsenetDownloadDir(dir);
    }
    else if (key == QStringLiteral("btWatchDir"))
        thePrefs.setBtWatchDir(val.toString());
    else if (key == QStringLiteral("indexerResultLimit"))
        thePrefs.setIndexerResultLimit(int(val.toInteger()));
    else if (key == QStringLiteral("indexerMaxPages"))
        thePrefs.setIndexerMaxPages(int(val.toInteger()));
    else if (key == QStringLiteral("indexerTimeoutSeconds"))
        thePrefs.setIndexerTimeoutSeconds(int(val.toInteger()));
    else if (key == QStringLiteral("indexerCapsRefreshDays"))
        thePrefs.setIndexerCapsRefreshDays(int(val.toInteger()));
    else if (key == QStringLiteral("indexerEnhanceFeed"))
        thePrefs.setIndexerEnhanceFeed(val.toBool());
    else if (key == QStringLiteral("indexerFeedFileLinks"))
        thePrefs.setIndexerFeedFileLinks(val.toBool());
    else
        return false;
    return true;
}

bool IpcClientHandler::applyPreferenceB(const QString& key, const QCborValue& val)
{
    // Extended (PPgTweaks)
    if (key == QStringLiteral("maxConsPerFive"))
        thePrefs.setMaxConsPerFive(static_cast<uint16>(val.toInteger()));
    else if (key == QStringLiteral("maxHalfConnections"))
        thePrefs.setMaxHalfConnections(static_cast<uint16>(val.toInteger()));
    else if (key == QStringLiteral("maxServedBuddies"))
        thePrefs.setMaxServedBuddies(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 0, Preferences::kMaxServedBuddiesLimit)));
    else if (key == QStringLiteral("cryptTCPPaddingLength"))
        thePrefs.setCryptTCPPaddingLength(static_cast<uint8>(
            std::clamp<qint64>(val.toInteger(), 0, Preferences::kMaxCryptTCPPadding)));
    else if (key == QStringLiteral("serverKeepAliveTimeout"))
        thePrefs.setServerKeepAliveTimeout(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("filterLANIPs")) {
        thePrefs.setFilterLANIPs(val.toBool());
        Address::setLabNetworkMode(!val.toBool());   // IPv6 acceptance follows at once
    }
    else if (key == QStringLiteral("checkDiskspace")) {
        thePrefs.setCheckDiskspace(val.toBool());
        if (theApp.downloadQueue)
            theApp.downloadQueue->checkDiskspace();
    } else if (key == QStringLiteral("minFreeDiskSpace")) {
        thePrefs.setMinFreeDiskSpace(static_cast<uint64>(val.toInteger()));
        if (theApp.downloadQueue)
            theApp.downloadQueue->checkDiskspace();
    }
    else if (key == QStringLiteral("logToDiskCore")) {
        thePrefs.setLogToDiskCore(val.toBool());
        DaemonApp::applyLogFileSettings();
    }
    // Acted on by the GUI, which opens its own files; the daemon only persists it.
    else if (key == QStringLiteral("logToDiskGui"))
        thePrefs.setLogToDiskGui(val.toBool());
    else if (key == QStringLiteral("verbose")) {
        thePrefs.setVerbose(val.toBool());
        DaemonApp::applyLogFilterRules();
    }
    else if (key == QStringLiteral("serverVerboseLog")) {
        thePrefs.setServerVerboseLog(val.toBool());
        DaemonApp::applyLogFilterRules();
    }
    else if (key == QStringLiteral("btVerboseLog")) {
        thePrefs.setBtVerboseLog(val.toBool());
        DaemonApp::applyLogFilterRules();
    }
    else if (key == QStringLiteral("btPeerConnectLog"))
        thePrefs.setBtPeerConnectLog(val.toBool());   // alert mask: btConfigChanged
    else if (key == QStringLiteral("hosterVerboseLog")) {
        thePrefs.setHosterVerboseLog(val.toBool());
        DaemonApp::applyLogFilterRules();
    }
    else if (key == QStringLiteral("usenetVerboseLog")) {
        thePrefs.setUsenetVerboseLog(val.toBool());
        DaemonApp::applyLogFilterRules();
    }
    else if (key == QStringLiteral("sharedFilesVerboseLog")) {
        thePrefs.setSharedFilesVerboseLog(val.toBool());
        DaemonApp::applyLogFilterRules();
    }
    else if (key == QStringLiteral("ussVerboseLog")) {
        thePrefs.setUssVerboseLog(val.toBool());
        DaemonApp::applyLogFilterRules();
    }
    else if (key == QStringLiteral("ed3kVerboseLog")) {
        // the node's own level follows on its next tick (Ed3kSession::applyLogLevel)
        thePrefs.setEd3kVerboseLog(val.toBool());
        DaemonApp::applyLogFilterRules();
    }
    else if (key == QStringLiteral("logPublicIP"))
        thePrefs.setLogPublicIP(val.toBool());
    else if (key == QStringLiteral("logFakeCheckShared"))
        thePrefs.setLogFakeCheckShared(val.toBool());
    else if (key == QStringLiteral("closeUPnPOnExit"))
        thePrefs.setCloseUPnPOnExit(val.toBool());
    else if (key == QStringLiteral("portMapProtocols"))
        thePrefs.setPortMapProtocols(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("portMapIPv6"))
        thePrefs.setPortMapIPv6(val.toBool());
    else if (key == QStringLiteral("portMapLeaseSecs"))
        thePrefs.setPortMapLeaseSecs(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("fileBufferSize"))
        thePrefs.setFileBufferSize(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("useCreditSystem"))
        thePrefs.setUseCreditSystem(val.toBool());
    else if (key == QStringLiteral("a4afSaveCpu"))
        thePrefs.setA4afSaveCpu(val.toBool());
    else if (key == QStringLiteral("autoArchivePreviewStart"))
        thePrefs.setAutoArchivePreviewStart(val.toBool());
    else if (key == QStringLiteral("ed2kHostname"))
        thePrefs.setEd2kHostname(val.toString());
    else if (key == QStringLiteral("ed2kLinkAdvertiseIPv6"))
        thePrefs.setEd2kLinkAdvertiseIPv6(val.toBool());
    else if (key == QStringLiteral("showExtControls"))
        thePrefs.setShowExtControls(val.toBool());
    else if (key == QStringLiteral("commitFiles"))
        thePrefs.setCommitFiles(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("hashingDiskLoad"))
        thePrefs.setHashingDiskLoad(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("extractMetaData"))
        thePrefs.setExtractMetaData(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("logSourceExchange"))
        thePrefs.setLogSourceExchange(val.toBool());
    else if (key == QStringLiteral("logBannedClients"))
        thePrefs.setLogBannedClients(val.toBool());
    else if (key == QStringLiteral("logRatingDescReceived"))
        thePrefs.setLogRatingDescReceived(val.toBool());
    else if (key == QStringLiteral("logSecureIdent"))
        thePrefs.setLogSecureIdent(val.toBool());
    else if (key == QStringLiteral("logFilteredIPs"))
        thePrefs.setLogFilteredIPs(val.toBool());
    else if (key == QStringLiteral("logFileSaving"))
        thePrefs.setLogFileSaving(val.toBool());
    else if (key == QStringLiteral("logA4AF"))
        thePrefs.setLogA4AF(val.toBool());
    else if (key == QStringLiteral("logUlDlEvents"))
        thePrefs.setLogUlDlEvents(val.toBool());
    else if (key == QStringLiteral("logRawSocketPackets"))
        thePrefs.setLogRawSocketPackets(val.toBool());
    else if (key == QStringLiteral("logMemoryUsage"))
        thePrefs.setLogMemoryUsage(val.toBool());
    else if (key == QStringLiteral("logWebServer"))
        thePrefs.setLogWebServer(val.toBool());
    else if (key == QStringLiteral("enableIpcLog"))
        thePrefs.setEnableIpcLog(val.toBool());
    else if (key == QStringLiteral("showUsenetLog"))
        thePrefs.setShowUsenetLog(val.toBool());
    else if (key == QStringLiteral("startCoreWithConsole"))
        thePrefs.setStartCoreWithConsole(val.toBool());
    else if (key == QStringLiteral("queueSize"))
        thePrefs.setQueueSize(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("uploadSlotTargetRate"))
        thePrefs.setUploadSlotTargetRate(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("powerShareMode"))
        thePrefs.setPowerShareMode(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("powerShareOnSources"))
        thePrefs.setPowerShareOnSources(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("powerShareOffSources"))
        thePrefs.setPowerShareOffSources(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("powerShareStopCopies"))
        thePrefs.setPowerShareStopCopies(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("powerShareKeywords"))
        thePrefs.setPowerShareKeywords(val.toString());
    else if (key == QStringLiteral("powerShareSlotPercent"))
        thePrefs.setPowerShareSlotPercent(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("completionCommandEnabled"))
        thePrefs.setCompletionCommandEnabled(val.toBool());
    else if (key == QStringLiteral("completionCommand"))
        thePrefs.setCompletionCommand(val.toString());
    else if (key == QStringLiteral("completionCommandNetworks"))
        thePrefs.setCompletionCommandNetworks(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("uploadUnderfillSlots"))
        thePrefs.setUploadUnderfillSlots(val.toBool());
    else if (key == QStringLiteral("rememberUploadQueue"))
        thePrefs.setRememberUploadQueue(val.toBool());
    // USS
    else if (key == QStringLiteral("dynUpEnabled"))
        thePrefs.setDynUpEnabled(val.toBool());
    else if (key == QStringLiteral("dynUpPingTolerance"))
        thePrefs.setDynUpPingTolerance(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("dynUpPingToleranceMs"))
        thePrefs.setDynUpPingToleranceMs(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("dynUpUseMillisecondPingTolerance"))
        thePrefs.setDynUpUseMillisecondPingTolerance(val.toBool());
    else if (key == QStringLiteral("dynUpGoingUpDivider"))
        thePrefs.setDynUpGoingUpDivider(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("dynUpGoingDownDivider"))
        thePrefs.setDynUpGoingDownDivider(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("dynUpNumberOfPings"))
        thePrefs.setDynUpNumberOfPings(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("minUpload"))   // KB/s, never below 1 (MFC PPgTweaks.cpp:401)
        thePrefs.setMinUpload(static_cast<uint32>(std::max<qint64>(1, val.toInteger())));
    else if (key == QStringLiteral("allocFullFile"))
        thePrefs.setAllocFullFile(val.toBool());
#ifdef Q_OS_WIN
    else if (key == QStringLiteral("sparsePartFiles"))
        thePrefs.setSparsePartFiles(val.toBool());
    else if (key == QStringLiteral("resolveShellLinks"))
        thePrefs.setResolveShellLinks(val.toBool());
    else if (key == QStringLiteral("multiUserSharing"))
        thePrefs.setMultiUserSharing(static_cast<int>(val.toInteger()));
#endif
    // Statistics
    else if (key == QStringLiteral("statsAverageMinutes"))
        thePrefs.setStatsAverageMinutes(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("graphsUpdateSec"))
        thePrefs.setGraphsUpdateSec(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("statsUpdateSec"))
        thePrefs.setStatsUpdateSec(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("fillGraphs"))
        thePrefs.setFillGraphs(val.toBool());
    else if (key == QStringLiteral("statsConnectionsMax"))
        thePrefs.setStatsConnectionsMax(static_cast<uint32>(val.toInteger()));
    else if (key == QStringLiteral("statsConnectionsRatio"))
        thePrefs.setStatsConnectionsRatio(static_cast<uint32>(val.toInteger()));
    // Directories
    // The GUI fields are typed in: drop empty ones, create missing folders
    // (MFC CPPgDirectories::OnApply), a remote GUI can't do that on our disk
    else if (key == QStringLiteral("incomingDir")) {
        const QString dir = val.toString().trimmed();
        if (dir.isEmpty())
            logWarning(QStringLiteral("Preference not stored: empty incomingDir"));
        else {
            makePrefFolder(dir, QStringLiteral("incoming"));
            thePrefs.setIncomingDir(dir);
        }
    }
    else if (key == QStringLiteral("tempDirs")) {
        QStringList dirs;
        for (const auto& item : val.toArray()) {
            const QString dir = item.toString().trimmed();
            if (dir.isEmpty())
                continue;
            makePrefFolder(dir, QStringLiteral("temp"));
            dirs.append(dir);
        }
        if (dirs.isEmpty())
            logWarning(QStringLiteral("Preference not stored: empty tempDirs"));
        else
            thePrefs.setTempDirs(dirs);
    }
    else if (key == QStringLiteral("sharedDirs")) {
        QStringList dirs;
        for (const auto& item : val.toArray())
            dirs.append(item.toString());
        thePrefs.editSharedDirs({.dirs = dirs, .base = {}, .recursive = {}, .unshared = {}});
    }
    else if (key == QStringLiteral("sharedDirsEdit"))   // a GUI's change, see SharedDirsEdit
        thePrefs.editSharedDirs(SharedDirsEdit::fromCbor(val.toMap()));

    else
        return false;
    return true;
}

bool IpcClientHandler::applyPreferenceC(const QString& key, const QCborValue& val)
{
    // Web Server
    if (key == QStringLiteral("webServerEnabled"))
        thePrefs.setWebServerEnabled(val.toBool());
    else if (key == QStringLiteral("webServerPort"))
        thePrefs.setWebServerPort(static_cast<uint16>(val.toInteger()));
    else if (key == QStringLiteral("webServerApiKey"))
        thePrefs.setWebServerApiKey(val.toString());
    else if (key == QStringLiteral("webServerListenAddress")) {
        // Empty = all interfaces; anything else has to be an address
        const QString address = val.toString().trimmed();
        if (address.isEmpty() || !QHostAddress(address).isNull())
            thePrefs.setWebServerListenAddress(address);
    }
    else if (key == QStringLiteral("webServerRestApiEnabled"))
        thePrefs.setWebServerRestApiEnabled(val.toBool());
    else if (key == QStringLiteral("webServerMcpEnabled"))
        thePrefs.setWebServerMcpEnabled(val.toBool());
    else if (key == QStringLiteral("webServerMcpReadOnly"))
        thePrefs.setWebServerMcpReadOnly(val.toBool());
    else if (key == QStringLiteral("webServerWebsitePlayground"))
        thePrefs.setWebServerWebsitePlayground(val.toBool());
    else if (key == QStringLiteral("webServerGzipEnabled"))
        thePrefs.setWebServerGzipEnabled(val.toBool());
    else if (key == QStringLiteral("webServerUPnP"))
        thePrefs.setWebServerUPnP(val.toBool());
    else if (key == QStringLiteral("ipcUPnP"))
        thePrefs.setIpcUPnP(val.toBool());
    else if (key == QStringLiteral("webServerTemplatePath"))
        thePrefs.setWebServerTemplatePath(val.toString());
    else if (key == QStringLiteral("webServerSessionTimeout"))
        thePrefs.setWebServerSessionTimeout(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("webServerHttpsEnabled"))
        thePrefs.setWebServerHttpsEnabled(val.toBool());
    else if (key == QStringLiteral("webServerCertPath"))
        thePrefs.setWebServerCertPath(val.toString());
    else if (key == QStringLiteral("webServerKeyPath"))
        thePrefs.setWebServerKeyPath(val.toString());
    else if (key == QStringLiteral("webServerAdminPassword"))
        thePrefs.setWebServerAdminPassword(val.toString());
    else if (key == QStringLiteral("webServerAdminAllowHiLevFunc"))
        thePrefs.setWebServerAdminAllowHiLevFunc(val.toBool());
    else if (key == QStringLiteral("webServerGuestEnabled"))
        thePrefs.setWebServerGuestEnabled(val.toBool());
    else if (key == QStringLiteral("webServerGuestPassword"))
        thePrefs.setWebServerGuestPassword(val.toString());
    // Sonarr/Radarr bridge, Gluetun
    else if (key == QStringLiteral("arrApiEnabled"))
        thePrefs.setArrApiEnabled(val.toBool());
    else if (key == QStringLiteral("arrInstances"))
        thePrefs.setArrInstances(arrInstancesFromCbor(val.toArray()));
    else if (key == QStringLiteral("arrWantedPollMinutes"))
        thePrefs.setArrWantedPollMinutes(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("arrSearchWaitSeconds"))
        thePrefs.setArrSearchWaitSeconds(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("gluetunEnabled"))
        thePrefs.setGluetunEnabled(val.toBool());
    else if (key == QStringLiteral("gluetunUrl"))
        thePrefs.setGluetunUrl(val.toString());
    else if (key == QStringLiteral("gluetunApiKey"))
        thePrefs.setGluetunApiKey(val.toString());
    else if (key == QStringLiteral("gluetunPortTarget"))
        thePrefs.setGluetunPortTarget(val.toString());

    // GUI-only settings (synced for YAML persistence)
    // General page
    else if (key == QStringLiteral("promptOnExit"))
        thePrefs.setPromptOnExit(val.toBool());
    else if (key == QStringLiteral("startMinimized"))
        thePrefs.setStartMinimized(val.toBool());
    else if (key == QStringLiteral("showSplashScreen"))
        thePrefs.setShowSplashScreen(val.toBool());
    else if (key == QStringLiteral("enableOnlineSignature"))
        thePrefs.setEnableOnlineSignature(val.toBool());
    else if (key == QStringLiteral("enableMiniMule"))
        thePrefs.setEnableMiniMule(val.toBool());
    else if (key == QStringLiteral("preventStandby"))
        thePrefs.setPreventStandby(val.toBool());
    else if (key == QStringLiteral("versionCheckEnabled"))
        thePrefs.setVersionCheckEnabled(val.toBool());
    else if (key == QStringLiteral("versionCheckDays"))
        thePrefs.setVersionCheckDays(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("bringToFrontOnLinkClick"))
        thePrefs.setBringToFrontOnLinkClick(val.toBool());
    else if (key == QStringLiteral("language"))
        thePrefs.setLanguage(val.toString());
    else if (key == QStringLiteral("startWithOS"))
        thePrefs.setStartWithOS(val.toBool());

    // Display page
    else if (key == QStringLiteral("depth3D"))
        thePrefs.setDepth3D(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("tooltipDelay"))
        thePrefs.setTooltipDelay(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("minimizeToTray"))
        thePrefs.setMinimizeToTray(val.toBool());
    else if (key == QStringLiteral("showTrayIcon"))
        thePrefs.setShowTrayIcon(val.toBool());
    else if (key == QStringLiteral("closeToTray"))
        thePrefs.setCloseToTray(val.toBool());
    else if (key == QStringLiteral("transferDoubleClick"))
        thePrefs.setTransferDoubleClick(val.toBool());
    else if (key == QStringLiteral("showDwlPercentage"))
        thePrefs.setShowDwlPercentage(val.toBool());
    else if (key == QStringLiteral("downloadBarMode"))
        thePrefs.setDownloadBarMode(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("simpleUploadBar"))
        thePrefs.setSimpleUploadBar(val.toBool());
    else if (key == QStringLiteral("showNetworkNames"))
        thePrefs.setShowNetworkNames(val.toBool());
    else if (key == QStringLiteral("dateFormat"))
        thePrefs.setDateFormat(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("showActiveDownloadsBold"))
        thePrefs.setShowActiveDownloadsBold(val.toBool());
    else if (key == QStringLiteral("showRatesInTitle"))
        thePrefs.setShowRatesInTitle(val.toBool());
    else if (key == QStringLiteral("showStatusBarFreeSpace"))
        thePrefs.setShowStatusBarFreeSpace(val.toBool());
    else if (key == QStringLiteral("showStatusBarSessionTotals"))
        thePrefs.setShowStatusBarSessionTotals(val.toBool());
    else if (key == QStringLiteral("showCatTabInfos"))
        thePrefs.setShowCatTabInfos(val.toBool());
    else if (key == QStringLiteral("categoryTabLimit"))
        thePrefs.setCategoryTabLimit(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("categoryListGroups"))
        thePrefs.setCategoryListGroups(val.toBool());
    else if (key == QStringLiteral("autoRemoveFinishedDownloads"))
        thePrefs.setAutoRemoveFinishedDownloads(val.toBool());
    else if (key == QStringLiteral("showTransToolbar"))
        thePrefs.setShowTransToolbar(val.toBool());
    else if (key == QStringLiteral("showSpeedGraph"))
        thePrefs.setShowSpeedGraph(val.toBool());
    else if (key == QStringLiteral("speedGraphTimeRangeMin"))
        thePrefs.setSpeedGraphTimeRangeMin(static_cast<uint32_t>(val.toInteger()));
    else if (key == QStringLiteral("storeSearches"))
        thePrefs.setStoreSearches(val.toBool());
    else if (key == QStringLiteral("disableKnownClientList"))
        thePrefs.setDisableKnownClientList(val.toBool());
    else if (key == QStringLiteral("disableQueueList"))
        thePrefs.setDisableQueueList(val.toBool());
    else if (key == QStringLiteral("useAutoCompletion"))
        thePrefs.setUseAutoCompletion(val.toBool());
    else if (key == QStringLiteral("useOriginalIcons"))
        thePrefs.setUseOriginalIcons(val.toBool());
    else if (key == QStringLiteral("logFont"))
        thePrefs.setLogFont(val.toString());

    // Files page (GUI-only)
    else if (key == QStringLiteral("watchClipboard4ED2KLinks"))
        thePrefs.setWatchClipboard4ED2KLinks(val.toBool());
    else if (key == QStringLiteral("useAdvancedCalcRemainingTime"))
        thePrefs.setUseAdvancedCalcRemainingTime(val.toBool());
    else if (key == QStringLiteral("videoPlayerCommand"))
        thePrefs.setVideoPlayerCommand(val.toString());
    else if (key == QStringLiteral("videoPlayerArgs"))
        thePrefs.setVideoPlayerArgs(val.toString());
    else if (key == QStringLiteral("autoCleanupFilenames"))
        thePrefs.setAutoCleanupFilenames(val.toBool());
    else if (key == QStringLiteral("filenameCleanups"))
        thePrefs.setFilenameCleanups(val.toString());
    else if (key == QStringLiteral("simpleCleanupOptions"))
        thePrefs.setSimpleCleanupOptions(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("simpleCleanupSearch"))
        thePrefs.setSimpleCleanupSearch(val.toString());
    else if (key == QStringLiteral("simpleCleanupReplace"))
        thePrefs.setSimpleCleanupReplace(val.toString());
    else if (key == QStringLiteral("simpleCleanupSearchChars") || key == QStringLiteral("simpleCleanupReplaceChars")) {
        QStringList list;
        for (const QCborValue& v : val.toArray())
            list << v.toString();
        if (key == QStringLiteral("simpleCleanupSearchChars"))
            thePrefs.setSimpleCleanupSearchChars(list);
        else
            thePrefs.setSimpleCleanupReplaceChars(list);
    }

    // Notifications page (GUI-side)
    else if (key == QStringLiteral("notifySoundType"))
        thePrefs.setNotifySoundType(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("notifySoundFile"))
        thePrefs.setNotifySoundFile(val.toString());

    // IRC page
    else if (key == QStringLiteral("ircServer"))
        thePrefs.setIrcServer(val.toString());
    else if (key == QStringLiteral("ircNick"))
        thePrefs.setIrcNick(val.toString());
    else if (key == QStringLiteral("ircUseChannelFilter"))
        thePrefs.setIrcUseChannelFilter(val.toBool());
    else if (key == QStringLiteral("ircChannelFilter"))
        thePrefs.setIrcChannelFilter(val.toString());
    else if (key == QStringLiteral("ircUsePerform"))
        thePrefs.setIrcUsePerform(val.toBool());
    else if (key == QStringLiteral("ircPerformString"))
        thePrefs.setIrcPerformString(val.toString());
    else if (key == QStringLiteral("ircConnectHelpChannel"))
        thePrefs.setIrcConnectHelpChannel(val.toBool());
    else if (key == QStringLiteral("ircLoadChannelList"))
        thePrefs.setIrcLoadChannelList(val.toBool());
    else if (key == QStringLiteral("ircAddTimestamp"))
        thePrefs.setIrcAddTimestamp(val.toBool());
    else if (key == QStringLiteral("ircEnableUTF8"))
        thePrefs.setIrcEnableUTF8(val.toBool());
    else if (key == QStringLiteral("ircIgnorePingPong"))
        thePrefs.setIrcIgnorePingPong(val.toBool());
    else if (key == QStringLiteral("ircShowSmileys"))
        thePrefs.setIrcShowSmileys(val.toBool());
    else if (key == QStringLiteral("ircPlaySoundEvents"))
        thePrefs.setIrcPlaySoundEvents(val.toBool());
    else if (key == QStringLiteral("ircIgnoreMiscInfoMessages"))
        thePrefs.setIrcIgnoreMiscInfoMessages(val.toBool());
    else if (key == QStringLiteral("ircIgnoreJoinMessages"))
        thePrefs.setIrcIgnoreJoinMessages(val.toBool());
    else if (key == QStringLiteral("ircIgnorePartMessages"))
        thePrefs.setIrcIgnorePartMessages(val.toBool());
    else if (key == QStringLiteral("ircIgnoreQuitMessages"))
        thePrefs.setIrcIgnoreQuitMessages(val.toBool());
    else if (key == QStringLiteral("ircAcceptLinks"))
        thePrefs.setIrcAcceptLinks(val.toBool());
    else if (key == QStringLiteral("ircAcceptLinksFriendsOnly"))
        thePrefs.setIrcAcceptLinksFriendsOnly(val.toBool());
    else if (key == QStringLiteral("ircAllowEmuleAddFriend"))
        thePrefs.setIrcAllowEmuleAddFriend(val.toBool());
    else if (key == QStringLiteral("ircIgnoreEmuleAddFriendMsgs"))
        thePrefs.setIrcIgnoreEmuleAddFriendMsgs(val.toBool());
    else if (key == QStringLiteral("ircIgnoreEmuleSendLinkMsgs"))
        thePrefs.setIrcIgnoreEmuleSendLinkMsgs(val.toBool());

    // Messages page (GUI-only)
    else if (key == QStringLiteral("showSmileys"))
        thePrefs.setShowSmileys(val.toBool());
    else if (key == QStringLiteral("indicateRatings"))
        thePrefs.setIndicateRatings(val.toBool());
    else if (key == QStringLiteral("chatSound"))
        thePrefs.setChatSound(val.toBool());
    else if (key == QStringLiteral("chatAlert"))
        thePrefs.setChatAlert(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("chatUnreadBadge"))
        thePrefs.setChatUnreadBadge(val.toBool());
    else if (key == QStringLiteral("chatWebLinks"))
        thePrefs.setChatWebLinks(val.toBool());
    else if (key == QStringLiteral("chatModStar"))
        thePrefs.setChatModStar(val.toBool());
    else if (key == QStringLiteral("chatRoomPrivateMessages"))
        thePrefs.setChatRoomPrivateMessages(val.toBool());
    else if (key == QStringLiteral("chatRoomMedia"))
        thePrefs.setChatRoomMedia(val.toBool());
    else if (key == QStringLiteral("chatRoomVideos"))
        thePrefs.setChatRoomVideos(val.toBool());

    else
        return false;
    return true;
}

bool IpcClientHandler::applyPreferenceBt(const QString& key, const QCborValue& val)
{
    // BitTorrent; the engine re-reads them on btConfigChanged
    if (key == QStringLiteral("btEnabled"))
        thePrefs.setBtEnabled(val.toBool());
    else if (key == QStringLiteral("btSingleTransfer"))
        thePrefs.setBtSingleTransfer(val.toBool());
    else if (key == QStringLiteral("btPeersInTransfers"))
        thePrefs.setBtPeersInTransfers(val.toBool());
    else if (key == QStringLiteral("btListenPort"))
        thePrefs.setBtListenPort(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 1, 65535)));
    else if (key == QStringLiteral("btDownloadDir"))
        thePrefs.setBtDownloadDir(val.toString());
    else if (key == QStringLiteral("btMaxDownloadKb"))
        thePrefs.setBtMaxDownloadKb(static_cast<uint32>(std::max<qint64>(0, val.toInteger())));
    else if (key == QStringLiteral("btMaxUploadKb"))
        thePrefs.setBtMaxUploadKb(static_cast<uint32>(std::max<qint64>(0, val.toInteger())));
    else if (key == QStringLiteral("btStopAfterMetadata"))
        thePrefs.setBtStopAfterMetadata(val.toBool());
    else if (key == QStringLiteral("btShareMode"))
        thePrefs.setBtShareMode(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("btMetaSelectedFileOnly"))
        thePrefs.setBtMetaSelectedFileOnly(val.toBool());
    else if (key == QStringLiteral("btDht"))
        thePrefs.setBtDht(val.toBool());
    else if (key == QStringLiteral("btLsd"))
        thePrefs.setBtLsd(val.toBool());
    else if (key == QStringLiteral("btPex"))
        thePrefs.setBtPex(val.toBool());
    else if (key == QStringLiteral("btAnnounceToAll"))
        thePrefs.setBtAnnounceToAll(val.toBool());
    else if (key == QStringLiteral("btEncryption"))
        thePrefs.setBtEncryption(int(val.toInteger()));
    else if (key == QStringLiteral("btMaxActiveDownloads"))
        thePrefs.setBtMaxActiveDownloads(int(val.toInteger()));
    else if (key == QStringLiteral("btMaxActiveSeeds"))
        thePrefs.setBtMaxActiveSeeds(int(val.toInteger()));
    else if (key == QStringLiteral("btSeedRatioPercent"))
        thePrefs.setBtSeedRatioPercent(int(val.toInteger()));
    else if (key == QStringLiteral("btSeedTimeLimitMinutes"))
        thePrefs.setBtSeedTimeLimitMinutes(int(val.toInteger()));
    else if (key == QStringLiteral("btSeedMinSeeds"))
        thePrefs.setBtSeedMinSeeds(int(val.toInteger()));
    else if (key == QStringLiteral("btDownloadSharePercent"))
        thePrefs.setBtDownloadSharePercent(int(val.toInteger()));
    else if (key == QStringLiteral("btUploadSharePercent"))
        thePrefs.setBtUploadSharePercent(int(val.toInteger()));
    else if (key == QStringLiteral("btMaxConnections"))
        thePrefs.setBtMaxConnections(int(val.toInteger()));
    else if (key == QStringLiteral("btMaxConnectionsPerTorrent"))
        thePrefs.setBtMaxConnectionsPerTorrent(int(val.toInteger()));
    else if (key == QStringLiteral("btMaxUploads"))
        thePrefs.setBtMaxUploads(int(val.toInteger()));
    else if (key == QStringLiteral("btMaxUploadsPerTorrent"))
        thePrefs.setBtMaxUploadsPerTorrent(int(val.toInteger()));
    else if (key == QStringLiteral("btPortMapping"))
        thePrefs.setBtPortMapping(val.toBool());
    else if (key == QStringLiteral("btAntiLeech"))
        thePrefs.setBtAntiLeech(val.toBool());
    else if (key == QStringLiteral("btBanLeecherClients"))
        thePrefs.setBtBanLeecherClients(val.toBool());
    else if (key == QStringLiteral("btAntiLeechSkipPrivate"))
        thePrefs.setBtAntiLeechSkipPrivate(val.toBool());
    else if (key == QStringLiteral("btIpFilter"))
        thePrefs.setBtIpFilter(val.toBool());
    else if (key == QStringLiteral("btIpFilterUrl"))
        thePrefs.setBtIpFilterUrl(val.toString());
    else if (key == QStringLiteral("btIpFilterAutoUpdate"))
        thePrefs.setBtIpFilterAutoUpdate(val.toBool());
    else if (key == QStringLiteral("btIpFilterUpdateDays"))
        thePrefs.setBtIpFilterUpdateDays(int(val.toInteger()));
    else if (key == QStringLiteral("btI2pMode"))
        thePrefs.setBtI2pMode(int(val.toInteger()));
    else if (key == QStringLiteral("btI2pHost"))
        thePrefs.setBtI2pHost(val.toString());
    else if (key == QStringLiteral("btI2pPort"))
        thePrefs.setBtI2pPort(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 1, 65535)));
    else if (key == QStringLiteral("btI2pMixed"))
        thePrefs.setBtI2pMixed(val.toBool());
    else if (key == QStringLiteral("btI2pOnlyNew"))
        thePrefs.setBtI2pOnlyNew(val.toBool());
    else if (key == QStringLiteral("btI2pEd3kJoin"))
        thePrefs.setBtI2pEd3kJoin(val.toBool());
    else if (key == QStringLiteral("btI2pTunnelLength"))
        thePrefs.setBtI2pTunnelLength(int(val.toInteger()));
    else if (key == QStringLiteral("btI2pTunnelQuantity"))
        thePrefs.setBtI2pTunnelQuantity(int(val.toInteger()));
    else if (key == QStringLiteral("btI2pTrackers"))
        thePrefs.setBtI2pTrackers(Preferences::rpcUrlList(val));
    else if (key == QStringLiteral("btPublicTrackers"))
        thePrefs.setBtPublicTrackers(Preferences::rpcUrlList(val));
    else if (key == QStringLiteral("btDefaultTrackers"))
        thePrefs.setBtDefaultTrackers(Preferences::rpcUrlList(val));
    else if (key == QStringLiteral("btI2pRouterPort"))
        thePrefs.setBtI2pRouterPort(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 1, 65535)));
    else if (key == QStringLiteral("btI2pShare"))
        thePrefs.setBtI2pShare(int(val.toInteger()));
    else if (key == QStringLiteral("btI2pBrowserProxy"))
        thePrefs.setBtI2pBrowserProxy(val.toBool());
    else if (key == QStringLiteral("btI2pBrowserProxyPort"))
        thePrefs.setBtI2pBrowserProxyPort(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 1, 65535)));
    else if (key == QStringLiteral("btI2pStatusPage"))
        thePrefs.setBtI2pStatusPage(val.toBool());
    else if (key == QStringLiteral("btI2pStatusPagePort"))
        thePrefs.setBtI2pStatusPagePort(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 1, 65535)));
    else if (key == QStringLiteral("btI2pStatusPageUser"))
        thePrefs.setBtI2pStatusPageUser(val.toString());
    else if (key == QStringLiteral("btI2pStatusPagePassword"))
        thePrefs.setBtI2pStatusPagePassword(val.toString());
    else
        return false;
    return true;
}

bool IpcClientHandler::applyPreferenceEd3k(const QString& key, const QCborValue& val)
{
    // ed3k node; the daemon re-reads them on ed3kConfigChanged
    if (key == QStringLiteral("ed3kEnabled"))
        thePrefs.setEd3kEnabled(val.toBool());
    else if (key == QStringLiteral("ed3kHashRamMiB"))
        thePrefs.setEd3kHashRamMiB(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("ed3kKadStoreMiB"))
        thePrefs.setEd3kKadStoreMiB(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("ed3kKadFarEvict"))
        thePrefs.setEd3kKadFarEvict(val.toBool());
    else if (key == QStringLiteral("ed3kRoomHistoryStore"))
        thePrefs.setEd3kRoomHistoryStore(val.toBool());
    else if (key == QStringLiteral("ed3kRoomHistoryMax"))
        thePrefs.setEd3kRoomHistoryMax(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("ed3kHashCacheLowRamPercent"))
        thePrefs.setEd3kHashCacheLowRamPercent(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("ed3kJointDownloads"))
        thePrefs.setEd3kJointDownloads(val.toBool());
    else if (key == QStringLiteral("ed3kCandidates"))
        thePrefs.setEd3kCandidates(val.toBool());
    else if (key == QStringLiteral("ed3kShareUsenetPosts"))
        thePrefs.setEd3kShareUsenetPosts(val.toBool());
    else if (key == QStringLiteral("ed3kArchiveContents"))
        thePrefs.setEd3kArchiveContents(val.toBool());
    else if (key == QStringLiteral("ed3kOwnSetsWatch"))
        thePrefs.setEd3kOwnSetsWatch(val.toBool());
    // was: not handled here (the Extended tree's switches never reached the core)
    else if (key == QStringLiteral("ed3kLanUnlimited"))
        thePrefs.setEd3kLanUnlimited(val.toBool());
    else if (key == QStringLiteral("ed3kRoomGateway"))
        thePrefs.setEd3kRoomGateway(val.toBool());
    else if (key == QStringLiteral("ed3kRoomGatewayPuzzleBits"))
        thePrefs.setEd3kRoomGatewayPuzzleBits(static_cast<int>(val.toInteger()));
    // hops.md §1: a network's ed3k join under the anonymous key while hiding
    else if (key == QStringLiteral("ed3kAnonEd2k"))
        thePrefs.setEd3kAnonEd2k(val.toBool());
    else if (key == QStringLiteral("ed3kAnonTorrent"))
        thePrefs.setEd3kAnonTorrent(val.toBool());
    else if (key == QStringLiteral("ed3kAnonUsenet"))
        thePrefs.setEd3kAnonUsenet(val.toBool());
    else if (key == QStringLiteral("ed3kAnonHoster"))
        thePrefs.setEd3kAnonHoster(val.toBool());
    else if (key == QStringLiteral("ed3kJoinAskFiles"))
        thePrefs.setEd3kJoinAskFiles(val.toBool());
    else if (key == QStringLiteral("ed3kJoinPremiumHostersOnly"))
        thePrefs.setEd3kJoinPremiumHostersOnly(val.toBool());
    else if (key == QStringLiteral("ed3kUdpPort"))
        thePrefs.setEd3kUdpPort(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 1, 65535)));
    else if (key == QStringLiteral("ed3kCreditRpc"))
        thePrefs.setEd3kCreditRpc(Preferences::rpcUrlList(val));
    else if (key == QStringLiteral("ed3kChaintubeRpc"))
        thePrefs.setEd3kChaintubeRpc(Preferences::rpcUrlList(val));
    else if (key == QStringLiteral("ed3kExtOff"))
        thePrefs.setEd3kExtOff(Preferences::rpcUrlList(val));
    else if (key == QStringLiteral("ed3kLan"))
        thePrefs.setEd3kLan(val.toBool());
    // was missing: ReloadPreferences listed it changed but never applied it
    else if (key == QStringLiteral("ed3kForceOpen"))
        thePrefs.setEd3kForceOpen(val.toBool());
    else if (key == QStringLiteral("ed3kKadOpenProof"))
        thePrefs.setEd3kKadOpenProof(val.toBool());
    else if (key == QStringLiteral("ed3kAutoIndexNode"))
        thePrefs.setEd3kAutoIndexNode(val.toBool());
    else if (key == QStringLiteral("ed3kHide"))
        thePrefs.setEd3kHide(val.toBool());
    else if (key == QStringLiteral("ed3kAnonHttp"))
        thePrefs.setEd3kAnonHttp(val.toBool());
    else if (key == QStringLiteral("ed3kBrowseAccess"))
        thePrefs.setEd3kBrowseAccess(static_cast<int>(std::clamp<qint64>(val.toInteger(), 0, 2)));
    else if (key == QStringLiteral("ed3kBrowseAnon"))
        thePrefs.setEd3kBrowseAnon(val.toBool());
    else if (key == QStringLiteral("ed3kHops"))
        thePrefs.setEd3kHops(static_cast<int>(std::clamp<qint64>(val.toInteger(), 0, 3)));
    else if (key == QStringLiteral("ed3kHopShare"))
        thePrefs.setEd3kHopShare(static_cast<int>(std::clamp<qint64>(val.toInteger(), 1, 100)));
    else if (key == QStringLiteral("ed3kForward"))
        thePrefs.setEd3kForward(val.toBool());
    else if (key == QStringLiteral("ed3kReportProxyType"))
        thePrefs.setEd3kReportProxyType(static_cast<int>(val.toInteger()));
    else if (key == QStringLiteral("ed3kReportProxyHost"))
        thePrefs.setEd3kReportProxyHost(val.toString());
    else if (key == QStringLiteral("ed3kReportProxyPort"))
        thePrefs.setEd3kReportProxyPort(static_cast<int>(std::clamp<qint64>(val.toInteger(), 0, 65535)));
    else if (key == QStringLiteral("ed3kReportProxyUser"))
        thePrefs.setEd3kReportProxyUser(val.toString());
    else if (key == QStringLiteral("ed3kReportProxyPassword"))
        thePrefs.setEd3kReportProxyPassword(val.toString());
    else if (key == QStringLiteral("ed3kNodeLists"))
        thePrefs.setEd3kNodeLists(Preferences::rpcUrlList(val));
    else if (key == QStringLiteral("ed3kNodeListAuto"))
        thePrefs.setEd3kNodeListAuto(val.toBool());
    else if (key == QStringLiteral("ed3kNodeListMaxAgeDays"))
        thePrefs.setEd3kNodeListMaxAgeDays(static_cast<int>(std::clamp<qint64>(val.toInteger(), 0, 3650)));
    else if (key == QStringLiteral("ed3kMaxConnections"))
        thePrefs.setEd3kMaxConnections(static_cast<int>(std::clamp<qint64>(val.toInteger(), 0, 65535)));
    else if (key == QStringLiteral("ed3kMaxSourcesPerFile"))
        thePrefs.setEd3kMaxSourcesPerFile(static_cast<int>(std::clamp<qint64>(val.toInteger(), 0, 65535)));
    else if (key == QStringLiteral("ed3kSeedFromEd2k"))
        thePrefs.setEd3kSeedFromEd2k(val.toBool());
    else if (key == QStringLiteral("ed3kSitePort"))
        thePrefs.setEd3kSitePort(static_cast<uint16>(std::clamp<qint64>(val.toInteger(), 1, 65535)));
    else if (Ed3kCreditPrefs c = thePrefs.ed3kCredit(); Preferences::applyEd3kCreditKey(c, key, val))
        thePrefs.setEd3kCredit(c);   // credits (credit.md): Ed3kCredit reconfigures
    else if (Ed3kChainPrefs chain = thePrefs.ed3kChain(); Preferences::applyEd3kChainKey(chain, key, val))
        thePrefs.setEd3kChain(chain);   // chaintube chain (chaintube.md §4.2): chainConfigure again
    else if (Ed3kHosterPrefs h = thePrefs.ed3kHoster(); Preferences::applyEd3kHosterKey(h, key, val))
        thePrefs.setEd3kHoster(h);   // hoster links (hoster.md): the join reconfigures
    else if (Ed3kMediaPrefs m = thePrefs.ed3kMedia(); Preferences::applyEd3kMediaKey(m, key, val))
        thePrefs.setEd3kMedia(m);   // media server (chaintube.md §5.6): rebinds
    else
        return false;
    return true;
}

// ---------------------------------------------------------------------------
// handleGetCollectionInfo
// ---------------------------------------------------------------------------

namespace {
QCborMap collectionInfo(const Collection& coll)
{
    QCborMap result;
    result.insert(QStringLiteral("name"), coll.m_name);
    result.insert(QStringLiteral("authorName"), coll.m_authorName);
    result.insert(QStringLiteral("authorKeyHash"), coll.authorKeyHashString());
    result.insert(QStringLiteral("authorKeyHex"), coll.authorKeyString());
    result.insert(QStringLiteral("textFormat"), coll.m_textFormat);

    QCborArray filesArr;
    for (const auto& [key, cf] : coll.files()) {
        QCborMap fm;
        fm.insert(QStringLiteral("hash"), md4str(cf->fileHash()));
        fm.insert(QStringLiteral("fileName"), cf->fileName());
        fm.insert(QStringLiteral("fileSize"), static_cast<qint64>(cf->fileSize()));
        filesArr.append(fm);
    }
    result.insert(QStringLiteral("files"), filesArr);
    return result;
}
} // namespace

void IpcClientHandler::handleGetCollectionInfo(const IpcMessage& msg)
{
    const QString hash = msg.fieldString(0);
    if (hash.size() != 32 && hash.size() != 64) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Invalid hash")));
        return;
    }

    if (hash.size() == 64) {
        // ed3k root: a download or a whole file from the upload lists, read off the main thread (NAS)
        QString path;
        QString name;
        if (!Ed3kDownloadsBridge::fileOf(hash, path, name) && !Ed3kUploadsBridge::fileOf(hash, path, name)) {
            sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("No collection for this file")));
            return;
        }
        diskPool().start([self = QPointer<IpcClientHandler>(this), seqId = msg.seqId(), path, name] {
            Collection coll;
            const bool ok = coll.initFromFile(path, name);
            const QCborMap result = ok ? collectionInfo(coll) : QCborMap();
            postToMainThread([self, seqId, ok, result] {
                if (!self)
                    return;
                if (ok)
                    self->sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(result)));
                else
                    self->sendMessage(IpcMessage::makeError(seqId, 404, QStringLiteral("No collection for this file")));
            });
        });
        return;
    }

    if (!theApp.sharedFileList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Shared list unavailable")));
        return;
    }
    const QByteArray hashBytes = QByteArray::fromHex(hash.toLatin1());
    const KnownFile* kf = theApp.sharedFileList->getFileByID(reinterpret_cast<const uint8*>(hashBytes.constData()));
    const Collection* coll = kf ? kf->collection() : nullptr;
    if (!coll) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404, QStringLiteral("No collection for this file")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(collectionInfo(*coll))));
}

// ---------------------------------------------------------------------------
// handleSaveCollection
// ---------------------------------------------------------------------------

void IpcClientHandler::handleGetKnownFiles(const IpcMessage& msg)
{
    constexpr qint64 kPageRows = 2000;
    const qint64 offset = std::max<qint64>(0, msg.fieldInt(0));

    QCborArray files;
    qint64 index = 0;
    qint64 total = 0;
    if (theApp.knownFileList) {
        theApp.knownFileList->forEachFile([&](const KnownFile* kf) {
            ++total;
            if (index++ < offset || files.size() >= kPageRows)
                return;
            files.append(QCborMap{{QStringLiteral("hash"), md4str(kf->fileHash())},
                                  {QStringLiteral("fileName"), kf->fileName()},
                                  {QStringLiteral("fileSize"), static_cast<qint64>(kf->fileSize())}});
        });
    }
    const qint64 next = offset + files.size();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(QCborMap{
        {QStringLiteral("files"), files},
        {QStringLiteral("next"), next},
        {QStringLiteral("more"), next < total}})));
}

void IpcClientHandler::handleSaveCollection(const IpcMessage& msg)
{
    // The name becomes the file name, so it is made valid first — MFC
    // OnEnKillFocusCollectionName does the same before saving.
    const QString name = stripInvalidFilenameChars(msg.fieldString(0).trimmed());
    const QCborArray hashesArr = msg.fieldArray(1);
    const bool textFormat = msg.fieldBool(2);
    const bool sign = msg.fieldBool(3);
    const bool overwrite = msg.fieldBool(4);

    if (name.isEmpty()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("Collection name required")));
        return;
    }

    if (!theApp.sharedFileList) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503, QStringLiteral("Shared list unavailable")));
        return;
    }

    Collection coll;
    coll.m_name = name;
    coll.m_textFormat = textFormat;

    // Add files by hash
    for (int i = 0; i < hashesArr.size(); ++i) {
        const QString fileHash = hashesArr.at(i).toString();
        const QByteArray hashBytes = QByteArray::fromHex(fileHash.toLatin1());
        if (hashBytes.size() != 16)
            continue;
        const auto* id = reinterpret_cast<const uint8*>(hashBytes.constData());
        KnownFile* kf = theApp.sharedFileList->getFileByID(id);
        // A file picked from the "Known" list need not be shared any more
        if (!kf && theApp.knownFileList)
            kf = theApp.knownFileList->findKnownFileByID(id);
        if (kf)
            coll.addFile(kf, true);
    }

    if (coll.fileCount() == 0) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400, QStringLiteral("No valid files for collection")));
        return;
    }

    // Signing
    evp_pkey_st* signKey = nullptr;
    if (sign && !textFormat) {
        auto* da = DaemonApp::instance();
        if (da && da->coreSession() && da->coreSession()->collectionKeys()) {
            auto* ck = da->coreSession()->collectionKeys();
            signKey = ck->signKey();
            coll.m_authorKey = ck->publicKeyDer();
            coll.m_authorName = thePrefs.nick();
        }
    }

    // Save to incoming directory
    const QString filePath = QDir(thePrefs.incomingDir())
                                 .filePath(name + QStringLiteral(".emulecollection"));

    // MFC asks before replacing a collection of the same name
    // (CollectionCreateDialog.cpp:285-300). The GUI asks; "exists" is its cue.
    if (QFile::exists(filePath)) {
        if (!overwrite) {
            sendMessage(IpcMessage::makeError(msg.seqId(), 409, QStringLiteral("exists")));
            return;
        }
        if (!QFile::remove(filePath)) {
            sendMessage(IpcMessage::makeError(msg.seqId(), 500,
                                              QStringLiteral("Could not delete the existing file")));
            return;
        }
    }

    if (!coll.writeToFile(filePath, signKey)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 500, QStringLiteral("Failed to write collection file")));
        return;
    }

    // Trigger rescan so the new file gets picked up and hashed
    theApp.sharedFileList->reload();

    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// Indexers — the shared newznab/torznab client (700-707)
//
// The API key never travels to the GUI. GetIndexers reports only `hasApiKey`,
// and SetIndexers treats a missing `apiKey` field as "keep the stored one" —
// the same contract GetNewsServers/SetNewsServers established for provider
// passwords.
//
// The key matters more here than a news-server password does, because it rides
// in the *query string* of every request. A URL that reaches the GUI, a log or
// an error message takes the key with it, which is why grabbing a result also
// happens daemon-side: the GUI is never given a download URL to fetch.
// ---------------------------------------------------------------------------

namespace {

QCborMap indexerConfigToCbor(const IndexerConfig& config)
{
    QCborMap out{
        {QStringLiteral("name"),       config.name},
        {QStringLiteral("url"),        config.url},
        {QStringLiteral("kind"),       int(config.kind)},
        {QStringLiteral("enabled"),    config.enabled},
        {QStringLiteral("hasApiKey"),  !config.apiKey.isEmpty()},
        {QStringLiteral("timeoutMs"),  config.timeoutMs},
    };

    // Whether the capabilities have ever been read, so the Options page can show
    // "not probed" rather than an empty category list that looks like a failure.
    const auto* caps = indexer::theIndexerSearchList
                           ? indexer::theIndexerSearchList->capsFor(config.name)
                           : nullptr;
    out.insert(QStringLiteral("capsOk"), caps != nullptr && !caps->isEmpty());
    out.insert(QStringLiteral("capsProbedAt"),
               caps && caps->probedAt.isValid() ? caps->probedAt.toSecsSinceEpoch()
                                                : qint64(0));
    return out;
}

IndexerConfig indexerConfigFromCbor(const QCborMap& m)
{
    IndexerConfig config;
    config.name = m.value(QStringLiteral("name")).toString().trimmed();
    config.url = m.value(QStringLiteral("url")).toString().trimmed();
    config.kind = static_cast<IndexerKind>(
        m.value(QStringLiteral("kind")).toInteger(int(IndexerKind::Newznab)));
    config.enabled = m.value(QStringLiteral("enabled")).toBool(true);
    config.timeoutMs = int(m.value(QStringLiteral("timeoutMs"))
                               .toInteger(thePrefs.indexerTimeoutSeconds() * 1000));
    return config;
}

QCborMap indexerFeedToCbor(const IndexerFeed& feed, const indexer::IndexerFeedStatus& status)
{
    QCborArray categories;
    for (const int cat : feed.categories)
        categories.append(cat);

    QCborArray indexers;
    for (const auto& name : feed.indexers)
        indexers.append(name);

    // The URL is redacted, never sent whole. It carries the API key in its query
    // — the same rule as GetIndexers and GetNewsServers, and for the same
    // reason: a secret the GUI never holds cannot leak through a screenshot, a
    // log, or an IPC session on a non-loopback socket.
    return QCborMap{
        {QStringLiteral("name"),            feed.name},
        {QStringLiteral("kind"),            indexerFeedKindToString(feed.kind)},
        {QStringLiteral("enabled"),         feed.enabled},
        {QStringLiteral("query"),           feed.query},
        {QStringLiteral("categories"),      categories},
        {QStringLiteral("indexers"),        indexers},
        {QStringLiteral("url"),             indexer::redactApiKey(QUrl(feed.url))},
        {QStringLiteral("hasUrl"),          !feed.url.isEmpty()},
        {QStringLiteral("network"),         indexerFeedNetworkToString(feed.network)},
        {QStringLiteral("accept"),          feed.accept},
        {QStringLiteral("reject"),          feed.reject},
        {QStringLiteral("minSize"),         feed.minSize},
        {QStringLiteral("maxSize"),         feed.maxSize},
        {QStringLiteral("maxAgeDays"),      feed.maxAgeDays},
        {QStringLiteral("intervalMinutes"), feed.intervalMinutes},
        {QStringLiteral("grabExisting"),    feed.grabExisting},
        {QStringLiteral("listOnly"),        feed.listOnly},
        {QStringLiteral("historyLimit"),    feed.historyLimit},
        {QStringLiteral("downloadCategory"), feed.downloadCategory},
        {QStringLiteral("lastPolled"),
         status.lastPolled.isValid() ? status.lastPolled.toSecsSinceEpoch() : qint64(0)},
        {QStringLiteral("lastError"),       status.lastError},
        {QStringLiteral("lastMatched"),     status.lastMatched},
        {QStringLiteral("seenCount"),       status.seenCount},
        {QStringLiteral("itemCount"),       status.itemCount},
        {QStringLiteral("polling"),         status.polling},
    };
}

IndexerFeed indexerFeedFromCbor(const QCborMap& map)
{
    IndexerFeed feed;
    feed.name = map.value(QStringLiteral("name")).toString().trimmed();
    feed.kind = indexerFeedKindFromString(map.value(QStringLiteral("kind")).toString());
    feed.enabled = map.value(QStringLiteral("enabled")).toBool(true);
    feed.query = map.value(QStringLiteral("query")).toString();
    feed.accept = map.value(QStringLiteral("accept")).toString();
    feed.reject = map.value(QStringLiteral("reject")).toString();
    feed.minSize = map.value(QStringLiteral("minSize")).toInteger(0);
    feed.maxSize = map.value(QStringLiteral("maxSize")).toInteger(0);
    feed.maxAgeDays = int(map.value(QStringLiteral("maxAgeDays")).toInteger(0));
    feed.intervalMinutes = int(map.value(QStringLiteral("intervalMinutes")).toInteger(30));
    feed.grabExisting = map.value(QStringLiteral("grabExisting")).toBool(false);
    feed.listOnly = map.value(QStringLiteral("listOnly")).toBool(false);
    feed.historyLimit =
        int(map.value(QStringLiteral("historyLimit")).toInteger(IndexerFeed::kDefaultHistory));
    feed.network = indexerFeedNetworkFromString(map.value(QStringLiteral("network")).toString());
    feed.downloadCategory = int(map.value(QStringLiteral("downloadCategory")).toInteger(0));

    for (const auto& cat : map.value(QStringLiteral("categories")).toArray())
        feed.categories.append(int(cat.toInteger(0)));
    for (const auto& name : map.value(QStringLiteral("indexers")).toArray())
        feed.indexers.append(name.toString());

    // `url` is filled in by the caller from the stored value when absent.
    return feed;
}

QCborMap indexerCapsToCbor(const indexer::IndexerCaps& caps)
{
    QCborArray modes;
    for (auto it = caps.modes.constBegin(); it != caps.modes.constEnd(); ++it) {
        QCborArray params;
        for (const auto& param : it->supportedParams)
            params.append(param);
        modes.append(QCborMap{
            {QStringLiteral("name"),      it.key()},
            {QStringLiteral("available"), it->available},
            {QStringLiteral("params"),    params},
        });
    }

    QCborArray categories;
    for (const auto& cat : caps.categories) {
        QCborArray subs;
        for (const auto& sub : cat.subcategories) {
            subs.append(QCborMap{{QStringLiteral("id"), sub.id},
                                 {QStringLiteral("name"), sub.name}});
        }
        categories.append(QCborMap{
            {QStringLiteral("id"),      cat.id},
            {QStringLiteral("name"),    cat.name},
            {QStringLiteral("subcats"), subs},
        });
    }

    return QCborMap{
        {QStringLiteral("serverTitle"),  caps.serverTitle},
        {QStringLiteral("limitMax"),     caps.limitMax},
        {QStringLiteral("limitDefault"), caps.limitDefault},
        {QStringLiteral("probedAt"),
         caps.probedAt.isValid() ? caps.probedAt.toSecsSinceEpoch() : qint64(0)},
        {QStringLiteral("modes"),        modes},
        {QStringLiteral("categories"),   categories},
    };
}

} // namespace

/// One result row. Defined outside the anonymous namespace because DaemonApp's
/// push path must produce exactly the same shape — two spellings of a row is how
/// a column ends up empty in one code path and populated in the other.
QCborMap indexerResultToCbor(const indexer::IndexerResult& result, const QString& expression)
{
    // Deliberately no downloadUrl and no magnet: the URL carries the API key.
    // The GUI asks for a row by id and the daemon does the fetching.
    QCborMap row{
        {QStringLiteral("id"),        result.id},
        {QStringLiteral("indexer"),   result.indexerName},
        {QStringLiteral("title"),     result.title},
        {QStringLiteral("size"),      result.size},
        {QStringLiteral("published"),
         result.published.isValid() ? result.published.toSecsSinceEpoch() : qint64(0)},
        {QStringLiteral("ageDays"),   result.ageDays()},
        {QStringLiteral("category"),  result.category},
        {QStringLiteral("audioLanguages"), QCborArray::fromStringList(result.audioLanguages)},
        {QStringLiteral("subtitleLanguages"), QCborArray::fromStringList(result.subtitleLanguages)},
        {QStringLiteral("videoQuality"), QCborArray::fromStringList(result.videoQuality())},
        {QStringLiteral("grabs"),     result.grabs},
        {QStringLiteral("files"),     result.files},
        {QStringLiteral("password"),  result.passwordProtected},
        {QStringLiteral("seeders"),   result.seeders},
        {QStringLiteral("peers"),     result.peers},
        {QStringLiteral("isUsenet"),  result.isUsenet()},
        // GetKnownTypes key; empty: Usenet, or no info hash stated
        {QStringLiteral("torrentId"), result.torrentId()},
        // a .torrent/.nzb to fetch, not just a magnet: what Details needs
        {QStringLiteral("hasFile"),
         result.downloadUrl.isValid() && !result.downloadUrl.isEmpty()
             && result.downloadUrl.scheme().compare(QLatin1StringView("magnet"), Qt::CaseInsensitive) != 0},
    };
    // A password the indexer hands over is no obstacle, and an unknown flag no finding.
    insertFakeVerdict(row, assessFile(
        listingInput(result.title, static_cast<uint64>(std::max<qint64>(result.size, 0)), {},
                     result.passwordStated && result.password.isEmpty(), expression),
        activeFakeFileRules()));
    return row;
}

void IpcClientHandler::handleGetIndexers(const IpcMessage& msg)
{
    QCborArray out;
    for (const auto& config : thePrefs.indexers())
        out.append(indexerConfigToCbor(config));

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(out)));
}

void IpcClientHandler::handleSetIndexers(const IpcMessage& msg)
{
    const QCborArray incoming = msg.fieldArray(0);
    QList<IndexerConfig> configs;
    configs.reserve(int(incoming.size()));
    for (const auto& value : incoming) {
        if (!value.isMap())
            continue;
        const QCborMap map = value.toMap();
        IndexerConfig config = indexerConfigFromCbor(map);
        if (map.contains(QStringLiteral("apiKey")))
            config.apiKey = map.value(QStringLiteral("apiKey")).toString();
        else
            config.apiKey = storedIndexerKey(config);
        configs.append(config);
    }

    // shared with the REST API: count, name, URL, unique names
    if (const QString error = saveIndexerConfigs(configs); !error.isEmpty()) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(error)));
        return;
    }

    emit indexerConfigChanged();

    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleGetIndexerFeeds(const IpcMessage& msg)
{
    QCborArray out;
    for (const auto& feed : thePrefs.indexerFeeds()) {
        const indexer::IndexerFeedStatus status =
            indexer::theIndexerFeeds ? indexer::theIndexerFeeds->statusFor(feed.name)
                                     : indexer::IndexerFeedStatus{};
        out.append(indexerFeedToCbor(feed, status));
    }

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(out)));
}

void IpcClientHandler::handleSetIndexerFeeds(const IpcMessage& msg)
{
    const QCborArray incoming = msg.fieldArray(0);
    if (incoming.size() > Preferences::kMaxFeeds) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false,
            QCborValue(tr("At most %1 feeds can be configured.").arg(Preferences::kMaxFeeds))));
        return;
    }

    QHash<QString, QString> storedUrls;
    for (const auto& existing : thePrefs.indexerFeeds())
        storedUrls.insert(existing.key(), existing.url);

    QList<IndexerFeed> feeds;
    feeds.reserve(int(incoming.size()));
    for (const auto& value : incoming) {
        if (!value.isMap())
            continue;
        const QCborMap map = value.toMap();
        IndexerFeed feed = indexerFeedFromCbor(map);

        if (feed.name.isEmpty()) {
            sendMessage(IpcMessage::makeResult(
                msg.seqId(), false, QCborValue(tr("A feed needs a name."))));
            return;
        }

        // Absent means "keep what is stored" — the GUI was only ever shown a
        // redacted URL, so it cannot send the real one back.
        if (map.contains(QStringLiteral("url")))
            feed.url = map.value(QStringLiteral("url")).toString().trimmed();
        else
            feed.url = storedUrls.value(feed.key());

        if (feed.kind == IndexerFeedKind::Url && !feed.feedUrl().isValid()) {
            sendMessage(IpcMessage::makeResult(
                msg.seqId(), false,
                QCborValue(tr("\"%1\" needs a usable http or https feed URL.").arg(feed.name))));
            return;
        }

        // Reported, not clamped silently: a user who typed five minutes should
        // learn why they got fifteen rather than watch the field change.
        if (feed.intervalMinutes < IndexerFeed::kMinIntervalMinutes) {
            sendMessage(IpcMessage::makeResult(
                msg.seqId(), false,
                QCborValue(tr("A feed cannot be checked more often than every %1 minutes.")
                               .arg(IndexerFeed::kMinIntervalMinutes))));
            return;
        }

        feeds.append(feed);
    }

    thePrefs.setIndexerFeeds(feeds);
    if (!thePrefs.save()) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false, QCborValue(tr("Could not write preferences.yml."))));
        return;
    }

    // The same route SetIndexers takes, rather than reaching into the poller
    // here: IpcServer forwards it to DaemonApp::applyIndexerConfig(), which
    // re-applies both lists. That is also what drops the sidecars of feeds the
    // user deleted, so a later feed reusing a name seeds its own history rather
    // than inheriting a stranger's.
    emit indexerConfigChanged();

    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handlePollIndexerFeedNow(const IpcMessage& msg)
{
    if (!indexer::theIndexerFeeds) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false, QCborValue(tr("Feeds are not running."))));
        return;
    }

    QString error;
    if (!indexer::theIndexerFeeds->pollNow(msg.fieldString(0), error)) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(error)));
        return;
    }

    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleShowIndexerFeed(const IpcMessage& msg)
{
    const QString name = msg.fieldString(0);
    const auto* items = indexer::theIndexerFeeds && indexer::theIndexerSearchList
                            ? indexer::theIndexerFeeds->items(name) : nullptr;
    if (!items) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false,
            QCborValue(indexer::theIndexerFeeds ? tr("There is no feed called \"%1\".").arg(name)
                                                : tr("Feeds are not running."))));
        return;
    }

    QString query;
    IndexerFeedNetwork network = IndexerFeedNetwork::Auto;
    const auto feeds = thePrefs.indexerFeeds();
    const QString key = IndexerFeed{.name = name}.key();
    for (const auto& feed : feeds) {
        if (feed.key() == key) {
            query = feed.kind == IndexerFeedKind::SavedSearch ? feed.query : QString();
            network = feed.kind == IndexerFeedKind::Url ? feed.network : IndexerFeedNetwork::Auto;
        }
    }

    // which columns the tab shows: what the feed says, else what most rows are
    bool torrents = network == IndexerFeedNetwork::BitTorrent;
    if (network == IndexerFeedNetwork::Auto) {
        const auto usenet = std::ranges::count_if(
            *items, [](const indexer::IndexerResult& row) { return row.isUsenet(); });
        torrents = usenet * 2 < items->size();
    }

    const quint32 id = indexer::theIndexerSearchList->openFeed(name, query, torrents, *items);
    IpcMessage reply = IpcMessage::makeResult(msg.seqId(), true, QCborValue(static_cast<qint64>(id)));
    reply.append(torrents);
    reply.append(static_cast<qint64>(items->size()));
    reply.append(indexer::theIndexerFeeds->statusFor(name).lastError);
    const bool empty = items->isEmpty();
    sendMessage(std::move(reply));

    // nothing kept yet: fetch it, the rows reach the open search when they arrive
    if (empty) {
        QString error;
        indexer::theIndexerFeeds->pollNow(name, error);
    }
}

void IpcClientHandler::handleGetArrFeedStatus(const IpcMessage& msg)
{
    const ArrWanted* wanted = theArrWanted;
    QCborArray sources, titles;
    if (wanted) {
        for (const ArrWanted::Source& s : wanted->sources()) {
            sources.append(QCborMap{
                {QStringLiteral("name"), s.name},
                {QStringLiteral("kind"), s.radarr ? QStringLiteral("radarr") : QStringLiteral("sonarr")},
                {QStringLiteral("lastPolled"), s.lastPolled.isValid() ? s.lastPolled.toSecsSinceEpoch() : qint64(0)},
                {QStringLiteral("error"), s.error},
                {QStringLiteral("wanted"), s.wanted},
            });
        }
        for (const ArrSearchBridge::WantedStatus& t : wanted->bridge()->wantedStatus()) {
            QStringList detail;
            if (t.term.episodes.isEmpty() && t.term.year > 0)
                detail << QString::number(t.term.year);
            constexpr qsizetype kShown = 5;
            for (const arr::Episode& e : t.term.episodes.first(std::min(kShown, t.term.episodes.size())))
                detail << arr::episodeCode(e);
            if (const auto more = t.term.episodes.size() - kShown; more > 0)
                detail << QStringLiteral("+%1").arg(more);
            titles.append(QCborMap{
                {QStringLiteral("title"), t.term.title},
                {QStringLiteral("detail"), detail.join(QStringLiteral(", "))},
                {QStringLiteral("source"), t.term.source},
                {QStringLiteral("searched"), t.searchedAt / 1000},
                {QStringLiteral("searching"), t.searching},
                {QStringLiteral("hits"), t.hits},
            });
        }
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(QCborMap{
        {QStringLiteral("on"), wanted && wanted->isOn()},
        {QStringLiteral("polling"), wanted && wanted->isPolling()},
        {QStringLiteral("kad"), gatherAutoSearchState().kadConnected},
        {QStringLiteral("feedRows"), wanted ? wanted->bridge()->feedSize() : 0},
        {QStringLiteral("sources"), sources},
        {QStringLiteral("titles"), titles},
    })));
}

void IpcClientHandler::handlePollArrWanted(const IpcMessage& msg)
{
    const bool ok = theArrWanted && theArrWanted->pollNow();
    sendMessage(IpcMessage::makeResult(msg.seqId(), ok,
                                       ok ? QCborValue() : QCborValue(tr("The feed for Sonarr and Radarr is off."))));
}

void IpcClientHandler::handleTestIndexer(const IpcMessage& msg)
{
    const QCborMap map = msg.fieldMap(0);
    IndexerConfig config = indexerConfigFromCbor(map);

    // Same escape hatch TestNewsServer has: an entry with no key in the form is
    // testing the stored one, or Test would be unusable on an account whose
    // secret the GUI was never given.
    if (map.contains(QStringLiteral("apiKey"))) {
        config.apiKey = map.value(QStringLiteral("apiKey")).toString();
    } else {
        config.apiKey = storedIndexerKey(config);
    }

    // QPointer, not this: the probe is a network round trip and the client may
    // disconnect during it. Same reasoning as handleTestNewsServer.
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();

    const QString error = testIndexerAccount(config, [self, seqId](const IndexerTestOutcome& out) {
        if (!self)
            return;
        QCborArray payload;
        payload.append(out.ok);
        payload.append(out.message);
        payload.append(out.error);
        self->sendMessage(IpcMessage::makeResult(seqId, true, QCborValue(payload)));
    });
    if (!error.isEmpty())
        sendMessage(IpcMessage::makeResult(seqId, false, QCborValue(error)));
}

void IpcClientHandler::handleGetIndexerCaps(const IpcMessage& msg)
{
    if (!indexer::theIndexerSearchList) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false,
                                           QCborValue(tr("The daemon is still starting."))));
        return;
    }

    const QString name = msg.fieldString(0);
    const auto* caps = indexer::theIndexerSearchList->capsFor(name);
    if (!caps) {
        // Not an error: nothing has been probed yet, and a search still works —
        // it simply goes out ungated.
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(QCborMap{})));
        return;
    }

    sendMessage(IpcMessage::makeResult(msg.seqId(), true,
                                       QCborValue(indexerCapsToCbor(*caps))));
}

void IpcClientHandler::handleStartIndexerSearch(const IpcMessage& msg)
{
    indexer::IndexerQuery query;
    query.text = msg.fieldString(0);
    for (const auto& value : msg.fieldArray(1))
        query.categories.append(int(value.toInteger()));
    query.mode = msg.fieldString(2);
    // fields 5-7: season, episode, IMDb id (digits only, "tt" dropped)
    query.season = msg.fieldString(5);
    query.episode = msg.fieldString(6);
    query.imdbId = msg.fieldString(7);
    // fields 8-9: size bounds in bytes, filtered here (no newznab parameter)
    query.minSize = msg.fieldInt(8);
    query.maxSize = msg.fieldInt(9);
    // fields 10-13: languages and video quality, filtered here too
    query.media = mediaFilterFrom(msg, 10);

    QStringList only;
    for (const auto& value : msg.fieldArray(3))
        only.append(value.toString());

    // field 4: 0 Usenet (newznab), 1 torrents (torznab)
    const IndexerStartResult started =
        startIndexerSearch(std::move(query), msg.fieldInt(4) == int(IndexerKind::Torznab), only);
    if (started.id == 0) {
        IpcMessage reply = IpcMessage::makeResult(msg.seqId(), false, QCborValue(started.error));
        // nothing configured for this network: field 2 tells the GUI to offer the Options page
        if (started.noIndexer)
            reply.append(QStringLiteral("noIndexer"));
        sendMessage(std::move(reply));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true,
                                       QCborValue(static_cast<qint64>(started.id))));
}

void IpcClientHandler::handleStopIndexerSearch(const IpcMessage& msg)
{
    const bool ok = indexer::theIndexerSearchList
                    && indexer::theIndexerSearchList->stopSearch(
                        static_cast<quint32>(msg.fieldInt(0)));
    sendMessage(IpcMessage::makeResult(msg.seqId(), ok));
}

void IpcClientHandler::handleRemoveIndexerSearch(const IpcMessage& msg)
{
    const bool ok = indexer::theIndexerSearchList
                    && indexer::theIndexerSearchList->removeSearch(
                        static_cast<quint32>(msg.fieldInt(0)));
    sendMessage(IpcMessage::makeResult(msg.seqId(), ok));
}

namespace {

/// The three queue choices an add may carry, from @p first onward. Positional
/// and optional, so a GUI that predates them sends nothing and gets exactly the
/// behaviour it had: no category (auto-categorisation runs), normal priority,
/// not paused. Shared by AddNzb, AddNzbUrl and GrabIndexerResult so the three
/// cannot drift.
struct AddChoices {
    int category = 0;
    int priority = 0;
    bool paused = false;
};

AddChoices readAddChoices(const IpcMessage& msg, int first)
{
    return {int(msg.fieldInt(first)), int(msg.fieldInt(first + 1)),
            msg.fieldBool(first + 2)};
}

/// Whether @p category names a real one. Mirrors SetUsenetItemCategory, which
/// answers 400 rather than silently filing a release somewhere else.
bool categoryExists(int category)
{
    return category >= 0 && category < int(thePrefs.categoryCount());
}

} // namespace

void IpcClientHandler::handleGrabIndexerResult(const IpcMessage& msg)
{
    // the Usenet engine is checked once the payload says it is an .nzb
    if (!indexer::theIndexerSearchList) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false,
                                           QCborValue(tr("No indexer is configured."))));
        return;
    }

    const auto searchId = static_cast<quint32>(msg.fieldInt(0));
    const QString resultId = msg.fieldString(1);
    // The user was shown the row's Known column, asked, and said yes. Carried
    // through the fetch so the answer survives it — re-grabbing to ask a second
    // time would spend another of the indexer's daily grabs.
    const bool force = msg.fieldBool(2);
    // Fields 3-5: Download To picks a category; the other two are there so the
    // three add paths carry the same shape.
    const AddChoices choices = readAddChoices(msg, 3);
    if (!categoryExists(choices.category)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
                                          QStringLiteral("Unknown category")));
        return;
    }

    // field 6: the files checked in the Details window; empty = all
    QList<int> kept;
    for (const QCborValue& v : msg.field(6).toArray())
        kept.append(int(v.toInteger(-1)));
    // fields 7, 8: archive entries to extract and an archive password (hoster.md §6.1)
    const QHash<QString, QStringList> keptEntries = ArchiveContentsBridge::entriesFromCbor(msg.field(7).toMap());
    const QString entryPassword = msg.fieldString(8);

    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    grabIndexerResult(
        {.searchId = searchId, .resultId = resultId, .force = force, .category = choices.category,
         .priority = choices.priority, .paused = choices.paused, .keptFiles = kept,
         .keptEntries = keptEntries, .entryPassword = entryPassword},
        [self, seqId](const IndexerGrabOutcome& out) {
        if (!self)
            return;
        switch (out.target) {
        case IndexerGrabOutcome::Target::Torrent: {
            IpcMessage reply = IpcMessage::makeResult(seqId, out.ok, QCborValue(out.ok ? out.id : out.error));
            reply.append(QStringLiteral("torrent"));
            self->sendMessage(std::move(reply));
            return;
        }
        case IndexerGrabOutcome::Target::Ed2k:
        case IndexerGrabOutcome::Target::Ed3k: {
            IpcMessage reply = IpcMessage::makeResult(seqId, out.ok, QCborValue(out.ok ? out.id : out.error));
            reply.append(out.target == IndexerGrabOutcome::Target::Ed3k ? QStringLiteral("ed3k") : QStringLiteral("ed2k"));
            self->sendMessage(std::move(reply));
            return;
        }
        case IndexerGrabOutcome::Target::Usenet:
            self->replyAddNzb(seqId, out.id, out.error, usenet::UsenetAddOutcome(out.usenetOutcome));
            return;
        case IndexerGrabOutcome::Target::None:
            self->sendMessage(IpcMessage::makeResult(seqId, false, QCborValue(out.error)));
            return;
        }
    });
}

void IpcClientHandler::handleInspectIndexerResult(const IpcMessage& msg)
{
    if (!indexer::theIndexerSearchList) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false,
                                           QCborValue(tr("No indexer is configured."))));
        return;
    }

    const auto searchId = static_cast<quint32>(msg.fieldInt(0));
    const QString resultId = msg.fieldString(1);
    const bool raw = msg.fieldCount() > 2 && msg.fieldBool(2);
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();

    const auto source = indexer::theIndexerSearchList->grabSource(searchId, resultId);
    const QUrl coverUrl = source ? source->coverUrl : QUrl();
    indexer::theIndexerSearchList->grab(
        searchId, resultId,
        [self, seqId, raw, coverUrl](bool ok, const QByteArray& payload, const QString& name, const QString&,
                           const QString& error) {
        if (!self)
            return;
        if (!ok || payload.isEmpty()) {
            self->sendMessage(IpcMessage::makeResult(
                seqId, false, QCborValue(error.isEmpty() ? tr("The indexer returned no file.") : error)));
            return;
        }
        if (isFileLinkPayload(payload)) {
            self->sendMessage(IpcMessage::makeResult(
                seqId, false, QCborValue(tr("This result is an ed2k or ed3k link, there is no file to show."))));
            return;
        }
        // Save File... in the search menu: the bytes as served, for another client
        if (raw) {
            const bool magnet = isMagnetPayload(payload);
            const bool torrent = !magnet && isTorrentPayload(payload);
            QCborMap out{{QStringLiteral("kind"), magnet    ? QStringLiteral("magnet")
                                                  : torrent ? QStringLiteral("torrent")
                                                            : QStringLiteral("nzb")}};
            if (magnet) {
                out.insert(QStringLiteral("magnet"), QString::fromUtf8(payload).trimmed());
            } else {
                out.insert(QStringLiteral("content"), payload);
                out.insert(QStringLiteral("fileName"), name);
            }
            // a torrent's info hashes: Copy Magnet Link on a row with a .torrent
            if (torrent) {
                QString inspectError;
                const QCborMap info = BtBridge::inspectTorrent(payload, inspectError);
                for (const auto* key : {"infoHashV1", "infoHashV2", "name"})
                    out.insert(QLatin1StringView(key), info.value(QLatin1StringView(key)));
            }
            self->sendMessage(IpcMessage::makeResult(seqId, true, out));
            return;
        }
        if (isMagnetPayload(payload)) {
            self->sendMessage(IpcMessage::makeResult(
                seqId, false,
                QCborValue(tr("This result is a magnet link. Its file list is known once the torrent is added."))));
            return;
        }
        const bool torrent = isTorrentPayload(payload);
        QString inspectError;
        const QCborMap inspection = torrent ? BtBridge::inspectTorrent(payload, inspectError)
                                            : UsenetBridge::inspectNzb(payload, name, inspectError);
        if (inspection.isEmpty()) {
            self->sendMessage(IpcMessage::makeResult(
                seqId, false,
                QCborValue(inspectError.isEmpty() ? tr("The file could not be read.") : inspectError)));
            return;
        }
        // the core fetches it: the GUI only learns that there is one
        if (!torrent && !coverUrl.isEmpty())
            UsenetBridge::setPreviewCover(inspection.value(QStringLiteral("previewToken")).toString(), coverUrl);
        self->sendMessage(IpcMessage::makeResult(
            seqId, true,
            QCborMap{{QStringLiteral("kind"), torrent ? QStringLiteral("torrent") : QStringLiteral("nzb")},
                     {QStringLiteral("inspection"), inspection},
                     {QStringLiteral("coverUrl"), indexer::redactApiKey(coverUrl)}}));
    });
}

// ---------------------------------------------------------------------------
// Usenet — news server configuration (720-722)
//
// The password never travels to the GUI. GetNewsServers reports only
// `hasPassword`, and SetNewsServers treats a missing `password` field as "keep
// the stored one". That is what lets the Options page round-trip a list whose
// secrets it was never given, and it means a GUI screenshot, an IPC log or a
// session on a non-loopback socket cannot carry a provider credential.
// ---------------------------------------------------------------------------

namespace {

/// Everything except the password. Shared by the get and the test paths so the
/// two cannot drift into disagreeing about field names.
/// One account row. @p periodBytes / @p totalBytes / @p periodStart are the
/// daemon's own measurements and travel **out only** — newsServerFromCbor()
/// ignores them, exactly as it ignores `hasPassword`. Passing them in rather
/// than reading the engine here keeps one serializer, so the get and the set
/// cannot drift into disagreeing about field names.
QCborMap newsServerToCbor(const NewsServer& s, qint64 periodBytes = 0,
                          qint64 totalBytes = 0, const QString& periodStart = {},
                          const QString& resetsOn = {}, bool overQuota = false)
{
    return QCborMap{
        {QStringLiteral("name"),             s.name},
        {QStringLiteral("host"),             s.host},
        {QStringLiteral("port"),             int(s.port)},
        {QStringLiteral("tls"),              int(s.tlsMode)},
        {QStringLiteral("user"),             s.user},
        {QStringLiteral("hasPassword"),      !s.pass.isEmpty()},
        {QStringLiteral("level"),            s.level},
        {QStringLiteral("group"),            s.group},
        {QStringLiteral("optional"),         s.optional},
        {QStringLiteral("retention"),        s.retention},
        {QStringLiteral("joinGroup"),        s.joinGroup},
        {QStringLiteral("maxConnections"),   s.maxConnections},
        {QStringLiteral("certVerification"), int(s.certVerification)},
        {QStringLiteral("enabled"),          s.enabled},
        {QStringLiteral("accountId"),        s.accountId},
        {QStringLiteral("quotaKind"),        int(s.quotaKind)},
        {QStringLiteral("quotaBytes"),       s.quotaBytes},
        {QStringLiteral("quotaResetDay"),    s.quotaResetDay},
        {QStringLiteral("quotaFallThrough"), s.quotaFallThrough},
        // Read-only, like hasPassword.
        {QStringLiteral("periodBytes"),      periodBytes},
        {QStringLiteral("totalBytes"),       totalBytes},
        {QStringLiteral("periodStart"),      periodStart},
        {QStringLiteral("resetsOn"),         resetsOn},
        {QStringLiteral("overQuota"),        overQuota},
    };
}

NewsServer newsServerFromCbor(const QCborMap& m)
{
    NewsServer s;
    s.name = m.value(QStringLiteral("name")).toString().trimmed();
    s.host = m.value(QStringLiteral("host")).toString().trimmed();
    s.port = static_cast<quint16>(
        m.value(QStringLiteral("port")).toInteger(kDefaultNntpTlsPort));
    s.tlsMode = static_cast<NntpTlsMode>(
        m.value(QStringLiteral("tls")).toInteger(int(NntpTlsMode::Implicit)));
    s.user = m.value(QStringLiteral("user")).toString();
    s.level = int(m.value(QStringLiteral("level")).toInteger(0));
    s.group = int(m.value(QStringLiteral("group")).toInteger(0));
    s.optional = m.value(QStringLiteral("optional")).toBool(false);
    s.retention = int(m.value(QStringLiteral("retention")).toInteger(0));
    s.joinGroup = m.value(QStringLiteral("joinGroup")).toBool(false);
    s.maxConnections = int(m.value(QStringLiteral("maxConnections")).toInteger(kDefaultMaxConnections));
    s.certVerification = static_cast<NntpCertVerification>(
        m.value(QStringLiteral("certVerification"))
            .toInteger(int(NntpCertVerification::Strict)));
    s.enabled = m.value(QStringLiteral("enabled")).toBool(true);
    s.accountId = m.value(QStringLiteral("accountId")).toString().trimmed();
    s.quotaKind = static_cast<NntpQuotaKind>(
        m.value(QStringLiteral("quotaKind")).toInteger(int(NntpQuotaKind::None)));
    s.quotaBytes = m.value(QStringLiteral("quotaBytes")).toInteger(0);
    s.quotaResetDay =
        std::clamp(int(m.value(QStringLiteral("quotaResetDay")).toInteger(1)), 1, 31);
    s.quotaFallThrough = m.value(QStringLiteral("quotaFallThrough")).toBool(false);
    // periodBytes / totalBytes / periodStart / resetsOn / overQuota are the
    // daemon's own measurements and are deliberately not read back.
    return s;
}

} // namespace

namespace {

/// One account with the engine's meter figures, when there is an engine. Shared
/// by GetNewsServers and GetUsenetStats so both carry the same numbers.
QCborMap newsServerRow(const NewsServer& server, const usenet::UsenetQueue* queue)
{
    if (!queue)
        return newsServerToCbor(server);

    const auto& usage = queue->usage();
    const QDate start = usage.periodStart(server.accountId);
    const QDate next = server.quotaKind == NntpQuotaKind::Monthly
        ? usenet::nntpQuotaNextReset(server.quotaResetDay, QDate::currentDate())
        : QDate();

    // The reset date is computed here so the GUI never re-implements the
    // short-month clamp — a plan billed on the 31st resets on the 28th in
    // February, and two copies of that rule would eventually disagree.
    return newsServerToCbor(
        server, usage.periodBytes(server.accountId), usage.totalBytes(server.accountId),
        start.isValid() ? start.toString(Qt::ISODate) : QString(),
        next.isValid() ? next.toString(Qt::ISODate) : QString(),
        queue->isOverQuota(server));
}

} // namespace

void IpcClientHandler::handleGetNewsServers(const IpcMessage& msg)
{
    const auto* queue = usenet::theUsenetSession ? usenet::theUsenetSession->queue() : nullptr;

    QCborArray out;
    for (const auto& server : thePrefs.usenetServers())
        out.append(newsServerRow(server, queue));

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(out)));
}

void IpcClientHandler::handleGetUsenetStats(const IpcMessage& msg)
{
    const auto* session = usenet::theUsenetSession;
    const auto* queue = session ? session->queue() : nullptr;
    const auto* stats = theApp.statistics;

    // Usenet and indexer counters are core's, so they read the same whether or
    // not the engine is running; only the live figures need the queue.
    QCborMap usenetMap;
    usenetMap.insert(QStringLiteral("session"),
                     countersToCbor(stats ? stats->usenetSession() : UsenetCounters{}));
    usenetMap.insert(QStringLiteral("cumulative"),
                     countersToCbor(stats ? stats->cumulativeUsenet() : thePrefs.cumUsenet()));

    QCborMap current;
    current.insert(QStringLiteral("running"), queue && queue->isRunning());
    current.insert(QStringLiteral("downRate"), queue ? queue->currentRate() : qint64(0));
    current.insert(QStringLiteral("limitKb"),
                   BandwidthCoordinator::instance()
                       ? BandwidthCoordinator::instance()->snapshot().usenetDownKb
                       : qint64(0));
    current.insert(QStringLiteral("activeConnections"), queue ? queue->activeFetches() : 0);
    current.insert(QStringLiteral("openConnections"), usenet::NntpSocket::openConnectionCount());
    current.insert(QStringLiteral("paused"), UsenetBridge::enginePaused());

    const usenet::UsenetQueueSummary summary =
        queue ? usenet::summarizeQueue(queue->items()) : usenet::UsenetQueueSummary{};
    current.insert(QStringLiteral("queue"), QCborMap{
        {QStringLiteral("count"),           summary.count},
        {QStringLiteral("downloading"),     summary.downloading},
        {QStringLiteral("queued"),          summary.queued},
        {QStringLiteral("paused"),          summary.paused},
        {QStringLiteral("checking"),        summary.checking},
        {QStringLiteral("postProcessing"),  summary.postProcessing},
        {QStringLiteral("failed"),          summary.failed},
        {QStringLiteral("complete"),        summary.complete},
        {QStringLiteral("totalBytes"),      summary.totalBytes},
        {QStringLiteral("downloadedBytes"), summary.downloadedBytes},
        {QStringLiteral("leftBytes"),       summary.leftBytes},
    });
    usenetMap.insert(QStringLiteral("current"), current);

    const QHash<QString, int> open = usenet::NntpSocket::openConnectionsByAccount();
    QCborArray servers;
    for (const auto& server : thePrefs.usenetServers()) {
        QCborMap row = newsServerRow(server, queue);
        row.insert(QStringLiteral("openConnections"), open.value(server.accountId));
        row.insert(QStringLiteral("session"),
                   countersToCbor(queue ? queue->stats().servers().value(server.accountId)
                                        : UsenetServerCounters{}));
        servers.append(row);
    }
    usenetMap.insert(QStringLiteral("servers"), servers);

    QCborMap indexerMap;
    indexerMap.insert(QStringLiteral("session"),
                      countersToCbor(stats ? stats->indexerSession() : IndexerCounters{}));
    indexerMap.insert(QStringLiteral("cumulative"),
                      countersToCbor(stats ? stats->cumulativeIndexer() : thePrefs.cumIndexer()));

    QCborMap out;
    out.insert(QStringLiteral("usenet"), usenetMap);
    out.insert(QStringLiteral("indexer"), indexerMap);
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(out)));
}

void IpcClientHandler::handleSetNewsServerUsage(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false,
                                           QCborValue(tr("The Usenet engine is not running."))));
        return;
    }

    const QString accountId = msg.fieldString(0);
    const qint64 periodBytes = msg.fieldInt(1);
    const qint64 totalBytes = msg.fieldInt(2);

    if (!usenet::theUsenetSession->queue()->setAccountUsage(accountId, periodBytes, totalBytes)) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false, QCborValue(tr("No usage is recorded for that account."))));
        return;
    }

    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetNewsServers(const IpcMessage& msg)
{
    const QCborArray incoming = msg.fieldArray(0);
    if (incoming.size() > Preferences::kMaxUsenetServers) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false,
            QCborValue(tr("At most %1 news servers can be configured.")
                           .arg(Preferences::kMaxUsenetServers))));
        return;
    }

    QList<NewsServer> servers;
    servers.reserve(int(incoming.size()));
    for (const auto& value : incoming) {
        if (!value.isMap())
            continue;
        const QCborMap map = value.toMap();
        NewsServer server = newsServerFromCbor(map);
        if (server.host.isEmpty()) {
            sendMessage(IpcMessage::makeResult(
                msg.seqId(), false, QCborValue(tr("A news server needs a host name."))));
            return;
        }

        // no password sent: the one already on disk
        server.pass = map.contains(QStringLiteral("password")) ? map.value(QStringLiteral("password")).toString()
                                                               : UsenetBridge::storedServerPassword(server);

        servers.append(server);
    }

    thePrefs.setUsenetServers(servers);
    if (!thePrefs.save()) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false, QCborValue(tr("Could not write preferences.yml."))));
        return;
    }

    // Same route webServerConfigChanged takes: the handler owns no back-pointer
    // to the daemon, so a config change is a signal IpcServer forwards.
    emit usenetConfigChanged();

    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// Download categories (268-270)
// ---------------------------------------------------------------------------

namespace {

/// One category row. Shared by the get and (minus the resolved path) the set,
/// so the two cannot drift into disagreeing about field names — the same reason
/// newsServerToCbor exists.
QCborMap categoryToCbor(const DownloadCategory& cat, const QString& resolvedIncoming, int index)
{
    return QCborMap{
        // The list is index-ordered, so this is redundant on the way out — it is
        // here to be sent *back* as `oldIndex`, which is what lets a reorder or
        // a removal move the downloads with their category.
        {QStringLiteral("index"),            index},
        {QStringLiteral("title"),            cat.title},
        {QStringLiteral("incoming"),         cat.incomingPath},
        // What a download in this category would actually land in, today. The
        // GUI shows this, so a category whose folder was deleted under it reads
        // as the global incoming dir rather than as a path that no longer works.
        {QStringLiteral("resolvedIncoming"), resolvedIncoming},
        {QStringLiteral("comment"),          cat.comment},
        {QStringLiteral("autocat"),          cat.autocat},
        {QStringLiteral("autocatRegexp"),    cat.autocatIsRegexp},
        {QStringLiteral("regexp"),           cat.regexp},
        {QStringLiteral("color"),            static_cast<qint64>(cat.color)},
        {QStringLiteral("prio"),             static_cast<int>(cat.prio)},
        // The view filter of the category's tab, and its download order
        {QStringLiteral("filter"),           cat.filter},
        {QStringLiteral("filterNeg"),        cat.filterNeg},
        {QStringLiteral("care4all"),         cat.care4all},
        {QStringLiteral("alphabetical"),     cat.downloadInAlphabeticalOrder},
    };
}

DownloadCategory categoryFromCbor(const QCborMap& m)
{
    DownloadCategory cat;
    cat.title = m.value(QStringLiteral("title")).toString().trimmed();
    cat.incomingPath = m.value(QStringLiteral("incoming")).toString().trimmed();
    cat.comment = m.value(QStringLiteral("comment")).toString();
    cat.autocat = m.value(QStringLiteral("autocat")).toString().trimmed();
    cat.autocatIsRegexp = m.value(QStringLiteral("autocatRegexp")).toBool(false);
    cat.regexp = m.value(QStringLiteral("regexp")).toString().trimmed();
    cat.color = static_cast<quint32>(
        m.value(QStringLiteral("color")).toInteger(kCategoryColorAuto));
    cat.prio = static_cast<quint8>(m.value(QStringLiteral("prio")).toInteger(cat.prio));
    // Absent for a client that does not know them; storeCategories() then keeps
    // what the stored entry has.
    cat.filter = static_cast<int>(m.value(QStringLiteral("filter")).toInteger(0));
    cat.filterNeg = m.value(QStringLiteral("filterNeg")).toBool(false);
    cat.care4all = m.value(QStringLiteral("care4all")).toBool(false);
    cat.downloadInAlphabeticalOrder = m.value(QStringLiteral("alphabetical")).toBool(false);
    return cat;
}

} // namespace

QCborArray IpcClientHandler::categoryList()
{
    const auto categories = thePrefs.categories();

    QCborArray out;
    for (int i = 0; i < categories.size(); ++i)
        out.append(categoryToCbor(categories.at(i), thePrefs.incomingDirForCategory(i), i));
    return out;
}

void IpcClientHandler::handleGetCategories(const IpcMessage& msg)
{
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(categoryList())));
}

void IpcClientHandler::handleSetCategories(const IpcMessage& msg)
{
    const ops::Status st = storeCategories(msg.fieldArray(0));
    if (!st.ok()) {
        // The GUI shows the text of a `false` result.
        sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(st.message)));
        return;
    }
    emit categoriesChanged();
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

ops::Status IpcClientHandler::storeCategories(const QCborArray& incoming)
{
    if (incoming.size() > kMaxCategories)
        return ops::Status::fail(
            400, tr("At most %1 categories can be configured.").arg(kMaxCategories));

    const auto stored = thePrefs.categories();
    const QStringList oldDirs = thePrefs.allIncomingDirs();

    QList<DownloadCategory> categories;
    categories.reserve(static_cast<int>(incoming.size()));

    // Where each entry used to live, so the downloads pointing at it can be
    // moved with it. An entry without `oldIndex` is new and nothing points at
    // it yet; an old index that never turns up here was deleted.
    QHash<uint32, uint32> oldToNew;
    // Categories just switched to downloading in alphabetical order (new index)
    QList<uint32> nowAlphabetical;

    for (int i = 0; i < incoming.size(); ++i) {
        if (!incoming.at(i).isMap())
            continue;

        const QCborMap map = incoming.at(i).toMap();
        DownloadCategory cat = categoryFromCbor(map);

        const int oldIndex =
            static_cast<int>(map.value(QStringLiteral("oldIndex")).toInteger(-1));
        // Index 0 too: the "All" tab has a view filter of its own
        if (oldIndex >= 0 && oldIndex < stored.size()) {
            // A client that does not send the view filter must not blank it: keep
            // it from wherever the entry used to be — not from the slot it now occupies.
            if (!map.contains(QStringLiteral("filter"))) {
                cat.filter = stored.at(oldIndex).filter;
                cat.filterNeg = stored.at(oldIndex).filterNeg;
                cat.care4all = stored.at(oldIndex).care4all;
            }
            if (!map.contains(QStringLiteral("alphabetical")))
                cat.downloadInAlphabeticalOrder = stored.at(oldIndex).downloadInAlphabeticalOrder;
            else if (cat.downloadInAlphabeticalOrder && !stored.at(oldIndex).downloadInAlphabeticalOrder)
                nowAlphabetical.append(static_cast<uint32>(categories.size()));

            if (oldIndex > 0)
                oldToNew.insert(static_cast<uint32>(oldIndex),
                                static_cast<uint32>(categories.size()));
        }
        if (categories.isEmpty()) {
            // "All" downloads nothing in its own order and files nothing by itself
            cat.care4all = false;
            cat.downloadInAlphabeticalOrder = false;
        }

        categories.append(cat);
    }

    // Renumber *everything* that stores a category index, before the new list is
    // stored, so nothing in between can read an index that no longer names what
    // it used to. Three stores, not one:
    //
    //  - the ED2K queue, always live while the daemon is;
    //  - the Usenet queue, which holds nothing while the engine is stopped and
    //    therefore has to be renumbered on disk instead;
    //  - the feeds, which are the worst of the three to get wrong — a queue item
    //    pointing at a deleted category costs one release in the wrong folder, a
    //    feed pointing at one costs every release it ever matches, for as long
    //    as it runs.
    if (theApp.downloadQueue)
        theApp.downloadQueue->remapCategories(oldToNew);
    // the complete files; one still in the queue was just done
    if (theApp.knownFileList) {
        QSet<const KnownFile*> queued;
        if (theApp.downloadQueue)
            for (const PartFile* f : theApp.downloadQueue->files())
                queued.insert(f);
        theApp.knownFileList->remapCategories(oldToNew, [&](const KnownFile* f) { return queued.contains(f); });
    }
    LandedCategories::instance().remap(oldToNew);
    if (usenet::theUsenetSession)
        usenet::theUsenetSession->remapCategories(oldToNew);
    remapFeedCategories(oldToNew);
    // and the torrents (BT/categories.json while the engine is off)
    BtBridge::remapCategories(oldToNew);
    // ed3k files, their folders and the hoster items
    Ed3kDownloadsBridge::remapCategories(oldToNew);
    Ed3kHosterBridge::remapCategories(oldToNew);

    thePrefs.setCategories(categories);

    // Alphabetical order replaces automatic priorities in that category
    // (MFC MP_DOWNLOAD_ALPHABETICAL, srchybrid/TransferWnd.cpp:969-977).
    if (theApp.downloadQueue) {
        for (const uint32 cat : std::as_const(nowAlphabetical)) {
            if (cat != 0)
                theApp.downloadQueue->removeAutoPrioInCat(cat, kPrNormal);
        }
    }

    if (!thePrefs.save())
        return ops::Status::fail(500, tr("Could not write preferences.yml."));

    // A category folder is a shared folder, so gaining or losing one changes
    // what we advertise. MFC reloads the share on exactly the same events
    // (srchybrid/TransferWnd.cpp:915, 934, 1126).
    if (theApp.sharedFileList && thePrefs.allIncomingDirs() != oldDirs)
        theApp.sharedFileList->reload();

    return {};
}

void IpcClientHandler::handleSetCategoryStatus(const IpcMessage& msg)
{
    const int category = static_cast<int>(msg.fieldInt(0));
    const auto action = static_cast<Ipc::CategoryAction>(msg.fieldInt(1));

    if (!theApp.downloadQueue) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Download queue unavailable")));
        return;
    }
    if (category < 0 || category >= thePrefs.categoryCount()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
                                          QStringLiteral("Unknown category")));
        return;
    }

    // Tab 0 covers what it shows — everything, unless it has a view filter (MFC
    // SetCatStatus); it used to cover the uncategorised downloads only.
    switch (action) {
    case Ipc::CategoryAction::Pause:
        theApp.downloadQueue->setCatStatus(category, true);
        break;
    case Ipc::CategoryAction::Resume:
        theApp.downloadQueue->setCatStatus(category, false);
        break;
    case Ipc::CategoryAction::Stop:
        theApp.downloadQueue->stopCategory(category);
        break;
    case Ipc::CategoryAction::Cancel:
        // A copy: cancelling frees the PartFile and takes it off the queue.
        for (PartFile* file : theApp.downloadQueue->filesInCategoryScope(category))
            cancelDownloadFile(file);
        break;
    case Ipc::CategoryAction::ResumeNext:
        theApp.downloadQueue->startNextFile(category);
        break;
    default:
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
                                          QStringLiteral("Unknown category action")));
        return;
    }

    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

// ---------------------------------------------------------------------------
// Usenet — the download queue (723-728)
//
// The queue lives on UsenetSession, which DaemonApp owns because core may not
// depend on eMule::Usenet. What each request does lives in UsenetBridge, which
// the web server's page and REST API share; these handlers only speak IPC.
// ---------------------------------------------------------------------------

void IpcClientHandler::handleGetUsenetQueue(const IpcMessage& msg)
{
    auto* queue = UsenetBridge::queue();
    if (!queue) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    if (msg.fieldCount() > 0) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(
            UsenetBridge::changesToCbor(*queue, m_usenetDelta, sinceOf(msg, 0), monotonicMs()))));
        return;
    }

    QCborArray out;
    for (const auto* item : queue->items())
        out.append(UsenetBridge::itemToCbor(*item));

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(out)));
}

/// Everything about one release that the queue row leaves out: article tallies,
/// the NZB's own subject and part counter, poster, date and newsgroups.
void IpcClientHandler::handleGetUsenetItemDetails(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    const QString itemId = msg.fieldString(0);
    const usenet::UsenetQueueItem* item = usenet::theUsenetSession->queue()->findItem(itemId);
    if (!item) {
        // 404 rather than an empty map: the dialog closes on this, and an empty
        // map would leave it polling a release that no longer exists.
        sendMessage(IpcMessage::makeError(msg.seqId(), 404,
                                          QStringLiteral("No such Usenet item")));
        return;
    }

    sendMessage(IpcMessage::makeResult(msg.seqId(), true,
                                       QCborValue(UsenetBridge::itemDetailsToCbor(*item))));
}

void IpcClientHandler::handleListUsenetArchiveEntries(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    const QString itemId = msg.fieldString(0);
    const int fileIndex = int(msg.fieldInt(1));

    sendMessage(IpcMessage::makeResult(
        msg.seqId(), true, QCborValue(UsenetBridge::archiveEntriesToCbor(itemId, fileIndex))));
}

void IpcClientHandler::handleAddNzb(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    const QByteArray data = msg.field(0).toByteArray();
    const QString name = msg.fieldString(1);
    if (data.isEmpty()) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false, QCborValue(tr("The NZB file is empty."))));
        return;
    }

    // Field 2 is the source. Positional, so an absent field reads as false and
    // every existing caller is correctly treated as manual — which they are.
    const auto source = msg.fieldBool(2) ? usenet::UsenetAddSource::Automatic
                                         : usenet::UsenetAddSource::Manual;
    // Field 3: the user was asked and said yes. Overrides the history and never
    // the live queue — addNzb() enforces that, not this.
    const bool force = msg.fieldBool(3);
    // Field 4: an archive passphrase typed in the Add NZB dialog. Absent reads
    // as empty, which is every older GUI and every other caller.
    const QString password = msg.fieldString(4);
    // Fields 5-7: what the Add NZB dialog asks for now.
    const AddChoices choices = readAddChoices(msg, 5);
    if (!categoryExists(choices.category)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
                                          QStringLiteral("Unknown category")));
        return;
    }

    // Field 8: NZB file indices the Add NZB dialog unchecked. Absent reads as
    // none, which is every other caller.
    QList<int> skippedFiles;
    for (const QCborValue& v : msg.field(8).toArray())
        skippedFiles.append(int(v.toInteger(-1)));

    const auto result = UsenetBridge::addNzbData(
        data, name,
        {.source = source, .force = force, .password = password,
         .category = choices.category, .priority = choices.priority,
         .paused = choices.paused, .skippedFiles = std::move(skippedFiles)},
        usenet::UsenetAddOrigin::File);
    replyAddNzb(msg.seqId(), result.itemId, result.error, result.outcome);
}

void IpcClientHandler::sendAddNzbResult(int seqId, const QString& itemId, const QString& error,
                                       usenet::UsenetAddOutcome outcome,
                                       usenet::UsenetAddOrigin origin)
{
    // Every caller reaches here only after addNzb() ran itself, so this is where
    // such an add is counted. UsenetBridge::addNzbData() counts its own.
    UsenetBridge::noteAdd(origin, outcome);
    replyAddNzb(seqId, itemId, error, outcome);
}

void IpcClientHandler::replyAddNzb(int seqId, const QString& itemId, const QString& error,
                                   usenet::UsenetAddOutcome outcome)
{
    // Three intake paths answered this question three times before; one helper so
    // their outcome codes cannot drift apart.
    if (!itemId.isEmpty()) {
        IpcMessage ok = IpcMessage::makeResult(seqId, true, QCborValue(itemId));
        ok.append(static_cast<qint64>(outcome));
        sendMessage(std::move(ok));
        return;
    }

    // A user-facing refusal, not a protocol fault: the GUI shows this string in a
    // dialog, so it has to read like a sentence. The outcome rides beside it so
    // the GUI can tell "you already have this" — which is a question — from "that
    // did not work", without reading the sentence.
    IpcMessage refused = IpcMessage::makeResult(
        seqId, false, QCborValue(error.isEmpty() ? tr("The NZB could not be read.") : error));
    refused.append(static_cast<qint64>(outcome));
    sendMessage(std::move(refused));
}

void IpcClientHandler::handleGetUsenetKnownTypes(const IpcMessage& msg)
{
    QCborArray types;

    if (usenet::theUsenetSession && usenet::theUsenetSession->queue()) {
        const auto titles = msg.fieldArray(0);
        for (const auto& val : titles)
            types.append(usenet::theUsenetSession->queue()->knownTypeForTitle(val.toString()));
        sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(types)));
        return;
    }

    // false, not a list of zeroes: a row left unmarked is honest about not
    // knowing, where "unknown" would claim we looked.
    sendMessage(IpcMessage::makeResult(msg.seqId(), false));
}

void IpcClientHandler::handleCheckUsenetItem(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    if (const QString why = UsenetBridge::recheck(msg.fieldString(0)); !why.isEmpty()) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(why)));
        return;
    }

    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(QString())));
}

void IpcClientHandler::handleAddNzbUrl(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    const QString url = msg.fieldString(0);
    const auto source = msg.fieldBool(1) ? usenet::UsenetAddSource::Automatic
                                         : usenet::UsenetAddSource::Manual;
    // Field 2: the same "asked and answered" bit AddNzb takes. Carried through the
    // fetch so saying yes does not cost a second HTTP GET to ask again.
    const bool force = msg.fieldBool(2);
    // Field 3: the same passphrase AddNzb takes, from the same dialog row.
    const QString password = msg.fieldString(3);
    // Fields 4-6: the same three AddNzb takes, from the same dialog.
    const AddChoices choices = readAddChoices(msg, 4);
    if (!categoryExists(choices.category)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
                                          QStringLiteral("Unknown category")));
        return;
    }
    if (m_nzbUrlFetchesInFlight >= kMaxNzbUrlFetches) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false,
            QCborValue(tr("Too many NZB downloads are already running — "
                          "try again in a moment."))));
        return;
    }
    ++m_nzbUrlFetchesInFlight;

    // QPointer for the same reason handleGrabIndexerResult uses one: the fetch
    // takes seconds and the client can disconnect inside them.
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();

    UsenetBridge::addNzbUrl(
        this, url,
        {.source = source, .force = force, .password = password,
         .category = choices.category, .priority = choices.priority,
         .paused = choices.paused},
        [self, seqId](const UsenetBridge::AddResult& result) {
            if (!self)
                return;
            --self->m_nzbUrlFetchesInFlight;

            // No attempt: a rejected link, a failed fetch or no engine. A sentence
            // with no outcome, which is what these replies always were.
            if (!result.attempted) {
                self->sendMessage(IpcMessage::makeResult(seqId, false, QCborValue(result.error)));
                return;
            }
            self->replyAddNzb(seqId, result.itemId, result.error, result.outcome);
        });
}

void IpcClientHandler::handleRemoveUsenetItem(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    const QString id = msg.fieldString(0);
    const bool deleteFiles = msg.fieldBool(1);
    if (!usenet::theUsenetSession->queue()->removeItem(id, deleteFiles)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404,
                                          QStringLiteral("Queue item not found")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetUsenetItemPassword(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    // Not trimmed, and not validated. An archive passphrase is opaque bytes:
    // leading spaces are legal in one, and the only thing that can judge it is
    // the unpack. An empty string is a deliberate clear, not a mistake.
    const QString id = msg.fieldString(0);
    const QString password = msg.fieldString(1);

    if (!usenet::theUsenetSession->queue()->setItemPassword(id, password)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404,
                                          QStringLiteral("Queue item not found")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(QString())));
}

void IpcClientHandler::handlePauseUsenetItem(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    if (!usenet::theUsenetSession->queue()->pauseItem(msg.fieldString(0))) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404,
                                          QStringLiteral("Queue item not found or not active")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleResumeUsenetItem(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    if (!usenet::theUsenetSession->queue()->resumeItem(msg.fieldString(0))) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404,
                                          QStringLiteral("Queue item not found or not paused")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetUsenetItemPriority(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    const QString id = msg.fieldString(0);
    const int priority = int(msg.fieldInt(1));
    if (!usenet::theUsenetSession->queue()->setItemPriority(id, priority)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404,
                                          QStringLiteral("Queue item not found")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetUsenetItemCategory(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    const QString id = msg.fieldString(0);
    const int category = int(msg.fieldInt(1));
    if (category < 0 || category >= thePrefs.categoryCount()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
                                          QStringLiteral("Unknown category")));
        return;
    }
    if (!usenet::theUsenetSession->queue()->setItemCategory(id, category)) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 404,
                                          QStringLiteral("Queue item not found")));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetUsenetCategoryStatus(const IpcMessage& msg)
{
    if (!usenet::theUsenetSession || !usenet::theUsenetSession->queue()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    const int category = int(msg.fieldInt(0));
    const auto action = static_cast<Ipc::CategoryAction>(msg.fieldInt(1));

    if (category < 0 || category >= thePrefs.categoryCount()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 400,
                                          QStringLiteral("Unknown category")));
        return;
    }

    // Refused rather than ignored: Stop keeps an ED2K file and drops its
    // sources, and Usenet has no sources; ResumeNext ranks paused files by the
    // category's a4af priority, which is an ED2K concept. A GUI sending either
    // has a bug, and silence would hide it.
    if (action != Ipc::CategoryAction::Pause && action != Ipc::CategoryAction::Resume
        && action != Ipc::CategoryAction::Cancel)
    {
        sendMessage(IpcMessage::makeError(
            msg.seqId(), 400,
            QStringLiteral("Usenet supports Pause, Resume and Cancel for a category")));
        return;
    }

    UsenetBridge::applyCategoryAction(category,
                                      action == Ipc::CategoryAction::Pause
                                          ? UsenetWebCategoryAction::Pause
                                      : action == Ipc::CategoryAction::Resume
                                          ? UsenetWebCategoryAction::Resume
                                          : UsenetWebCategoryAction::Cancel);

    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleSetUsenetPaused(const IpcMessage& msg)
{
    // No engine needed: the preference is what start() reads.
    UsenetBridge::setEnginePaused(msg.fieldBool(0));
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleClearUsenetCompleted(const IpcMessage& msg)
{
    auto* queue = UsenetBridge::queue();
    if (!queue) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }
    IpcMessage reply = IpcMessage::makeResult(msg.seqId(), true);
    reply.append(static_cast<qint64>(queue->clearCompleted()));
    sendMessage(reply);
}

void IpcClientHandler::handleFetchNzbImages(const IpcMessage& msg)
{
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    // field 1, the cover's URL, is not taken from the client: the token names it
    UsenetBridge::fetchPreviewImages(msg.fieldString(0), [self, seqId](bool ok, const QCborValue& result) {
        if (self)
            self->sendMessage(IpcMessage::makeResult(seqId, ok, result));
    });
}

void IpcClientHandler::handleFetchNzbNfo(const IpcMessage& msg)
{
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    UsenetBridge::fetchPreviewNfo(msg.fieldString(0), [self, seqId](bool ok, const QCborValue& result) {
        if (self)
            self->sendMessage(IpcMessage::makeResult(seqId, ok, result));
    });
}

void IpcClientHandler::handleLookupArchiveContents(const IpcMessage& msg)
{
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    ArchiveContentsBridge::lookup(msg.fieldString(0), msg.field(1).toMap(), [self, seqId](bool ok, const QCborValue& result) {
        if (self)
            self->sendMessage(IpcMessage::makeResult(seqId, ok, result));
    });
}

void IpcClientHandler::handleDownloadArchiveEntries(const IpcMessage& msg)
{
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    ArchiveContentsBridge::downloadEntries(msg.field(0).toArray(), msg.fieldString(1), int(msg.fieldInt(2)),
                                           [self, seqId](bool ok, const QCborValue& result) {
        if (self)
            self->sendMessage(IpcMessage::makeResult(seqId, ok, result));
    });
}

void IpcClientHandler::handleSetArchiveEntries(const IpcMessage& msg)
{
    const int seqId = msg.seqId();
    ArchiveContentsBridge::setEntries(msg.field(0).toMap(), msg.field(1).toMap(), [this, seqId](bool ok, const QCborValue& result) {
        sendMessage(IpcMessage::makeResult(seqId, ok, result));
    });
}

void IpcClientHandler::handleTakeArchiveFromDisk(const IpcMessage& msg)
{
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    ArchiveContentsBridge::takeFromDisk(msg.field(0).toMap(), msg.field(1).toArray(), msg.fieldString(2), int(msg.fieldInt(3)),
                                        [self, seqId](bool ok, const QCborValue& result) {
        if (self)
            self->sendMessage(IpcMessage::makeResult(seqId, ok, result));
    });
}

void IpcClientHandler::handleLocateLocalCopies(const IpcMessage& msg)
{
    // #251: the eD2K downloads first (core), then ed3k's (any network's joins); one reply
    static LocalCopyScan* scan = new LocalCopyScan(qApp);
    QPointer<IpcClientHandler> self(this);
    const int seqId = msg.seqId();
    QStringList folders;
    for (const QCborValue& v : msg.field(0).toArray())
        folders << QDir::fromNativeSeparators(v.toString());
    if (folders.isEmpty()) {
        sendMessage(IpcMessage::makeError(seqId, 400, tr("No folder given.")));
        return;
    }
    if (scan->running()) {
        sendMessage(IpcMessage::makeError(seqId, 409, tr("A folder scan is running already.")));
        return;
    }
    auto conn = std::make_shared<QMetaObject::Connection>();
    *conn = connect(scan, &LocalCopyScan::finished, scan, [self, seqId, folders, conn](const LocalScanResult& ed2k) {
        QObject::disconnect(*conn);
        ArchiveContentsBridge::locateLocalCopies(folders, [self, seqId, ed2k](bool ok, const QCborValue& result) {
            if (!self)
                return;
            // ed3k off, not built in or busy: the eD2K part alone
            const QCborMap e = ok ? result.toMap() : QCborMap{};
            if (!ok)
                logInfo(QStringLiteral("Locate Files: ed3k not scanned: %1").arg(result.toString()));
            const auto num = [&e](const char* key) { return e.value(QLatin1StringView(key)).toInteger(); };
            QCborArray paths = QCborArray::fromStringList(ed2k.paths);
            for (const QCborValue& p : e.value(QStringLiteral("paths")).toArray())
                paths.append(p);
            // both walk the same folders: files are counted once
            self->sendMessage(IpcMessage::makeResult(seqId, true, QCborMap{
                {QStringLiteral("files"), std::max<qint64>(ed2k.files, num("files"))},
                {QStringLiteral("candidates"), qint64(ed2k.candidates) + num("candidates")},
                {QStringLiteral("hashed"), qint64(ed2k.hashed) + num("hashed")},
                {QStringLiteral("matched"), qint64(ed2k.matched) + num("matched")},
                {QStringLiteral("paths"), paths}}));
        });
    });
    (void)scan->start(folders);   // false: finished() came already (nothing to look for)
}

void IpcClientHandler::handleSetUsenetFilesSkipped(const IpcMessage& msg)
{
    auto* queue = UsenetBridge::queue();
    if (!queue) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 503,
                                          QStringLiteral("Usenet engine unavailable")));
        return;
    }

    QList<int> files;
    for (const QCborValue& v : msg.field(1).toArray())
        files.append(int(v.toInteger(-1)));

    // The refusal is a sentence the GUI shows as it is: which files cannot be
    // skipped, or that the release is past the point of choosing.
    if (const QString why = queue->setFilesSkipped(msg.fieldString(0), files, msg.fieldBool(2));
        !why.isEmpty()) {
        sendMessage(IpcMessage::makeError(msg.seqId(), 409, why));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true));
}

void IpcClientHandler::handleInspectNzb(const IpcMessage& msg)
{
    QString error;
    const QCborMap inspected =
        UsenetBridge::inspectNzb(msg.field(0).toByteArray(), msg.fieldString(1), error);
    if (inspected.isEmpty()) {
        sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(error)));
        return;
    }
    sendMessage(IpcMessage::makeResult(msg.seqId(), true, QCborValue(inspected)));
}

void IpcClientHandler::handleTestNewsServer(const IpcMessage& msg)
{
    NewsServer server = newsServerFromCbor(msg.fieldMap(0));
    if (server.host.isEmpty()) {
        sendMessage(IpcMessage::makeResult(
            msg.seqId(), false, QCborValue(tr("Enter a host name first."))));
        return;
    }

    // A password field that is absent means "use the stored one", exactly as in
    // handleSetNewsServers — otherwise Test would be unusable on an account the
    // GUI was never given the secret for.
    const QCborMap map = msg.fieldMap(0);
    if (map.contains(QStringLiteral("password"))) {
        server.pass = map.value(QStringLiteral("password")).toString();
    } else {
        server.pass = UsenetBridge::storedServerPassword(server);
    }

    auto* socket = new usenet::NntpSocket(this);
    // Short by design: this is a user waiting on a button, not a download.
    socket->setResponseTimeout(20'000);
    // The route a download would take, or Test proves a connection nothing uses.
    const ProxySettings route = thePrefs.usenetProxySettings();
    socket->setProxy(toNetworkProxy(route));

    const int seqId = msg.seqId();
    // shared: failed() can still come while close() says QUIT
    const auto answered = std::make_shared<bool>(false);

    // QPointer, not `this`: the user can close the dialog and disconnect while
    // the provider is still deciding, and replying into a dead connection is a
    // crash rather than a wasted message.
    QPointer<IpcClientHandler> self(this);

    auto reply = [self, seqId, answered, socket](bool ok, const QString& text) {
        if (*answered)
            return;
        *answered = true;

        if (self) {
            self->sendMessage(IpcMessage::makeResult(
                seqId, true, QCborValue(QCborArray{ok, text})));
        }
        socket->close();
        socket->deleteLater();
    };

    connect(socket, &usenet::NntpSocket::ready, this, [reply, server] {
        reply(true, server.user.isEmpty()
                        ? tr("200 Connected (no authentication requested)")
                        : tr("281 Authentication accepted"));
    });
    connect(socket, &usenet::NntpSocket::failed, this,
            [reply, route](usenet::NntpError error, const QString& text) {
                // The provider's own words, not ours: "481 Authentication
                // failed" tells a user which half of the form to fix, where
                // "connection failed" does not.
                QString answer = text.isEmpty() ? usenet::describeNntpError(error) : text;
                // Qt has no SOCKS4 client and speaks SOCKS5 to it instead, which
                // a SOCKS4-only proxy refuses without saying why.
                if (error == usenet::NntpError::ProxyFailed && route.useProxy
                    && isSocks4ProxyType(route.type)) {
                    answer = tr("%1 (SOCKS4 proxies are reached with SOCKS5, which "
                                "this one may not accept)").arg(answer);
                }
                reply(false, answer);
            });

    socket->connectToServer(server);
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

void IpcClientHandler::remapFeedCategories(const QHash<uint32, uint32>& oldToNew)
{
    auto feeds = thePrefs.indexerFeeds();
    if (!eMule::remapFeedCategories(feeds, oldToNew))
        return;

    // Logged, unlike the two queues: a feed losing its category changes where
    // every future match lands, and that is worth a line even though nothing
    // failed and nobody was watching.
    for (const auto& feed : feeds) {
        logInfo(QStringLiteral("Feed \"%1\": download category is now %2")
                    .arg(feed.name, QString::number(feed.downloadCategory)));
    }
    thePrefs.setIndexerFeeds(feeds);
}

bool IpcClientHandler::rebaseCategoryDirs(const QString& oldIncomingDir)
{
    const QString newIncomingDir = thePrefs.incomingDir();
    if (oldIncomingDir.isEmpty() || newIncomingDir.isEmpty()
        || oldIncomingDir == newIncomingDir)
    {
        return false;
    }

    // Only the categories that lived *inside* the old incoming directory move
    // with it. One pointed somewhere else entirely — another volume, say — was
    // chosen deliberately and is left alone. MFC asks the user first
    // (IDS_UPDATECATINCOMINGDIRS, srchybrid/PPgDirectories.cpp:232-248); here
    // the alternative is a category silently pointing into a folder the user
    // just moved away from, so it is done and logged.
    const QString oldBase = QDir::cleanPath(QDir(oldIncomingDir).absolutePath());
    const QString newBase = QDir::cleanPath(QDir(newIncomingDir).absolutePath());

    auto categories = thePrefs.categories();
    bool changed = false;

    for (auto& cat : categories) {
        if (cat.incomingPath.isEmpty())
            continue;

        const QString path = QDir::cleanPath(QDir(cat.incomingPath).absolutePath());
        if (!path.startsWith(oldBase + QLatin1Char('/'), Qt::CaseInsensitive))
            continue;

        cat.incomingPath = newBase + path.mid(oldBase.size());
        changed = true;
        logInfo(QStringLiteral("Category \"%1\": incoming directory moved to %2")
                    .arg(cat.displayName(), cat.incomingPath));
    }

    if (changed)
        thePrefs.setCategories(categories);
    return changed;
}

void IpcClientHandler::cancelDownloadFile(PartFile* pf)
{
    ops::cancelDownload(pf);
}

void IpcClientHandler::sendStatus(const IpcMessage& msg, const ops::Status& st)
{
    sendMessage(st.ok() ? IpcMessage::makeResult(msg.seqId(), true)
                        : IpcMessage::makeError(msg.seqId(), st.code, st.message));
}

bool IpcClientHandler::kadIsConnected()
{
    const auto* kadInst = kad::Kademlia::instance();
    return kadInst && kadInst->isConnected();
}

bool IpcClientHandler::rejectIfKadUnavailable(const IpcMessage& msg, bool requireConnected)
{
    auto* kadInst = kad::Kademlia::instance();
    if (kadInst && (requireConnected ? kadInst->isConnected() : kadInst->isRunning()))
        return false;

    // Same wording as the Kad branch of handleStartSearch, so the GUI shows one
    // consistent message no matter which button the user pressed.
    const QString text = requireConnected
        ? tr("Kad is not connected.\n\nWait until Kad is connected before starting "
             "a Kad search.")
        : tr("Kad is not running.\n\nConnect to the Kad network first.");
    sendMessage(IpcMessage::makeResult(msg.seqId(), false, QCborValue(text)));
    return true;
}

Friend* IpcClientHandler::friendOf(const QString& hash, const QString& addr, int port, bool* bad)
{
    *bad = false;
    if (!theApp.friendList)
        return nullptr;
    uint8 hashBuf[16]{};
    if (hexToHash(hash, hashBuf)) {
        for (const auto& f : theApp.friendList->friends())
            if (f->hasUserhash() && std::memcmp(f->userHash().data(), hashBuf, 16) == 0)
                return f.get();
        return nullptr;
    }
    const Address a = Address::fromString(addr);
    if (a.isNull() || port <= 0 || port > 0xFFFF) {
        *bad = true;
        return nullptr;
    }
    return theApp.friendList->searchFriendByAddress(a, static_cast<uint16>(port));
}

void IpcClientHandler::sendIPFilterList(int seqId)
{
    QByteArray text;
    bool modified = false;
    if (const IPFilter* filter = theApp.ipFilter) {
        modified = filter->isModified();
        text.reserve(filter->entryCount() * 48);
        // Tabs and line breaks would split the row
        const auto desc = [filter](const auto& e) {
            const std::string_view d = filter->description(e);
            QByteArray b(d.data(), static_cast<qsizetype>(d.size()));
            for (char& ch : b)
                if (ch == '\t' || ch == '\n' || ch == '\r')
                    ch = ' ';
            return b;
        };
        for (const auto& e : filter->entries()) {
            text += "4\t" + QByteArray::number(e.start) + '\t' + QByteArray::number(e.end) + '\t'
                  + QByteArray::number(e.level) + '\t' + QByteArray::number(e.hits) + '\t'
                  + desc(e) + '\n';
        }
        for (const auto& e : filter->entries6()) {
            const auto hex = [](const std::array<uint8, 16>& a) {
                return QByteArray(reinterpret_cast<const char*>(a.data()), 16).toHex();
            };
            text += "6\t" + hex(e.start) + '\t' + hex(e.end) + '\t' + QByteArray::number(e.level)
                  + '\t' + QByteArray::number(e.hits) + '\t' + desc(e) + '\n';
        }
    }
    QCborMap out;
    out[QStringLiteral("list")] = qCompress(text);
    out[QStringLiteral("modified")] = modified;
    out[QStringLiteral("enabled")] = thePrefs.ipFilterEnabled();
    sendMessage(IpcMessage::makeResult(seqId, true, out));
}

} // namespace eMule
