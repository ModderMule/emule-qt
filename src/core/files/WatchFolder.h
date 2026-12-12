#pragma once

/// @file WatchFolder.h
/// @brief A folder files dropped into are picked up from: .nzb (Usenet), .torrent (BitTorrent).
///
/// Not obvious, each the subject of a test (tst_UsenetWatchFolder):
///
///   - **A file still being written has not arrived yet.** The watcher fires when a file is
///     created, before the writer is done. Without a settle check it is read half, declared
///     invalid and filed into `_failed/`. So a candidate is read only once its size and mtime
///     held still for kSettleMs.
///   - **The watcher alone is not enough.** FSEvents coalesces, and nothing fires for files
///     there when the daemon started: a periodic rescan and a scan at start.
///   - **Adding the watch can hang** (macOS waits for fseventsd, 19-38 s seen): SharedDirWatcher
///     adds it off-thread.
///   - **A duplicate is a success**: `_processed/`, else every scan re-reads it.
///
/// Consumed files are moved, never deleted.

#include <QDateTime>
#include <QFileInfoList>
#include <QHash>
#include <QObject>
#include <QString>

class QTimer;

namespace eMule {

class SharedDirWatcher;

class WatchFolder : public QObject {
    Q_OBJECT

public:
    /// What became of a file handed to take()
    enum class Take {
        Done,       ///< added, or already there: to _processed
        Rejected,   ///< never usable: to _failed
        Retry,      ///< transient: tried again, _failed after kMaxAttempts
        Later,      ///< not readable yet (locked): left, no attempt counted
    };

    explicit WatchFolder(QObject* parent = nullptr);
    ~WatchFolder() override;

    /// Re-read wantedDir() and start or stop accordingly. At startup and on every settings save.
    void applyPreferences();
    /// Scan now, listing here. The timer and the watcher do the same with the listing on the
    /// pool (scanLater), so a test never waits.
    void scan();

    [[nodiscard]] QString directory() const { return m_dir; }

    /// Where a consumed file goes. Subfolders of the watch folder, never scanned.
    static constexpr auto kProcessedDir = "_processed";
    static constexpr auto kFailedDir = "_failed";
    /// How long a file's size and mtime must hold still before it is read.
    static constexpr int kSettleMs = 2000;
    /// Rescan period: covers a coalesced event and files from while the daemon was down.
    static constexpr int kRescanMs = 30 * 1000;
    /// Attempts before a file that will not add is filed as failed.
    static constexpr int kMaxAttempts = 3;

protected:
    /// The folder the preferences name, sanitised; empty = off.
    [[nodiscard]] virtual QString wantedDir() const = 0;
    /// Name filter, e.g. "*.nzb".
    [[nodiscard]] virtual QString pattern() const = 0;
    /// The consumer can take files now; else scan() waits.
    [[nodiscard]] virtual bool ready() const { return true; }
    /// Read and add @p path. @p error: why, for the log.
    virtual Take take(const QString& path, QString& error) = 0;
    /// The module's log channel.
    virtual void log(const QString& line, bool warning) const = 0;

private:
    /// What a candidate looked like last time we saw it.
    struct Sighting {
        qint64 size = 0;
        QDateTime modified;
        QDateTime firstSeen;
        int attempts = 0;
    };

    /// A listing taken at @p now: settle, then consume.
    void sift(const QFileInfoList& entries, const QDateTime& now);
    void scanLater();
    void consume(const QString& path);
    void fileTo(const QString& path, const char* subdir);
    void stopWatching();

    QString m_dir;
    SharedDirWatcher* m_watcher = nullptr;
    QTimer* m_rescan = nullptr;
    /// Keyed by absolute path.
    QHash<QString, Sighting> m_seen;
    bool m_listing = false;      ///< a listing is on the pool
    bool m_listAgain = false;    ///< asked for meanwhile
};

} // namespace eMule
