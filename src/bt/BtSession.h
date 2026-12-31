#pragma once

/// @file BtSession.h
/// @brief Façade of the BitTorrent engine (libtorrent): what the daemon owns.
///
/// Like UsenetSession: constructed always, the preferences gate what it does. Lives in
/// eMule::Bt, which links eMule::Core; core never reaches into bt. No libtorrent type in
/// this header (research doc §4): the session is behind a pImpl.
///
/// libtorrent runs its own threads. Its alerts are drained on this object's thread
/// (research doc §5.2); every signal and call here is on that thread.

#include "BtJoin.h"
#include "BtTrackerList.h"
#include "BtTypes.h"

#include <QBitArray>
#include <QObject>
#include <QStringList>

#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace eMule::bt {

class BtJoinDiskIo;
struct BtUploadBan;

class BtSession : public QObject {
    Q_OBJECT

public:
    explicit BtSession(QObject* parent = nullptr);
    ~BtSession() override;

    /// Starts libtorrent with these settings, the session state and the torrents of
    /// `settings.stateDir`. Idempotent.
    void start(const BtSettings& settings);

    /// Saves resume data of every torrent and the session state, then stops libtorrent.
    /// Waits for libtorrent's disk jobs too: a slow network mount may hold it. Idempotent.
    void stop();
    /// stop() without the wait for the disk jobs: waitStopped(), start() or the destructor
    /// takes it. Keep this object until then.
    void stopInBackground();
    /// The disk jobs of the last stopInBackground() still run.
    [[nodiscard]] bool isClosing() const;
    void waitStopped();
    /// waitStopped() for the end of the process: only for jobs that would lose data (writes,
    /// moves, deletes), not for reads a slow mount holds. Logs what it waits for. false:
    /// libtorrent's threads still run. The destructor leaves them alone then, and the caller
    /// must end the process without static destructors (_Exit).
    [[nodiscard]] bool waitForWrites();
    /// libtorrent's open disk jobs as text for the log, also while closing; empty: none
    [[nodiscard]] QString openDiskJobs() const;

    [[nodiscard]] bool isRunning() const;
    /// A torrent of the last run, still on its way in (async add at start): no row yet.
    [[nodiscard]] bool isResuming(const QString& id) const;
    /// start() reads the resume files on a worker; the torrents come after it returns
    /// (isResuming() is true for any id until then). Off: read in start() (tests).
    void setBackgroundResumeReads(bool on);

    /// New settings while running. PEX changes when the session starts again.
    void applySettings(const BtSettings& settings);

    /// Session-wide caps in KB/s, 0 = unlimited. Set twice a second by the daemon's
    /// share of the global limits; overrides BtSettings' caps until the next call.
    /// Cheap when nothing changed.
    void setRateLimits(quint32 downKb, quint32 upKb);

    /// The app's IP filter (research doc §7.6): peers in these ranges are refused.
    /// Kept across stop/start; replaces the previous one. Empty = no filter.
    void setIpFilter(const std::vector<BtIpRange4>& v4, const std::vector<BtIpRange6>& v6);
    /// Peers in these ranges get no upload; they stay connected and may serve us. Kept
    /// across stop/start; empty = none.
    void setUploadBlockList(const std::vector<BtIpRange4>& v4, const std::vector<BtIpRange6>& v6);
    /// RAM of setIpFilter()'s ranges here and in libtorrent, which keeps two set nodes each (estimate)
    [[nodiscard]] std::size_t ipFilterBytes() const;
    /// peers refused by the filter since start
    [[nodiscard]] quint64 blockedPeers() const;

    /// Demand on the shared lines; samples the session counters as a side effect,
    /// so call it at a steady pace (the coordinator's tick).
    [[nodiscard]] BtDemand demand();

    /// Adds a .torrent file. `savePath` empty = the download dir. @p i2pOnly: an I2P
    /// torrent; nullopt = the settings' default (BtAddSource::applyI2p). @p stopAfterMetadata:
    /// stop once the file list is known; nullopt = the settings' default.
    /// @p wantedFiles: file indices to download, the rest skipped; empty = all. Already
    /// in the list: those files are switched on there (Duplicate all the same).
    /// Never waits for libtorrent's thread: the row and files() are there at once,
    /// torrentAdded follows when libtorrent has the torrent.
    /// @p ownRoot: another torrent uses that name there: saved as "Name (2)", the row's name too;
    /// nullopt = only without a @p savePath (a folder the user picked is taken as it is).
    BtAddResult addTorrentFile(const QByteArray& data, const QString& savePath = {}, bool paused = false,
                               std::optional<bool> i2pOnly = std::nullopt,
                               std::optional<bool> stopAfterMetadata = std::nullopt,
                               const QList<int>& wantedFiles = {},
                               std::optional<bool> ownRoot = std::nullopt);
    /// A .torrent made here (#191) over data already at @p savePath: added in seed mode
    /// (no recheck), started; I2P as the settings default.
    BtAddResult addCreatedTorrent(const QByteArray& data, const QString& savePath);
    /// The .torrent of @p id (#196): its info dictionary as is, v2 piece layers, current
    /// trackers, web seeds, comment. Error (English): unknown id, no metadata or still being
    /// added, v2 piece layers not all known. Waits briefly for libtorrent's thread.
    [[nodiscard]] std::expected<QByteArray, QString> exportTorrent(const QString& id) const;
    /// Reads a .torrent without adding it; works with the engine stopped.
    /// Error: an English reason.
    [[nodiscard]] static std::expected<BtTorrentPreview, QString> inspectTorrentFile(const QByteArray& data);
    /// The id a magnet (or ed3k:file link with bt=) or .torrent would be added under; empty:
    /// unreadable. Works with the engine stopped.
    [[nodiscard]] static QString idOf(const QByteArray& torrentOrMagnet);
    /// Adds a BitTorrent magnet link. @p ownRoot as above, once the metadata is there.
    BtAddResult addMagnet(const QString& uri, const QString& savePath = {}, bool paused = false,
                          std::optional<bool> i2pOnly = std::nullopt,
                          std::optional<bool> stopAfterMetadata = std::nullopt,
                          std::optional<bool> ownRoot = std::nullopt);

    // -- hidden candidates (Ed3kCandidates) ----------------------------------------

    /// Adds a torrent (a .torrent or a magnet link) that maybe holds a file downloaded
    /// elsewhere: in no list and no signal but the candidate ones, no resume data, gone at
    /// stop(). Nothing is fetched before setCandidatePieces(). Duplicate: the user has it.
    /// @p magnet: the search row's link, its trackers join a .torrent without them (a Meta API
    /// .torrent has none). The default trackers (I2P ones as for any torrent) come too, a bare
    /// magnet's at once (else only DHT finds its peers, none at all where DHT gets no nodes).
    BtAddResult addCandidate(const QByteArray& torrentOrMagnet, const QString& savePath, const QString& magnet = {});
    [[nodiscard]] bool isCandidate(const QString& id) const;
    /// The only pieces fetched of a candidate, @p first before the others. Once all are here
    /// libtorrent calls it finished and leaves the seeds: they are dialled again when more is asked.
    bool setCandidatePieces(const QString& id, const QList<int>& pieces, const QList<int>& first = {});

    bool remove(const QString& id, bool deleteFiles);
    bool pause(const QString& id);
    /// @p byUser: resuming a seed at its limit keeps it seeding past the limit
    bool resume(const QString& id, bool byUser = true);
    bool recheck(const QString& id);
    /// File @p path of a torrent was deleted outside libtorrent (Shared Files): skipped in
    /// every torrent holding it, then rechecked so its pieces are neither served nor fetched
    /// again. Call after the delete. Returns the torrents left with no wanted file.
    QStringList skipDeletedFile(const QString& path);
    /// #224: unfinished files of the torrent looked for in @p folders (size, then the torrent's
    /// own hashes). Proved ones are used where they are (not copied), then the torrent is
    /// rechecked. Remove with files keeps them. @p done: nullopt = unknown id, busy or stopped.
    void locateFiles(const QString& id, const QStringList& folders, std::function<void(std::optional<BtLocateReport>)> done);
    /// Called once the found files are asked of libtorrent, before its answers are read.
    void setLinksAskedHookForTests(std::function<void()> hook);
    /// Files used in place (file index → path).
    [[nodiscard]] std::map<int, QString> locatedFiles(const QString& id) const;
    bool reannounce(const QString& id);
    /// Moves the torrent's data to @p dir (#187); an errored torrent (disk full) restarts
    /// there. Async: storage_moved(_failed)_alert finishes it. false: unknown id or busy.
    /// The name taken there: renamed first, and not moved when that fails.
    bool moveStorage(const QString& id, const QString& dir);
    /// Renames the torrent's folder (single file: the file) under its save folder. All files or
    /// none: one that fails takes the others back. The folder of another torrent is shared with it
    /// when no file is in the other's way, there or on disk. @p done: empty, or why not (English).
    void renameRoot(const QString& id, const QString& name, std::function<void(const QString& error)> done);
    [[nodiscard]] bool isRenaming(const QString& id) const;
    /// One libtorrent priority 0..7 per file, in file order.
    bool setFilePriorities(const QString& id, const QList<int>& priorities);

    /// Per-torrent speed, peer and seed limits. nullopt: unknown id.
    /// Download category of @p id (Preferences::categories() index), 0 = none. Kept in
    /// BT/categories.json. false: unknown id.
    bool setCategory(const QString& id, int category);
    [[nodiscard]] int category(const QString& id) const;   ///< 0: none, or unknown id
    /// After the category list changed: every stored index through @p remap (0 = gone).
    /// Stopped: the file on disk is rewritten instead, for the next start. May be kept and
    /// called later (the last run's files still being read): capture by value.
    void remapCategories(const std::function<int(int)>& remap);
    /// remapCategories() for an engine never started this run: the file in @p stateDir.
    static void remapCategoriesOnDisk(const QString& stateDir, const std::function<int(int)>& remap);

    [[nodiscard]] std::optional<BtTorrentOptions> options(const QString& id) const;
    bool setOptions(const QString& id, const BtTorrentOptions& options);
    /// Adds trackers to the last tier, skipping those already there.
    bool addTrackers(const QString& id, const QStringList& urls);
    bool removeTrackers(const QString& id, const QStringList& urls);
    /// One edit of the tracker list (#143). nullopt: unknown id; false: nothing changed.
    std::optional<bool> editTrackers(const QString& id, const BtTrackerEdit& edit);

    /// The rows as of the last status update (≤ 1 s old); candidates left out.
    [[nodiscard]] QList<BtTorrentRow> torrents() const;
    [[nodiscard]] std::optional<BtTorrentRow> torrent(const QString& id) const;
    /// torrents() without a copy, i2pMode not filled in: sums over all rows
    void forEachTorrent(const std::function<void(const BtTorrentRow&)>& fn) const;
    /// Detail queries answer from the last libtorrent answer and ask for a new one: the
    /// first call may be empty, the next (≤ 1 s) has it. Never waits for libtorrent's thread.
    [[nodiscard]] QList<BtFileRow> files(const QString& id) const;
    /// files() plus the piece maps of the unfinished ones
    [[nodiscard]] QList<BtFileRow> filesWithPieces(const QString& id) const;
    /// files() with progress newer than the last change of the torrent; nullopt: asked,
    /// torrentChanged follows with it
    [[nodiscard]] std::optional<QList<BtFileRow>> currentFiles(const QString& id) const;
    /// The torrents of the last run from @p stateDir's resume data, no session needed (BT
    /// off: the share guard still applies btShareMode). Magnets without metadata are left out.
    [[nodiscard]] static QList<BtSavedTorrent> savedTorrents(const QString& stateDir, const QString& downloadDir);
    [[nodiscard]] QList<BtPeerRow> peers(const QString& id) const;
    [[nodiscard]] QList<BtTrackerRow> trackers(const QString& id) const;
    /// Peers per piece, bucketed (BtTorrentView::availabilityMap).
    [[nodiscard]] QByteArray availabilityMap(const QString& id) const;
    [[nodiscard]] BtStatus status() const;
    /// The open listen sockets. The port can differ per address: libtorrent takes the next
    /// one where the configured port is in use.
    [[nodiscard]] QList<BtListenEndpoint> listenSockets() const;

    /// The disk I/O of the session, for an ed3k join (torrent.md §4); null while stopped.
    [[nodiscard]] BtJoinDiskIo* diskIo() const;

    // -- an ed3k join (torrent.md §4): what it needs of a torrent ----------------

    /// Routes the piece checks of @p id through @p sink, also across stop/start. false:
    /// unknown id.
    bool attachJoin(const QString& id, std::shared_ptr<BtJoinSink> sink);
    void detachJoin(const QString& id);
    /// The bencoded info dictionary; empty before the metadata is there.
    [[nodiscard]] QByteArray infoSection(const QString& id) const;
    /// Pieces and files; nullopt before the metadata or for an unknown id.
    [[nodiscard]] std::optional<BtLayout> layout(const QString& id) const;
    /// Hands a whole piece to libtorrent (it hashes it as if a peer had sent it).
    bool addPiece(const QString& id, int piece, const QByteArray& data);
    /// Asks libtorrent for its download queue (async); partialPieces() has it a moment later.
    void requestPartialPieces(const QString& id);
    /// Pieces with blocks from peers (received or being written) at the last
    /// requestPartialPieces() answer; empty: no answer yet.
    [[nodiscard]] QBitArray partialPieces(const QString& id) const;
    /// Asks peers for these pieces first (a held piece waits for them).
    void raisePieces(const QString& id, const QList<int>& pieces);
    /// File @p fileIndex of @p id (-1: the largest playable, else the largest) for a player
    /// reading from @p offset. @p fetch: the pieces from the first missing one get
    /// deadlines, and passed pieces still in the write cache are flushed. nullopt: unknown
    /// id, no metadata yet, or no such file.
    [[nodiscard]] std::optional<BtStreamSpan> streamFrom(const QString& id, int fileIndex, qint64 offset, bool fetch);
    /// The archive preview of file @p fileIndex (-1: as streamFrom()). @p fetch: its first and
    /// last pieces (an archive's table of contents) are fetched before all others.
    [[nodiscard]] std::optional<BtFilePreview> filePreview(const QString& id, int fileIndex, bool fetch);
    /// Writes the blocks libtorrent holds in memory to disk; cacheFlushed follows. false:
    /// unknown id (no signal).
    bool flushCache(const QString& id);
    /// Pieces libtorrent has (hash passed); empty before the metadata or for an unknown id.
    /// From the last status update (≤ 1 s old) plus finished pieces; never waits.
    [[nodiscard]] QBitArray havePieces(const QString& id) const;
    /// libtorrent has checked the files since the last (re)check began, havePieces is
    /// current. false while queued for a check: writing into its files then could
    /// overwrite pieces it would have found whole (#264).
    [[nodiscard]] bool filesChecked(const QString& id) const;
    /// The ed3k:file link the torrent was added with (link or magnet `xs`); kept across
    /// restarts. Empty: none.
    [[nodiscard]] QString ed3kLink(const QString& id) const;

signals:
    void torrentAdded(const QString& id);
    void torrentChanged(const QString& id);
    void torrentRemoved(const QString& id);
    /// Before torrentRemoved, a user torrent only (no candidate): whether it was complete.
    void torrentLeft(const QString& id, bool complete);
    /// every wanted byte is there
    void torrentFinished(const QString& id);
    /// After torrentFinished, only for one that was downloading: not a seed loaded or checked
    void downloadFinished(const QString& id);
    /// File @p path (absolute) of a user torrent is complete and on disk; before torrentFinished
    void fileCompleted(const QString& id, const QString& path);
    void statusChanged();
    /// The info dictionary of a magnet arrived.
    void metadataReceived(const QString& id);
    /// libtorrent's verdict on a piece of a torrent (not of a hidden candidate).
    // was: of a torrent with a join attached only
    void pieceResult(const QString& id, int piece, bool passed);
    /// libtorrent checked the files of a torrent with a join attached; follows the status
    /// update with the checked pieces, so havePieces is current.
    void torrentChecked(const QString& id);
    /// A candidate is gone: removed, refused by libtorrent, or added by the user.
    void candidateRemoved(const QString& id);
    /// The info dictionary of a candidate magnet arrived; no piece is fetched yet.
    void candidateMetadata(const QString& id);
    /// Every block written before the last flushCache (or finish) is on disk.
    void cacheFlushed(const QString& id);
    /// A peer ("ip:port") gets no upload (antiLeech, banLeecherClients, setUploadBlockList);
    /// once an hour per address and reason. @p reason: English
    void uploadBanned(const QString& id, const QString& peer, const QString& reason);

private slots:
    void drainAlerts();
    void tick();

private:
    /// I2P flag, I2P trackers and the peers of the dropped kind (setOptions)
    void setI2pMode(const QString& id, BtI2pMode mode);
    /// Locate Files: the next batch of proved pieces read and given to libtorrent, then the links
    void locateCopyNext(const QString& id);
    /// Locate Files: stopped, then the found files linked (linkLocated)
    void locateLink(const QString& id);
    void noteUploadBan(const BtUploadBan& ban);

    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace eMule::bt
