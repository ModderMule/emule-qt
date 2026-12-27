#include "pch.h"
/// @file DiskLoadLimiter.cpp
/// @brief Keeps a hashing read loop from saturating the disk.

#include "utils/DiskLoadLimiter.h"
#include "prefs/Preferences.h"
#include "utils/PathUtils.h"
#include "utils/ShutdownFlag.h"
#include "utils/DriveTable.h"
#include "utils/FolderMounts.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QThread>

#include <algorithm>
#include <map>
#include <mutex>

#if defined(Q_OS_LINUX)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(Q_OS_MACOS)
#include <sys/resource.h>
#endif

namespace eMule {

namespace {

qint64 monotonicNs()
{
    static const QElapsedTimer timer = [] {
        QElapsedTimer t;
        t.start();
        return t;
    }();
    return timer.nsecsElapsed();
}

} // namespace

struct DiskLoadLimiter::Ledger {
    std::mutex mutex;
    qint64 freeAtNs = 0;   ///< the volume's share is used up to here

    /// @p busyNs of reading just ended at @p nowNs: the idle time to wait for.
    qint64 reserve(qint64 nowNs, qint64 busyNs, int percent)
    {
        const qint64 p = std::max(percent, 1);
        const qint64 span = busyNs * 100 / p;
        std::lock_guard lock(mutex);
        const qint64 start = std::max(freeAtNs, nowNs - busyNs);
        // never further ahead than one pause: a stop request is not kept waiting
        freeAtNs = std::min(start + span, nowNs + kMaxPauseNs);
        return std::max<qint64>(0, freeAtNs - nowNs);
    }
};

DiskLoadLimiter::DiskLoadLimiter()
    : DiskLoadLimiter(Hooks{})
{
}

DiskLoadLimiter::DiskLoadLimiter(Hooks hooks)
    : m_hooks(std::move(hooks))
{
    if (!m_hooks.nowNs)
        m_hooks.nowNs = &monotonicNs;
    if (!m_hooks.sleepMs)
        m_hooks.sleepMs = [](qint64 ms) { QThread::msleep(static_cast<unsigned long>(ms)); };
    if (!m_hooks.percent)
        m_hooks.percent = [] { return thePrefs.hashingDiskLoad(); };

    // The main thread never sleeps for this: it would stall the whole core.
    const QCoreApplication* app = QCoreApplication::instance();
    m_active = m_hooks.allowMainThread || !app || QThread::currentThread() != app->thread();
}

DiskLoadLimiter& DiskLoadLimiter::thisThread()
{
    thread_local DiskLoadLimiter limiter;
    return limiter;
}

void DiskLoadLimiter::lowerThisThread()
{
    const QCoreApplication* app = QCoreApplication::instance();
    if (app && QThread::currentThread() == app->thread())
        return;
#if defined(Q_OS_LINUX)
    // Qt priorities do nothing under SCHED_OTHER: nice and I/O class are per thread here
    const auto tid = static_cast<id_t>(::syscall(SYS_gettid));
    (void)::setpriority(PRIO_PROCESS, tid, 10);
#ifdef SYS_ioprio_set
    constexpr int kWhoProcess = 1;          // IOPRIO_WHO_PROCESS
    constexpr int kBestEffortLowest = (2 << 13) | 7;   // IOPRIO_CLASS_BE, level 7
    (void)::syscall(SYS_ioprio_set, kWhoProcess, static_cast<int>(tid), kBestEffortLowest);
#endif
#else
    QThread::currentThread()->setPriority(QThread::LowPriority);
#if defined(Q_OS_MACOS)
    (void)::setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_UTILITY);
#endif
#endif
}

void DiskLoadLimiter::setFile(const QString& path)
{
    if (m_active)
        setVolume(volumeKey(path));
}

void DiskLoadLimiter::setVolume(const QString& key)
{
    if (key == m_volume && (m_ledger || key.isEmpty()))
        return;
    m_volume = key;
    m_ledger = key.isEmpty() ? nullptr : ledgerFor(key);
}

void DiskLoadLimiter::beginRead()
{
    if (m_active)
        m_readStartNs = m_hooks.nowNs();
}

void DiskLoadLimiter::endRead()
{
    if (!m_active)
        return;
    m_busyNs += std::max<qint64>(0, m_hooks.nowNs() - m_readStartNs);
    if (m_busyNs < kMinBusyNs)
        return;

    const int percent = m_hooks.percent();
    const qint64 busy = m_busyNs;
    m_busyNs = 0;
    if (percent >= 100 || shuttingDown())   // no pause before the worker sees the stop
        return;
    // shared: what other threads read from the same volume is waited for too
    const qint64 pause = m_ledger ? m_ledger->reserve(m_hooks.nowNs(), busy, percent) : pauseNs(busy, percent);
    if (pause >= 1'000'000)
        m_hooks.sleepMs(pause / 1'000'000);
}

qint64 DiskLoadLimiter::pauseNs(qint64 busyNs, int percent)
{
    if (busyNs <= 0 || percent >= 100)
        return 0;
    const qint64 p = std::max(percent, 1);
    return std::min(busyNs * (100 - p) / p, kMaxPauseNs);
}

QString DiskLoadLimiter::volumeKey(const QString& path)
{
    // the drive the upload and write lanes go by: partitions, shares of one NAS are one
    QString real = path;
#ifndef Q_OS_WIN
    // a folder of the root disk may be a symlink to another; a mounted volume is not asked
    if (!folderMountOf(path) && !onSlowVolume(path)) {
        if (const QString target = QFileInfo(path).canonicalFilePath(); !target.isEmpty())
            real = target;
    }
#endif
    if (const QString drive = driveOfPath(real); !drive.isEmpty())
        return drive;
    return cachedVolumeRoot(path).toLower();
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

std::shared_ptr<DiskLoadLimiter::Ledger> DiskLoadLimiter::ledgerFor(const QString& key)
{
    static std::mutex mutex;
    static std::map<QString, std::shared_ptr<Ledger>> ledgers;   // a few volumes: kept
    std::lock_guard lock(mutex);
    auto& ledger = ledgers[key];
    if (!ledger)
        ledger = std::make_shared<Ledger>();
    return ledger;
}

} // namespace eMule
