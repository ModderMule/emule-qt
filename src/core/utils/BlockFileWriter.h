#pragma once

/// @file BlockFileWriter.h
/// @brief Block writes into part files on one worker thread per drive, off the main thread.
///
/// A QFile::write on a busy disk blocked the core's main thread for 10-20 s (hoster joins,
/// eight downloads at once): every ed3k connection stood still meanwhile. Writes queue here in
/// order instead; each one's done() runs on the context's thread after it landed. A file stays
/// open while writes for it are queued and is closed once none are. Removes and size checks of
/// part files queue here too: a stat or unlink on that disk stalled the core the same way.
///
/// One worker per drive (UploadDiskIOThread::driveOf, the mount table): with one for all, a
/// cloud mount stuck in open() held up the writes to every local disk. In order per file.

#include "utils/LateRemovals.h"

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

class QFile;

namespace eMule {

class BlockFileWriter {
public:
    /// After the write: @p error empty = written.
    using Done = std::function<void(const QString& error)>;

    /// done() runs on @p context's thread, not at all once it is gone.
    explicit BlockFileWriter(QObject* context);
    ~BlockFileWriter();   ///< drops what is queued, waits for a write in progress
    BlockFileWriter(const BlockFileWriter&) = delete;
    BlockFileWriter& operator=(const BlockFileWriter&) = delete;

    /// What a size check found: the file's size, -1 when missing.
    using Sized = std::function<void(qint64 size)>;

    /// Queues @p data for @p path at @p offset (the file made if missing; its folder too
    /// unless !@p makeFolder: a gone temp folder is an unplugged disk, an error then).
    void write(const QString& path, std::uint64_t offset, QByteArray data, Done done, bool makeFolder = true);
    /// Drops the writes queued for @p path (no done() for them) and waits for a write of it in
    /// progress: the caller removes or moves the file next. A queued remove() stays.
    void discard(const QString& path);
    /// discard() without the wait, for a shutdown: a write in progress still lands, the file
    /// is closed after it.
    void dropQueued(const QString& path);
    /// The owner lets go of @p writer. While the core stops nobody waits: a write in progress,
    /// the close (a mount sends its data then) and the removes go on until waitRetired().
    /// Otherwise as its destructor. No done() after this.
    static void retire(std::unique_ptr<BlockFileWriter> writer);
    /// Waits for the retired ones, @p limit at most; false: some still run.
    [[nodiscard]] static bool waitRetired(std::chrono::milliseconds limit);
    /// The files the retired ones still work on.
    [[nodiscard]] static QStringList retiredPaths();
    /// Waits until everything queued for @p path is written and the file closed.
    void flush(const QString& path);
    /// flush() without the wait: @p then runs once what is queued for @p path now is written
    /// and the file closed. False, nothing queued: no then(), the caller goes on right away.
    bool whenWritten(const QString& path, Done then);
    /// Drops what is queued for @p path (no done() for it), then removes the file once a write
    /// of it in progress ended, no wait; then each of @p rmdirs if empty. Writes queued after
    /// it make the file anew. Runs even when the writer goes (a stop). One still held by a
    /// reader (Windows) is tried again until it is free (LateRemovals).
    void remove(const QString& path, QStringList rmdirs = {});
    /// @p sized with the size of @p path once what is queued before it landed; on the
    /// context's thread.
    void sizeOf(const QString& path, Sized sized);
    /// Bytes queued or being written for @p path.
    [[nodiscard]] std::uint64_t queuedBytes(const QString& path) const;
    /// Bytes queued or being written for every path.
    [[nodiscard]] std::uint64_t queuedBytes() const;
    /// The same for the drive of @p path only.
    [[nodiscard]] std::uint64_t queuedBytesOnDrive(const QString& path) const;

    /// Workers started, one per drive (tests).
    [[nodiscard]] std::size_t driveCount() const;
    /// Tests, before the first write: the drive per path, @p hook on the worker before each write.
    void setDriveResolver(std::function<QString(const QString&)> resolver) { m_resolver = std::move(resolver); }
    void setBeforeWriteHook(std::function<void(const QString& path)> hook) { m_beforeWrite = std::move(hook); }

private:
    enum class Kind : std::uint8_t {
        Write,
        Barrier,   ///< no write: done() once the ones before it landed
        Remove,
        Size,
        Close,     ///< discard(): the open file let go of
    };
    struct Job {
        QString path;
        std::uint64_t offset = 0;
        QByteArray data;
        Done done;
        Kind kind = Kind::Write;
        QStringList rmdirs;   ///< Remove: folders removed after it when empty
        Sized sized;          ///< Size
        bool makeFolder = true;   ///< Write: its folder made when missing
    };

    /// One drive: its queue and its worker.
    struct Lane {
        QString drive;
        std::condition_variable wake;   ///< work came, or stop
        std::deque<Job> jobs;
        std::optional<QString> writing;
        std::uint64_t writingBytes = 0;   ///< of the job running now
        std::set<QString> open;           ///< paths of files, for discard()
        LateRemovals late;                ///< could not be removed yet
        bool ended = false;               ///< the worker touches no file any more
        // worker only: files with writes queued, closed once none are
        std::map<QString, std::unique_ptr<QFile>> files;
        std::thread thread;
    };

    [[nodiscard]] QString driveOf(const QString& path) const;
    /// Lock held: the lane of @p path, made (its worker started) if need be. A file with
    /// anything left keeps its lane, whatever the mount table says now: order.
    [[nodiscard]] Lane& laneFor(const QString& path);
    /// Lock held: where @p path has something left; null: nowhere.
    [[nodiscard]] Lane* laneIn(const QString& path) const;
    /// Lock held: @p path may change lanes once nothing of it is left.
    void letGo(const Lane& lane, const QString& path);
    /// Lock held: queued writes of @p path dropped, a remove or size check stays.
    void dropWrites(Lane& lane, const QString& path);
    void enqueue(Job job);

    void run(Lane& lane);
    /// Ends the workers once their removes are done, no wait.
    void endSoon();
    /// One more try at a removal that is due; lock held on entry and exit.
    void retryRemoval(std::unique_lock<std::mutex>& lock, Lane& lane);
    /// Writes @p job, lock not held; the error, empty: written.
    QString writeJob(Lane& lane, const Job& job);
    /// Runs @p job, lock not held; the error, empty: done. @p size: what a Size job found;
    /// @p held: what a Remove could not delete yet.
    QString runJob(Lane& lane, const Job& job, qint64& size, std::optional<LateRemovals::Item>& held);
    [[nodiscard]] static bool queued(const Lane& lane, const QString& path);   ///< lock held
    [[nodiscard]] static bool queuedWrite(const Lane& lane, const QString& path);   ///< lock held: a Write only

    QObject* m_context;   ///< owns this writer (outlives the workers)
    std::function<QString(const QString&)> m_resolver;
    std::function<void(const QString&)> m_beforeWrite;
    mutable std::mutex m_mutex;
    std::condition_variable m_idle;   ///< a write ended
    std::map<QString, std::uint64_t> m_bytes;   ///< queued + writing, by path
    std::map<QString, Lane*> m_home;            ///< paths with anything left in a lane
    bool m_stop = false;
    std::vector<std::unique_ptr<Lane>> m_lanes;   ///< a few drives: kept
};

} // namespace eMule
