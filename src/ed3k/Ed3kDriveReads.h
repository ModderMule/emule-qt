#pragma once

/// @file Ed3kDriveReads.h
/// @brief Workers for ed3k's file reads, one per drive.
///
/// One pool for all drives let two reads hung on one disk stall every upload. Same split
/// as eD2K's UploadDiskIOThread: the drive is told from the mount table, never by touching
/// the file.

#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace eMule::ed3k {

class Ed3kDriveReads {
public:
    Ed3kDriveReads();
    /// Waits for the reads running.
    ~Ed3kDriveReads();

    Ed3kDriveReads(const Ed3kDriveReads&) = delete;
    Ed3kDriveReads& operator=(const Ed3kDriveReads&) = delete;

    static constexpr int kThreadsPerDrive = 1;   // was: 2; one reader per drive, as eD2K's uploads

    /// The drive @p path is on; empty: unknown (those share one pool).
    [[nodiscard]] QString driveOf(const QString& path) const;
    /// The workers of the drive of @p path.
    [[nodiscard]] QThreadPool& pool(const QString& path);
    /// Runs @p job, an upload's read of @p path, on them, before other reads queued there: slow
    /// and stuck ones are logged.
    /// Not run when @p wanted (this thread, as its turn comes) says no: the stream has closed.
    void startUpload(const QString& path, std::function<void()> job, std::function<bool()> wanted = {});

    /// Drives read from so far (tests).
    [[nodiscard]] std::size_t driveCount() const { return m_lanes.size(); }
    /// Slow and stuck reads logged so far (tests).
    [[nodiscard]] std::uint64_t warnings() const;
    /// Tests: the drive per path, @p hook on the worker before each upload read, thresholds.
    void setDriveResolver(std::function<QString(const QString&)> resolver) { m_resolver = std::move(resolver); }
    void setBeforeReadHook(std::function<void(const QString&)> hook) { m_beforeRead = std::move(hook); }
    void setWarnMs(qint64 slowMs, qint64 stuckMs);

private:
    struct Lane;

    [[nodiscard]] Lane& laneOf(const QString& path);
    void startWaiting(Lane& lane);
    void logStuck();

    QObject m_context;   ///< of the workers' calls; outlives the lanes
    std::map<QString, std::unique_ptr<Lane>> m_lanes;
    std::function<QString(const QString&)> m_resolver;
    std::function<void(const QString&)> m_beforeRead;
    qint64 m_slowMs;
    qint64 m_stuckMs;
    QTimer m_stuckTimer;   ///< while upload reads run
};

} // namespace eMule::ed3k
