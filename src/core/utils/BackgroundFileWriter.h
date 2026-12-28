#pragma once

/// @file BackgroundFileWriter.h
/// @brief Atomic file writes on worker threads, off the main thread.
///
/// QSaveFile::commit() syncs and renames: seconds on a busy disk, and the core's main
/// thread stood still meanwhile (report 23: resume data, ed3k joins). Writes queue here
/// instead, newest data per path wins, and pending() reads them back before they land.
/// A failed write is tried again a few times (Windows: a scanner or indexer holding the
/// file blocks the rename); failed() tells a caller to write it again later.

#include "utils/LateRemovals.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

namespace eMule {

class BackgroundFileWriter {
public:
    /// Writes @p data to @p path atomically; false: failed (logged by the writer).
    using WriteFn = std::function<bool(const QString& path, const QByteArray& data)>;
    /// Makes the bytes on the worker: an encode too slow for the main thread (report 28).
    /// Copyable and safe to call from any thread, more than once.
    using ProduceFn = std::function<QByteArray()>;

    BackgroundFileWriter();
    ~BackgroundFileWriter();   ///< flushes
    BackgroundFileWriter(const BackgroundFileWriter&) = delete;
    BackgroundFileWriter& operator=(const BackgroundFileWriter&) = delete;

    /// The one writer of the process.
    [[nodiscard]] static BackgroundFileWriter& instance();

    /// Queues @p data for @p path; replaces data still queued for it. Folders are made.
    void write(const QString& path, QByteArray data, WriteFn fn);
    /// write() ahead of the ordinary writes queued on its lane: what costs hours when a hung
    /// shutdown loses it (a hash state), before what costs nothing (a .met).
    void writeFirst(const QString& path, QByteArray data, WriteFn fn);
    /// The same, the bytes made by @p produce on the worker.
    void writeProduced(const QString& path, ProduceFn produce, WriteFn fn);
    /// write() that waits for every write queued before it, like removeLater(): @p fn takes
    /// something away that an earlier write replaces elsewhere (a move).
    void writeAfterOthers(const QString& path, QByteArray data, WriteFn fn);
    /// What is queued or being written for @p path; nullopt: nothing, the file is current.
    /// A produced job is made on the caller's thread for this.
    [[nodiscard]] std::optional<QByteArray> pending(const QString& path) const;
    /// Drops what is queued for @p path and waits for a write of it in progress: the
    /// caller removes the file next.
    void discard(const QString& path);
    /// discard() without the wait; the writer then removes @p path and after the last write
    /// of it also @p others first (same folder). A remove in progress is waited for by flush().
    /// One still held by a reader (Windows) is tried again until it is free (LateRemovals).
    void removeLater(const QString& path, QStringList others = {});
    /// The same for every path under the folder @p dir.
    void discardUnder(const QString& dir);
    /// Waits until everything queued is written; what could not be removed yet gets one more try.
    void flush();
    /// flush() for @p limit at most; false: outstanding() is still to do.
    [[nodiscard]] bool flushFor(std::chrono::milliseconds limit);
    /// What is queued or being done, by path; those being done first.
    [[nodiscard]] QStringList outstanding() const;
    /// Waits until what is queued for @p path is written: a reader of the file itself
    void flush(const QString& path);
    /// Waits until what is queued for every path under the folder @p dir is written; the
    /// other paths (a slow temp mount) go on meanwhile.
    void flushUnder(const QString& dir);
    /// What is queued (or being done) right now below the folder @p dir, no wait: a folder
    /// listing next misses the writes and still shows the removals.
    struct Queued {
        QStringList writes;
        QStringList removals;
    };
    [[nodiscard]] Queued queuedUnder(const QString& dir) const;
    /// The last write of @p path failed after its retries and nothing newer is queued:
    /// the caller writes it again (e.g. on its next save).
    [[nodiscard]] bool failed(const QString& path) const;

    /// QSaveFile with folders made: the default WriteFn.
    static bool saveFile(const QString& path, const QByteArray& data);
    /// saveFile, the file there before kept as <path>.bak (an empty one is not kept).
    static bool saveFileKeepBak(const QString& path, const QByteArray& data);
    /// For large files: written aside, then swapped in by renames, the file before becomes
    /// <path>.bak (no copy). @p sync: flushed to the disk first (AppContext::commitFilesNow).
    [[nodiscard]] static WriteFn rotatingSave(bool sync);
    /// Keeps @p path as <path>.bak before it is replaced. Any thread.
    static void keepBak(const QString& path);
    /// discard() + removes @p path and its .bak: a deleted file must not come back.
    void removeWithBak(const QString& path);
    /// What @p path holds once the queue is written: the queued copy, else the file;
    /// nullopt: neither (missing or unreadable).
    [[nodiscard]] static std::optional<QByteArray> readFile(const QString& path);

    /// Tests, before the first write: the drive per path.
    void setDriveResolver(std::function<QString(const QString&)> resolver) { m_resolver = std::move(resolver); }

private:
    struct Job {
        QStringList removes{};       ///< these go first, in order
        bool removesPath = false;    ///< then the path itself: no write
        QByteArray data{};
        ProduceFn produce{};   ///< set: data is made from it
        WriteFn fn{};
        bool afterOthers = false;    ///< waits for the writes queued before it, on every temp lane
        bool first = false;          ///< writeFirst(): these lead the lane, in their order
        std::uint64_t seq = 0;       ///< place in the queue
    };

    /// One worker: the download folders' files have their own, a slow temp drive must not
    /// hold up the config. Several of them, by file: one call stuck on a cloud mount for
    /// 67 s held up all the others. Per drive: a stuck mount took all of them, local files waited.
    struct Lane {
        std::condition_variable wake;   ///< work came, or stop
        std::deque<QString> order;      ///< paths in queue order
        std::optional<QString> writing;
        Job writingJob;                 ///< what `writing` writes, for pending()
        bool dropped = false;           ///< discard() of `writing`: no more retries
        bool heldBack = false;          ///< its first job waits for another lane's write
        LateRemovals late;              ///< could not be removed yet
        std::thread thread;
    };

    /// Lock held: the lane of @p path: a part file and all beside it (.met, .bak, .hash) share
    /// one, in order. The first one (never a temp file's) for a drive nothing was queued for yet.
    [[nodiscard]] Lane& laneOf(const QString& path);
    [[nodiscard]] const Lane& laneOf(const QString& path) const;
    /// Lock held: the same, the lanes of its drive made first. A folder keeps its drive while
    /// anything is queued, whatever the mount table says now: order.
    [[nodiscard]] Lane& laneToQueue(const QString& path);
    [[nodiscard]] QString driveOf(const QString& path) const;
    /// Lock held: a lane is writing (or removing) @p path.
    [[nodiscard]] bool writingNow(const QString& path) const;
    void enqueue(const QString& path, Job job);
    /// Lock held: @p path behind the writeFirst() jobs that lead @p lane.
    void queueFirst(Lane& lane, const QString& path);
    /// Lock held: the first job of @p lane takes files away, and a write queued before it on
    /// another lane is still out.
    [[nodiscard]] bool mustWait(const Lane& lane) const;
    /// Lock held: nothing queued, being done or due.
    [[nodiscard]] bool allDone() const;
    /// Lock held: held removals get their next try now.
    void hurryRemovals();
    /// Lock held: a job ended or was dropped.
    void noteProgress();
    /// Lock held: forgets what is queued for @p path and ends the retries of its write.
    void dropQueued(const QString& path);

    void run(Lane& lane);
    /// One more try at a removal that is due; lock held on entry and exit.
    void retryRemoval(std::unique_lock<std::mutex>& lock, Lane& lane);
    /// Writes one job, retried while it fails and nothing newer or a discard came; lock held
    /// on entry and exit.
    bool writeWithRetries(std::unique_lock<std::mutex>& lock, Lane& lane, const QString& path, const Job& job);
    /// Waits, lock held, until @p path is not being written.
    void waitNotWriting(std::unique_lock<std::mutex>& lock, const std::function<bool(const QString&)>& match);

    mutable std::mutex m_mutex;
    std::condition_variable m_idle;   ///< a write ended
    std::map<QString, Job> m_jobs;    ///< queued, by path
    std::set<QString> m_failed;      ///< last write failed, nothing newer queued
    bool m_stop = false;
    std::uint64_t m_seq = 0;
    static constexpr std::size_t kTempLanes = 8;
    std::deque<Lane> m_lanes;   ///< config, then kTempLanes per drive; those start with their first job
    std::map<QString, std::size_t> m_firstLane;   ///< drive → its first in m_lanes; kept
    std::map<QString, QString> m_driveOfDir;      ///< of the folders queued for
    std::function<QString(const QString&)> m_resolver;
};

} // namespace eMule
