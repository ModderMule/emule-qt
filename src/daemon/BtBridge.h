#pragma once

/// @file BtBridge.h
/// @brief The daemon's one implementation of each BitTorrent request (IPC 800-899).
///
/// The header stays free of the bt module, like UsenetBridge.h: the daemon builds
/// without it (EMULE_BITTORRENT=OFF), and then every request answers 503.

#include "IpcMessage.h"
#include "RowDelta.h"
#include "SingleTransfer.h"
#include "archive/ArchiveListing.h"
#include "stats/StatsHistory.h"

#include <QCborArray>
#include <QCborMap>
#include <QHash>
#include <QSet>
#include <QString>

#include <QStringList>

#include <functional>
#include <optional>

namespace eMule {

class I2pRouter;
struct UsenetStreamSource;

namespace DownloadProgress {
struct Totals;
}

namespace bt {
class BtSession;
struct BtSettings;
} // namespace bt

namespace BtBridge {

/// The engine the requests go to; set by DaemonApp, null when absent.
void setSession(bt::BtSession* session);
[[nodiscard]] bt::BtSession* session();

/// Torrent @p id ("bt:v1:<hex>") in SearchFile::KnownType numbering: 2 in the list, 3 removed
/// complete, 4 removed unfinished (both while rememberCancelledFiles); 0: none.
[[nodiscard]] int knownTypeOf(const QString& id);
/// enodemeta releases (20 hex, fold10 of the info hash) of the torrents in the list (#308).
[[nodiscard]] QSet<QString> liveMetaReleases();
/// A release whose torrent left the list: 3 downloaded, 4 cancelled, 0 not remembered.
[[nodiscard]] int removedMetaReleaseKnownType(const QString& release);

/// "Move to" (#187): torrent @p id's data to @p dir. Empty: started; else why not.
[[nodiscard]] QString moveTo(const QString& id, const QString& dir);

/// Torrent preview (WebServer::setBtStreamResolver): file @p fileIndex of torrent @p id
/// (-1: the largest) read from @p offset. @p fetch (seeking on): its next pieces first
/// (BtSession::streamFrom). found = false: no such torrent/file, or no BitTorrent.
[[nodiscard]] UsenetStreamSource streamFrom(const QString& id, int fileIndex, qint64 offset, bool fetch);
/// One file as the Archive Preview reads it (BtSession::filePreview; -1: the core picks).
[[nodiscard]] std::optional<ArchiveSource> archiveSource(const QString& id, int fileIndex, bool fetch);

/// Shared file @p path was deleted: torrents holding it skip it (no download again); one
/// left with no wanted file is removed when btRemoveEmptiedTorrent is on.
void fileDeleted(const QString& path);

/// Toolbar Disconnect: no DHT and no tracker requests, torrents and their peers go on. For
/// this run only; any Connect by the user ends it. True: changed, apply the BT settings.
/// @p own: the Torrents window's button. Its off ends only with setConnected(true).
bool setConnected(bool on, bool own = false);
/// eD2K, Kad or ed3k connected by the user: on again, unless off by the Torrents button.
bool resumeConnected();

/// The bundled I2P router (btI2pMode 1); set by DaemonApp, null when absent.
void setI2pRouter(I2pRouter* router);

/// Whether the daemon was built with the BitTorrent module.
[[nodiscard]] bool available();

/// The port the engine listens on (TCP and UDP); 0 when it is not listening.
[[nodiscard]] quint16 listenPort();

/// The open listen sockets as [{address, port, tcp}] (PortTestApi.h).
[[nodiscard]] QCborArray listenSockets();

/// Whether an opcode is one of the BitTorrent block (800-899).
[[nodiscard]] bool isBtRequest(Ipc::IpcMsgType type);

/// Answers a BitTorrent request through `reply`. False: not a BitTorrent opcode.
bool handleRequest(const Ipc::IpcMessage& msg, const std::function<void(const Ipc::IpcMessage&)>& reply);

/// Torrent @p id as another name of an ed3k root (Transfers tooltip, Details):
/// {network: "torrent", name, id: "btih:<hex>" / "btmh:<hex>"}; empty: no such torrent.
[[nodiscard]] QCborMap aliasOf(const QString& id);

/// The peers torrent @p id gets bytes from now, as GetDownloadClients rows (network "bt").
void appendDownloading(QCborArray& out, const QString& id);
/// The peers torrent @p id sends bytes to now, as GetUploads "uploading" rows (network "bt").
void appendUploading(QCborArray& out, const QString& id);

/// Torrent @p id as a Transfers row in single transfer mode (SingleTransfer); nullopt: none.
[[nodiscard]] std::optional<SingleTransfer::Job> transferJob(const QString& id);
/// Adds every unfinished, unpaused torrent to @p totals in one pass (DownloadProgress).
void addProgress(DownloadProgress::Totals& totals);
/// SingleTransfer::control on Torrent @p id. False: not done.
bool transferControl(const QString& id, int action, qint64 value);
/// Torrent ids; @p downloadingOnly: those fetching now (not paused, not complete, file list known), what
/// single transfer mode may pause. Empty while the engine is not running.
[[nodiscard]] QStringList jobIds(bool downloadingOnly);
/// The engine runs (its torrents are known).
[[nodiscard]] bool running();

/// One GetTorrents row, also what PushTorrentAdded/Update carry. Empty when the id
/// is unknown.
[[nodiscard]] QCborMap rowToCbor(const QString& id);

/// GetTorrents [since]: only the rows changed since (RowDelta::end); none while the engine is
/// off. @p nowMs: monotonic. nullopt: libtorrent refused, ask again.
[[nodiscard]] std::optional<QCborMap> changesToCbor(RowDelta<QString>& delta, uint64 since, qint64 nowMs);

/// GetBtStatus, also what PushBtStatus carries.
[[nodiscard]] QCborMap statusToCbor();

/// Payload rates in KB/s; 0 while stopped or absent.
[[nodiscard]] EngineRates ratesKb();

/// GetStats' rateDownBt/rateUpBt, which the GUI adds to its totals.
void insertRates(QCborMap& stats);

/// GetBtStats: the session and cumulative counters plus the live figures.
[[nodiscard]] QCborMap statsToCbor();

/// Adds .torrent bytes to the download dir: AddTorrentFile's {outcome, id, message}.
/// Outcome 3 (not running) without an engine. @p wantedFiles: as AddTorrentFile field 5.
/// @p category: download category, 0 = auto-category by name; one with its own folder saves there.
[[nodiscard]] QCborMap addTorrentData(const QByteArray& data, bool paused, const QList<int>& wantedFiles = {},
                                      int category = 0);

/// Adds a magnet URI to the download dir: AddMagnet's {outcome, id, message}. @p category: as addTorrentData.
[[nodiscard]] QCborMap addMagnetUri(const QString& uri, bool paused, int category = 0);

/// The category list changed (SetCategories): each torrent's category to its new index, 0 = gone.
/// The engine off: BT/categories.json rewritten for the next start.
void remapCategories(const QHash<uint32, uint32>& oldToNew);

/// A .torrent read without adding it: {id, name, infoHashV1, infoHashV2, totalSize,
/// pieceLength, pieceCount, private, comment, creator, creationDate,
/// files: [{index, path, size, pad}], trackers: [{url, tier}], webSeeds: [url]}.
/// Works with the engine stopped. Empty with `error` set when unreadable or not built.
[[nodiscard]] QCborMap inspectTorrent(const QByteArray& data, QString& error);

/// Hands the app's IP filter (ranges below ipFilterLevel(), the rule of
/// IPFilter::isFiltered) to the session; empty while ipFilterEnabled() is off.
/// `onlyIfLevelChanged`: skip when level and switch are the ones applied last (options saves). No-op without a session or filter.
void applyIpFilter(bool onlyIfLevelChanged = false);
/// RAM of the filter in the session and libtorrent (estimate); 0 without a session.
[[nodiscard]] std::size_t ipFilterBytes();
[[nodiscard]] std::size_t torrentCount();

#ifdef EMULE_HAVE_BITTORRENT
/// The session's settings from Preferences: the download dir resolved, the state dir
/// under the config dir.
[[nodiscard]] bt::BtSettings settingsFromPrefs();

/// Whether the bundled I2P router should run for @p s (btI2pMode 1, BT on, network up).
[[nodiscard]] bool wantsI2pRouter(const bt::BtSettings& s, bool enginesHeld);
#endif

} // namespace BtBridge
} // namespace eMule
