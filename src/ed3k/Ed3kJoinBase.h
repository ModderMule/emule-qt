#pragma once

/// @file Ed3kJoinBase.h
/// @brief What every ed3k join (usenet.md §4, torrent.md §4) does on the ed3k side: ed3k
/// downloads of member roots (Kad sources, streams, block requests), manifests fetched
/// into memory, serving shared roots, sharing blobs, hashing complete files on a worker,
/// debounced saving, §4.2 set searches (ALIAS records naming sets), and what is kept for a
/// restart (blobs and verified members under Config/ed3k/<tag>/<owner>/).
///
/// Everything runs on the daemon thread (the engine's). The derived join says which
/// blocks it wants, where a block goes and what may be served; it keys its own state by
/// an owner id (queue item, torrent) and a member index.

#include "Ed3kFfi.h"
#include "utils/Log.h"

#include "utils/HashReads.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QHash>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

class QLoggingCategory;

namespace eMule {
class BlockFileWriter;
}

namespace eMule::ed3k {

namespace ffi = ::ed3k;

class Ed3kSession;

class Ed3kJoinBase : public QObject {
    Q_OBJECT

public:
    ~Ed3kJoinBase() override;

    /// Joins for what is there (saved ones loaded). Called when ed3k starts; idempotent.
    virtual void start() = 0;
    /// Saves every join and drops them; closes downloads. Before the ed3k node stops.
    virtual void stop() = 0;
    [[nodiscard]] bool isStarted() const { return m_started; }

    /// Holding back (usenet.md §6): no ALIAS records, no kept sets or lists. Default off.
    /// A change while started restarts the join; switching on withdraws the kept ALIAS records.
    void setHoldBack(bool on);
    [[nodiscard]] bool holdsBack() const { return m_holdBack; }
    /// hops.md §1: this network's files follow the hiding switch (Options › ed3k › Extended ›
    /// Kad publishing): downloads, shares, set and ALIAS records under the anonymous key while
    /// hiding runs. Off: node key only, a file of the anonymous key is left out (skipped).
    /// A change while started restarts the join; kept sets and ALIAS records are taken back
    /// first and go out again under their files' key. Default off.
    void setAnonKey(bool on);
    [[nodiscard]] bool anonKey() const { return m_anonKey; }
    /// Days a deleted file's records stay out (alias.md §3 "Deleted file"; yaml
    /// ed3k.deletedFileDays, default 365, 0: no age limit, < 0: none). Shorter ends the rows
    /// over at once. Their network's check ends them regardless.
    void setDeletedDays(int days);
    [[nodiscard]] int deletedDays() const { return m_deletedDays; }
    /// A deleted file's name is asked at least this often (alias.md §3: 7 days)
    static constexpr qint64 kDeletedCheckMs = qint64(7) * 24 * 3600 * 1000;
    /// Deleted files kept (tests, Statistics).
    [[nodiscard]] std::size_t deletedCount() const { return deletedRows().size(); }
    /// Kad searches (sources, claims) on/off; tests switch them off.
    void setSearchEnabled(bool on) { m_searchEnabled = on; }
    /// Block writes on a writer thread (the daemon); off: inline (tests).
    void setBackgroundWrites(bool on) { m_backgroundWrites = on; }
    /// Sources of a download are searched again every @p everyMs while no stream holds a
    /// slot, and when its last stream closed, at most once per @p minGapMs. Tests shorten it.
    void setSourceResearch(int everyMs, int minGapMs);
    /// Kad source searches asked for so far (tests).
    [[nodiscard]] std::size_t sourceSearches() const { return m_sourceSearches; }
    /// File reads queued or running on a worker (tests).
    [[nodiscard]] std::size_t readsInFlight() const;
    /// Reads of @p owner queued or running.
    [[nodiscard]] bool readsPending(const QString& owner) const;
    /// A scan of the temp dirs runs (scanMets): unfinished items still come in.
    [[nodiscard]] bool metsLoading() const { return m_metsLoading; }
    /// Every .met read of a background scan takes this long (a cloud mount).
    void setMetReadDelayForTests(int ms) { m_metReadDelayMs = ms; }
    /// .met files that scan listed (-1: still listing) and read so far.
    [[nodiscard]] qsizetype metsListed() const { return m_metsListed; }
    [[nodiscard]] qsizetype metsRead() const { return m_metsRead; }
signals:
    /// metsLoading(), metsListed() or metsRead() changed (a batch landed, the scan ended).
    void metScanChanged();
    /// The kept set and ALIAS records of @p owner were published again after a start
    /// (@p aliases: records taken; 0 while holding back).
    void keptRecordsPublished(const QString& owner, int aliases);
    /// A source lookup of @p root answered plain links at hosters for the whole file
    /// (hoster.md §2: riders of SOURCE records; sealed and partial ones left out).
    void sourceLinksFound(const ::ed3k::Root& root, const QStringList& links);

public:
    /// A file hashed: its root and block values.
    struct FileHash {
        ffi::Root root;
        std::uint64_t size = 0;
        ffi::Bytes hashes;
        QByteArray ed2k{}; ///< eD2K MD4 (16 B) when asked for, in the same read; else empty
        qint64 mtimeMs = 0; ///< hashInBackground: the file's date once read, taken on the worker
    };

    /// Whether this node serves @p root (a member or a blob) now.
    [[nodiscard]] bool sharesRoot(const ffi::Root& root) const { return m_shared.contains(root); }
    /// Whether another sharer (eMule's share list over ed3k) serves @p root already: a
    /// complete file is not opened here again.
    void setSharedElsewhere(std::function<bool(const ffi::Root&)> pred) { m_sharedElsewhere = std::move(pred); }
    /// A set search of @p owner is running or has candidates left.
    [[nodiscard]] bool setSearching(const QString& owner) const;
    /// A priority switch at a node may happen now: with a slot always; queued, only 30 min after
    /// the last queued switch there (Protocol.md §12.5: a 2nd within the budget is BUSY).
    [[nodiscard]] static bool switchAllowed(bool queued, std::optional<std::chrono::steady_clock::time_point> last,
                                            std::chrono::steady_clock::time_point now);

    /// A source of a download as the Transfers list shows it: its stream at the uploader.
    struct SourceInfo {
        ffi::KeyKind key = ffi::KeyKind::Node;   ///< the key of ours it serves
        ffi::NodeId node;
        ffi::Root root;
        QString join;                            ///< the join's tag ("torrent", "usenet", "hoster", "dl", ...)
        QString fileName;                        ///< the download's (empty: unnamed)
        std::uint64_t size = 0;
        std::optional<ffi::Address> endpoint;    ///< none: relays only, or the anonymous key
        bool holding = false;     ///< holds an upload slot there
        /// asked for this file; its one stream there (§12.5) serves @c otherName now
        bool otherFile = false;
        QString otherName;
        /// the other downloads of ours waiting for this node (eD2K's A4AF files of the source)
        QStringList otherWants;
        /// FileStatus.have per 4 MiB piece (missing bits are held, empty = complete file)
        std::vector<std::uint8_t> have;
        bool haveKnown = false;   ///< a FileStatus.have came (was: empty read as not told)
        /// per 4 MiB piece: every block of it is ours (what the join still wants is not)
        std::vector<bool> ownPieces;
        /// block offsets asked on its stream, not here yet (in order)
        std::vector<std::uint64_t> asked;
    };
    /// The sources of @p root: stream holders, then nodes held by another download of ours.
    [[nodiscard]] std::vector<SourceInfo> sourcesOf(const ffi::Root& root) const;
    /// Nodes where @p root waits for another download's turn (eD2K's A4AF source count).
    [[nodiscard]] int waitingFor(const ffi::Root& root) const;
    /// The roots of this join with a waitingFor() above 0.
    [[nodiscard]] std::set<ffi::Root> waitingRoots() const;
    /// sourcesOf @p root in every join of @p session.
    [[nodiscard]] static std::vector<SourceInfo> sourcesAt(const Ed3kSession& session, const ffi::Root& root);
    /// Download source @p node of @p key in any join of @p session; nullopt: no stream there.
    [[nodiscard]] static std::optional<SourceInfo> sourceAt(const Ed3kSession& session, ffi::KeyKind key,
                                                          const ffi::NodeId& node);
    /// The sources of @p session holding an upload slot for us (the Downloading list).
    [[nodiscard]] static std::vector<SourceInfo> downloadingAt(const Ed3kSession& session);
    /// A node any join of @c session downloads from or waits for, without its file (Known Clients).
    struct SourceNode {
        ffi::KeyKind key = ffi::KeyKind::Node;
        ffi::NodeId node;
        std::optional<ffi::Address> endpoint;    ///< none: relays only, or the anonymous key
        bool holding = false;                    ///< holds an upload slot there
        QStringList joins;                       ///< tags of the torrent/usenet/hoster joins that want it
    };
    /// Each node once.
    [[nodiscard]] static std::vector<SourceNode> sourceNodesAt(const Ed3kSession& session);
    /// Tag of the first torrent/usenet/hoster join of @p session sharing or downloading @p root; empty: none.
    [[nodiscard]] static QString networkJoinAt(const Ed3kSession& session, const ffi::Root& root);
    /// A job of a join: its tag and owner (torrent id, usenet item id, "h<id>" hoster item, md4 hex).
    struct JoinOwner {
        QString tag;
        QString owner;
        friend bool operator==(const JoinOwner&, const JoinOwner&) = default;
    };
    /// Jobs of the eD2K/torrent/usenet/hoster joins of @p session sharing or downloading @p root:
    /// the other names of a root known here (alias.md has no root → name lookup).
    [[nodiscard]] static std::vector<JoinOwner> aliasJobsAt(const Ed3kSession& session, const ffi::Root& root);
    /// Torrent/usenet/hoster jobs of @p session with a root of theirs downloaded or shared on
    /// ed3k: the Transfers Downloading list shows their own network's clients too.
    [[nodiscard]] static std::vector<JoinOwner> networkJobsAt(const Ed3kSession& session);
    /// The other eD2K/torrent/usenet/hoster networks a torrent/usenet/hoster job shares a root
    /// with: "<tag>|<owner>" -> their tags. Jobs with none are left out. Walks every root.
    [[nodiscard]] static QHash<QString, QStringList> otherNetworksAt(const Ed3kSession& session);
    /// The ed3k sources of the downloads of job @p owner of the join tagged @p tag (one per
    /// node and key, a slot holder first): its peers in the Torrents/Usenet/Hoster tab.
    [[nodiscard]] static std::vector<SourceInfo> jobSourcesAt(const Ed3kSession& session, const QString& tag,
                                                             const QString& owner);
    /// Whether the join tagged @p tag of @p session has job @p owner. nullopt: that join is
    /// not started (ed3k starting or off), nothing can be judged yet.
    [[nodiscard]] static std::optional<bool> joinedAt(const Ed3kSession& session, const QString& tag,
                                                      const QString& owner);
    [[nodiscard]] const QString& tag() const { return m_tag; }
    /// What a network join (eD2K, BitTorrent, usenet, hoster) does with a root (File Details).
    struct JoinState {
        enum class Kind {
            Joined,      ///< a job of it shares or downloads the root on ed3k
            Skipped,     ///< left out, see reason (a job of it holds the file or would)
            Available,   ///< running, no job of it holds the root
            Off,         ///< not started (its network or ed3k off)
        };
        QString tag;
        Kind kind = Kind::Off;
        QStringList owners;   ///< Joined, Skipped: its jobs
        /// Skipped: "anonKey" (hops.md §1: the root is under the anonymous key, the network's
        /// anonymous key switch is off)
        QString reason;
        /// Joined: true while held under the anonymous key (the network's switch on)
        bool anon = false;
    };
    /// One row per network join of @p session (eD2K, BitTorrent, usenet, hoster) for @p root.
    [[nodiscard]] static std::vector<JoinState> joinStatesAt(const Ed3kSession& session, const ffi::Root& root);
    /// hops.md §1: this join (not anonCapable) left @p root out, it is under the anonymous key.
    [[nodiscard]] bool skipped(const ffi::Root& root) const { return m_skipped.contains(root); }

    // -- #224 local copies -------------------------------------------------------

    /// A file on disk found under @p root (folder scan, Ed3kLocalScan): every join of
    /// @p session copies from it like from a shared file, the open downloads of it start now.
    /// Kept for the session; a read checks @p size and @p mtimeMs (changed: not read).
    static void addFoundCopy(const Ed3kSession& session, const ffi::Root& root, const QString& path,
                             std::uint64_t size, qint64 mtimeMs);
    /// Found copies of @p session (tests, Statistics).
    [[nodiscard]] static int foundCopies(const Ed3kSession& session);
    /// Root and size of every open file download of @p session (what a folder scan looks for).
    [[nodiscard]] static std::vector<std::pair<ffi::Root, std::uint64_t>> wantedFiles(const Ed3kSession& session);
    /// A whole file of @p root (@p size bytes) here: a shared one all servable, or a found
    /// copy; empty: none. No disk access (the read checks).
    [[nodiscard]] static QString localCopyPath(const Ed3kSession& session, const ffi::Root& root, std::uint64_t size);
    /// Block values (hash blob) of @p root stored by a join of @p session, to @p done (now or
    /// later, nullopt: unreadable); false: none stores them (hash a copy instead).
    using HashesDone = std::function<void(std::optional<std::span<const std::byte>>)>;
    static bool storedHashes(const Ed3kSession& session, const ffi::Root& root, const HashesDone& done);
    /// Hashes @p path (blocking: a worker): its root, size and hash blob; nullopt: unreadable
    /// or cancelled.
    [[nodiscard]] static std::optional<std::tuple<ffi::Root, std::uint64_t, ffi::Bytes>> hashFileBlob(const QString& path,
                                                                                                     const std::atomic<bool>& cancel);
    /// Hashes @p path (blocking: a worker); root and size, nullopt: unreadable or cancelled.
    [[nodiscard]] static std::optional<std::pair<ffi::Root, std::uint64_t>> hashFileRoot(const QString& path,
                                                                                      const std::atomic<bool>& cancel);

protected:
    static constexpr std::uint64_t kBlock = 256 * 1024;
    /// One .met read on the worker; returns what takes it up on this thread (empty: skipped).
    using MetRead = std::function<std::function<void()>(const QString& metPath)>;
    /// Lists the @p suffix files of @p dirs and reads them on a worker (@p before first, there).
    /// Batches (kMetBatch files or kMetBatchMs) are taken up here as they come, @p batchDone(last)
    /// after each: a slow mount (rclone, NAS) shows its items while read, not after the whole scan.
    /// @p read runs on kMetReaders threads at once (a mount's latency, not its rate); taken up in list order.
    /// Folder by folder, local disks first; @p batchDone(false) runs once before any is listed
    /// (a cloud mount lists for minutes), so the list goes on with what is there.
    /// Never waits for the write queue: what is queued counts as listed (running downloads keep
    /// it filled, a scan again waited for good). metsListed() is -1 while a folder is listed.
    /// @p listed gets each folder's paths before their batches, @p last with the last ones.
    /// Order: the local disk, external ones, then network and cloud mounts.
    void scanMets(const QStringList& dirs, QStringView suffix, bool subfolders, std::function<void()> before,
                  MetRead read, std::function<void(bool last)> batchDone,
                  std::function<void(const QString& dir, const QStringList& paths, bool last)> listed = {});
    /// The scan in flight is dropped (stop()): no batch of it is taken up any more.
    void dropMetScan();
    static constexpr std::size_t kMetBatch = 256;
    static constexpr qint64 kMetBatchMs = 1000;
    static constexpr int kMetReaders = 8;
    /// setSharedElsewhere says so
    [[nodiscard]] bool sharedElsewhere(const ffi::Root& root) const { return m_sharedElsewhere && m_sharedElsewhere(root); }
    /// #224: blocks of a local copy per background read
    static constexpr std::size_t kCopyBatch = 16;
    /// bytes queued for a slow disk above which no more are asked for
    static constexpr std::uint64_t kWritesMax = 32ULL * 1024 * 1024;
    static constexpr int kCopyWaitMs = 200;   ///< writesBehind(): next local copy batch after this
    /// Largest set manifest (file-set.md §2.1)
    static constexpr std::uint64_t kManifestMax = 4ULL * 1024 * 1024;
    /// member index of a set's manifest fetched into memory (set searches, links)
    static constexpr int kSetManifest = -1;
    /// a complete member whose hash failed is hashed again after this long (and at the next start)
    static constexpr int kRehashMs = 10 * 60 * 1000;
    static constexpr int kRehashTries = 6;

    /// One ed3k download: a member's root into its file, or a manifest into memory.
    struct Download {
        QString owner;
        int member = -1;
        std::uint64_t size = 0;
        std::map<std::uint64_t, bool> streams;                ///< stream → holds a slot
        std::map<std::uint64_t, std::uint64_t> outstanding;   ///< offset → stream
        std::set<ffi::NodeId> asked;
        bool hashes = false;
        /// fetched into memory (fetchBlob): the bytes and the blocks there
        bool inMemory = false;
        QByteArray memory;
        std::set<std::uint64_t> got;
        /// sources last searched (ms since the epoch); 0: never
        qint64 searchedAt = 0;
        /// stream → the uploader's piece bitmap as FileStatus told it (missing bits held)
        std::map<std::uint64_t, std::vector<std::uint8_t>> sourceHave;
        /// stream → last usable FileStatus (for late eD2K hints joining an already-open stream)
        std::map<std::uint64_t, ffi::event::FileStatus> usableStatus;
        /// the key it is downloaded under (hops.md §1; Ed3kHide::keyFor at open)
        ffi::KeyKind key = ffi::KeyKind::Node;
        /// anonymous key: downloadOpen done (after the first anonFileRequest held the root there)
        bool anonOpened = false;
        /// #224: blocks read from a local copy (copyLocal); network requests wait meanwhile
        bool copying = false;
        bool copied = false;   ///< the local copy was read through once
        bool writeWait = false;   ///< requests held back: the disk is behind (writesBehind)
        int copiedBlocks = 0;
        /// stream → when it got its slot and the bytes of the last seconds (endgame trim)
        struct StreamRate {
            qint64 slotSince = 0;                              ///< ms since the epoch; 0: no slot
            std::deque<std::pair<qint64, std::uint64_t>> got;  ///< (ms, bytes) of recent blocks
        };
        std::map<std::uint64_t, StreamRate> rates;
    };

    /// A file read for a worker. size, mtimeMs >= 0: the file must still have them.
    struct FileRead {
        QString path;
        std::uint64_t offset = 0;
        std::uint32_t len = 0;
        qint64 size = -1;
        qint64 mtimeMs = -1;
        QString fallback = {}; ///< read when path is not there
    };
    /// A file as a worker found it.
    struct FileStat {
        bool isFile = false;
        qint64 size = 0;
        qint64 mtimeMs = 0;
    };
    /// What tells whether a member that could not be read is gone for good: its files (the
    /// first there counts; looked at on a worker), or gone already.
    struct GoneCheck {
        bool gone = false;
        QStringList paths;
    };
    using ReadResults = std::vector<std::optional<QByteArray>>;

    /// A root this node serves: a member's file (owner, member) or a blob in memory.
    struct Shared {
        QString owner;
        int member = -1;
        std::uint64_t size = 0;
        QByteArray blob;
        /// last told to the engine (fileHave): every FileRequest of a download carries it,
        /// packmule takes a request's have as the file's (was: Have{}, cleared it per source)
        ffi::Have have;
    };

    /// @p tag names the join in log lines ("usenet", "torrent").
    Ed3kJoinBase(Ed3kSession& session, const QString& configDir, QString tag, QObject* parent);

    // -- what the derived join decides ------------------------------------

    /// Block offsets of a file download still wanted (outstanding ones are skipped here).
    [[nodiscard]] virtual std::vector<std::uint64_t> wantedBlocks(const Download& d) const = 0;
    /// A block wanted but not asked for now: what is on disk of it is being checked.
    [[nodiscard]] virtual bool heldBack(const Download& d, std::uint64_t offset) const { Q_UNUSED(d) Q_UNUSED(offset) return false; }
    /// Name of a file download, shown on its Kad source lookups; empty: none.
    [[nodiscard]] virtual QString downloadName(const ffi::Root& root, const Download& d) const
    {
        Q_UNUSED(root) Q_UNUSED(d) return {};
    }
    /// A verified block of a file download arrived.
    virtual void onFileBlock(const Download& d, const ffi::event::Block& b) = 0;
    /// A blob (fetchBlob) is complete and verified block by block. The download is gone.
    virtual void onBlobFetched(const QString& owner, int member, const ffi::Root& root, const QByteArray& data) = 0;
    /// The engine holds download @p d of @p root now, no source asked yet: the place for
    /// block values kept of an earlier run (Engine::downloadHashes).
    virtual void onDownloadOpen(const Download& d, const ffi::Root& root) { Q_UNUSED(d) Q_UNUSED(root) }
    /// The block values of a download arrived (event::Hashes).
    virtual void onDownloadHashes(const Download& d, const ffi::Bytes& blob) { Q_UNUSED(d) Q_UNUSED(blob) }
    /// #224: a block of download @p d read from a local copy (copyLocal): taken like a network
    /// block (written, counted); true: taken. Default: not taken.
    virtual bool takeLocalBlock(const Download& d, std::uint64_t offset, std::span<const std::byte> data)
    {
        Q_UNUSED(d) Q_UNUSED(offset) Q_UNUSED(data) return false;
    }
    /// #224: the local copy of @p d was read through, @p blocks taken; the network asks for the
    /// rest after this (the download may be gone already: complete).
    virtual void onLocalCopyDone(const Download& d, int blocks) { Q_UNUSED(d) Q_UNUSED(blocks) }
    /// Writes of @p d's blocks queued past what the disk keeps up with: the local copy and
    /// new block requests wait. Default: the base's writer (writeBlockData).
    [[nodiscard]] virtual bool writesBehind(const Download& d) const { Q_UNUSED(d) return blockWritesBehind(); }
    /// Where the bytes of a shared member to serve are (read on a worker); nullopt: not
    /// servable (not verified, gone).
    [[nodiscard]] virtual std::optional<FileRead> sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const = 0;
    /// The upload priority of a shared member, for the engine's queue (eMule's score).
    [[nodiscard]] virtual ffi::UploadPriority uploadPriority(const Shared& s) const
    {
        Q_UNUSED(s) return ffi::UploadPriority::Normal;
    }
    /// PowerShare is on for a shared member: the engine's queue serves its requesters first.
    [[nodiscard]] virtual bool powerShared(const Shared& s) const { Q_UNUSED(s) return false; }
    /// A shared member could not be read: where to look whether its file is gone. No disk access.
    [[nodiscard]] virtual GoneCheck goneCheck(const Shared& s) const { Q_UNUSED(s) return {}; }
    /// Whether @p stat of goneCheck()'s file says it is gone for good (not shared then).
    [[nodiscard]] virtual bool sharedGone(const Shared& s, const FileStat& stat) const { Q_UNUSED(s) return !stat.isFile; }
    /// Engine events the base leaves alone (AliasFound of searches not startSetSearch's ...).
    virtual void onOtherEvent(const ffi::Event& event) { Q_UNUSED(event) }
    /// event::WantHashes of a shared root opened with hashesStored: true when taken (answer
    /// later with hashesProvide / hashesFail, by @p id); false: failed for it.
    [[nodiscard]] virtual bool answerHashes(std::uint64_t id, const ffi::Root& root) { Q_UNUSED(id) Q_UNUSED(root) return false; }
    /// The block values of @p root this join stores, to @p done (now or later); false: none.
    virtual bool readHashes(const ffi::Root& root, const HashesDone& done) { Q_UNUSED(root) Q_UNUSED(done) return false; }
    /// event::HashesLost: the stored values of a shared root failed (hash it again).
    virtual void onHashesLost(const ffi::Root& root) { Q_UNUSED(root) }
    /// A file stream of a download was opened to @p source (FileRequest sent).
    virtual void onStreamOpened(const ffi::Root& root, std::uint64_t stream, const ffi::Source& source)
    {
        Q_UNUSED(root) Q_UNUSED(stream) Q_UNUSED(source)
    }
    /// The FileStatus of a stream of this join (after the base took it).
    virtual void onStreamStatus(const ffi::event::FileStatus& status) { Q_UNUSED(status) }
    /// A stream of this join closed (after the base dropped it).
    virtual void onStreamClosed(const ffi::event::StreamClosed& closed) { Q_UNUSED(closed) }
    /// Download priority, -2 (very low) to 2 (very high), eD2K's order (realPriority - 2).
    /// Turn order at a source node shared with other downloads (one file stream per uploader,
    /// Protocol.md §12.5): higher first (a higher waiter takes the node from a lower holder at
    /// once), the same in arrival order. Also the weight of a download in the session's
    /// block-request depth and its stream cap (priorityWeight). Default 0.
    [[nodiscard]] virtual int downloadPriority(const Download& d) const { Q_UNUSED(d) return 0; }
    /// A player waits on @p d (Protocol.md §12.6): the media rate in bytes of file per second,
    /// 0 when not known; nullopt: none waits (or the pref is off), the full depth.
    [[nodiscard]] virtual std::optional<std::uint64_t> playingMediaRate(const Download& d) const
    {
        Q_UNUSED(d) return std::nullopt;
    }
    /// The download's own stream cap (eD2K's per-file source limit); 0: by priority (streamCap).
    [[nodiscard]] virtual int downloadSourceLimit(const Download& d) const { Q_UNUSED(d) return 0; }
    /// Whether @p owner still wants a set: the candidates of its set searches are tried only then.
    [[nodiscard]] virtual bool wantsSet(const QString& owner) const { Q_UNUSED(owner) return false; }
    /// The manifest of the set tried for @p owner arrived (verified block by block): take it,
    /// or refuseSet(). The download is gone.
    virtual void onSetManifest(const QString& owner, const ffi::Root& root, const QByteArray& data)
    {
        Q_UNUSED(owner) Q_UNUSED(root) Q_UNUSED(data)
    }
    /// Every set search of @p owner ended and no set was taken.
    virtual void onSetSearchDone(const QString& owner) { Q_UNUSED(owner) }
    /// Whether what is kept of @p owner is still wanted (its queue item, its torrent is there).
    [[nodiscard]] virtual bool keepsOwner(const QString& owner) const { Q_UNUSED(owner) return false; }
    /// The file of a kept member now; empty: none.
    [[nodiscard]] virtual QString keptMemberPath(const QString& owner, int member) const
    {
        Q_UNUSED(owner) Q_UNUSED(member) return {};
    }
    /// Every place it may be, best first: a worker sees which is there. No disk access.
    [[nodiscard]] virtual QStringList keptMemberPlaces(const QString& owner, int member) const
    {
        return {keptMemberPath(owner, member)};
    }
    /// A worker found a kept member's file gone. true: @p owner may be unwanted now.
    virtual bool keptMemberGone(const QString& path) { Q_UNUSED(path) return false; }
    /// Whether @p path is there: at once on the system drive, else asked on a worker (a dead
    /// drive must not hold the daemon thread). Not called once stopped.
    void askExists(const QString& path, std::function<void(bool)> done);
    /// Kept blobs are shared (again); false while they are held back (usenet §6).
    [[nodiscard]] virtual bool shareKeptBlobs() const { return true; }
    /// What was kept of @p owner is shared again; false holds it back (kept on disk).
    [[nodiscard]] virtual bool sharesKeptOwner(const QString& owner) const { Q_UNUSED(owner) return true; }
    /// Whether this join's downloads and member shares follow the hiding switch (Ed3kHide):
    /// plain downloads and the share list always. Joins of other networks as the user set it
    /// per network (setAnonKey; was: never, they stayed on the node key).
    // was: [[nodiscard]] virtual bool anonCapable() const { return false; }
    [[nodiscard]] virtual bool anonCapable() const { return m_anonKey; }
    /// Hiding started (true) or stopped (false; the anonymous node took its downloads and
    /// shares along, the base dropped them). Default: nothing.
    virtual void onHideChanged(bool hiding) { Q_UNUSED(hiding) }
    [[nodiscard]] virtual bool hasOwner(const QString& owner) const = 0;
    virtual void saveOwner(const QString& owner) = 0;
    /// true: saveOwner writes every owner's state (one file); saveDirty calls it once a pass
    [[nodiscard]] virtual bool savesAllOwners() const { return false; }

    // -- ed3k downloads ----------------------------------------------------

    /// Opens a download of @p root into the member's file and searches its sources.
    /// false: open already, or refused.
    bool openDownload(const ffi::Root& root, std::uint64_t size, const QString& owner, int member);
    /// The same into memory: onBlobFetched() when every block is there. The size is a stranger's
    /// claim: one above @p maxSize is refused, before anything is held (file-set.md §2.1).
    bool fetchBlob(const ffi::Root& root, std::uint64_t size, const QString& owner, int member,
                   std::uint64_t maxSize = kManifestMax);
    void stopDownload(const ffi::Root& root);
    /// Every download of @p owner.
    void stopDownloads(const QString& owner);
    [[nodiscard]] bool downloading(const ffi::Root& root) const { return m_downloads.contains(root); }
    /// The open download of @p root (streams, outstanding blocks); null: none.
    [[nodiscard]] const Download* downloadOf(const ffi::Root& root) const;
    /// Bytes of the fetches into memory (fetchBlob) of @p owner: their sizes, held once a block came.
    [[nodiscard]] std::uint64_t inMemoryBytes(const QString& owner) const;
    /// A source of a download's root: asked for the file.
    void addSource(const ffi::Root& root, const ffi::Source& source);
    void requestBlocks(const ffi::Root& root);
    /// #224: what wantedBlocks() lists of the open download @p root read from a local copy
    /// first (hasLocalCopy), batch by batch through takeLocalBlock(); its block requests wait
    /// meanwhile, onLocalCopyDone() after. false: none here, not open, or read once already.
    bool copyLocal(const ffi::Root& root);
    [[nodiscard]] bool copyingLocal(const ffi::Root& root) const;
    /// downloadPriority() of @p root changed: its waits re-ordered, nodes taken from or given
    /// to other downloads by the new order, its depth asked again.
    void priorityChanged(const ffi::Root& root);
    /// downloadSourceLimit() of @p root changed: a higher one takes sources of the next search.
    void sourceLimitChanged(const ffi::Root& root);
    /// eD2K's "Swap All A4AF Sources to This File": @p root goes first at every node it waits
    /// for; a queued holder there switches now (30 min budget, §12.5), a slot holder keeps its
    /// turn. Returns the nodes it waits for.
    int swapTurnsTo(const ffi::Root& root);
    /// Sources (open streams) holding each 4 MiB piece of @p d, as their FileStatus told it
    /// (255 at most); empty: no stream told a bitmap.
    [[nodiscard]] static std::vector<std::uint8_t> pieceAvailability(const Download& d);
    /// Bytes per second @p stream delivered over the last kRateWindowMs before @p nowMs.
    [[nodiscard]] static std::uint64_t streamRate(const Download& d, std::uint64_t stream, qint64 nowMs);
    /// Ranges outstanding on a stream while a player waits (§12.6: only enough to keep the
    /// source busy, a seek waits behind them): about @p streamRate times a lag that grows as
    /// the download's @p rate nears @p mediaRate (0: not known), 2 to @p depth.
    [[nodiscard]] static std::size_t playRanges(std::uint64_t streamRate, std::uint64_t rate, std::uint64_t mediaRate,
                                                std::size_t depth);
    /// Endgame trim (endgame::toDrop): slot streams of @p d to close, slowest first, given the
    /// blocks still wanted (outstanding ones included). Streams whose slot is younger than
    /// endgame::kGraceMs or whose bitmap is not known stay.
    [[nodiscard]] static std::vector<std::uint64_t> endgameDrops(const Download& d, std::span<const std::uint64_t> wanted,
                                                                 qint64 nowMs);
    static constexpr qint64 kRateWindowMs = 3000;
    /// Weight of a download (eD2K's order: very low 1 … very high 5).
    [[nodiscard]] int priorityWeight(const Download& d) const;

    // -- serving -----------------------------------------------------------

    /// Shares @p data from memory under its root; logs when it is not @p expect. Its root;
    /// nullopt: not shared. @p key: Anon opens and publishes it on the anonymous node
    /// (anonFileOpen, anonPublish; State while not hiding), recorded when anonCapable().
    // was: std::optional<ffi::Root> shareBlob(const QByteArray& data, const QString& name, std::optional<ffi::Root> expect);
    std::optional<ffi::Root> shareBlob(const QByteArray& data, const QString& name, std::optional<ffi::Root> expect,
                                       ffi::KeyKind key = ffi::KeyKind::Node);
    /// Opens a member file on the engine (complete or partial). false: refused (logged).
    bool shareMember(const ffi::SharedFile& file, const QString& owner, int member);
    void unshare(const ffi::Root& root);
    /// Forgets the share of @p root without closing it on the engine (another sharer took it).
    void forgetShare(const ffi::Root& root) { m_shared.erase(root); }
    /// What this join serves under @p root; null: nothing
    [[nodiscard]] const Shared* sharedOf(const ffi::Root& root) const
    {
        const auto it = m_shared.find(root);
        return it == m_shared.end() ? nullptr : &it->second;
    }
    /// uploadPriority() and powerShared() of @p root again (changed by the user).
    void updateUploadPriority(const ffi::Root& root);
    /// Every root of @p owner.
    void unshareOwner(const QString& owner);
    /// unshareOwner, its kept blobs (manifest, info dictionary) too, and its kept set and ALIAS
    /// records withdrawn: the owner leaves ed3k (torrent.md §6.3 turned off). Kept on disk.
    void withdrawOwner(const QString& owner);
    /// Publishes a shared file: its SOURCE record, and its keywords unless holding back
    /// (Publish::Both). A name without a keyword (Protocol.md §10.1) gets its source alone.
    /// The mode taken, or the engine's error.
    std::expected<ffi::Publish, ffi::Error> publishShared(const ffi::FileInfo& info);
    [[nodiscard]] bool isShared(const ffi::Root& root) const { return m_shared.contains(root); }
    /// #224: some join of the session serves a file under @p root here (Shared Files, a
    /// finished download, another torrent's member), not a member of @p owner of this join.
    [[nodiscard]] bool hasLocalCopy(const ffi::Root& root, const QString& owner) const;
    /// #224: where to read [@p offset, +@p len) of @p root from such a local copy; nullopt:
    /// none, or those bytes not servable there (unverified, changed).
    [[nodiscard]] std::optional<FileRead> localCopyRead(const ffi::Root& root, std::uint64_t offset, std::uint32_t len,
                                                        const QString& owner) const;
    /// Takes back what publishShared published (unpublish, or anonUnshare + anonUnpublish
    /// under the anonymous key).
    void unpublishShared(const ffi::Root& root, ffi::Publish mode);
    /// declined() changed (Ed3kSession::declinedChanged, declined-records.md §2): shared roots
    /// now listed are withdrawn (unpublishShared Both, their note); ones no longer listed are
    /// published again from the FileInfo publishShared kept. Their ALIAS and set records only
    /// at the next start (shareKept).
    virtual void onDeclinedChanged();
    /// publishShared keeps each FileInfo for onDeclinedChanged; off for a join with its own
    /// republish path (Ed3kShared: many files).
    void setKeepPublishInfo(bool on) { m_keepPublishInfo = on; }
    /// The key a member of this join is opened under: Ed3kHide::keyFor when anonCapable(),
    /// else the node key.
    [[nodiscard]] ffi::KeyKind keyFor(const ffi::Root& root) const;
    /// The key this join holds @p root under: the node key unless anonCapable(); then the
    /// recorded key, the engine's (fileKey) unless only joins of the node key hold it, else
    /// what keyFor would take.
    // was: the engine's key first: a torrent member opened under the node key first took
    // the shared file of the same root there for good (keys.json overwritten)
    [[nodiscard]] ffi::KeyKind keyOf(const ffi::Root& root) const;
    /// hops.md §1: @p root is under the anonymous key or an anonCapable() join takes it there
    /// (hiding). A join that is not anonCapable() leaves it out (skipped), never opens it.
    [[nodiscard]] bool anonHeld(const ffi::Root& root) const;
    /// hops.md §1: the set (MEMBER rows, published under the node key) of @p owner is left out
    /// while a member is skipped or anonHeld: it would tie the anonymous file to this node.
    /// anonCapable(): left out while its members are under both keys (setKeyOf).
    [[nodiscard]] bool withholdSet(const QString& owner, std::span<const ffi::Root> members) const;
    /// hops.md §1: the key the set records of @p owner go under (manifest, set, MEMBER rows):
    /// the one key all @p members are under (none yet: keyForUse). nullopt: withheld (both
    /// keys, a member left out, or the anonymous key while hiding is off).
    [[nodiscard]] std::optional<ffi::KeyKind> setKeyOf(const QString& owner, std::span<const ffi::Root> members) const;
    /// The key blobs of @p owner (manifest, info dictionary, article list) are shared under:
    /// setKeyOf of its members held and kept, and of @p members. nullopt: withheld, not shared
    /// (was: the node key, which showed the names of anonymous files under this node).
    [[nodiscard]] std::optional<ffi::KeyKind> blobKeyOf(const QString& owner, std::span<const ffi::Root> members = {}) const;
    /// ALIAS records one by one, each under its file's key (hops.md §1: an anonymous file's
    /// only through a path): the node key; State (held under the anonymous key) on the
    /// anonymous node when anonCapable() and hiding. The count published; none: the last error.
    std::expected<std::uint32_t, ffi::Error> publishAliasRecords(std::span<const ffi::Bytes> records);
    /// alias.md §3, §14.4: the `ed2k` ALIAS record of a file still downloaded, its bytes verified
    /// under both hashes here, and its SOURCE record (packmule takes an ALIAS only for a shared
    /// root). Taken back when the root is not shared any more. false: not shared yet, holding
    /// back, declined, under the anonymous key, shared files off ed3k.
    bool publishEarlyAlias(const ffi::Root& root, std::uint64_t size, const QString& name, const QByteArray& md4);
    void withdrawEarlyAlias(const ffi::Root& root);
    [[nodiscard]] bool earlyAliasOut(const ffi::Root& root) const { return m_earlyAliases.contains(root); }
    /// The set of manifest @p root taken back under either key.
    void unpublishSet(const ffi::Root& root);
    /// An anonCapable() join takes @p root (before it opens it): default, it shares or
    /// downloads it. Ed3kShared: a listed file hashed to it.
    [[nodiscard]] virtual bool claimsRoot(const ffi::Root& root) const
    {
        return m_shared.contains(root) || m_downloads.contains(root);
    }
    /// Hiding is off for long enough (Ed3kHide::fallbackDue) that the complete file @p root of
    /// the anonymous key goes to the node key; false while a join of the session keeps it.
    [[nodiscard]] bool keyFallsBack(const ffi::Root& root) const;
    /// This join holds @p root to its key whatever the fallback says: default, a download.
    [[nodiscard]] virtual bool keepsKey(const ffi::Root& root) const { return m_downloads.contains(root); }
    /// Moves an open download to @p key (hops.md §1: the user was asked): closed under its key,
    /// opened again under the other. false: no such download, or the key is the same.
    bool moveDownloadKey(const ffi::Root& root, ffi::KeyKind key);

    // -- hashing -----------------------------------------------------------

    /// A worker's hash or copy: progress 0-1000, and a stop from this thread.
    struct FileStep {
        std::atomic<int> permille{0};
        std::atomic<bool> stop{false};
    };
    /// Hashes @p path on a worker; @p done on this thread (nullopt: unreadable), not at
    /// all once stopped or destroyed. @p withEd2k: its eD2K hash too. @p step: its progress.
    /// One at a time per drive and @p use.
    void hashInBackground(const QString& path, std::function<void(std::optional<FileHash>)> done, bool withEd2k = false,
                          std::shared_ptr<FileStep> step = {}, HashReads::Use use = HashReads::Use::Share);
    /// Runs @p work on the hash thread of the drive of @p path (disk load lowered); the step it
    /// returns runs on this thread, not at all once stopped or destroyed.
    void runHashJob(const QString& path, std::function<std::function<void()>(const std::atomic<bool>& cancel)> work,
                    HashReads::Use use = HashReads::Use::Share);
    /// The same on this thread (files about to be deleted).
    [[nodiscard]] static std::optional<FileHash> hashNow(const QString& path);
    /// Hash state of the whole 256 KiB blocks of @p path below @p upTo (Hasher::checkpoint),
    /// for a whole read going on after a restart (httpWholeResume).
    struct HashCheckpoint {
        QByteArray blob;
        std::uint64_t offset = 0;
        /// bytes after the last whole block, [offset, upTo): a short last block checked alone
        QByteArray tail;
    };
    /// On a worker; @p done on this thread (nullopt: unreadable or no whole block), not at
    /// all once stopped or destroyed. @p permille: the bytes hashed so far, 0-1000.
    /// Own thread per drive: never waits behind whole-file hashes (a download waits on it).
    void checkpointInBackground(const QString& path, std::uint64_t upTo,
                                std::function<void(std::optional<HashCheckpoint>)> done,
                                std::shared_ptr<std::atomic<int>> permille = {});

    /// "Move to" (#187): the part file @p src to @p dst on a worker (rename, else a copy
    /// that fits; the source then goes). @p done on this thread, empty = moved; also after a
    /// stop (the move is not cut short: the caller must learn where the file is), not at all
    /// once destroyed. The caller writes its .met beside the new place.
    /// @p permille: the copy so far, 0-1000.
    void relocateInBackground(const QString& src, const QString& dst, std::uint64_t dataSize,
                              std::function<void(QString error)> done,
                              std::shared_ptr<std::atomic<int>> permille = {});
    /// Delivers @p src to @p dst across volumes on a worker (FileMoveThread::copyThenRename).
    /// @p done on this thread, true = there and @p src gone; not at all once stopped or destroyed.
    void copyInBackground(const QString& src, const QString& dst, std::shared_ptr<FileStep> step,
                          std::function<void(bool ok)> done);

    /// @p ask (a stat, a mkpath: may block for minutes on a mount) on a worker, then @p done
    /// with its answer on this thread; not at all once destroyed. Its own few threads: file
    /// copies and reads fill the global pool.
    template <class Ask, class Done>
    void askDisk(Ask ask, Done done)
    {
        QPointer<Ed3kJoinBase> self(this);
        askPool().start([self, ask = std::move(ask), done = std::move(done)]() mutable {
            auto found = ask();
            if (auto* app = QCoreApplication::instance())
                QMetaObject::invokeMethod(
                    app,
                    [self, done = std::move(done), found = std::move(found)]() mutable {
                        if (self)
                            done(std::move(found));
                    },
                    Qt::QueuedConnection);
        });
    }
    [[nodiscard]] static QThreadPool& askPool();

    // -- reads ---------------------------------------------------------------

    /// One read; nullopt: unreadable, short, or the file changed (size, mtimeMs).
    [[nodiscard]] static std::optional<QByteArray> readFile(const FileRead& r);
    /// Reads @p reads on the read pool of the first one's drive; @p done on this thread with one result
    /// each, in order. One batch per @p owner at a time (the order of the calls); dropped at
    /// closeAll(). Inline while m_readsNow.
    /// @p wanted (as its turn comes): false drops the batch, @p done is not called.
    void readInBackground(const QString& owner, std::vector<FileRead> reads, std::function<void(ReadResults)> done,
                          std::function<bool()> wanted = {});
    /// Looks at @p paths (the first there counts) on a worker of their drive; @p done on this
    /// thread, not at all once stopped or destroyed.
    void statInBackground(const QStringList& paths, std::function<void(FileStat)> done);

    // -- block writes --------------------------------------------------------

    /// @p data into @p path at @p offset; @p done(error) on this thread, empty: written.
    /// Inline unless setBackgroundWrites(): then on the join's writer thread of the drive in call order,
    /// @p done later (not at all once destroyed). @p makeFolder: the folder made if missing.
    void writeBlockData(const QString& path, std::uint64_t offset, std::span<const std::byte> data, bool makeFolder,
                        std::function<void(const QString& error)> done);
    /// Drops the writes queued for @p path, waits for one in progress (the file moves or goes next).
    void discardBlockWrites(const QString& path);
    /// The same for a stop: one in progress is waited for only at the app's shutdown or on the
    /// config's drive. Elsewhere it lands later (its bytes are verified): a settings save
    /// restarts the node and must not hang on another drive.
    void dropBlockWritesAtStop(const QString& path);
    /// A stop may wait for a write to @p path: see dropBlockWritesAtStop().
    [[nodiscard]] bool stopWaitsFor(const QString& path) const;
    /// Drops the writes queued for @p path and removes the file; with background writes on the
    /// writer thread, no wait for a stalled disk.
    void removeBlockFile(const QString& path);
    /// More than kWritesMax queued for the drive of @p path; empty: for all together.
    [[nodiscard]] bool blockWritesBehind(const QString& path = {}) const;
    /// @p then once what is queued for @p path now landed; false: nothing queued, no call.
    bool whenBlocksWritten(const QString& path, std::function<void()> then);

    // -- §4.2 set searches (alias.md §4) ---------------------------------

    /// ALIAS search of @p id under @p scheme with relation @p rel. Once it found roots and
    /// wantsSet(), its candidates are tried in turn: each manifest fetched (fetchBlob,
    /// kSetManifest) → onSetManifest(). false: not started (searches off, refused).
    bool startSetSearch(const QString& owner, std::string_view scheme, std::span<const std::uint8_t> id,
                        std::uint32_t rel = ED3K_REL_SET);
    /// A set found otherwise (known, tests): tried like a candidate of a search. false: not fetched.
    bool trySetCandidate(const QString& owner, const ffi::Root& root, std::uint64_t size,
                         std::span<const ffi::PublisherKey> publishers);
    /// The set tried for @p owner (@p root) was refused: its publishers blamed (§8), the next
    /// candidate tried. false: none left (onSetSearchDone() when no search is left either).
    bool refuseSet(const QString& owner, const ffi::Root& root);
    /// The set being tried for @p owner, and the keys of its publishers.
    [[nodiscard]] std::optional<ffi::Root> setTrying(const QString& owner) const;
    [[nodiscard]] std::vector<ffi::PublisherKey> setPublishers(const QString& owner) const;
    /// Ends every set search of @p owner.
    void endSetSearches(const QString& owner);

    // -- kept for a restart (Config/ed3k/<tag>/<owner>/) -----------------

    /// Shares @p data (shareBlob) and keeps it, to share it again after a restart. @p members:
    /// the files it names (blobKeyOf); withheld: kept only, shared once they are under one key.
    void keepBlob(const QString& owner, const QByteArray& data, const QString& name, std::optional<ffi::Root> expect,
                  std::span<const ffi::Root> members = {});
    /// A verified member to share again after a restart; hashed again first.
    void keepMember(const QString& owner, int member, const ffi::Root& root, std::uint64_t size, const QString& name);
    /// What completion published, to publish again after a restart: the set (its manifest
    /// kept with keepBlob) for the MEMBER rows, and ALIAS records (added to those kept).
    void keepRecords(const QString& owner, std::optional<ffi::Root> set, const QString& name,
                     const std::vector<ffi::Bytes>& aliases);
    /// Shares again what was kept of the owners still there (keepsOwner); drops the rest.
    /// The kept records are published again once each member had its first hash.
    /// Members are hashed again first, unless the block hashes saved at the last hash still
    /// fit (size, mtime, root); one unreadable is tried again after kRehashMs.
    void shareKept();
    /// What was kept of @p owner shared and published again (sharesKeptOwner permitting).
    void shareKeptOwner(const QString& owner);
    /// Forgets what is kept of @p owner (removed).
    void dropKept(const QString& owner);
    [[nodiscard]] QString keptDir(const QString& owner) const;
    /// Root of the set kept for @p owner at its completion; none: not complete here.
    [[nodiscard]] std::optional<ffi::Root> keptSet(const QString& owner) const;
    /// Where the kept members of @p owner are on disk (member → path), for a member file that
    /// outlives its job (a cleared NZB: files left in incoming). Kept with keepMember.
    void keepMemberPaths(const QString& owner, const QHash<int, QString>& paths);
    [[nodiscard]] QHash<int, QString> keptMemberPaths(const QString& owner) const;

    // -- deleted files (alias.md §3 "Deleted file"; Config/ed3k/<tag>/deleted.tsv) -----

    /// A verified file deleted after its own use (volumes unpacked): its ALIAS records stay
    /// out without the file until its name is found gone or deletedDays() after deletion.
    struct DeletedFile {
        ffi::Root root;
        QString owner;
        int member = -1;
        std::uint64_t size = 0;
        QString name;
        qint64 deletedAt = 0;   ///< ms since the epoch
        qint64 checkedAt = 0;   ///< ms: its name last found there; 0: not yet
        QStringList check;      ///< what its network asks (usenet: message ids; hoster: the link)
    };
    /// Keeps @p f (saved, told to the engine). false: off (0 days), over, or refused.
    bool keepDeleted(const DeletedFile& f);
    /// Its name gone, deleted by the user, or over: the engine's records of it end, the row
    /// goes; the owner's kept records are withdrawn once nothing keeps it.
    void endDeleted(const ffi::Root& root, const QString& why);
    [[nodiscard]] bool isDeleted(const ffi::Root& root) const;
    [[nodiscard]] bool hasDeleted(const QString& owner) const;
    [[nodiscard]] std::vector<DeletedFile> deletedOf(const QString& owner) const;
    [[nodiscard]] const std::vector<DeletedFile>& deletedFiles() const { return deletedRows(); }
    /// Its name found there now (the network's check).
    void deletedChecked(const ffi::Root& root, qint64 at);
    /// The saved rows told to the engine, the over ones ended; the hourly check started. At
    /// start, before shareKept publishes the kept records.
    void loadDeleted();
    /// The kept ALIAS records of @p owner published again (a file of it just deleted).
    void republishKeptAliases(const QString& owner);
    /// The network's checks of deleted files due (hourly while started); default none.
    virtual void checkDeleted(qint64 now) { Q_UNUSED(now) }
    /// A row ended: the network forgets what it holds for it; default nothing.
    virtual void onDeletedEnded(const DeletedFile& f) { Q_UNUSED(f) }

    // -- state -------------------------------------------------------------

    void scheduleSave(const QString& owner);
    /// The same, saved after @p delayMs at the latest (a hash run: fewer index rewrites).
    void scheduleSave(const QString& owner, int delayMs);
    void dropDirty(const QString& owner) { m_dirty.remove(owner); }
    /// Marks started, a fresh cancel flag.
    void beginStart();
    /// Closes every download, stream and share; cancels workers; saves nothing.
    void closeAll();
    void pumpSession();
    [[nodiscard]] QString joinDir(const QString& sub) const;
    void logDebug(const QString& msg) const;
    /// Lazy: @p make runs only while the category's debug lines are on
    template <LogMessageMaker F> void logDebug(F&& make) const
    {
        if (logCategory()().isDebugEnabled())
            logDebug(QString(make()));
    }
    void logWarning(const QString& msg) const;
    void logError(const QString& msg) const;
    void logInfo(const QString& msg) const;
    /// Category of the log*() lines: emule.ed3k unless a join has its own tab (hoster)
    using LogCategory = const QLoggingCategory& (*)();
    [[nodiscard]] virtual LogCategory logCategory() const;

    static QString hexOf(std::span<const std::uint8_t> bytes);
    /// 64 hex digits; nullopt: not a root
    static std::optional<ffi::Root> rootFromHex(const QString& hex);
    static QString errorName(ffi::Error e);
    static std::span<const std::byte> spanOf(const QByteArray& b);
    /// A plain file name for one directory, never a path; @p fallback when nothing is left.
    static QString safeName(QString name, const QString& fallback = {});
    /// Every file ending in @p suffix in @p dirs (each dir once), absolute paths.
    /// @p subfolders: also one level down (a hoster package's own folder).
    static QStringList metFilesIn(const QStringList& dirs, QStringView suffix, bool subfolders = false);

    Ed3kSession& m_session;
    QString m_configDir;
    bool m_started = false;
    bool m_holdBack = false;
    bool m_anonKey = false;   ///< setAnonKey
    bool m_searchEnabled = true;
    /// reads inline (files about to be deleted: usenet filesRepaired)
    bool m_readsNow = false;

private:
    /// "ed3k <tag>: ", or "<tag>: " in a join's own category
    [[nodiscard]] QString logPrefix() const;
    /// Options label of this network's anonymous-key switch ("Torrents"); empty: none.
    [[nodiscard]] QString anonSwitchName() const;
    struct SetTry;
    struct Kept;
    /// Per session: the download holding each source node, and those waiting for it.
    struct NodeTurns;
    /// A source node as one key of this machine sees it: the node and the anonymous node are
    /// two downloaders to an uploader (§12.5 per key).
    using TurnNode = std::pair<ffi::KeyKind, ffi::NodeId>;
    struct ReadBatch {
        std::vector<FileRead> reads;
        std::function<void(ReadResults)> done;
        std::function<bool()> wanted;
    };
    struct ReadQueue {
        std::deque<ReadBatch> batches;
        bool busy = false;
    };

    /// publishEarlyAlias
    struct EarlyAlias {
        ffi::Bytes record;
        bool source = false;   ///< the SOURCE record is ours too
    };
    std::map<ffi::Root, EarlyAlias> m_earlyAliases;

    // was: void onEventPolled(const ffi::Event& event, bool* handled);
    void onEventPolled(const ffi::Event& event, ffi::KeyKind key, bool* handled);
    void onSessionStatus();
    /// Ed3kHide started / stopped: anonymous streams and lookups dropped or searched again.
    void hideChanged(bool hiding);
    /// m_sourceLookups key: a lookup id of the anonymous node gets bit 63 (ids of both nodes
    /// may be the same).
    [[nodiscard]] static std::uint64_t lookupKey(std::uint64_t lookup, ffi::KeyKind key);
    bool answerBlock(std::uint64_t id, const ffi::Root& root, std::uint64_t offset, std::optional<std::uint32_t> len);
    /// The bytes of a WantBlock / VerifyBlock (nullopt: blockFail, and a gone file unshared).
    void finishBlock(std::uint64_t id, const ffi::Root& root, std::optional<QByteArray> data);
    /// After a failed read: not shared any more when its file is gone.
    void checkGone(const ffi::Root& root);
    void unshareGone(const ffi::Root& root);
    /// The front batch of @p owner on a worker.
    void runReads(const QString& owner);
    void readsDone(const QString& owner, ReadResults results);
    void onBlock(const ffi::event::Block& b);
    // was: void onKadFound(const ffi::event::KadFound& found);
    void onKadFound(const ffi::event::KadFound& found, ffi::KeyKind key);
    bool open(const ffi::Root& root, std::uint64_t size, const QString& owner, int member, bool inMemory);
    /// #224: the next batch of copyLocal from block @p from on; endLocalCopy when none is left.
    void copyLocalBatch(const ffi::Root& root, std::uint64_t from);
    void endLocalCopy(const ffi::Root& root);
    void saveDirty();
    /// Kad sources of a download again (when allowed by the gap).
    void searchSourcesAgain(const ffi::Root& root, bool force);
    void onResearchTimer();
    /// Every endgame::kIntervalMs: endgame trim of every download.
    void onEndgameTimer();
    /// Blocks of @p d still wanted, outstanding ones included (memory or wantedBlocks).
    [[nodiscard]] std::vector<std::uint64_t> stillWanted(const Download& d) const;
    void onSetAliasFound(const ffi::event::AliasFound& found);
    /// The next candidate of @p owner's search; another search with roots after the last.
    bool tryNextSet(const QString& owner);
    [[nodiscard]] Kept readKept(const QString& owner) const;
    /// readKept of the kept dir @p dir; any thread
    [[nodiscard]] static Kept readKeptIn(const QString& dir);
    /// shareKeptOwner after the read pool read @p kept and its blobs (@p blobs, one per kept.blobs)
    void shareKeptRead(const QString& owner, const Kept& kept, const std::vector<QByteArray>& blobs);
    /// publishKeptRecords after the read pool read the set manifest and the ALIAS records
    void publishKeptRead(const QString& owner, const Kept& kept, const QByteArray& manifest,
                         const std::vector<ffi::Bytes>& records);
    void writeKept(const QString& owner, const Kept& kept);
    void shareKeptMember(const QString& owner, int member, const ffi::Root& root, std::uint64_t size, const QString& name,
                         int tries);
    /// shareKeptMember after the read pool's look: @p hashes the saved block hashes that
    /// still fit (size, mtime, root); nullopt: hashed again.
    void shareKeptChecked(const QString& owner, int member, const ffi::Root& root, std::uint64_t size, const QString& name,
                          int tries, const QString& path, const QString& cache, qint64 mtimeMs,
                          std::optional<ffi::Bytes> hashes);
    void shareKeptHashed(const QString& owner, int member, const ffi::Root& root, std::uint64_t size, const QString& name,
                         int tries, const QString& path, const std::optional<FileHash>& hashed);
    /// A kept member's first hash is done; the last one publishes the kept records.
    void keptMemberDone(const QString& owner);
    void publishKeptRecords(const QString& owner);
    /// The kept blobs (@p blobs: their data) shared under blobKeyOf; withheld: noted, and tried
    /// again by publishKeptRecords (members moved to the node key meanwhile).
    void shareBlobsOf(const QString& owner, const Kept& kept, const std::vector<QByteArray>& blobs);
    /// Closes a shared blob, its SOURCE record taken back.
    void unshareBlob(const ffi::Root& root);
    [[nodiscard]] std::vector<DeletedFile>& deletedRows() const;
    void saveDeleted() const;
    [[nodiscard]] QString deletedPath() const;
    /// Rows over deletedDays() ended; the network's checks asked.
    void onDeletedTimer();
    /// @p f is past the age limit at @p now (never with 0 days: no limit).
    [[nodiscard]] bool deletedOver(const DeletedFile& f, qint64 now) const;
    /// unpublishAlias of every kept owner's records (hold back switched on).
    void withdrawKeptRecords();
    /// unpublishSet of every kept owner's set (setAnonKey: published again under the new key).
    void withdrawKeptSets();

    // -- turns at a source node (Protocol.md §12.5: one file stream per uploader) --------

    // -- hops.md §1: joins of the node key and the anonymous key ---------------

    /// A root this join (not anonCapable) left out for the anonymous key: its job.
    struct Skipped {
        QString owner;
        int member = -1;
    };
    /// Leaves @p root out (anonHeld): logged once per root, kept for File Details and a rejoin.
    void skipRoot(const ffi::Root& root, Skipped s);
    /// An anonCapable() join takes @p root under the anonymous key: joins of the node key
    /// holding it give it up (yieldToAnon).
    void takeFromNodeJoins(const ffi::Root& root);
    /// This join (not anonCapable) gives @p root up: records taken back, closed, skipped.
    void yieldToAnon(const ffi::Root& root);
    /// @p root moved to the node key (Ed3kHide::keyMoved): a skipped member shared again.
    void rejoinSkipped(const ffi::Root& root);
    /// Only joins of the node key hold @p root (its engine key says nothing of the user's choice).
    [[nodiscard]] bool heldByNodeJoinsOnly(const ffi::Root& root) const;
    /// Drops the skipped roots of @p owner (job gone, withdrawn).
    void dropSkipped(const QString& owner);
    /// A member of @p owner yielded to the anonymous key: its kept set and blobs taken back
    /// (withholdSet).
    void withdrawSet(const QString& owner);

    /// The registries by session; turnsOf: the one of @p session (every join of it shares one).
    [[nodiscard]] static std::map<const Ed3kSession*, NodeTurns>& turnsMap();
    [[nodiscard]] static NodeTurns& turnsOf(const Ed3kSession& session);
    [[nodiscard]] NodeTurns& turns() const;
    /// The FileRequest of @p root to @p source; the node is held by it then. false: refused.
    bool openStream(const ffi::Root& root, const ffi::Source& source);
    /// SourceInfo of @p stream of @p root at @p node; nullopt: its download is gone.
    [[nodiscard]] std::optional<SourceInfo> holderInfo(const TurnNode& node, const ffi::Root& root, std::uint64_t stream,
                                                      const ffi::Source& source) const;
    /// SourceInfo of @p root waiting for @p node (otherFile); nullopt: its download is gone.
    [[nodiscard]] std::optional<SourceInfo> waitingInfo(const TurnNode& node, const ffi::Root& root) const;
    /// A stream of @p root already holds the node of @p source: the newer record goes to
    /// packmule, which keeps the stream and takes its endpoints and relays (true).
    bool refreshStream(const ffi::Root& root, const ffi::Source& source);
    /// Another download holds the node of @p source: @p root waits for its turn (true).
    bool waitTurn(const ffi::Root& root, const ffi::Source& source);
    /// The node a stream of this join holds.
    [[nodiscard]] std::optional<TurnNode> nodeHeldBy(std::uint64_t stream) const;
    /// A hint source's stream answered from @p node: its turn re-keyed from the hint bytes to the node.
    void nodeAnswered(std::uint64_t stream, const ffi::NodeId& node);
    /// @p source as the node a turn is held at when its hint bytes match one, else unchanged.
    [[nodiscard]] ffi::Source heldNodeOf(const ffi::Root& root, const ffi::Source& source) const;
    /// @p node under the key the download of @p root is under.
    [[nodiscard]] TurnNode turnNode(const ffi::Root& root, const ffi::NodeId& node) const;
    /// The node is free: the next waiting download takes it (its FileRequest replaces an
    /// open stream at the core, §12.5: the slot or position stays). false: none took it.
    bool passTurn(const TurnNode& node);
    /// @p root of this join gets its turn at the node of @p source. false: not opened.
    bool grantTurn(const ffi::Root& root, const ffi::Source& source);
    /// The stream of @p root gives its node to the next waiting download and waits again
    /// itself (round robin). false: none waits, nothing changed.
    bool switchTurn(const ffi::Root& root, std::uint64_t stream);
    /// The waiters of @p node lose it (unreachable): asked again after a source search.
    void dropWaiters(const TurnNode& node);
    /// The wait of @p root at @p node ended without a turn.
    void turnLost(const ffi::Root& root, const ffi::NodeId& node);
    /// Every turn and wait of this join; @p pass: held nodes go to the next waiter.
    void dropTurns(bool pass);
    /// The holder of @p node switches to a waiter of higher priority, if one waits. true: switched.
    bool yieldToHigher(const TurnNode& node);

    // -- priority shares (the session's downloads, every join) ------------------

    /// Streams a download may open (its weight: kMaxStreams at normal).
    [[nodiscard]] std::size_t streamCap(const Download& d) const;
    /// Sources a download may have, streams + waits (its own limit, else
    /// thePrefs.ed3kMaxSourcesPerFile); 0: no limit.
    [[nodiscard]] std::size_t sourceLimit(const Download& d) const;
    /// Streams + waits of @p root.
    [[nodiscard]] std::size_t sourceCount(const ffi::Root& root, const Download& d) const;
    /// Downloads over sourceLimit: their newest waits end, then their newest queued streams,
    /// each node handed to another download of ours waiting there (A4AF swap). Slots stay.
    void trimSources();
    /// The pieces last told for @p root (shareMember); none while nothing is shared.
    [[nodiscard]] ffi::Have haveOf(const ffi::Root& root) const;
    /// Ranges to keep outstanding on each of @p granted streams of @p d: the engine's hint
    /// for every granted stream of the session, shared by priorityWeight.
    [[nodiscard]] std::size_t rangesPerStream(const Download& d, std::size_t granted) const;

    QString m_tag;
    std::map<ffi::Root, Shared> m_shared;
    std::function<bool(const ffi::Root&)> m_sharedElsewhere;
    /// roots left out for the anonymous key (hops.md §1), not anonCapable() only
    std::map<ffi::Root, Skipped> m_skipped;
    std::map<ffi::Root, std::unique_ptr<Download>> m_downloads;
    /// download streams → root; Kad source lookups → root
    std::map<std::uint64_t, ffi::Root> m_streams;
    std::map<std::uint64_t, ffi::Root> m_sourceLookups;   ///< by lookupKey()
    /// set searches → (owner, roots found); per owner the set tried
    std::map<std::uint32_t, std::pair<QString, bool>> m_setSearches;
    std::map<QString, std::unique_ptr<SetTry>> m_setTries;
    QSet<QString> m_dirty;
    QTimer m_saveTimer;
    QTimer m_researchTimer;
    QTimer m_endgameTimer;
    int m_researchGapMs = 60 * 1000;
    std::size_t m_sourceSearches = 0;
    /// kept members of an owner whose first hash after start is still running
    std::map<QString, int> m_keptPending;
    std::set<QString> m_withheldBlobs;   ///< owners whose kept blobs are not shared (blobKeyOf)
    std::map<QString, ReadQueue> m_reads;
    std::set<ffi::Root> m_goneChecks;   ///< running
    std::shared_ptr<std::atomic<bool>> m_cancel;
    /// deleted.tsv, read on first use
    mutable std::optional<std::vector<DeletedFile>> m_deleted;
    QTimer m_deletedTimer;
    int m_deletedDays = 365;
    /// publishShared's FileInfo per shared root (onDeclinedChanged), and the roots withdrawn
    /// or refused as declined
    std::map<ffi::Root, ffi::FileInfo> m_publishInfo;
    std::set<ffi::Root> m_declinedOut;
    bool m_keepPublishInfo = true;
    bool m_backgroundWrites = false;
    std::unique_ptr<BlockFileWriter> m_blockWriter;   ///< made on first background write
    /// Worker: the @p suffix files of @p dir not in @p seen, added to it; queued writes count as
    /// there, queued removals as gone.
    [[nodiscard]] static QStringList metsOf(const QString& dir, const QString& suffix, bool subfolders, QSet<QString>& seen);
    quint32 m_metScanGen = 0;   ///< dropMetScan() drops scans in flight
    bool m_metsLoading = false;
    int m_metReadDelayMs = 0;   ///< setMetReadDelayForTests
    qsizetype m_metsListed = -1;
    qsizetype m_metsRead = 0;
};

} // namespace eMule::ed3k
