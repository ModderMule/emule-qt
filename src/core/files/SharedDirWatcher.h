#pragma once

/// @file SharedDirWatcher.h
/// @brief Tells the shared file list which shared directories changed on disk.
///
/// Watches the roots non-recursively — the share model is one directory, no
/// subdirectories (new ones below a recursive folder become roots, SharedDirSet.h). Events are held until a directory has been quiet for a moment,
/// so a burst (a copy of many files) becomes one rescan. Roots the OS would not
/// watch, and roots on a network share (where a watch is accepted but tells
/// nothing reliable), are polled: the worker lists them and only a listing that
/// differs from the last one is reported, handed over with the report so the
/// rescan need not read the share again (#84: a NAS froze the core every poll).
/// A poll still waiting on a slow share skips the round.
///
/// Local roots are also checked for being there: on macOS a volume that is
/// unmounted and mounted again sends no event and keeps its watch, so a root
/// that went or came back is reported by that check (files rejoin from known.met).
///
/// No change is lost while a watch is set up: a root is compared with what it was
/// before, once the OS watches it. Every platform reports what comes after that
/// (inotify and Windows at once; macOS from an event number taken before).
///
/// On Windows WinDirWatcher holds the watches: QFileSystemWatcher locked shared folders
/// against renaming. On macOS MacDirWatcher does: it kept the name of every file in RAM.
///
/// The OS calls run on a worker thread: on macOS starting a watch
/// waits for fseventsd, which took 19-38 s at startup and froze the core. A root
/// counts as neither watched nor polled until the worker answers.

#include <QDateTime>
#include <QFileInfo>
#include <QHash>
#include <QList>
#include <QObject>
#include <QStringList>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>

class QFileSystemWatcher;
class QThread;

namespace eMule {

class MacDirWatcher;
class WinDirWatcher;

/// One file of a polled directory, its stat taken on the worker.
struct ListedFile {
    QFileInfo info;
    QString sharedDirectory;   // set when info is a shell link's target
};
using DirListing = QList<ListedFile>;

/// Owns the OS watches; lives on SharedDirWatcher's worker thread.
class SharedDirWatchWorker : public QObject {
    Q_OBJECT

public:
    explicit SharedDirWatchWorker(QObject* parent = nullptr);
    ~SharedDirWatchWorker() override;

    struct Request {
        QString dir;
        quint64 id = 0;
    };

    // Worker thread only.
    /// One addPaths() for the lot: Qt restarts the macOS stream once per call.
    void watch(const QList<Request>& requests, bool checkRemote);
    void unwatch(const QString& dir);
    /// Re-adds a directory that lost its watch (deleted and made again).
    void rewatchIfLost(const QString& dir, quint64 request);
    /// Lists a polled directory and fingerprints it; 0 = missing.
    void probe(const QString& dir, quint64 request);
    /// Whether each directory exists; one presenceChecked() per directory.
    void checkPresence(const QStringList& dirs);

    std::function<bool(const QString&)> isRemote;
    std::function<void(const QString&)> beforeAdd;
    std::function<void(const QString&)> beforeProbe;
    std::function<DirListing(const QString&)> lister;
    std::function<bool(const QString&)> exists;

signals:
    /// @p missing: not there just before the watch was tried (first requests only).
    void watched(const QString& dir, bool ok, bool remote, bool missing, quint64 request);
    void rewatched(const QString& dir, bool ok, bool missing, quint64 request);
    void probed(const QString& dir, quint64 fingerprint, const eMule::DirListing& listing,
                quint64 request);
    void directoryChanged(const QString& dir);
    void presenceChecked(const QString& dir, bool exists);

private:
    [[nodiscard]] bool isThere(const QString& dir) const;
    /// Plain files, stat cached; used when no lister is set.
    [[nodiscard]] static DirListing listFiles(const QString& dir);

    [[nodiscard]] bool isWatched(const QString& dir);
    /// Returns those that failed
    [[nodiscard]] QStringList addWatches(QStringList dirs);
    QFileSystemWatcher* watcher();   // created on first use, on the worker thread

    QFileSystemWatcher* m_watcher = nullptr;   // Windows: removable drives only; macOS: unused
#ifdef Q_OS_WIN
    std::unique_ptr<WinDirWatcher> m_winWatcher;
#elif defined(Q_OS_MACOS)
    std::unique_ptr<MacDirWatcher> m_macWatcher;
#endif
};

class SharedDirWatcher : public QObject {
    Q_OBJECT

public:
    explicit SharedDirWatcher(QObject* parent = nullptr);
    ~SharedDirWatcher() override;

    /// Replace the watched set. Unchanged roots keep their watch. Returns at once;
    /// new roots are watched once the worker answers.
    void setRoots(const QStringList& dirs);
    [[nodiscard]] QStringList roots() const { return m_roots.keys(); }
    /// Roots the OS refused to watch, or on a network share; these are polled.
    [[nodiscard]] QStringList polledRoots() const;
    /// True while the worker has not answered for some root yet.
    [[nodiscard]] bool watchesPending() const;

    /// Test seam: whether a directory counts as being on a network share.
    /// Called on the worker thread.
    void setRemoteCheck(std::function<bool(const QString&)> check);
    /// Test seam: runs on the worker thread before each addPath(), e.g. to stall.
    void setBeforeAddHook(std::function<void(const QString&)> hook);
    /// Test seam: runs on the worker thread before each poll listing, e.g. to stall.
    void setBeforeProbeHook(std::function<void(const QString&)> hook);
    /// How a polled directory is listed; runs on the worker thread.
    void setLister(std::function<DirListing(const QString&)> lister);
    /// Test seam: whether a root is there, for the presence check. Worker thread.
    void setPresenceCheck(std::function<bool(const QString&)> check);
    /// Presence check period for local roots; 0 or less: off.
    static constexpr int kDefaultPresenceMs = 60 * 1000;
    void setPresenceInterval(int presenceMs);
    /// Are the local roots there? Asked on the worker (also by the timer).
    void checkPresence();
    /// Poll period; 0 or less: polled roots are never looked at again.
    void setPollInterval(int pollMs);
    [[nodiscard]] int pollInterval() const { return m_pollMs; }
    /// True for a directory on a network filesystem.
    [[nodiscard]] static bool isOnNetworkShare(const QString& dir);

    /// Quiet time before a changed directory is reported, the longest a busy one is
    /// held back, and the poll period. Tests shorten them.
    static constexpr int kDefaultPollMs = 5 * 60 * 1000;
    void setTimings(int settleMs, int maxHoldMs, int pollMs);

    /// Above this many directories waiting at once, report one overflow instead.
    static constexpr int kMaxPending = 64;
    /// A watch that took longer than this may have missed changes: report the root once.
    static constexpr int kSlowWatchMs = 1000;

signals:
    /// What the worker found in a changed directory, just before its report. Left out
    /// when the directory changed again since: the owner reads it then.
    void directoryListed(const QString& dir, const eMule::DirListing& listing);
    void directoryChanged(const QString& dir);
    /// Everything that settled in one go; emitted with directoryChanged().
    void directoriesChanged(const QStringList& dirs);
    /// Too much changed at once: rescan everything.
    void overflow();

private:
    struct Root {
        bool watched = false;
        bool remote = false;      // network share: polled even when watched
        bool pending = false;     // worker has not answered yet
        bool catchUp = false;     // report once if the answer came late
        quint64 request = 0;
        qint64 askedMs = 0;
        bool probing = false;     // a poll listing is out on the worker
        bool listed = false;      // fingerprint holds a first listing
        quint64 probeRequest = 0;
        quint64 fingerprint = 0;  // 0: missing
        int present = -1;         // presence check: -1 not checked yet, 0 gone, 1 there
        bool checking = false;    // a presence check is out on the worker
    };
    struct Pending {
        qint64 firstMs = 0;
        qint64 lastMs = 0;
        std::optional<DirListing> listing;   // handed over unless a later event outdates it
    };

    /// False when the event overflowed (overflow() was emitted); m_roots may be new then.
    bool onDirectoryEvent(const QString& dir, std::optional<DirListing> listing = std::nullopt);
    void flush();
    void poll();
    /// Marks the root pending and queues it; sendWatches() hands the batch over.
    void requestWatch(const QString& dir, Root& root, bool catchUp);
    void sendWatches(bool checkRemote);
    void onWatched(const QString& dir, bool ok, bool remote, bool missing, quint64 request);
    void onRewatched(const QString& dir, bool ok, bool missing, quint64 request);
    void sendProbe(const QString& dir, Root& root);
    void onProbed(const QString& dir, quint64 fingerprint, const DirListing& listing,
                  quint64 request);
    void updatePollTimer();
    void onPresenceChecked(const QString& dir, bool exists);
    [[nodiscard]] static bool isPolled(const Root& r) { return !r.pending && (!r.watched || r.remote); }

    QThread* m_thread = nullptr;
    SharedDirWatchWorker* m_worker = nullptr;
    QHash<QString, Root> m_roots;
    QHash<QString, Pending> m_pending;
    QTimer m_flushTimer;
    QTimer m_pollTimer;
    QTimer m_presenceTimer;
    int m_settleMs = 2000;
    int m_maxHoldMs = 10000;
    int m_pollMs = kDefaultPollMs;
    int m_presenceMs = kDefaultPresenceMs;
    quint64 m_nextRequest = 1;
    QList<SharedDirWatchWorker::Request> m_toWatch;
};

} // namespace eMule

Q_DECLARE_METATYPE(eMule::DirListing)
