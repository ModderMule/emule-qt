#pragma once

/// @file BlockFileWriter.h
/// @brief Block writes into part files on one worker thread, off the main thread.
///
/// A QFile::write on a busy disk blocked the core's main thread for 10-20 s (hoster joins,
/// eight downloads at once): every ed3k connection stood still meanwhile. Writes queue here in
/// order instead; each one's done() runs on the context's thread after it landed. A file stays
/// open while writes for it are queued and is closed once none are.

#include <QByteArray>
#include <QObject>
#include <QString>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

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

    /// Queues @p data for @p path at @p offset (the file is made if missing).
    void write(const QString& path, std::uint64_t offset, QByteArray data, Done done);
    /// Drops what is queued for @p path (no done() for it) and waits for a write of it in
    /// progress: the caller removes or moves the file next.
    void discard(const QString& path);
    /// Waits until everything queued for @p path is written and the file closed.
    void flush(const QString& path);
    /// flush() without the wait: @p then runs once what is queued for @p path now is written
    /// and the file closed. False, nothing queued: no then(), the caller goes on right away.
    bool whenWritten(const QString& path, Done then);
    /// Bytes queued or being written for @p path.
    [[nodiscard]] std::uint64_t queuedBytes(const QString& path) const;

private:
    struct Job {
        QString path;
        std::uint64_t offset = 0;
        QByteArray data;
        Done done;
        bool barrier = false;   ///< no write: done() once the ones before it landed
    };

    void run();
    /// Writes @p job, lock not held; the error, empty: written.
    QString writeJob(const Job& job);
    [[nodiscard]] bool queued(const QString& path) const;   ///< lock held

    QObject* m_context;   ///< owns this writer (outlives the worker)
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;   ///< work came, or stop
    std::condition_variable m_idle;   ///< a write ended
    std::deque<Job> m_jobs;
    std::map<QString, std::uint64_t> m_bytes;   ///< queued + writing, by path
    std::optional<QString> m_writing;
    bool m_stop = false;
    // worker only: files with writes queued, closed once none are
    std::map<QString, std::unique_ptr<QFile>> m_files;
    std::thread m_thread;
};

} // namespace eMule
