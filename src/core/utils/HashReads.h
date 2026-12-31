#pragma once

/// @file HashReads.h
/// @brief Hashing at shutdown: a read of a slow disk is left behind, the next start hashes again.
///
/// A worker marks its hashing with Scope and a save inside it with Saving. leave() waits for the
/// worker as usual; while the core stops only for a moment, unless it is saving. A worker left
/// behind never gets to a write: it halts at its next Saving or at the end of its Scope. The
/// process must then end with _Exit (DaemonApp::leftThreads).

#include <QDeadlineTimer>
#include <QString>

#include <functional>

QT_BEGIN_NAMESPACE
class QThread;
class QThreadPool;
QT_END_NAMESPACE

namespace eMule {

class HashReads {
public:
    /// How long a stopping core waits for a read to end by itself.
    static constexpr int kLeaveMs = 500;

    /// The calling thread only hashes from here on: it may be left behind.
    class Scope {
    public:
        Scope();
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    };

    /// A write within a Scope: waited for. No effect outside one.
    class Saving {
    public:
        Saving();
        ~Saving();
        Saving(const Saving&) = delete;
        Saving& operator=(const Saving&) = delete;
    };

    /// Waits for @p thread, told to stop already. false: left in a read (only while the core
    /// stops, after @p grace): it and what it uses must never be deleted.
    [[nodiscard]] static bool leave(QThread* thread, QDeadlineTimer grace = QDeadlineTimer(kLeaveMs));

    /// For jobs that only read and hash, and whose result a stop drops. Never for a write:
    /// those go to the global pool, the exit waits for it. Only files the next start writes
    /// anew from the beginning may be written here (hoster upload volumes).
    [[nodiscard]] static QThreadPool* pool();
    /// What a whole-file read is for: each has its own thread on a drive.
    enum class Use {
        Share,    ///< files to share: may queue for hours
        Check,    ///< a finished download, checked before it is delivered
        Resume,   ///< a download waits for it to go on
        Upgrade,  ///< old shared files, brought up to date (SharedFileUpgrade): pauses a lot
    };
    /// Such a pool of one thread for the drive @p path is on (the mount table, the drive is not
    /// asked): one read at a time there, and a stuck mount holds up no other drive.
    [[nodiscard]] static QThreadPool* drivePool(const QString& path, Use use);
    /// Tests: the drive per path; empty: the real one.
    static void setDriveResolver(std::function<QString(const QString&)> resolver);
    /// Another such pool with @p threads threads.
    [[nodiscard]] static QThreadPool* makePool(int threads);
    /// Waits for the jobs of @p pool; while the core stops: queued ones are dropped, running ones
    /// left behind after @p grace (false).
    static bool leavePool(QThreadPool* pool, QDeadlineTimer grace = QDeadlineTimer(kLeaveMs));
    /// leavePool() for every pool made here.
    static bool leavePools();

    /// Whether anything was left behind.
    [[nodiscard]] static bool left();

private:
    /// Ends the calling thread's work for good if it was left behind.
    static void haltIfLeft();
};

} // namespace eMule
