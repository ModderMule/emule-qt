#include "pch.h"
/// @file BackgroundFileWriter.cpp
/// @brief Atomic file writes on worker threads, off the main thread.

#include "utils/BackgroundFileWriter.h"
#include "utils/Log.h"
#include "utils/SafeFile.h"
#include "utils/ArgStr.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>   // UploadDiskIOThread.h needs it complete
#include <QFileInfo>
#include <QSaveFile>

#include "transfer/UploadDiskIOThread.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <utility>
#include <vector>

namespace eMule {

namespace {
// between the tries of a failed write: a scanner's or indexer's handle is gone by then
constexpr std::array kRetryDelays{std::chrono::milliseconds(100), std::chrono::milliseconds(400),
                                  std::chrono::milliseconds(1500)};

/// Where the file name of @p path starts.
qsizetype nameAt(const QString& path)
{
    return std::max(path.lastIndexOf(u'/'), path.lastIndexOf(u'\\')) + 1;
}

/// NNN.part, NNN.part.met and the source lists beside them: NNN; empty: no part file's.
QStringView partNameOf(const QString& path)
{
    const qsizetype name = nameAt(path);
    const qsizetype part = path.indexOf(QLatin1String(".part"), name);
    return part < 0 ? QStringView() : QStringView(path).sliced(name, part - name);
}
} // namespace

BackgroundFileWriter::BackgroundFileWriter()
{
    Lane& config = m_lanes.emplace_back();
    config.thread = std::thread([this, &config] { run(config); });
}

BackgroundFileWriter::~BackgroundFileWriter()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    for (Lane& lane : m_lanes)
        lane.wake.notify_all();
    for (Lane& lane : m_lanes) {
        if (lane.thread.joinable())
            lane.thread.join();
    }
}

BackgroundFileWriter& BackgroundFileWriter::instance()
{
    static BackgroundFileWriter writer;
    // Written while the app object goes, not first by the destructor: that runs inside exit(),
    // where MSVC holds the atexit lock. A worker making its first function-local static there
    // (a log category) waits for the lock, exit() for the worker.
    [[maybe_unused]] static const bool flushedAtEnd = [] {
        qAddPostRoutine([] { writer.flush(); });
        return true;
    }();
    return writer;
}

void BackgroundFileWriter::write(const QString& path, QByteArray data, WriteFn fn)
{
    enqueue(path, Job{.data = std::move(data), .fn = std::move(fn)});
}

void BackgroundFileWriter::writeFirst(const QString& path, QByteArray data, WriteFn fn)
{
    enqueue(path, Job{.data = std::move(data), .fn = std::move(fn), .first = true});
}

void BackgroundFileWriter::writeProduced(const QString& path, ProduceFn produce, WriteFn fn)
{
    enqueue(path, Job{.produce = std::move(produce), .fn = std::move(fn)});
}

void BackgroundFileWriter::writeAfterOthers(const QString& path, QByteArray data, WriteFn fn)
{
    enqueue(path, Job{.data = std::move(data), .fn = std::move(fn), .afterOthers = true});
}

std::optional<QByteArray> BackgroundFileWriter::pending(const QString& path) const
{
    Job job;
    {
        std::lock_guard lock(m_mutex);
        if (const auto it = m_jobs.find(path); it != m_jobs.end())
            job = it->second;
        else if (const Lane& lane = laneOf(path); lane.writing && *lane.writing == path)
            job = lane.writingJob;
        else
            return std::nullopt;
    }
    if (job.removesPath)
        return std::nullopt;   // on its way out
    // made outside the lock: the worker goes on meanwhile
    return job.produce ? job.produce() : job.data;
}

void BackgroundFileWriter::discard(const QString& path)
{
    std::unique_lock lock(m_mutex);
    dropQueued(path);
    // the caller may save it itself next, with a new .bak
    const QString beside = path + u'.';
    Lane& lane = laneOf(path);
    lane.late.forgetIf([&beside](const QString& p) { return p.startsWith(beside); });
    // such a removal being tried right now: waited for, not tried again
    if (lane.writing && lane.writingJob.removesPath && lane.writing->startsWith(beside))
        lane.dropped = true;
    waitNotWriting(lock, [&](const QString& p) {
        return p == path || (p.startsWith(beside) && lane.writing == p && lane.writingJob.removesPath);
    });
}

void BackgroundFileWriter::removeLater(const QString& path, QStringList others)
{
    {
        std::lock_guard lock(m_mutex);
        for (const QString& other : std::as_const(others))
            dropQueued(other);
        dropQueued(path);
    }
    enqueue(path, Job{.removes = std::move(others), .removesPath = true});
}

void BackgroundFileWriter::discardUnder(const QString& dir)
{
    const QString prefix = QDir::cleanPath(dir) + u'/';
    const auto under = [&prefix](const QString& p) { return p.startsWith(prefix); };
    std::unique_lock lock(m_mutex);
    std::erase_if(m_jobs, [&under](const auto& j) { return under(j.first); });
    std::erase_if(m_failed, under);
    for (Lane& lane : m_lanes) {
        std::erase_if(lane.order, under);
        lane.late.forgetIf(under);
        if (lane.writing && under(*lane.writing)) {
            lane.dropped = true;
            lane.wake.notify_all();
        }
    }
    noteProgress();
    waitNotWriting(lock, under);
}

void BackgroundFileWriter::flush()
{
    std::unique_lock lock(m_mutex);
    hurryRemovals();
    m_idle.wait(lock, [this] { return allDone(); });
}

bool BackgroundFileWriter::flushFor(std::chrono::milliseconds limit)
{
    std::unique_lock lock(m_mutex);
    hurryRemovals();
    return m_idle.wait_for(lock, limit, [this] { return allDone(); });
}

QStringList BackgroundFileWriter::outstanding() const
{
    std::lock_guard lock(m_mutex);
    QStringList out;
    for (const Lane& lane : m_lanes)
        if (lane.writing)
            out << *lane.writing;
    for (const auto& [path, job] : m_jobs)
        if (!out.contains(path))
            out << path;
    return out;
}

void BackgroundFileWriter::flush(const QString& path)
{
    std::unique_lock lock(m_mutex);
    m_idle.wait(lock, [&] { return !m_jobs.contains(path) && !writingNow(path); });
}

void BackgroundFileWriter::flushUnder(const QString& dir)
{
    const QString prefix = QDir::cleanPath(dir) + u'/';
    const auto under = [&prefix](const QString& p) { return p.startsWith(prefix); };
    std::unique_lock lock(m_mutex);
    m_idle.wait(lock, [&] {
        return std::ranges::none_of(m_jobs, [&under](const auto& j) { return under(j.first); })
               && std::ranges::none_of(m_lanes, [&under](const Lane& l) { return l.writing && under(*l.writing); });
    });
}

BackgroundFileWriter::Queued BackgroundFileWriter::queuedUnder(const QString& dir) const
{
    const QString prefix = QDir::cleanPath(dir) + u'/';
    Queued out;
    const auto add = [&](const QString& path, const Job& job) {
        for (const QString& other : job.removes)
            if (other.startsWith(prefix))
                out.removals << other;
        if (path.startsWith(prefix))
            (job.removesPath ? out.removals : out.writes) << path;
    };
    std::lock_guard lock(m_mutex);
    for (const auto& [path, job] : m_jobs)
        add(path, job);
    for (const Lane& lane : m_lanes) {
        // queued again meanwhile: that job decides
        if (lane.writing && !m_jobs.contains(*lane.writing))
            add(*lane.writing, lane.writingJob);
        for (const QString& path : lane.late.paths())
            if (path.startsWith(prefix))
                out.removals << path;
    }
    return out;
}

bool BackgroundFileWriter::failed(const QString& path) const
{
    std::lock_guard lock(m_mutex);
    return m_failed.contains(path);
}

bool BackgroundFileWriter::saveFile(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    if (f.write(data) != data.size()) {
        f.cancelWriting();
        return false;
    }
    return f.commit();
}

bool BackgroundFileWriter::saveFileKeepBak(const QString& path, const QByteArray& data)
{
    keepBak(path);
    return saveFile(path, data);
}

BackgroundFileWriter::WriteFn BackgroundFileWriter::rotatingSave(bool sync)
{
    return [sync](const QString& path, const QByteArray& data) {
        const QString tmpPath = path + QStringLiteral(".tmp");
        try {
            QDir().mkpath(QFileInfo(path).absolutePath());
            SafeFile file;
            if (!file.open(tmpPath, QIODevice::WriteOnly | QIODevice::Truncate))
                return false;
            file.write(data.constData(), data.size());
            // an empty file is no backup: it must not rotate a good .bak away
            if (const QFileInfo before(path); before.exists() && before.size() == 0)
                QFile::remove(path);
            commitAndReplace(file, tmpPath, path, sync);
        } catch (const std::exception& e) {
            logDebug([&]() -> QString { return QStringLiteral("Cannot save %1: %2")
                         .arg(path, QString::fromUtf8(e.what())); });
            QFile::remove(tmpPath);
            return false;
        }
        return true;
    };
}

void BackgroundFileWriter::keepBak(const QString& path)
{
    // a copy, not a rename: the file stays in place should the save fail
    if (QFileInfo(path).size() <= 0)
        return;
    const QString bak = path + QStringLiteral(".bak");
    QFile::remove(bak);
    (void)QFile::copy(path, bak);
}

void BackgroundFileWriter::removeWithBak(const QString& path)
{
    removeLater(path, {path + QStringLiteral(".bak")});   // was: a wait for a write in progress
}

std::optional<QByteArray> BackgroundFileWriter::readFile(const QString& path)
{
    if (auto queued = instance().pending(path))
        return queued;
    auto& writer = instance();
    writer.flush(path);   // only a removal can still be out: the file goes first
    {
        std::lock_guard lock(writer.m_mutex);
        if (writer.laneOf(path).late.contains(path))
            return std::nullopt;   // removed, only still held by someone
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return std::nullopt;
    return f.readAll();
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

BackgroundFileWriter::Lane& BackgroundFileWriter::laneOf(const QString& path)
{
    return const_cast<Lane&>(std::as_const(*this).laneOf(path));
}

const BackgroundFileWriter::Lane& BackgroundFileWriter::laneOf(const QString& path) const
{
    const QStringView part = partNameOf(path);
    if (part.isNull())
        return m_lanes.front();
    const auto dir = m_driveOfDir.find(path.first(nameAt(path)));
    const auto first = m_firstLane.find(dir == m_driveOfDir.end() ? driveOf(path) : dir->second);
    if (first == m_firstLane.end())
        return m_lanes.front();   // nothing of it was ever queued
    return m_lanes[first->second + qHash(part) % kTempLanes];
}

BackgroundFileWriter::Lane& BackgroundFileWriter::laneToQueue(const QString& path)
{
    if (partNameOf(path).isNull())
        return m_lanes.front();
    // nothing left anywhere: folders may be on another drive by now
    if (m_jobs.empty() && std::ranges::none_of(m_lanes, [](const Lane& l) { return l.writing || !l.late.paths().isEmpty(); }))
        m_driveOfDir.clear();
    const auto [dir, isNew] = m_driveOfDir.try_emplace(path.first(nameAt(path)));
    if (isNew)
        dir->second = driveOf(path);
    if (m_firstLane.try_emplace(dir->second, m_lanes.size()).second) {
        for (std::size_t i = 0; i < kTempLanes; ++i)
            m_lanes.emplace_back();
    }
    return laneOf(path);
}

QString BackgroundFileWriter::driveOf(const QString& path) const
{
    return m_resolver ? m_resolver(path) : UploadDiskIOThread::driveOf(path);   // mount table in memory
}

bool BackgroundFileWriter::writingNow(const QString& path) const
{
    return std::ranges::any_of(m_lanes, [&path](const Lane& l) { return l.writing == path; });
}

void BackgroundFileWriter::dropQueued(const QString& path)
{
    Lane& lane = laneOf(path);
    if (m_jobs.erase(path) > 0)
        std::erase(lane.order, path);
    m_failed.erase(path);
    lane.late.forget(path);
    if (lane.writing && *lane.writing == path) {
        lane.dropped = true;   // a retry waiting ends now
        lane.wake.notify_all();
    }
    noteProgress();   // a flush may wait for what was dropped
}

void BackgroundFileWriter::run(Lane& lane)
{
    std::unique_lock lock(m_mutex);
    for (;;) {
        const auto ready = [&] { return m_stop || !lane.order.empty() || lane.late.anyDue(); };
        if (const auto due = lane.late.nextDue())
            lane.wake.wait_until(lock, *due, ready);
        else
            lane.wake.wait(lock, ready);
        if (lane.order.empty()) {
            if (m_stop)
                return;   // all written
            retryRemoval(lock, lane);
            continue;
        }
        if (mustWait(lane)) {
            lane.heldBack = true;   // noteProgress() wakes it
            lane.wake.wait(lock, [&] { return !mustWait(lane); });
            lane.heldBack = false;
            continue;
        }
        const QString path = lane.order.front();
        lane.order.pop_front();
        auto node = m_jobs.extract(path);
        if (node.empty())
            continue;
        Job job = std::move(node.mapped());
        lane.writing = path;
        lane.writingJob = job;
        lane.dropped = false;
        bool ok = true;
        if (QStringList removes = job.removes; job.removesPath || !removes.isEmpty()) {
            if (job.removesPath)
                removes.append(path);
            std::vector<LateRemovals::Item> held;
            lock.unlock();
            // was: one try, a warning (Windows: a .part being read stayed for good)
            for (const QString& file : std::as_const(removes)) {
                if (auto item = LateRemovals::remove(file))
                    held.push_back(std::move(*item));
            }
            lock.lock();
            // written again now or next: those files stay
            if (job.removesPath && !lane.dropped && !m_jobs.contains(path)) {
                for (auto& item : held)
                    lane.late.add(std::move(item));
            }
        }
        if (!job.removesPath)
            ok = writeWithRetries(lock, lane, path, job);
        if (job.fn) {
            // what it holds may take a while to go (a lock file): not under the mutex, and before
            // a flush() goes on
            WriteFn done = std::exchange(lane.writingJob.fn, {});
            lock.unlock();
            job.fn = {};
            done = {};
            lock.lock();
        }
        // newer data queued meanwhile: that write decides
        if (ok || lane.dropped || m_jobs.contains(path))
            m_failed.erase(path);
        else
            m_failed.insert(path);
        lane.writing.reset();
        lane.writingJob = {};
        lane.dropped = false;
        noteProgress();
    }
}

void BackgroundFileWriter::retryRemoval(std::unique_lock<std::mutex>& lock, Lane& lane)
{
    auto item = lane.late.takeDue();
    if (!item)
        return;
    const QString path = item->path;
    lane.writing = path;   // a discard or flush waits for it
    lane.writingJob = Job{.removesPath = true};
    lane.dropped = false;
    lock.unlock();
    item = LateRemovals::retry(std::move(*item));
    lock.lock();
    if (item && !lane.dropped && !m_jobs.contains(path))
        lane.late.add(std::move(*item));
    lane.writing.reset();
    lane.writingJob = {};
    lane.dropped = false;
    noteProgress();
}

bool BackgroundFileWriter::writeWithRetries(std::unique_lock<std::mutex>& lock, Lane& lane, const QString& path,
                                            const Job& job)
{
    lock.unlock();
    const QByteArray data = job.produce ? job.produce() : job.data;
    const WriteFn fn = job.fn ? job.fn : WriteFn(&BackgroundFileWriter::saveFile);
    bool ok = fn(path, data);
    // folder gone (deleted, drive away): no lock to wait out, the tries only hold up the lane
    const bool folderGone = !ok && !QFileInfo::exists(QFileInfo(path).absolutePath());
    lock.lock();
    if (folderGone) {
        logDebug([&]() -> QString { return QStringLiteral("Cannot write %1: folder gone").arg(argStr(path)); });
        return false;
    }
    for (const auto delay : kRetryDelays) {
        if (ok)
            return true;
        // a discard or newer data ends the tries; a stop does not (the last data still lands)
        if (lane.wake.wait_for(lock, delay, [&] { return lane.dropped || m_jobs.contains(path); }))
            return false;
        lock.unlock();
        ok = fn(path, data);
        lock.lock();
    }
    if (!ok && !lane.dropped && !m_jobs.contains(path))
        logWarning(QStringLiteral("Cannot write %1 (%2 tries)").arg(argStr(path), argStr(kRetryDelays.size() + 1)));
    return ok;
}

void BackgroundFileWriter::enqueue(const QString& path, Job job)
{
    {
        std::lock_guard lock(m_mutex);
        Lane& lane = laneToQueue(path);
        if (!job.removesPath) {
            // a new file now, and what its save puts beside it (.bak, .tmp)
            const QString beside = path + u'.';
            lane.late.forgetIf([&](const QString& p) { return p == path || p.startsWith(beside); });
            // one being tried right now: not tried again
            if (lane.writing && lane.writingJob.removesPath && lane.writing->startsWith(beside))
                lane.dropped = true;
        }
        if (const auto it = m_jobs.find(path); it != m_jobs.end()) {
            // what a removal queued before takes along still goes
            for (const QString& other : std::as_const(it->second.removes))
                if (!job.removes.contains(other))
                    job.removes.append(other);
            // one that takes files away waits for older writes: in front of them it never ended
            job.first = job.first && job.removes.isEmpty();
            const bool was = it->second.first;
            const bool first = job.first;
            job.seq = was && !first ? ++m_seq : it->second.seq;   // else it keeps its place
            it->second = std::move(job);
            if (was != first) {
                std::erase(lane.order, path);
                if (first)
                    queueFirst(lane, path);
                else
                    lane.order.push_back(path);
            }
        } else {
            job.seq = ++m_seq;
            const bool first = job.first;
            m_jobs.emplace(path, std::move(job));
            if (first)
                queueFirst(lane, path);
            else
                lane.order.push_back(path);
        }
        m_failed.erase(path);
        if (!lane.thread.joinable())
            lane.thread = std::thread([this, &lane] { run(lane); });
        lane.wake.notify_all();   // the worker: idle, or a retry of this path that can end
    }
}

void BackgroundFileWriter::queueFirst(Lane& lane, const QString& path)
{
    const auto at = std::ranges::find_if(lane.order, [&](const QString& p) {
        const auto j = m_jobs.find(p);
        return p != path && (j == m_jobs.end() || !j->second.first);
    });
    lane.order.insert(at, path);
}

void BackgroundFileWriter::waitNotWriting(std::unique_lock<std::mutex>& lock,
                                          const std::function<bool(const QString&)>& match)
{
    m_idle.wait(lock, [&] {
        return std::ranges::none_of(m_lanes, [&](const Lane& l) { return l.writing && match(*l.writing); });
    });
}

bool BackgroundFileWriter::mustWait(const Lane& lane) const
{
    if (&lane == &m_lanes.front() || lane.order.empty())
        return false;
    const auto it = m_jobs.find(lane.order.front());
    if (it == m_jobs.end())
        return false;
    const Job& job = it->second;
    if (!job.removesPath && !job.afterOthers && job.removes.isEmpty())
        return false;
    // the oldest job never waits: no lanes waiting for each other
    const auto before = [&job](const Job& other) { return !other.removesPath && other.seq < job.seq; };
    for (std::size_t i = 1; i < m_lanes.size(); ++i)
        if (m_lanes[i].writing && before(m_lanes[i].writingJob))
            return true;
    return std::ranges::any_of(m_jobs, [&](const auto& j) {
        return before(j.second) && &laneOf(j.first) != &m_lanes.front();
    });
}

bool BackgroundFileWriter::allDone() const
{
    return m_jobs.empty() && std::ranges::none_of(m_lanes, [](const Lane& l) { return l.writing || l.late.anyDue(); });
}

void BackgroundFileWriter::hurryRemovals()
{
    for (Lane& lane : m_lanes) {
        lane.late.hurry();
        lane.wake.notify_all();
    }
}

void BackgroundFileWriter::noteProgress()
{
    m_idle.notify_all();
    for (Lane& lane : m_lanes)
        if (lane.heldBack)
            lane.wake.notify_all();
}

} // namespace eMule
