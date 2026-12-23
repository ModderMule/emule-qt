#pragma once

/// @file UsenetQueue.h
/// @brief The Usenet download queue: scheduling, failover and completion.
///
/// Lives on the daemon thread and owns every policy decision. The workers own the
/// sockets; this owns *what to ask for and what to do when the answer is no*.
/// That split is the same one ArticleFetcher already documents ("It holds no
/// policy: which server to ask and what to do about a failure belong to the pool
/// and the queue respectively") — extended one level up.
///
/// The failover rule is the whole of Usenet fault tolerance, and it is one line
/// of judgement that must not be re-derived anywhere else:
///
///   - `escalatesToNextLevel(error)` — this server cannot supply the article:
///     it has no copy (430), or the copy it has does not decode
///     (`ArticleCorrupt`), which it will still not do next time. Retry at
///     `level + 1`, with that account added to `ignoreServers` so the escalation
///     never asks it twice. Out of servers means one missing article for PAR2,
///     never a failed download.
///   - anything else is a *connection* fault. Retry the **same** level. The
///     worker has already backed the server off; a different account on the same
///     rung picks the article up.
///
/// Getting that backwards means either hammering a fill server every time the
/// main provider is briefly busy, or paying for a block account that never gets
/// used.
///
/// **Completion is a cycle, not a line.** Since phase 4 the plan deliberately
/// leaves out the PAR2 recovery volumes, so "every planned segment resolved"
/// means the *download* phase is done, not the item. Post-processing then
/// verifies, and a verify that comes up short sends the item back to
/// downloading for exactly the recovery volumes it turned out to need. Every
/// path out of that loop has to terminate: requestPar2Volumes() returning false
/// — nothing further to ask for — is what ends it, and kMaxPar2Rounds is the
/// backstop.

#include "nntp/NewsServer.h"
#include "post/Par2NameIndex.h"
#include "post/UsenetDirectUnpack.h"
#include "post/UsenetPostProcessor.h"
#include "queue/UsenetHealth.h"
#include "queue/UsenetHistory.h"
#include "queue/UsenetStateWriter.h"
#include "queue/UsenetQueueItem.h"
#include "queue/UsenetStatistics.h"
#include "queue/UsenetUsage.h"
#include "queue/UsenetWorker.h"
#include "stream/UsenetEncryptedPreview.h"
#include "stream/UsenetStreamIndex.h"
#include "utils/Types.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QNetworkProxy>
#include <QObject>
#include <QSet>
#include <QPair>
#include <QPointer>
#include <QSemaphore>
#include <QString>

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

class QThread;
class QTimer;

namespace eMule::usenet {

/// What post-processing should do with a finished item. A struct rather than a
/// row of positional bools, which no call site could be read back from.
struct PostProcessingOptions {
    bool par2 = true;
    bool rename = true;
    bool unpack = true;
    bool cleanup = true;

    /// Unpack an archive set as its volumes land, instead of at the end. Only
    /// meaningful when `unpack` is on — it is the same extraction, moved.
    bool directUnpack = true;

    /// Check against the release's .sfv when PAR2 did not run.
    bool sfv = true;
};

/// Byte rate over the last few scheduler ticks.
///
/// The ED2K/Usenet split reads this to see what Usenet actually uses. One 250 ms
/// tick is at the mercy of the token bucket's 100 ms refills and of TLS record
/// boundaries; a jittery figure would move the split on every tick.
class TickRateWindow {
public:
    static constexpr int kTicks = 8;

    void push(qint64 bytes, qint64 elapsedMs)
    {
        const auto at = static_cast<size_t>(m_next);
        m_sumBytes += bytes - m_bytes[at];
        m_sumMs += elapsedMs - m_ms[at];
        m_bytes[at] = bytes;
        m_ms[at] = elapsedMs;
        m_next = (m_next + 1) % kTicks;
    }

    void clear() { *this = {}; }

    /// Mean over the ticks seen so far, not over a full window, so a queue that
    /// just started is not under-reported for its first two seconds.
    [[nodiscard]] qint64 bytesPerSecond() const
    {
        return m_sumMs > 0 ? m_sumBytes * 1000 / m_sumMs : 0;
    }

    /// Mean over the newest @p ticks only (≈0.5 s at 2): spots an engine pressing
    /// its cap without waiting for the full window to catch up.
    [[nodiscard]] qint64 recentBytesPerSecond(int ticks = 2) const
    {
        qint64 bytes = 0;
        qint64 ms = 0;
        for (int i = 1; i <= std::min(ticks, kTicks); ++i) {
            const auto at = static_cast<size_t>((m_next - i + kTicks) % kTicks);
            bytes += m_bytes[at];
            ms += m_ms[at];
        }
        return ms > 0 ? bytes * 1000 / ms : 0;
    }

private:
    std::array<qint64, kTicks> m_bytes{};
    std::array<qint64, kTicks> m_ms{};
    qint64 m_sumBytes = 0;
    qint64 m_sumMs = 0;
    int m_next = 0;
};

class UsenetQueue : public QObject {
    Q_OBJECT

public:
    explicit UsenetQueue(QObject* parent = nullptr);
    ~UsenetQueue() override;

    /// Load persisted items and spin the worker threads up. Idempotent.
    void start();

    /// Stop dispatching, join every worker thread, flush state. Idempotent, and
    /// must complete before anything the queue references is destroyed.
    void stop();

    [[nodiscard]] bool isRunning() const { return m_running; }
    /// The items are in memory: running, or listed by an add while stopped.
    [[nodiscard]] bool itemsRestored() const { return m_itemsRestored; }
    /// start() reads the stored items on a worker: they are in memory once this returns
    /// (each announced with itemAdded). Nothing to do when no read runs.
    void waitForRestore();
    /// start() reads the stored items on a worker (the daemon); off: inline (tests).
    void setBackgroundRestore(bool on) { m_backgroundRestore = on; }

    /// Deletes the `.usenetpart` files no item has any more (a crash, a removed sidecar), in
    /// the Usenet folders and the work folders; untouched since @p before. Off this thread;
    /// tried again later while an item is being finished. start() does it once, some minutes in.
    void sweepOrphanedParts(const QDateTime& before);

    /// Block until every posted `.nzbstate` write is on disk. stop() does this;
    /// tests that read a sidecar mid-run call it first.
    void flushState() { m_stateWriter.flush(); }

    /// Sidecar writes so far. For tests of the save debounce.
    [[nodiscard]] int stateWrites() const { return m_stateWriter.writesPerformed(); }

    /// Direct-unpack runs started so far. For tests.
    [[nodiscard]] int directUnpackStarts() const { return m_directUnpackStarts; }

    /// Re-slice the server list across the workers. Safe while running.
    void applyServers(const QList<NewsServer>& servers, int retryIntervalSec);

    /// Route for every news-server connection. Takes effect at the next worker
    /// rebuild, so call it before applyServers(), which does one.
    void setProxy(const QNetworkProxy& proxy) { m_proxy = proxy; }

    /// The bound network interface changed: every connection is on the old route.
    /// Drop them and rebuild the workers.
    void rebuildForRouteChange();

    // -- Queue operations ---------------------------------------------------

    /// Parse @p data and queue it. Returns the new item id, or an empty string
    /// with @p error set.
    ///
    /// @p options is every choice an intake path may make -- see
    /// UsenetAddOptions, where each field carries its own contract. They are one
    /// struct rather than five trailing arguments because designated
    /// initialisers let a caller name only what it means, the way
    /// setPostProcessingOptions() already does.
    /// @p outcome, when given, says *why* -- which is what lets an automatic
    /// caller stop retrying something it already has. It stays a parameter
    /// because it is an answer, not a choice.
    ///
    /// Four things are enforced *here* rather than at each intake path, so every
    /// present and future caller inherits them by construction: the duplicate
    /// guard, `usenetAutoAddPaused`, auto-categorisation when nobody picked a
    /// category, and the priority clamp.
    ///
    /// Password precedence: a **manual** add wins outright, because a person
    /// typed it. Otherwise the NZB is authoritative -- `<meta type="password">`
    /// first, then the `{{password}}` convention in the name, then this. A feed
    /// guessing over a release's own metadata is how a working download stops
    /// working.
    QString addNzb(const QByteArray& data, const QString& name, QString& error,
                   const UsenetAddOptions& options = {},
                   UsenetAddOutcome* outcome = nullptr);

    /// What we already know about a release called @p title, using the same
    /// numbering as SearchFile::KnownType so one colour helper serves both search
    /// models: 0 unknown, 2 in the queue now, 3 downloaded, 4 cancelled.
    ///
    /// A folded-name match, because an indexer row carries no message-ids. Only
    /// ever used to mark a row and raise a question — what an add actually does
    /// is still decided by the article digest.
    [[nodiscard]] int knownTypeForTitle(const QString& title) const;

    /// Re-run the availability probe for @p id. A release queued a week ago is a
    /// different question from the one answered when it was added.
    ///
    /// Returns false when the item is unknown, is not in a state that can be
    /// probed, or when nothing could be asked — never an error the user has to
    /// act on, because a probe that cannot run simply produces no verdict.
    bool recheckItem(const QString& id);

    /// STAT of @p messageIds apart from any item (ed3k: the articles of a volume deleted
    /// after unpacking still there?), up the server ladder as a health probe goes, from the
    /// probes' slice. articlesChecked() follows. false: no usable account, or @p checkId runs.
    bool checkArticles(const QString& checkId, const QStringList& messageIds, const QStringList& groups, qint64 date);

    bool removeItem(const QString& id, bool deleteFiles);
    /// Drop every Complete item from the list, files kept. Returns the count.
    int clearCompleted();
    bool pauseItem(const QString& id);

    /// Who is resuming. Only the user may overrule a check that stopped an item:
    /// a category-wide resume never looked at the release, and a password is an
    /// answer to a different question.
    enum class ResumeIntent : quint8 { User, Password, Bulk };

    bool resumeItem(const QString& id, ResumeIntent intent = ResumeIntent::User);
    bool setItemPriority(const QString& id, int priority);

    /// Ask again for every article this item gave up on, and resume it.
    ///
    /// "Missing" means *no server I had, when I asked* -- a verdict about the
    /// accounts configured at the time, which the user may since have added to.
    /// Nothing else in the module clears a `done` bit; this is what makes that
    /// verdict revocable, and the only actor allowed to revoke it is the user.
    ///
    /// Returns false, changing nothing, when the item is unknown, is not Failed,
    /// is post-processing, has no recorded holes, or was persisted before the
    /// `missing` map existed -- that last one is a refusal rather than a guess,
    /// because the count alone cannot say *which* articles they were.
    ///
    /// Articles that are genuinely gone stay gone: this re-asks, it does not
    /// repair. What comes back is kept, so a later retry starts from the smaller
    /// hole set.
    bool retryMissingArticles(const QString& id);

    // -- ed3k join hooks (usenet.md §4) -----------------------------------
    //
    // Unused until packmule is wired in; harmless without a listener. See
    // libs/packmule/docs/usenet-join-host.md for the contract.

    /// Fetch the articles covering `[offset, offset + length)` of @p fileIndex
    /// again, never from @p excludeServerKey (added to their `tried`, so the
    /// ladder skips it; empty excludes nobody). For a block whose articles
    /// failed under BLAKE3: their bytes stop counting as written.
    ///
    /// An article is covered when its range overlaps: the range it landed at,
    /// or, for one that never landed this session, part length arithmetic.
    /// Articles in flight are left alone. Returns how many were re-queued; 0
    /// for an unknown item, a sealed or skipped file, or a running post job.
    int refetchRange(const QString& itemId, int fileIndex, qint64 offset, qint64 length,
                     const QString& excludeServerKey);

    /// Another source (ed3k) wrote and verified `[offset, offset + length)`
    /// into the file's `tempPath`. Articles wholly inside count as done and are
    /// not fetched; a hole they filled closes. Needs the part length, so
    /// nothing is accepted before the item's first article landed. Articles in
    /// flight still land and overwrite. Returns how many were accepted; 0 when
    /// refused as for refetchRange().
    int acceptExternalRange(const QString& itemId, int fileIndex, qint64 offset, qint64 length);

    /// Asked before a file whose articles all resolved is sealed (renamed, padded):
    /// true keeps it unsealed, so ed3k can still fill its holes (usenet-join.md
    /// "Sealing"). Unset: never held. Called on this thread; must not call back in.
    using SealHold = std::function<bool(const QString& itemId, int fileIndex)>;
    void setSealHold(SealHold hold) { m_sealHold = std::move(hold); }
    /// The hold on @p fileIndex is over: seal it now if every article resolved.
    void releaseSealHold(const QString& itemId, int fileIndex);

    /// Asked before a move to another folder copies an item's files: true while writes of
    /// ed3k blocks to them are still queued. No new ones while item.movePermille >= 0.
    using MoveHold = std::function<bool(const QString& itemId)>;
    void setMoveHold(MoveHold hold) { m_moveHold = std::move(hold); }
    /// Tests: how often the folders of finished releases are looked up.
    void setPublishedCheckMsForTests(int ms) { m_publishedCheckMs = ms; }

    /// Move @p id into category @p category, or out of one with 0.
    bool setItemCategory(const QString& id, int category);

    /// "Move to" (#187): the item's work folder to `<dir>/<id>`, off the main thread once
    /// nothing is in flight. Paused meanwhile; running (or failed on a full disk) items
    /// start again there. A complete item moves its published files into @p dir instead
    /// (subfolders under its landing folder kept); the history follows. Empty: started;
    /// else why not (English).
    [[nodiscard]] QString moveItem(const QString& id, const QString& dir);

    /// A published file is at @p to now (the share scan found it moved, or a move):
    /// every item that published @p from names @p to. True: one did.
    bool relocatePublished(const QString& from, const QString& to);

    /// Renumber every item's category after the list was reordered or trimmed.
    ///
    /// Mirrors `DownloadQueue::remapCategories()`, including its fallback: an
    /// index absent from the map means the category is gone, and the item keeps
    /// its place and loses only its label. `UsenetQueueStore::remapCategories()`
    /// is the same job for the items this queue is not holding because it is not
    /// running -- and between them they are why deleting a category cannot file a
    /// finished release into a stranger's folder.
    void remapCategories(const QHash<uint32, uint32>& oldToNew);

    /// Set the archive passphrase for @p id, and retry if it had already failed.
    ///
    /// The retry is the point. A release that failed to unpack still has every
    /// byte of itself in its work directory, so supplying the password is one
    /// resumeItem() away from a finished download — and asking the user to
    /// press Resume separately, after they just answered the only question that
    /// was blocking it, is a step with no decision in it.
    bool setItemPassword(const QString& id, const QString& password);
    /// The archive entries to extract (hoster.md §6.1, UsenetQueueItem::keptEntries); empty:
    /// everything. false: no such item, or its unpack ran or runs already.
    bool setItemKeptEntries(const QString& id, const QHash<QString, QStringList>& entries);
    /// Whether the item's extraction choice can still change.
    [[nodiscard]] bool keptEntriesEditable(const QString& id) const;

    /// Leave files of @p id out of the download, or bring them back. Widened to
    /// whole archive sets. Empty when applied, else why not.
    QString setFilesSkipped(const QString& id, const QList<int>& fileIndices, bool skipped);

    /// The files @p requested stands for once archive sets are widened, keeping
    /// only those whose flag would change. Empty when valid, else why not.
    [[nodiscard]] static QString expandSkipRequest(const UsenetQueueItem& item,
                                                   const QList<int>& requested, bool skipped,
                                                   QSet<int>& out);

    /// @p requested plus every volume of the archive sets they belong to. Par2
    /// files and indices out of range are dropped.
    [[nodiscard]] static QSet<int> widenToArchiveSets(const UsenetQueueItem& item,
                                                      const QList<int>& requested);

    /// What one file is doing, for the GUI's icon and bar.
    struct FileView {
        UsenetFileWireState state = UsenetFileWireState::Queued;
        QByteArray segmentMap{}; ///< see buildSegmentMap(); often empty
    };

    /// Parallel to the item's files; empty for an unknown item.
    [[nodiscard]] QList<FileView> fileViews(const QString& itemId) const;

    [[nodiscard]] QList<const UsenetQueueItem*> items() const;
    [[nodiscard]] const UsenetQueueItem* findItem(const QString& id) const;

    /// Every item with a count that rises on itemChanged() and once an archive header was
    /// read (previewability()), and whether articles are in flight.
    void forEachItem(const std::function<void(const UsenetQueueItem& item, quint64 changes, bool inFlight)>& fn) const;

    // -- Streaming ----------------------------------------------------------

    /// One run of the logical file, and the file on disk that holds it.
    ///
    /// Paths are resolved on every call and must not be cached: sealFile()
    /// renames the scratch file the moment the last article lands, and
    /// publishStaged() moves it again.
    struct StreamPiece {
        QString path;
        qint64 virtualOffset = 0;   ///< where it starts in the logical file
        qint64 fileOffset = 0;      ///< where it starts inside `path`
        qint64 length = 0;
    };

    /// Everything a Range request needs to answer, for one logical file.
    ///
    /// A raw-posted release is one piece. A stored RAR set is one piece per
    /// volume, and the logical file is the `.mkv` inside — which is why this
    /// stopped being a path in phase 6b.
    struct StreamInfo {
        bool found = false;
        QString fileName;

        /// Unpacked size of the logical file. Zero until enough has been read to
        /// know it — the NZB cannot supply it, its `bytes` being the encoded size.
        qint64 totalSize = 0;

        /// End of the readable run *containing the requested offset*. For a
        /// request at 0 this is the old meaning unchanged.
        qint64 availableEnd = 0;

        bool complete = false;

        QList<StreamPiece> pieces;

        /// Set when this release can never be streamed — a compressed, solid or
        /// encrypted archive. The caller reports it instead of waiting out the
        /// poll, so the user learns why before a player opens.
        QString notSeekableReason;
    };

    /// Whether a Preview action should be offered for @p fileIndex, and if not,
    /// why — a compressed or encrypted archive gets a sentence the GUI can show
    /// instead of a silently greyed-out menu entry, which is §7.3's requirement
    /// that seekability be surfaced rather than fail at play time.
    ///
    /// Container-aware, which is why it lives here and not on UsenetQueueItem:
    /// deciding it needs the streaming index, and the item has no access to one.
    struct PreviewInfo {
        bool previewable = false;
        QString note;
        bool archive = false;   ///< archiveFile() can list it
    };
    [[nodiscard]] PreviewInfo previewability(const QString& itemId, int fileIndex);

    /// Look up a logical file for streaming, **and ask for the bytes**.
    ///
    /// The two are one call on purpose: asking about a byte is asking for it.
    /// The item is boosted above the priority field for the next
    /// kStreamingBoostMs, and the articles covering
    /// `[wantOffset, wantOffset + wantLength)` are moved to the front of the
    /// plan — which is what makes a seek land without fetching everything in
    /// between. The boost lapses on its own so nothing has to clear it.
    ///
    /// @p fileIndex may name any volume of an archive set; they all resolve to
    /// the same *set*. @p entryOrdinal then picks a file within it, `-1`
    /// meaning the first playable one — which is what makes a release that
    /// packs an `.nfo` ahead of the feature play the feature.
    ///
    /// @p fetch false ("Enable seeking in downloads" off): a lookup only — no boost, no
    /// range promoted; an archive set's missing headers are still asked for, or it never maps.
    ///
    /// Daemon-thread only, like everything else on this class.
    StreamInfo requestStream(const QString& itemId, int fileIndex,
                             qint64 wantOffset = 0, qint64 wantLength = 0,
                             int entryOrdinal = -1, bool fetch = true);

    /// One row of an archive set's contents, for the GUI's chooser.
    struct ArchiveEntryInfo {
        int entry = -1;         ///< the ordinal `requestStream`'s entryOrdinal takes
        QString name;
        qint64 size = 0;
        bool playable = false;  ///< a Preview of this entry will work
        QString note;           ///< why not, when it will not
    };

    struct ArchiveListing {
        enum class Status {
            Unknown,       ///< nothing on disk and nothing fetchable — paused, or gone
            Scanning,      ///< bytes were promoted; ask again, and `entries` grows
            Complete,      ///< every header parsed; `entries` is final
            NotSeekable,   ///< solid or header-encrypted: there is nothing to list
            NotAnArchive,  ///< a raw post or a `.001` split — one file, never a choice
        };
        Status status = Status::Unknown;
        QString note;
        QList<ArchiveEntryInfo> entries;
    };

    /// Enumerate the files inside @p fileIndex's archive set.
    ///
    /// Unlike previewability(), this **asks for the bytes it is missing** — the
    /// header of the second file inside a set sits past the first file's
    /// payload, so listing a set costs articles. It deliberately does *not*
    /// take requestStream()'s cross-item priority boost: opening a list is not
    /// watching a video, and an item should not outrank every other download
    /// because someone opened a dialog. Reordering within the item's own plan
    /// is all a scan needs.
    ///
    /// Daemon-thread only.
    [[nodiscard]] ArchiveListing listArchiveEntries(const QString& itemId, int fileIndex);

    /// An archive or disc image of a release: a RAR set, a `.7z.001` split, a lone .zip.
    struct ArchiveSetInfo {
        QString name;         ///< without the split number
        QList<int> volumes;   ///< NZB file indices, in volume order
        bool joined = false;  ///< the volumes are one file cut in pieces (not RAR volumes)
    };
    [[nodiscard]] static QList<ArchiveSetInfo> archiveSets(const UsenetQueueItem& item);

    /// What the Archive Preview scans: an archive's volumes on disk.
    struct ArchiveFile {
        struct Volume {
            QString path;                         ///< empty: nothing of it on disk
            qint64 size = 0;
            QList<QPair<qint64, qint64>> gaps;    ///< missing, inclusive ends
        };
        int index = -1;        ///< first volume's NZB file index
        QString name;
        QList<Volume> volumes;
        bool joined = false;
        bool complete = false; ///< every byte is here
        bool listed = false;   ///< every header of the set is here
        bool waiting = false;  ///< headers are being fetched: ask again
        bool skipped = false;  ///< not selected for download
    };
    /// The archive @p fileIndex belongs to (any volume); @p fetch: its table of contents
    /// comes first (no cross-item boost, as listArchiveEntries()). Daemon thread.
    [[nodiscard]] std::optional<ArchiveFile> archiveFile(const QString& itemId, int fileIndex, bool fetch);

    /// Bytes per second this engine may use in total. 0 is unlimited, as
    /// everywhere else in eMuleQt. Divided across workers by their live sockets,
    /// then across those sockets, so every socket gets the same rate.
    void setRateLimit(qint64 bytesPerSecond);

    /// Per-worker shares of @p limit, weighted by live sockets. An idle worker
    /// weighs 1 and gets a trickle, never 0 (which would mean unlimited).
    [[nodiscard]] static QList<qint64> rateShares(qint64 limit, const QList<int>& live);

    /// Post-processing settings, refreshed from preferences at each job. Kept
    /// here rather than read inside the pipeline so a job carries a consistent
    /// snapshot across the thread boundary.
    void setPostProcessingOptions(const PostProcessingOptions& options);

    /// NNTP wire bytes per second, averaged over the last TickRateWindow::kTicks
    /// ticks (2 s). Feeds the ED2K/Usenet budget split, its only consumer. Wire,
    /// not decoded: it is what the line carries and what the rate limit charges.
    [[nodiscard]] qint64 currentRate() const { return m_rateWindow.bytesPerSecond(); }
    /// The last ~0.5 s of currentRate(); the bandwidth split's pressing signal.
    [[nodiscard]] qint64 recentRate() const { return m_rateWindow.recentBytesPerSecond(); }

    /// One item's share of currentRate(), split by articles in flight. An item's
    /// decoded bytes move only when articles finish, in batches under a rate
    /// limit, so a rate sampled from them swings between 0 and huge.
    [[nodiscard]] qint64 itemRate(const QString& id) const;

    /// A news server an item got articles from in the last kServerWindowMs.
    struct ItemServer {
        QString accountId;
        QString name;       ///< the server's name, else its host
        QString host;
        quint16 port = 0;
        qint64 rate = 0;    ///< its share of itemRate(), by bytes in the window
        qint64 bytes = 0;   ///< wire bytes from it for this item this session
    };
    static constexpr qint64 kServerWindowMs = 5000;
    /// The servers item @p id downloads from now (the Transfers Downloading list).
    [[nodiscard]] QList<ItemServer> itemServers(const QString& id) const;

    /// Encoded bytes done plus bytes of articles still in flight, so progress
    /// moves while a batch of articles is being read, not only when it lands.
    /// Same unit as UsenetQueueItem::totalEncodedBytes().
    [[nodiscard]] qint64 itemProgressBytes(const QString& id) const;
    /// itemProgressBytes() per NZB file index.
    [[nodiscard]] QList<qint64> fileProgressBytes(const QString& id) const;

    /// Whether anything is actually downloading, i.e. whether Usenet needs a
    /// share of the budget at all. An item parked on a spent allowance does not
    /// count: it is not downloading and reserving a share of the line for it
    /// would take bandwidth away from ED2K for as long as the quota lasts.
    [[nodiscard]] bool hasActiveDownloads() const;

    /// Pause or resume the whole engine. Nothing new is dispatched and no
    /// post-processing starts while paused; articles in flight still land and no
    /// item's status changes. Idempotent.
    void setEnginePaused(bool paused);
    [[nodiscard]] bool isEnginePaused() const { return m_enginePaused; }

    /// Internet connection down (ConnectionChecker): holds the engine like a pause,
    /// but apart from the user's pause and its pref. Idempotent.
    void setNetworkHold(bool held);
    [[nodiscard]] bool isNetworkHeld() const { return m_networkHold; }

    /// Per-account byte meters. Read for the IPC report; written only here.
    [[nodiscard]] const UsenetUsageTracker& usage() const { return m_usage; }

    /// The Statistics window's judgement on engine events, and the per-account
    /// session figures. Non-const for the intake call sites, which live outside.
    [[nodiscard]] UsenetStatistics& stats() { return m_stats; }
    [[nodiscard]] const UsenetStatistics& stats() const { return m_stats; }

    /// Articles in flight across every worker right now — probes and jobs still
    /// waiting on a handshake included, pipelined ones not (they share a
    /// connection), so an upper bound on busy connections.
    [[nodiscard]] int activeFetches() const;

    /// Whether @p s has spent its allowance. Grouped accounts share one meter:
    /// `group` already means "one provider reached two ways", so the plan behind
    /// those host names is one plan and two meters would simply be a wrong
    /// number.
    [[nodiscard]] bool isOverQuota(const NewsServer& s) const;

    /// Correct one account's meter — a plan change, a block top-up, or our
    /// count disagreeing with the provider's. -1 leaves a figure alone. Unparks
    /// anything the old figure had stalled.
    bool setAccountUsage(const QString& accountId, qint64 periodBytes, qint64 totalBytes);

    /// Bytes read outside the queue (search Details › Images / NFO), charged to
    /// @p accountId's meter like an article's, and counted in Statistics as
    /// preview traffic. The next dispatch round sees it.
    void chargeUsage(const QString& accountId, qint64 bytes);

signals:
    /// Progress or state moved. Coalesced by the daemon before it reaches a GUI.
    void itemChanged(const QString& id);

    void itemAdded(const QString& id);
    /// @p deleteFiles: the user removed it with its files (removeItem)
    void itemRemoved(const QString& id, bool deleteFiles);

    /// A terminal outcome. Deliberately separate from itemChanged so the daemon
    /// can broadcast it *uncoalesced*: this is a transition, not a latest value,
    /// and collapsing it inside a coalescing window loses it entirely.
    void itemFinished(const QString& id, bool success, const QString& message);
    /// A move of its unfinished files ended, also one that failed.
    void itemMoved(const QString& id);
    /// checkArticles() done: @p present held by an account, @p missing refused by every
    /// account, @p unknown no answer (transport, nothing leasable for long).
    void articlesChecked(const QString& checkId, int present, int missing, int unknown);

    /// Files a release just put into incoming under their final names (the daemon
    /// remembers them for usenetShareFiles, #177)
    void filesPublished(const QStringList& paths);

    /// Move to of a complete release moved @p from to @p to (the share follows it)
    void fileRelocated(const QString& from, const QString& to);

    /// setEnginePaused() changed the answer.
    void enginePausedChanged(bool paused);

    /// One article decoded into @p fileIndex's file at `[offset, offset +
    /// length)`, its bytes on disk. @p crcOk is false when it failed pcrc32 or
    /// the =yend size (it is then asked of the next server, too); true also
    /// when it carried no checksum. @p partNumber is the NZB `number` of the
    /// segment, i.e. its place in usenet.md's article list. @p rawYbeginLine
    /// is YencDecoder::rawBeginLine(). @p messageId is the segment fetched (a number
    /// listed twice has two). Emitted on this queue's thread after the
    /// bookkeeping, never from a worker: a slot may call refetchRange().
    void articleDecoded(const QString& itemId, int fileIndex, qint64 offset, qint64 length,
                        bool crcOk, int partNumber, const QByteArray& rawYbeginLine,
                        const QString& serverKey, const QString& messageId);

    /// Post-processing repaired the release (PAR2) and it passed; @p fileIndices
    /// are the files none of whose articles could be fetched, still on disk at
    /// `finalPath` or `tempPath`. Emitted before consumed volumes are deleted.
    /// The ed3k join's member_repaired (usenet-join-host.md "Repair files").
    void filesRepaired(const QString& itemId, const QList<int>& fileIndices);

private:
    struct SegmentKey {
        int fileIndex = -1;
        int segmentIndex = -1;
        [[nodiscard]] quint64 packed() const
        {
            return (quint64(quint32(fileIndex)) << 32) | quint32(segmentIndex);
        }
    };

    /// What has already been tried for a segment that failed at least once.
    /// Segments with no entry have tried nothing, which is the overwhelmingly
    /// common case — so this stays small even for a huge release.
    ///
    /// **The failover rung is deliberately not stored.** It is derived from
    /// `tried` by nextServableLevel() on every dispatch, which is what makes
    /// "escalate only when every account on this level said 430" true by
    /// construction: while an untried sibling remains, the same rung comes back.
    /// A stored rung has to be incremented by somebody, and the somebody
    /// incremented it on the *first* 430.
    struct SegmentAttempt {
        QStringList tried;
        int transportRetries = 0;

        /// Whether any account blamed for a transport fault here was one the
        /// download is allowed to depend on. Optional accounts are not: a block
        /// or fill account being down must not fail the item. Per segment rather
        /// than per attempt, because successive retries reach different accounts
        /// and one required failure anywhere has to keep the failing outcome.
        bool requiredFailure = false;

        /// How many times storing this segment failed locally. Kept apart from
        /// transportRetries because the two mean opposite things: one is a
        /// statement about a server and escalates the ladder, this one is about
        /// this machine and must never reach a server's record.
        int writeFailures = 0;
    };

    /// One archive set being extracted while the item still downloads.
    struct DirectUnpackRun {
        UsenetDirectUnpack* worker = nullptr;   ///< lives on `thread`, deleted with it
        QThread* thread = nullptr;
        bool running = false;
        UsenetDirectUnpackResult result;

        /// How far the extraction has got, pushed over from the worker thread.
        /// This is the second byte source a preview can be served from, and the
        /// only one for a set no map can describe.
        UsenetDirectUnpackProgress progress;

        /// Post-processing owns the output from here: a repair is about to
        /// discard it, or staging is about to rename it into the incoming
        /// directory. Serving from it past this point hands a player a file that
        /// is being moved out from under it.
        bool closing = false;

        /// Last volume ordinal a preview asked the scheduler for. Promoting a
        /// whole volume walks the plan once per segment, so it is done once per
        /// volume rather than once per 250 ms poll.
        int promotedVolume = -1;
    };

    /// Previewing an encrypted set by re-running the external unpacker.
    ///
    /// The state that outlives a run is what matters here. A run always starts
    /// at byte 0 and dies at the first volume that has not landed, so `bytes` is
    /// a high-water mark rather than a progress figure, and `member` is chosen
    /// once and kept — re-listing the archive every twenty seconds would spawn
    /// the tool for an answer that cannot change.
    struct EncryptedPreviewRun {
        UsenetEncryptedPreview* worker = nullptr;   ///< lives on `thread`
        QThread* thread = nullptr;
        bool running = false;

        QString setKey;      ///< the volume set this belongs to
        QString member;      ///< chosen once, on the worker's thread
        QString path;        ///< the visible prefix; never truncated in place
        qint64 memberSize = 0;
        qint64 bytes = 0;    ///< high-water mark, only ever raised

        /// Volumes contiguously sealed when the last run was scheduled. A
        /// re-run with the same number of volumes would decrypt the same bytes
        /// again for nothing.
        int volumesAtLastRun = 0;
        qint64 lastRunMs = 0;

        /// Nothing here can ever be previewed — no tool, or an archive that
        /// listed cleanly with nothing playable in it. The one state that
        /// becomes a refusal; everything else is a wait.
        bool refused = false;

        /// Somebody asked for this member while a run was already going. The
        /// run cannot be extended, so the next one starts as soon as it lands.
        bool rerunWanted = false;
    };

    struct PublishJob;
    struct MoveJob;

    struct ItemRuntime {
        std::unique_ptr<UsenetQueueItem> item;
        QHash<quint64, SegmentAttempt> attempts;
        QSet<quint64> inFlight;
        /// Body bytes read so far per in-flight article, written by the worker.
        /// Keys not in `inFlight` are stale; onTick() prunes them.
        QHash<quint64, ArticleProgress> inFlightBytes;
        /// Order segments are handed out in: the index PAR2 last, because it is
        /// only worth having if something else came up short. Recovery volumes
        /// are not in here at all until requestPar2Volumes() adds them.
        QList<quint64> plan;
        int planCursor = 0;
        bool dirty = false;

        /// Guards the download → verify → download cycle. Incremented per round
        /// trip, never reset, and checked against kMaxPar2Rounds.
        int par2Rounds = 0;
        bool volumesRewritten = false;   ///< PAR2 rewrote some in an earlier round

        /// A job is with the post-processing thread. Nothing may dispatch for
        /// this item, and no second job may start, until it comes back.
        bool postRunning = false;
        std::shared_ptr<UsenetPostTicket> postTicket;   ///< of the last job

        /// The job is back and its files are being renamed into place on the
        /// disk pool. postRunning stays set; the processor is free already.
        bool publishing = false;
        std::shared_ptr<PublishJob> publishJob;   ///< set while publishing

        /// The stage the running job last reported, and since when — the
        /// statistics' time per stage. Runtime only.
        PostStage postStage = PostStage::Idle;
        QElapsedTimer postStageClock;

        /// Every account that could still serve this item's next article has
        /// spent its allowance. The item leaves the dispatch order until a
        /// rollover, a usage edit or a config change can change the answer —
        /// without that the plan cursor reaches the end with work still pending
        /// and onTick() rebuilds the whole plan four times a second until the
        /// billing day. Runtime only.
        bool quotaParked = false;

        /// Waiting out usenetPropagationDelayMinutes after its newest post.
        /// Re-derived every tick from the NZB dates and the pref. Runtime only.
        bool propagationHeld = false;

        /// A retry of the articles a previous attempt could not find anywhere.
        ///
        /// It is a transaction because two things have to happen when the last
        /// re-armed article resolves rather than as each one does: every file it
        /// touched has to be padded back to `declaredSize` (a file whose opening
        /// article was missing was never padded at all, and one whose trailing
        /// article is still missing would otherwise stay short), and the stream
        /// index has to be dropped once, because a re-fetched article can turn a
        /// region it already scanned as zeros into a real volume header.
        ///
        /// `armed` and `landed` outlive the run, so a second failure can say
        /// what the retry achieved instead of repeating the first failure.
        /// Runtime only: a retry does not survive a restart, and half of one
        /// restored from disk would be worse than none.
        struct Refetch {
            int armed = 0;
            int outstanding = 0;
            int landed = 0;
            QSet<int> files;
        };
        Refetch refetch;

        /// Wire bytes per account: this session's total and recent (ms, bytes)
        /// answers within kServerWindowMs (itemServers). Runtime only.
        struct ServerTraffic {
            qint64 total = 0;
            QList<QPair<qint64, qint64>> recent;
        };
        QHash<QString, ServerTraffic> serverTraffic;

        /// Unwanted member names direct unpack reported, acted on from the tick:
        /// stopping cancels the very run whose progress handler found them.
        QStringList unwantedPending;

        // -- Availability probe -------------------------------------------
        //
        // A whole second key space, deliberately. Sharing `plan` / `planCursor`
        // / `inFlight` / `attempts` looks obvious and is destructive: they are
        // keyed by SegmentKey::packed(), so a probe and a fetch for the same
        // article become mutually exclusive; dispatch() skips any segment whose
        // done bit is set, so a probe could never look at anything already
        // downloaded; and both terminals are wrong for a probe.
        // markSegmentDone() would seal empty files and start post-processing on
        // a STAT, and markSegmentMissing() sets the done bit *and* increments
        // missingSegments — simultaneously stopping the article from ever being
        // fetched and inflating the PAR2 damage estimate. The ladder functions
        // are stateless and are reused; this state is not.
        //
        // All of it is runtime only. No probe survives a restart, and re-probing
        // on every start would spend round trips to re-learn advice.
        QList<quint64> checkPlan;
        int checkCursor = 0;
        QSet<quint64> checkInFlight;
        QHash<quint64, SegmentAttempt> checkAttempts;

        /// What to put the item back to when the probe finishes cleanly.
        ///
        /// Not always Queued: a recheck of a *paused* item must leave it paused.
        /// Un-pausing something the user paused, as a side effect of asking a
        /// question about it, would be the probe deciding something.
        UsenetItemStatus checkResumeStatus = UsenetItemStatus::Queued;

        /// Bytes each answered probe stood for, and how many of those no account
        /// would serve. In Sample mode one article stands for its whole file, so
        /// the weight is the file's; in Full mode it is the article's own.
        qint64 checkProbedBytes = 0;
        qint64 checkMissingBytes = 0;

        /// Files with at least one article no account would serve. A recovery
        /// volume in here cannot repair anything, so it stops counting towards
        /// the recovery total.
        QSet<int> checkMissingFiles;

        /// Somebody is streaming this item until at least this instant, so it
        /// sorts ahead of the priority field in dispatch(). Runtime only, never
        /// persisted: a crash must not leave an item boosted forever.
        qint64 streamingUntilMs = 0;

        // -- Names from the PAR2 set ---------------------------------------
        //
        // Runtime only, and deliberately: it re-derives exactly from the index
        // .par2 still sitting in the work directory, and a stored copy would
        // only be a second thing that can disagree with the first — the call
        // articleDigest already makes for itself. The *names* it produces are
        // persisted; the list is not.
        enum class Par2NamesState { Unread, Reading, Loaded, Unavailable };
        Par2NamesState par2NamesState = Par2NamesState::Unread;
        Par2NameIndex par2Names;

        /// What the index said beyond names, for the repair estimate: its block
        /// size and what it covers. Read with PAR2 on whether or not rename is.
        qint64 par2BlockSize = 0;
        QList<Par2SetFile> par2SetFiles;

        /// Something the estimate depends on changed since it was last asked: a
        /// hole, a file matched to the set by name, the index itself.
        bool repairEstimateStale = false;

        /// Maps reads of the logical file onto the volumes holding it. Runtime
        /// only: every input is on disk or one article away, so rebuilding it
        /// after a restart is cheaper than keeping it honest across one.
        UsenetStreamIndex streamIndex;

        /// Archive sets being unpacked as their volumes land, keyed by set base
        /// name. Runtime only — a compressed stream cannot resume mid-way, so
        /// after a restart a set simply starts over from volume one, which costs
        /// only disk since every sealed volume is already there.
        QHash<QString, DirectUnpackRun> directUnpack;

        /// moveItem() (#187): where to, and whether to resume once there. Runtime only:
        /// a restart before the copy is done keeps the old folder.
        QString moveTarget;
        std::shared_ptr<std::atomic<int>> moveProgress;   ///< written by the copy thread
        bool moving = false;
        bool resumeAfterMove = false;

        /// Most bytes ever advertised of an extracted member, by its path.
        ///
        /// An extraction that restarts truncates its output back to zero, and a
        /// player that was at 300 MB must not be told the file is 4 MB long
        /// again. Outlives the run it came from, which is the whole point: while
        /// a fresh run is still below this mark the answer is "wait", not a
        /// shorter file.
        QHash<QString, qint64> streamHighWater;

        /// The re-run that previews a password-protected set. At most one per
        /// item, because every refresh re-decrypts the whole prefix.
        EncryptedPreviewRun encryptedPreview;

        /// Where each article landed this session, `[start, end)` by
        /// SegmentKey. What refetchRange() maps a bad block back to articles
        /// with; runtime only, part arithmetic stands in after a restart.
        QHash<quint64, QPair<qint64, qint64>> landed;
    };

    /// Lists the saved items, once until stop(). An add while stopped; while start()'s read
    /// runs, waits for it.
    void restoreItems();
    /// The stored items, read and parsed; any thread.
    [[nodiscard]] static std::vector<std::unique_ptr<UsenetQueueItem>> loadStoredItems(const QString& tempDir);
    /// @p items into the queue (m_itemsRestored). @p announce: itemAdded each, and dispatched
    /// when running (start()'s read, done after the queue started).
    void adoptRestored(std::vector<std::unique_ptr<UsenetQueueItem>> items, bool announce);
    struct PartLeftover {
        QString path;
        qint64 size = 0;
        QDateTime modified;
    };
    /// Those of @p found without an item are deleted on a pool thread. @p stateIds: the items
    /// on disk before the listing.
    void removeOrphanedParts(std::vector<PartLeftover> found, const QSet<QString>& stateIds, const QDateTime& before);
    /// start()'s read of generation @p gen is done: adoptRestored().
    void finishRestore(quint64 gen);
    void startWorkers();
    void stopWorkers();
    void startPostProcessor();
    void stopPostProcessor();
    void rebuildPlan(ItemRuntime& rt);
    void dispatch();
    /// @param current false for a result from a worker stopWorkers() already
    ///        tore down (engine stop, settings save). Its slot and in-flight
    ///        markers were reset there and may belong to its replacement now,
    ///        so such a result may be counted but must not be *booked*.
    void onSegmentFinished(const UsenetFetchResult& result, bool current);
    void onCapacityChanged(int workerIndex, int capacity);
    void distributeRateLimit();
    void onTick();

    /// Segment indices covering `[offset, offset + length)` of @p fileIndex's
    /// file, plus one either side as §7.1's ±1 probe. Empty when the part length
    /// is not known yet — no article of that file has landed.
    [[nodiscard]] static QList<int> segmentsCovering(const UsenetQueueItem& item, int fileIndex,
                                                     qint64 offset, qint64 length);

    /// Move those segments to the front of the plan so they are dispatched next,
    /// and drag the cursor back with them so the sequential read-ahead follows
    /// the play head instead of carrying on where it was.
    void promoteRange(ItemRuntime& rt, int fileIndex, qint64 offset, qint64 length);

    void markSegmentDone(ItemRuntime& rt, const UsenetFetchResult& result);

    /// `[start, end)` of one article in its file: where it landed, else part
    /// length arithmetic (bounded by declaredSize). Nothing when unknown.
    [[nodiscard]] static std::optional<QPair<qint64, qint64>>
    segmentRange(const ItemRuntime& rt, int fileIndex, int segmentIndex);

    /// Whether refetchRange()/acceptExternalRange() may touch @p fileIndex.
    [[nodiscard]] static bool acceptsRangeHooks(const ItemRuntime& rt, int fileIndex);

    void handleSegmentFailure(ItemRuntime& rt, const UsenetFetchResult& result);
    /// Put a never-asked article back at the cursor, but behind earlier parts
    /// of its file already waiting there (a retry that must go first).
    void returnToPlan(ItemRuntime& rt, quint64 key);
    /// Worker @p workerIndex had nothing leasable: skip it until the tick.
    void markStarved(int workerIndex);
    /// Log why dispatch() stopped, or that it resumed; once per change.
    void noteDispatchPark(const QString& reason);
    /// The periodic Usenet state line, while there is anything to say.
    void logQueueState();
    [[nodiscard]] static QList<qint64> fileProgressBytes(const ItemRuntime& rt);
    void checkFileCompletion(ItemRuntime& rt, int fileIndex);

    /// Close a finished file off in the item's scratch directory: pad it out to
    /// its declared length so PAR2 sees the holes rather than a short file, and
    /// mark it done. It does **not** publish — that is post-processing's last
    /// step now.
    void sealFile(ItemRuntime& rt, int fileIndex);

    /// Grow @p st's file to `declaredSize` so a hole reads as zeros rather than
    /// as a short file. Shared by sealFile() and the end of a retry, because a
    /// hole at the *end* of a file leaves nothing to grow it afterwards and PAR2
    /// then sees every later block at the wrong offset.
    void padToDeclaredSize(const UsenetFileState& st);

    /// Book a re-armed segment as resolved. At the last one, pad what the retry
    /// touched and drop the stream index once.
    void noteRefetchResolved(ItemRuntime& rt, int fileIndex, int segmentIndex, bool landed);

    /// Re-arm @p fileIndex's missing segments, or say why it could not be.
    ///
    /// The file has to still be identifiable on disk: post-processing renames
    /// (par2's rename pass repairs as a side effect), repairs and deletes files
    /// without writing the new name back into `tempPath`, and ArticleWriter
    /// *creates* whatever it cannot open — so a re-arm against a stale path
    /// would quietly build a fresh sparse file holding one article, which the
    /// unpack and share scans would then find. Rescue by the PAR2/yEnc name
    /// first; refuse the file if even that is gone.
    bool rearmMissingSegments(ItemRuntime& rt, int fileIndex);

    /// Re-measure the scratch volume, at most every kDiskCheckIntervalMs unless
    /// @p force. Parks or unparks the queue, with one log line per edge.
    /// The first and a forced measure run here, the others on the pool.
    void refreshDiskState(bool force = false);
    struct DiskProbe {
        bool missing = false;   ///< volumeMissing
        std::optional<std::uint64_t> free;
    };
    [[nodiscard]] static DiskProbe probeDisk(const QString& dir);
    void applyDiskProbe(const DiskProbe& probe);
    /// Are the folders of finished releases there (UsenetQueueItem::missing)? On the pool.
    void checkPublished();
    void publishedChecked(const QSet<QString>& asked, const QSet<QString>& gone);

    /// Whether @p dir has room to receive a release, for the publish gate.
    /// Unknown reads as "no" for the same reason it does at dispatch: a volume
    /// nobody can measure is not one to copy gigabytes onto.
    [[nodiscard]] std::optional<bool> volumeHasRoom(const QString& dir) const;   ///< nullopt: not measured yet
    /// The disk floor for one item: the shared stall for the default folder, a measured
    /// (cached) answer for a folder it was moved to (#187). Measured on the pool only;
    /// blocked until the first answer.
    [[nodiscard]] bool itemDiskBlocked(const ItemRuntime& rt);
    void applyRootProbe(const QString& root, const DiskProbe& probe);
    [[nodiscard]] static bool rootBlocked(const DiskProbe& probe);
    using ExtractionThreads = std::vector<std::pair<QObject*, QThread*>>;   ///< worker, its thread
    /// Ends @p rt's extractions without waiting for them; deleteWorkDir() waits and frees them.
    [[nodiscard]] ExtractionThreads takeExtractions(ItemRuntime& rt);
    /// Deletes @p dir (empty: none) on the pool once @p runs are out of it, and frees those.
    /// The folder is renamed aside now.
    static void deleteWorkDir(const QString& dir, ExtractionThreads runs);
    /// A "Move to" on a thread of its own.
    struct MoveJob {
        QString id;
        QString from;             ///< work folder; empty: published files
        QString to;
        QList<QPair<QString, QString>> moved;   ///< published files, from -> to
        QString error;
        bool dropFiles = false;   ///< main thread: item removed with its files meanwhile
        QPointer<QThread> thread;
        QSemaphore done;          ///< released once moved and error are set
    };
    void startMoveThread(const std::shared_ptr<MoveJob>& job, std::function<void(MoveJob&)> body);
    void moveDone(const std::shared_ptr<MoveJob>& job);
    /// stop(): ends the moves under way and takes them in, with a bounded wait.
    void finishMoves();
    /// moveItem(): copy once the in-flight articles are back (polls), then finishMove().
    void continueMove(const QString& id, int attempt);
    void finishMove(const QString& id, const QString& from, const QString& to, const QString& error);
    /// Copies the move's progress into the item while it runs (every 500 ms).
    void pollMoveProgress(const QString& id);
    /// moveItem() of a complete item: its published files into @p dir on a worker.
    [[nodiscard]] QString moveCompleted(ItemRuntime& rt, const QString& dir);
    void finishCompletedMove(const QString& id, const QList<QPair<QString, QString>>& moved,
                             const QString& error);
    /// @p from → @p to in @p item's publishedPaths and finalPaths. True: it named @p from.
    static bool rebasePublished(UsenetQueueItem& item, const QString& from, const QString& to);

    /// A connection died at the proxy. Parks the whole queue for the retry
    /// interval, and re-asks noteWaitReason() for every item — never a statement
    /// about a server, never a spent retry, and never over a floor that is
    /// already holding the same queue.
    void noteProxyStall(const QString& text);

    /// Something came through, or the settings changed: lift the proxy park and
    /// the reason it left on the items.
    void noteProxyRecovered();

    /// Write on @p rt the global wait that is holding it, and nothing when none
    /// is: the pause, then the disk floor, then the proxy, then a pending check
    /// — dispatch()'s own gate order, since an item held at the first gate must
    /// not name a later one the round never reached. The single owner of that order: every path back
    /// into waiting calls this, because each global wait writes its text at its
    /// own edge and an item that starts waiting afterwards would hear nothing.
    /// True when the text changed.
    bool noteWaitReason(ItemRuntime& rt);

    /// Seconds left of the propagation delay for @p rt; 0 = free to go. Off
    /// when the pref is 0 or the NZB carries no post dates.
    [[nodiscard]] static qint64 propagationWaitSecs(const ItemRuntime& rt);

    /// The same for the whole queue, after a global wait went up or came down.
    /// Skips a quota-parked item: the allowance's sentence is the item's own and
    /// nothing could write it back.
    void noteWaitReasons();

    /// After a resume: swap the pause reason for whatever global wait is still
    /// in force — the disk, the proxy, a pending check — or for nothing.
    void restoreWaitReasons();

    [[nodiscard]] static QString enginePausedText();
    [[nodiscard]] static QString networkHoldText();
    /// Paused by the user or held for the network: nothing new starts.
    [[nodiscard]] bool engineHeld() const { return m_enginePaused || m_networkHold; }

    /// A check fired: pause or fail @p rt per the user's setting, from any
    /// status, with @p detail as the reason. False, changing nothing, when the
    /// setting is to keep going or the user already overruled this check here.
    bool stopForCheck(ItemRuntime& rt, UsenetStopReason reason, const QString& detail);

    /// What a job for @p rt checks for; empty when the check is off, set to keep
    /// going, or overruled for this item.
    [[nodiscard]] QStringList unwantedExtensionsFor(const ItemRuntime& rt) const;

    /// A playable name in the NZB, or a video tag in the release's name.
    [[nodiscard]] bool isMediaRelease(const ItemRuntime& rt) const;

    /// Stop @p rt if its estimate is stale and now proves it cannot be repaired.
    void checkRepairable(ItemRuntime& rt);

    /// A digest of the accounts that could have served this item, as they were
    /// when it failed. What makes Resume able to tell "the user changed
    /// something" from "the user pressed the same button twice".
    [[nodiscard]] QString serverLadderDigest() const;

    /// Read the recovery set's file list out of the index .par2, once.
    ///
    /// Runs when that file has sealed, and again on the restart path where it
    /// sealed in an earlier session and no segment event is coming. Sets the
    /// state either way: a read that failed must not be retried once per
    /// article.
    void learnPar2Names(ItemRuntime& rt);

    /// What learnPar2Names() read on the disk pool.
    struct Par2NamesRead {
        enum class Outcome { NotLanded, TooLarge, Read };
        Outcome outcome = Outcome::NotLanded;
        eMule::usenet::Par2FileList list;
        qint64 ms = 0;
    };
    [[nodiscard]] static Par2NamesRead readPar2Names(const QStringList& candidates);
    void onPar2NamesRead(const QString& itemId, const Par2NamesRead& read);

    /// Give @p fileIndex the name the PAR2 set has for it, if its first 16 KiB
    /// are readable and the match is unambiguous.
    ///
    /// ⚠️ Only for a file that has **not** been sealed. Naming a sealed one
    /// would leave the GUI, the streaming index and the unpacker's directory
    /// scan disagreeing about it; renaming it on disk instead would strand any
    /// direct-unpack run keyed on its old base name. When it happens anyway,
    /// post-processing's rename pass is the answer, exactly as before.
    void resolvePar2Name(ItemRuntime& rt, int fileIndex);

    void checkItemCompletion(ItemRuntime& rt);

    /// Hand a just-sealed volume to the extraction that is following its set,
    /// starting one if this is the set's first volume. Does nothing unless the
    /// preference is on and the file is an archive volume.
    void pumpDirectUnpack(ItemRuntime& rt, int fileIndex);

    /// Start a run for @p baseName, if volume one of that set is already sealed
    /// and the cap allows it, replaying every volume of the set that has landed.
    /// False when the set is not ready to be extracted yet.
    bool startDirectUnpack(ItemRuntime& rt, const QString& baseName);

    /// Tell every run for this item that no more volumes are coming, so a run
    /// waiting past the last volume ends instead of blocking.
    void endDirectUnpackSets(ItemRuntime& rt);

    /// Abandon every run for this item and join its threads.
    void cancelDirectUnpack(ItemRuntime& rt);

    void onDirectUnpackFinished(const eMule::usenet::UsenetDirectUnpackResult& result);

    /// Record how far an extraction has got. Queued from the worker thread.
    void onDirectUnpackProgress(const eMule::usenet::UsenetDirectUnpackProgress& state);

    /// Start a run for every set of this item whose first volume is already
    /// sealed. Called after a resume, where pauseItem() cancelled the runs and
    /// nothing else would ever start them again: pumpDirectUnpack() only fires
    /// from a *newly* sealed volume.
    void restartDirectUnpack(ItemRuntime& rt);

    /// The member of @p fileIndex's set that @p entryOrdinal names, as far as
    /// the extraction has got — or nullptr when there is no run, or it has not
    /// reached that member.
    ///
    /// Matched by name whenever the index enumerated members, because the two
    /// sides number differently: the index numbers the members it could place,
    /// libarchive numbers everything it walks past.
    [[nodiscard]] const UsenetDirectUnpackEntry* extractionEntryFor(ItemRuntime& rt,
                                                                   int fileIndex,
                                                                   int entryOrdinal);

    /// Serve @p info from the extraction instead of from the volumes.
    ///
    /// The answer for everything the map refuses but libarchive can unpack —
    /// compressed and solid sets. False means "not this way"; true with no
    /// pieces means "wait", which is not the same as a refusal and must not be
    /// turned into one.
    [[nodiscard]] bool streamFromExtraction(ItemRuntime& rt, int fileIndex, int entryOrdinal,
                                            StreamInfo& info);

    /// Ask the scheduler for the volume the extraction is waiting on, so a
    /// preview of a set being unpacked pulls its own next bytes.
    void promoteExtractionVolume(ItemRuntime& rt, int fileIndex);

    /// Serve @p info from a re-run of the external unpacker over the volumes
    /// that have landed. The last byte source, for the one case the other two
    /// cannot touch: a password-protected set.
    ///
    /// False means "not this way" and lets the caller refuse; true with no
    /// pieces means "wait". Only RAR ever gets a true — a partial 7z set
    /// decodes to nothing at all, its metadata living at the end of the set.
    [[nodiscard]] bool streamFromEncryptedPreview(ItemRuntime& rt, int fileIndex,
                                                  StreamInfo& info);

    /// Start a preview re-run for @p baseName if one is worth starting: not
    /// already running, new volumes since the last one, and past the interval.
    void maybeStartEncryptedPreview(ItemRuntime& rt, const QString& baseName);

    /// Ask the scheduler for the next volumes of @p fileIndex's set.
    ///
    /// Not promoteExtractionVolume(), which asks the *run* what it is waiting
    /// on: an external tool is handed a fixed list and waits for nothing, so
    /// that would promote volume one forever. What unblocks the next re-run is
    /// simply the next volume that has not sealed.
    void promoteEncryptedPreviewVolumes(ItemRuntime& rt, int fileIndex);

    /// Contiguously sealed volumes of @p baseName, in volume order, starting at
    /// volume one. Stops at the first gap: a preallocated file that has not
    /// sealed reads as zeros, not as a short file, so handing one to the tool
    /// produces a prefix that is quietly wrong rather than quietly short.
    [[nodiscard]] QStringList sealedVolumesOf(const ItemRuntime& rt,
                                              const QString& baseName) const;

    /// Whether @p baseName's set is a RAR. 7z cannot be previewed this way at
    /// all, and saying so up front beats spawning a tool to be told.
    [[nodiscard]] bool setIsRar(const ItemRuntime& rt, const QString& baseName) const;

    void onEncryptedPreviewFinished(
        const eMule::usenet::UsenetEncryptedPreviewResult& result);

    /// Stop the run and join its thread. Same call sites as cancelDirectUnpack().
    void cancelEncryptedPreview(ItemRuntime& rt);

    /// Let the extraction overrule a member the map refused: playable once
    /// there are bytes, and saying so in the meantime.
    void annotateFromExtraction(ItemRuntime& rt, int fileIndex, int entryOrdinal,
                                ArchiveEntryInfo& row);

    /// Rows for a set the index refused outright, taken from what the extraction
    /// has walked past. Its ordinals are libarchive's, which is the only
    /// numbering that exists when the index enumerated nothing.
    void appendExtractionRows(ItemRuntime& rt, int fileIndex, ArchiveListing& listing);

    /// 0-based position of @p fileIndex within its volume set, or -1. The
    /// naming schemes number differently — `.partNN.rar` from 1, `.rNN` from 0
    /// with a bare `.rar` ahead of it — so it is the number less the scheme's start.
    [[nodiscard]] static int volumeOrdinal(const ItemRuntime& rt, int fileIndex,
                                           const QString& baseName);

    /// Best known filename for @p fileIndex: the sealed name, else what the
    /// article header said, else the NZB's.
    [[nodiscard]] static QString volumeNameOf(const ItemRuntime& rt, int fileIndex);

    /// Whether @p fileIndex takes part in the current download round. False for
    /// a recovery volume nobody has asked for.
    [[nodiscard]] static bool isPlanned(const ItemRuntime& rt, int fileIndex);

    /// Whether this release can name itself at all.
    ///
    /// True when no payload file has a name that is either an archive volume or
    /// a playable media name — a fully obfuscated post, where even
    /// `=ybegin name=` is scrambled and the PAR2 index is the only thing that
    /// knows what anything is called.
    ///
    /// Crude on purpose, because the cost of being wrong is asymmetric: a false
    /// positive fetches a few hundred KB of .par2 ahead of the payload and
    /// delays the first playable byte by about one article, while a false
    /// negative is exactly today's behaviour. Evaluated from bestFileName(), so
    /// it sharpens as article names land.
    [[nodiscard]] static bool looksObfuscated(const UsenetQueueItem& item);

    void beginPostProcessing(ItemRuntime& rt);

    /// Delete the scratch files of skipped files and forget what they held, so
    /// verify reads them as absent and a repair that wants one starts clean.
    void discardSkippedFiles(ItemRuntime& rt);
    void onPostStage(const QString& itemId, int stage, int percent, const QString& detail);
    void onPostFinished(const eMule::usenet::UsenetPostResult& result);

    /// Add the smallest set of unrequested recovery volumes covering @p blocks.
    /// False when there is nothing left to add, which is what ends the cycle.
    bool requestPar2Volumes(ItemRuntime& rt, const QString& setName, int blocks);

    /// Offer the staged files publishOnDisk() renamed into place to the share.
    void publishStaged(ItemRuntime& rt, const eMule::usenet::UsenetPostResult& result,
                       const QList<bool>& renamed);

    /// The disk side of a publish, run on the disk pool: renames, then which of
    /// the probe exist, then the consumed volumes removed.
    struct PublishDisk {
        QList<bool> renamed;      ///< per result.staged
        QSet<QString> existing;   ///< of probe
    };
    struct PublishJob {
        eMule::usenet::UsenetPostResult result;
        QStringList probe;
        std::atomic<bool> cancel = false;   ///< item removed with its files: undo
        QSemaphore done;                    ///< released once `disk` is filled
        PublishDisk disk;
        bool undone = false;
    };
    /// Puts the staged files in place on the disk pool; onPublished() completes the item.
    void startPublish(ItemRuntime& rt, const eMule::usenet::UsenetPostResult& result, const QStringList& probe);
    /// A restored item whose publish a stop cut off: goes on with it.
    void resumePublish(ItemRuntime& rt);
    /// stop(): takes in the publishes under way, with a bounded wait.
    void finishPublishes();
    static void publishOnDisk(PublishJob& job);
    /// Any thread: removes what @p job put into incoming.
    static void undoPublish(PublishJob& job);
    void onPublished(const std::shared_ptr<PublishJob>& job);

    void failItem(ItemRuntime& rt, const QString& message);

    /// The one place a terminal outcome is announced, so statistics count each
    /// release exactly once however it ended.
    void finishItem(ItemRuntime& rt, bool success, const QString& message);

    /// Book the time since the last stage report against that stage.
    void closePostStage(ItemRuntime& rt);

    void persist(ItemRuntime& rt);

    [[nodiscard]] ItemRuntime* runtimeFor(const QString& id);
    QHash<QString, quint64> m_changes;   ///< item id → itemChanged() count
    /// The configured account for @p serverKey, or null when it is gone.
    [[nodiscard]] const NewsServer* serverFor(const QString& serverKey) const;

    /// Whether @p s can plausibly still hold an article posted at @p date.
    ///
    /// Fails safe in every direction: an unknown date (0), an unknown retention
    /// (0), a future date and a nonsense date all answer true. Retention is a
    /// figure the user copied off a pricing page, not a protocol fact, so the
    /// only safe error is to ask anyway.
    [[nodiscard]] static bool retentionCovers(const NewsServer& s, qint64 date);

    /// The rung to ask next for an article posted at @p date, given the accounts
    /// in @p tried. -1 means the ladder is exhausted.
    ///
    /// @p relaxed is set when the answer was only reachable by ignoring the
    /// configured retention figures — the caller then sends no retention
    /// exclusions, so a wrong figure can never be the reason an article is
    /// declared missing. The relaxed search restarts at rung 0, deliberately: the
    /// last account tried before giving up is the one retention had skipped.
    [[nodiscard]] int nextServableLevel(const QStringList& tried, qint64 date,
                                        bool& relaxed) const;

    /// Lowest rung at or above @p floorRung holding an untried account that
    /// passes the requested filters, or -1.
    ///
    /// The one scan both ladder questions use. That nextServableLevel() passes
    /// `respectQuota = false` is a structural guarantee rather than a comment:
    /// no quota state can reach the exhaustion verdict, so a spent allowance can
    /// never be the reason an article is declared missing.
    /// Put @p rt into Checking and build its probe plan, or leave it alone and
    /// return false. Returning false is the normal, safe outcome: the engine may
    /// be stopped, no account may be configured, or the mode may be Off, and
    /// none of those may delay a download by a millisecond.
    bool beginHealthCheck(ItemRuntime& rt);

    /// Hand probe requests to the workers, from a reserved slice of their
    /// capacity. Reserved rather than leftover: a busy queue never has leftover
    /// slots, and a Checking item would then wait for the whole queue to drain.
    void dispatchProbes();

    void handleProbeResult(ItemRuntime& rt, const UsenetFetchResult& result);

    /// checkArticles(): one STAT per id, by its index in `ids`
    struct ArticleCheck {
        QStringList ids;
        QStringList groups;
        qint64 date = 0;
        QList<int> plan;
        int cursor = 0;
        QSet<int> inFlight;
        QHash<int, SegmentAttempt> attempts;
        int present = 0;
        int missing = 0;
        int unknown = 0;
    };
    /// From the probes' slice of each worker, after the items' probes.
    void dispatchArticleChecks();
    void handleArticleCheckResult(const UsenetFetchResult& result);
    /// Checks with nothing left to ask: articlesChecked(), dropped.
    void finishArticleChecks();

    /// Turn the answers into a verdict and let the item go — to Queued, or to
    /// Paused with a reason when the shortfall is past the threshold and the
    /// recovery volumes cannot cover it. Never to Failed.
    void finishHealthCheck(ItemRuntime& rt);

    void clearHealthCheck(ItemRuntime& rt) const;

    /// How many bytes one probe of this article stands for.
    [[nodiscard]] qint64 probeWeight(const ItemRuntime& rt, int fileIndex,
                                     int segIndex) const;

    /// What already exists for @p nzb, and which kind of "already" it is.
    ///
    ///   - `Duplicate` — in the queue and still on its way. @p force never
    ///     reaches this check, so nothing can override it.
    ///   - `AlreadyDownloaded` — finished, or in the history. @p force suppresses
    ///     exactly this verdict. Whether it is a refusal or a question is the
    ///     caller's business, which is why UsenetAddSource is not consulted here
    ///     any more: a feed treats it as terminal, a person is asked.
    ///   - `Added` — nothing matched.
    ///
    /// Finished-and-still-listed and finished-and-cleared deliberately give the
    /// same answer. They used to differ, which made the behaviour depend on
    /// whether the user happened to have pressed Clear.
    ///
    /// @p why is filled with a sentence when the answer is not Added.
    ///
    /// ⚠️ The sentence must not contain " — ": AddNzbUrlDialog formats a failed
    /// line as "<url> — <reason>" and recovers the URL with section(" — ", 0, 0),
    /// so an em-dash-space inside the reason silently corrupts its retry list.
    /// Another release of the TV episode @p name names, queued (not failed) or
    /// downloaded. False for a non-episode name and for PROPER/REPACK.
    [[nodiscard]] bool findEpisodeDuplicate(const QString& name, QString& why) const;

    [[nodiscard]] UsenetAddOutcome findDuplicate(const NzbInfo& nzb,
                                                 const QString& name,
                                                 bool force,
                                                 QString& why,
                                                 QString* inFlightId = nullptr) const;

    /// keptFiles of an add whose release is still arriving: bring those files
    /// back into item @p id. Empty when applied, else why not.
    [[nodiscard]] QString joinKeptFiles(const QString& id, const NzbInfo& nzb,
                                        const QList<int>& keptFiles);

    [[nodiscard]] int lowestUntriedRung(const QStringList& tried, qint64 date, int floorRung,
                                        bool respectRetention, bool respectQuota) const;

    /// The rung this queue may actually *spend* on, at or above @p floorRung.
    ///
    /// -1 means every remaining candidate is over its allowance — a **wait**,
    /// never a verdict, which is the whole difference from nextServableLevel().
    /// @p relaxed is promoted to true when retention had to be ignored to find
    /// one, so a retention guess can no more stall the queue than it can strand
    /// an article.
    [[nodiscard]] int nextAffordableLevel(const QStringList& tried, qint64 date,
                                          int floorRung, bool& relaxed) const;

    /// Accounts on @p rung that must not be asked for this article: over
    /// allowance always, retention-uncovered only when @p applyRetention.
    ///
    /// The quota half is never relaxed — an over-quota account is a measured
    /// fact, not a figure off a pricing page.
    [[nodiscard]] QStringList dispatchExclusions(int rung, qint64 date,
                                                 bool applyRetention) const;

    /// Whether worker @p w holds connection budget on an account at @p rung that
    /// is not in @p ignore. Subsumes the old rung-coverage test — with nothing
    /// excluded it answers exactly what m_workerLevels did — and additionally
    /// stops a worker being handed an article it can only bounce.
    [[nodiscard]] bool workerCanServe(int w, int rung, const QStringList& ignore) const;

    /// Whether an untried account exists that is only being skipped because it
    /// has spent its allowance.
    ///
    /// While one does, a failure is not final: the article is reachable and we
    /// are merely choosing not to pay for it. Both of handleSegmentFailure()'s
    /// terminal transitions gate on this, because neither consults
    /// nextServableLevel() and either would otherwise turn a spending limit into
    /// a missing article or a failed item.
    [[nodiscard]] bool quotaBlockedCandidateExists(const QStringList& tried) const;

    /// Whether an enabled, non-optional account not in @p tried remains. Gates
    /// the "optional server unavailable" verdict: a dead block account must not
    /// spend the budget of an article the required one was never asked for.
    [[nodiscard]] bool requiredCandidateExists(const QStringList& tried) const;

    /// Recompute the over-allowance set. Cheap (16 accounts at most) and done
    /// once per dispatch round rather than once per segment, so every segment in
    /// a round sees the same answer.
    void refreshQuotaState();

    /// Park @p rt and say why, once per stall rather than four times a second.
    void noteQuotaStall(ItemRuntime& rt, const QStringList& tried, qint64 date);

    /// Let every parked item try again — a rollover, a usage edit or a config
    /// change happened, so the answer can have changed.
    void unparkQuotaStalls();

    /// Record a segment as resolved-but-absent and say why. The `done` bit means
    /// resolved, so this is what stops the scheduler asking again; PAR2 repair is
    /// what recovers the bytes.
    void markSegmentMissing(ItemRuntime& rt, int fileIndex, int segmentIndex,
                            const QString& messageId, const QString& reason);

    // std::vector, not QList: QList requires copyable elements and ItemRuntime
    // holds a unique_ptr.
    std::vector<std::unique_ptr<ItemRuntime>> m_items;

    QList<QThread*> m_threads;
    QList<UsenetWorker*> m_workers;
    /// checkArticles() running, by check id (runtime only)
    QHash<QString, ArticleCheck> m_articleChecks;
    QList<int> m_workerCapacity;
    QList<int> m_workerInFlight;
    QList<int> m_workerLive;        ///< live download sockets per worker
    QList<int> m_workerSlots;       ///< pipeline capacity per worker, on top of capacity
    QList<int> m_workerFollowers;   ///< pipelined articles in flight per worker
    QList<qint64> m_workerShare;    ///< rate share last sent, -1 = none yet
    bool m_rateSharesDirty = false; ///< m_workerLive moved since the last distribution

    /// Which set of workers the per-slot lists above describe. Bumped by
    /// stopWorkers(), captured by each worker's connections, and compared on
    /// every result: the slots are reused by index, so without it a result from
    /// a torn-down worker books itself against its replacement.
    quint32 m_workerGeneration = 0;

    QList<NewsServer> m_servers;
    int m_retryIntervalSec = 60;

    /// What the running workers were built from. A save that changes none of it
    /// (a new speed limit, say) keeps every connection instead of rebuilding.
    QList<NewsServer> m_workerServersBuilt;
    int m_workerRetryBuilt = 0;
    QNetworkProxy m_workerProxyBuilt{QNetworkProxy::NoProxy};
    bool m_routeChanged = false;   ///< forces the next applyServers() to rebuild

    /// Distinct configured levels, ascending — the failover ladder. A level's
    /// index here is its rung. Built by nntpLevelLadder() from the same list and
    /// the same predicate every worker's pool uses, so the two cannot number the
    /// rungs differently.
    QList<int> m_ladder;

    /// Every usable account is optional, so there is no "elsewhere" to try and
    /// the flag means nothing. Without this a lone optional account being down
    /// would mark every article missing and publish a silently ruined release
    /// instead of failing legibly.
    bool m_allServersOptional = false;

    /// Rungs each worker can actually lease on. A grouped account's divided
    /// share can be zero on most workers, and a worker asked for a rung it does
    /// not hold answers "no server available" — indistinguishable from busy, and
    /// it bounces every tick.
    QList<QSet<int>> m_workerLevels;

    /// The accounts behind those rungs. A rung is only worth giving a worker an
    /// article for when the worker holds budget on an account there that this
    /// article may ask — and a spent allowance changes that without changing any
    /// slice, which is why the rung set alone is not enough.
    QList<QSet<QString>> m_workerServers;

    /// Per-account byte meters, and the sidecar behind them.
    UsenetUsageTracker m_usage;

    UsenetStatistics m_stats;
    /// Releases that have left the queue. Loads itself lazily, so an add reaching
    /// a queue that was never started still gets a truthful answer.
    mutable UsenetHistory m_history;

    /// `.nzbstate` writes, off this thread and debounced per item.
    UsenetStateWriter m_stateWriter;

    /// Keys of accounts that have spent their allowance. Recomputed per dispatch
    /// round and **never** written into SegmentAttempt::tried, so a rollover or
    /// a raised cap takes effect on the very next dispatch with no state to
    /// migrate.
    QSet<QString> m_overQuota;

    /// Ticks since the last usage flush, and whether the "everything is over its
    /// allowance" line has already been logged for the current stall. The stall
    /// re-evaluates four times a second; unguarded it would fill log.log.
    int m_usageTicks = 0;
    bool m_quotaStallLogged = false;

    /// Buckets already warned at 90% of their allowance, so the line is said
    /// once rather than four times a second. Cleared when the figure drops back
    /// under — a rollover or a correction re-arms it for the new period.
    QSet<QString> m_quotaWarned;

    QThread* m_postThread = nullptr;
    UsenetPostProcessor* m_postProcessor = nullptr;
    /// Items removed while their job ran: work folder to delete once it is back (empty: keep)
    struct RemovedInPost {
        QString dir;
        std::shared_ptr<UsenetPostTicket> ticket;
        ExtractionThreads runs;   ///< may still read the folder
    };
    QHash<QString, RemovedInPost> m_removedInPost;
    /// What the job of a removed item left: staged files, the work folder.
    static void dropPostLeftovers(const RemovedInPost& removed);
    std::vector<std::shared_ptr<MoveJob>> m_moves;   ///< threads still out
    /// ed3k join: keeps a file unsealed while ed3k fills its holes
    SealHold m_sealHold;
    MoveHold m_moveHold;

    bool m_par2Enabled    = true;
    bool m_renameEnabled  = true;
    bool m_unpackEnabled  = true;
    bool m_cleanupEnabled = true;
    bool m_directUnpackEnabled = true;
    bool m_sfvEnabled = true;

    /// Runs in flight across the whole queue. Each holds a thread that is
    /// blocked for as long as its download takes, so this is capped rather than
    /// left to grow with the queue; a set over the cap just unpacks at the end.
    int m_directUnpackRuns = 0;
    int m_directUnpackStarts = 0;          ///< lifetime count; tests
    static constexpr int kMaxDirectUnpacks = 2;

    /// Encrypted-preview re-runs in flight. One, deliberately: a run decrypts
    /// the whole prefix from volume one every time, so two of them is two full
    /// releases of CPU spent on a picture nobody is looking at yet.
    int m_encryptedPreviewRuns = 0;
    static constexpr int kMaxEncryptedPreviews = 1;

    /// Never re-run more often than this. The floor is a guess, but the shape is
    /// not: the cost of a run grows with the prefix, so a fixed interval spends
    /// a steadily larger fraction of a core as the download goes on.
    static constexpr qint64 kEncryptedPreviewRerunMs = 20'000;

    QTimer* m_tickTimer = nullptr;
    qint64 m_rateLimit = 0;
    TickRateWindow m_rateWindow;
    qint64 m_lastWireBytes = 0;     ///< NntpSocket::totalWireBytesRead() at the last tick

    /// Per worker: its last dispatch found nothing leasable. Cleared on the next
    /// tick (a spin becomes a 250 ms retry) or when its capacity or slots grow.
    /// Per worker, so one full worker does not park the other seven.
    QList<bool> m_workerStarved;

    /// Diagnostics for logQueueState(), reset per line.
    int m_diagNoServer = 0;          ///< noServerAvailable results
    int m_diagStarvedSkips = 0;      ///< worker rounds skipped as starved
    int m_diagRequeued = 0;          ///< pipelined articles put back
    int m_diagTicks = 0;
    QString m_dispatchParkReason;    ///< last reason logged by noteDispatchPark()

    /// The scratch volume is below the floor the user set, so nothing new is
    /// started until it is not.
    ///
    /// Global rather than per item, unlike quotaParked: an allowance is a fact
    /// about an account and differs per article, while free space is one fact
    /// about one volume that every item shares. The *reason* is still written on
    /// each item, because that is where the user reads it.
    ///
    /// This is a filter, and the module's rule for filters is that they may
    /// never become verdicts: it stops the queue asking, it can never make an
    /// article missing. Runtime only — a restart re-measures.
    bool m_diskBlocked = false;
    bool m_diskStallLogged = false;
    QElapsedTimer m_diskCheckClock;
    /// itemDiskBlocked() for moved items: per folder, measured each kDiskCheckIntervalMs.
    struct RootRoom {
        QElapsedTimer clock;    ///< last answer; invalid: none yet
        bool blocked = true;
        bool probing = false;   ///< a measure is on the pool
    };
    QHash<QString, RootRoom> m_rootRoom;
    bool m_diskProbing = false;   ///< the same for the shared folder
    QElapsedTimer m_publishedClock;   ///< last checkPublished()
    bool m_publishedProbing = false;
    int m_publishedCheckMs = 30'000;
    quint64 m_diskProbeGen = 0;   ///< a forced measure outdates the one on the pool

    /// Route for every connection the workers open; NoProxy unless the user's
    /// proxy is on and meant for news servers.
    QNetworkProxy m_proxy{QNetworkProxy::NoProxy};

    /// A connection died at the proxy: nothing is dispatched before this
    /// epoch-ms time. Global like m_diskBlocked, since every account sits behind
    /// the one proxy. Runtime only.
    qint64 m_proxyBlockedUntilMs = 0;

    /// The reason written on the items, empty when no stall is unresolved. Also
    /// what keeps the warning to one per stall.
    QString m_proxyStallReason;

    /// The disk-floor reason while m_diskBlocked, kept so anything that starts
    /// waiting mid-stall — an added release, a resume, a lifted pause — can be
    /// told what it is waiting for.
    QString m_diskStallReason;

    /// The user paused the whole engine. Gates dispatch() like the disk floor,
    /// but is a choice rather than a wait, and the one global reason the others
    /// may not overwrite. Persisted as a preference, not in any sidecar.
    bool m_enginePaused = false;
    /// Internet down (setNetworkHold); never persisted.
    bool m_networkHold = false;

    bool m_running = false;
    bool m_itemsRestored = false;   ///< m_items holds what is on disk
    bool m_partsSwept = false;      ///< sweepOrphanedParts() is planned, once a run
    /// start()'s read of the stored items (was: on this thread, a YAML parse per item)
    std::thread m_restoreThread;
    std::vector<std::unique_ptr<UsenetQueueItem>> m_restored;   ///< its result, read after the join
    quint64 m_restoreGen = 0;
    bool m_backgroundRestore = false;
};

} // namespace eMule::usenet
