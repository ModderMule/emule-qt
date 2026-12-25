/// @file Ed3kDriveReads.cpp
/// @brief Workers for ed3k's file reads, one per drive — implementation.

#include "Ed3kDriveReads.h"

#include <QFile>   // UploadDiskIOThread.h needs it complete
#include "transfer/UploadDiskIOThread.h"
#include "utils/ArgStr.h"
#include "utils/Log.h"

#include <QDir>

#include <algorithm>
#include <chrono>
#include <deque>
#include <utility>

namespace eMule::ed3k {

namespace {

qint64 nowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

QString driveName(const QString& drive)
{
    return drive.isEmpty() ? QStringLiteral("(unknown)") : drive;
}

/// QThreadPool priority of upload reads (the others: 0): a pile of file checks at the start
/// must not hold up every upload from the drive
constexpr int kUploadPriority = 1;

} // namespace

struct Ed3kDriveReads::Lane {
    struct Running {
        QString path;
        qint64 since = 0;
        bool stuckLogged = false;
    };

    struct Waiting {
        QString path;
        std::function<void()> job;
        std::function<bool()> wanted;
    };

    QString drive;
    std::deque<Waiting> waiting;   ///< main thread
    int active = 0;                ///< given to the pool; main thread
    std::atomic<int> pending{0};   ///< upload reads queued and running
    std::atomic<std::uint64_t> warnings{0};
    std::mutex mutex;              ///< below
    std::map<std::uint64_t, Running> running;
    std::uint64_t nextId = 0;
    qint64 lastSlowLog = 0;   ///< 0: none
    int slowNotLogged = 0;
    QThreadPool pool;         ///< last: its reads end before the rest goes

    void read(const QString& path, qint64 slowMs, const std::function<void(const QString&)>& before,
              const std::function<void()>& job);
    void noteTime(const Running& r, qint64 slowMs);
};

Ed3kDriveReads::Ed3kDriveReads()
    : m_slowMs(qint64(UploadDiskIOThread::kSlowReadMs))
    , m_stuckMs(qint64(UploadDiskIOThread::kStuckReadMs))
{
    m_stuckTimer.setInterval(1000);
    QObject::connect(&m_stuckTimer, &QTimer::timeout, &m_stuckTimer, [this] { logStuck(); });
}

Ed3kDriveReads::~Ed3kDriveReads() = default;

QString Ed3kDriveReads::driveOf(const QString& path) const
{
    return m_resolver ? m_resolver(path) : UploadDiskIOThread::driveOf(path);
}

QThreadPool& Ed3kDriveReads::pool(const QString& path)
{
    return laneOf(path).pool;
}

void Ed3kDriveReads::startUpload(const QString& path, std::function<void()> job, std::function<bool()> wanted)
{
    Lane& lane = laneOf(path);
    ++lane.pending;
    if (!m_stuckTimer.isActive())
        m_stuckTimer.start();
    lane.waiting.push_back(Lane::Waiting{path, std::move(job), std::move(wanted)});
    startWaiting(lane);
}

std::uint64_t Ed3kDriveReads::warnings() const
{
    std::uint64_t n = 0;
    for (const auto& [drive, lane] : m_lanes)
        n += lane->warnings.load();
    return n;
}

void Ed3kDriveReads::setWarnMs(qint64 slowMs, qint64 stuckMs)
{
    m_slowMs = slowMs;
    m_stuckMs = stuckMs;
    m_stuckTimer.setInterval(int(std::min<qint64>(1000, std::max<qint64>(10, stuckMs / 2))));
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void Ed3kDriveReads::Lane::read(const QString& path, qint64 slowMs, const std::function<void(const QString&)>& before,
                                const std::function<void()>& job)
{
    std::uint64_t id = 0;
    {
        std::lock_guard lock(mutex);
        id = nextId++;
        running.emplace(id, Running{path, nowMs()});
    }
    if (before)
        before(path);
    job();
    --pending;
    Running r;
    {
        std::lock_guard lock(mutex);
        auto node = running.extract(id);
        r = std::move(node.mapped());
    }
    noteTime(r, slowMs);
}

void Ed3kDriveReads::Lane::noteTime(const Running& r, qint64 slowMs)
{
    const qint64 now = nowMs();
    const qint64 ms = now - r.since;
    if (ms < slowMs)
        return;
    int more = 0;
    {
        std::lock_guard lock(mutex);
        // once a minute per drive, but always the end of one logged as stuck
        if (!r.stuckLogged && lastSlowLog != 0 && now - lastSlowLog < qint64(UploadDiskIOThread::kSlowReadLogGapMs)) {
            ++slowNotLogged;
            return;
        }
        lastSlowLog = now;
        more = std::exchange(slowNotLogged, 0);
    }
    ++warnings;
    logEd3kWarning(QStringLiteral("ed3k: slow disk read for an upload, %1 ms, %2 on drive %3, %4 reads waiting%5")
                       .arg(argStr(ms), argStr(QDir::toNativeSeparators(r.path)), argStr(driveName(drive)), argStr(pending.load()),
                            argStr(more == 0 ? QString()
                                             : QStringLiteral(" (%1 more slow reads on it since the last note)").arg(more))));
}

Ed3kDriveReads::Lane& Ed3kDriveReads::laneOf(const QString& path)
{
    const QString drive = driveOf(path);
    auto& lane = m_lanes[drive];
    if (!lane) {
        lane = std::make_unique<Lane>();
        lane->drive = drive;
        lane->pool.setMaxThreadCount(kThreadsPerDrive);
    }
    return *lane;
}

void Ed3kDriveReads::startWaiting(Lane& lane)
{
    while (lane.active < kThreadsPerDrive && !lane.waiting.empty()) {
        auto next = std::move(lane.waiting.front());
        lane.waiting.pop_front();
        if (next.wanted && !next.wanted()) {
            --lane.pending;
            continue;
        }
        ++lane.active;
        lane.pool.start([this, &lane, path = next.path, slow = m_slowMs, before = m_beforeRead, job = std::move(next.job)] {
            lane.read(path, slow, before, job);
            QMetaObject::invokeMethod(
                &m_context,
                [this, &lane] {
                    --lane.active;
                    startWaiting(lane);
                },
                Qt::QueuedConnection);
        }, kUploadPriority);
    }
}

void Ed3kDriveReads::logStuck()
{
    bool any = false;
    const qint64 now = nowMs();
    for (const auto& [drive, lane] : m_lanes) {
        any = any || lane->pending.load() > 0;
        std::vector<Lane::Running> stuck;
        {
            std::lock_guard lock(lane->mutex);
            for (auto& [id, r] : lane->running)
                if (!r.stuckLogged && now - r.since >= m_stuckMs) {
                    r.stuckLogged = true;
                    stuck.push_back(r);
                }
        }
        for (const auto& r : stuck) {
            ++lane->warnings;
            logEd3kWarning(QStringLiteral("ed3k: disk read for an upload waiting for %1 s on drive %2: %3. %4 more reads wait, "
                                          "other drives go on")
                               .arg(argStr((now - r.since) / 1000), argStr(driveName(drive)),
                                    argStr(QDir::toNativeSeparators(r.path)), argStr(lane->pending.load() - 1)));
        }
    }
    if (!any)
        m_stuckTimer.stop();
}

} // namespace eMule::ed3k
