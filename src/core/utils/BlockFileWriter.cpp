#include "pch.h"
/// @file BlockFileWriter.cpp
/// @brief Block writes into part files on one worker thread per drive, off the main thread.

#include "utils/BlockFileWriter.h"
#include "utils/ShutdownFlag.h"

#include <QDir>
#include <QFile>   // UploadDiskIOThread.h needs it complete
#include <QFileInfo>
#include <QMetaObject>

#include "transfer/UploadDiskIOThread.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace eMule {

namespace {
struct Retired {
    std::mutex mutex;
    std::vector<std::unique_ptr<BlockFileWriter>> writers;
};
Retired& retired()
{
    static Retired r;
    return r;
}
} // namespace

BlockFileWriter::BlockFileWriter(QObject* context)
    : m_context(context)
{
}

BlockFileWriter::~BlockFileWriter()
{
    endSoon();
    for (const auto& lane : m_lanes)
        if (lane->thread.joinable())
            lane->thread.join();
}

void BlockFileWriter::write(const QString& path, std::uint64_t offset, QByteArray data, Done done, bool makeFolder)
{
    enqueue(Job{.path = path, .offset = offset, .data = std::move(data), .done = std::move(done), .makeFolder = makeFolder});
}

void BlockFileWriter::discard(const QString& path)
{
    std::unique_lock lock(m_mutex);
    Lane* const lane = laneIn(path);
    if (!lane) {
        m_bytes.erase(path);
        return;
    }
    dropWrites(*lane, path);
    // kept open for the writes just dropped: closed first (Windows renames an open file not)
    if (lane->open.contains(path) && lane->writing != path) {
        lane->jobs.push_front(Job{.path = path, .kind = Kind::Close});
        lane->wake.notify_one();
    }
    m_idle.wait(lock, [&] { return lane->writing != path && !lane->open.contains(path); });
    m_bytes.erase(path);
    letGo(*lane, path);
}

void BlockFileWriter::dropQueued(const QString& path)
{
    std::lock_guard lock(m_mutex);
    Lane* const lane = laneIn(path);
    if (!lane) {
        m_bytes.erase(path);
        return;
    }
    dropWrites(*lane, path);
    if (lane->writing == path && lane->writingBytes > 0)
        m_bytes[path] = lane->writingBytes;
    else
        m_bytes.erase(path);
    if (lane->open.contains(path) && lane->writing != path) {
        lane->jobs.push_front(Job{.path = path, .kind = Kind::Close});
        lane->wake.notify_one();
    }
    letGo(*lane, path);
}

void BlockFileWriter::retire(std::unique_ptr<BlockFileWriter> writer)
{
    if (!writer || !shuttingDown())
        return;   // its destructor waits
    writer->endSoon();
    Retired& r = retired();
    std::lock_guard lock(r.mutex);
    r.writers.push_back(std::move(writer));
}

bool BlockFileWriter::waitRetired(std::chrono::milliseconds limit)
{
    const auto until = std::chrono::steady_clock::now() + limit;
    Retired& r = retired();
    std::lock_guard lock(r.mutex);
    while (!r.writers.empty()) {
        BlockFileWriter& w = *r.writers.back();
        {
            std::unique_lock wait(w.m_mutex);
            const auto ended = [&w] { return std::ranges::all_of(w.m_lanes, [](const auto& l) { return l->ended; }); };
            if (!w.m_idle.wait_until(wait, until, ended))
                return false;
        }
        r.writers.pop_back();
    }
    return true;
}

QStringList BlockFileWriter::retiredPaths()
{
    Retired& r = retired();
    std::lock_guard lock(r.mutex);
    QStringList out;
    for (const auto& w : r.writers) {
        std::lock_guard wait(w->m_mutex);
        for (const auto& lane : w->m_lanes) {
            if (lane->writing)
                out << *lane->writing;
            for (const QString& path : lane->open)
                if (!out.contains(path))
                    out << path;
            for (const Job& job : lane->jobs)
                if (!out.contains(job.path))
                    out << job.path;
        }
    }
    return out;
}

void BlockFileWriter::flush(const QString& path)
{
    std::unique_lock lock(m_mutex);
    const Lane* const lane = laneIn(path);
    if (!lane)
        return;
    m_idle.wait(lock, [&] { return m_stop || (lane->writing != path && !queued(*lane, path)); });
}

bool BlockFileWriter::whenWritten(const QString& path, Done then)
{
    std::lock_guard lock(m_mutex);
    Lane* const lane = laneIn(path);
    if (m_stop || !lane || (lane->writing != path && !queued(*lane, path)))
        return false;
    lane->jobs.push_back(Job{.path = path, .done = std::move(then), .kind = Kind::Barrier});
    lane->wake.notify_one();
    return true;
}

void BlockFileWriter::remove(const QString& path, QStringList rmdirs)
{
    {
        std::lock_guard lock(m_mutex);
        Lane* const lane = laneIn(path);
        if (lane)
            dropWrites(*lane, path);
        // only a write in progress counts on (was: all of them, for good: queuedBytes() stuck)
        if (lane && lane->writing == path && lane->writingBytes > 0)
            m_bytes[path] = lane->writingBytes;
        else
            m_bytes.erase(path);
    }
    enqueue(Job{.path = path, .kind = Kind::Remove, .rmdirs = std::move(rmdirs)});
}

void BlockFileWriter::sizeOf(const QString& path, Sized sized)
{
    enqueue(Job{.path = path, .kind = Kind::Size, .sized = std::move(sized)});
}

std::uint64_t BlockFileWriter::queuedBytes(const QString& path) const
{
    std::lock_guard lock(m_mutex);
    const auto it = m_bytes.find(path);
    return it == m_bytes.end() ? 0 : it->second;
}

std::uint64_t BlockFileWriter::queuedBytes() const
{
    std::lock_guard lock(m_mutex);
    std::uint64_t sum = 0;
    for (const auto& [path, bytes] : m_bytes)
        sum += bytes;
    return sum;
}

std::uint64_t BlockFileWriter::queuedBytesOnDrive(const QString& path) const
{
    const QString drive = driveOf(path);
    std::lock_guard lock(m_mutex);
    std::uint64_t sum = 0;
    for (const auto& [p, bytes] : m_bytes)
        if (const Lane* lane = laneIn(p); lane && lane->drive == drive)
            sum += bytes;
    return sum;
}

std::size_t BlockFileWriter::driveCount() const
{
    std::lock_guard lock(m_mutex);
    return m_lanes.size();
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

QString BlockFileWriter::driveOf(const QString& path) const
{
    return m_resolver ? m_resolver(path) : UploadDiskIOThread::driveOf(path);   // mount table in memory
}

BlockFileWriter::Lane& BlockFileWriter::laneFor(const QString& path)
{
    if (Lane* lane = laneIn(path))
        return *lane;
    const QString drive = driveOf(path);
    auto it = std::ranges::find_if(m_lanes, [&](const auto& l) { return l->drive == drive; });
    if (it == m_lanes.end()) {
        it = m_lanes.insert(m_lanes.end(), std::make_unique<Lane>());
        (*it)->drive = drive;
        (*it)->thread = std::thread([this, lane = it->get()] { run(*lane); });
    }
    m_home[path] = it->get();
    return **it;
}

BlockFileWriter::Lane* BlockFileWriter::laneIn(const QString& path) const
{
    const auto it = m_home.find(path);
    return it == m_home.end() ? nullptr : it->second;
}

void BlockFileWriter::letGo(const Lane& lane, const QString& path)
{
    if (lane.writing != path && !lane.open.contains(path) && !lane.late.contains(path) && !queued(lane, path))
        m_home.erase(path);
}

void BlockFileWriter::dropWrites(Lane& lane, const QString& path)
{
    std::erase_if(lane.jobs, [&path](const Job& j) {
        return j.path == path && (j.kind == Kind::Write || j.kind == Kind::Barrier);
    });
}

void BlockFileWriter::enqueue(Job job)
{
    std::lock_guard lock(m_mutex);
    Lane& lane = laneFor(job.path);
    if (job.kind == Kind::Write) {
        lane.late.forget(job.path);   // a new file now
        m_bytes[job.path] += std::uint64_t(job.data.size());
    }
    lane.jobs.push_back(std::move(job));
    lane.wake.notify_one();
}

void BlockFileWriter::endSoon()
{
    std::lock_guard lock(m_mutex);
    m_stop = true;
    for (const auto& lane : m_lanes) {
        // removes still run: a part file let go of must not stay
        std::erase_if(lane->jobs, [](const Job& j) { return j.kind != Kind::Remove; });
        lane->wake.notify_all();
    }
    m_idle.notify_all();
}

void BlockFileWriter::run(Lane& lane)
{
    std::unique_lock lock(m_mutex);
    for (;;) {
        const auto ready = [&] { return m_stop || !lane.jobs.empty() || lane.late.anyDue(); };
        if (const auto due = lane.late.nextDue())
            lane.wake.wait_until(lock, *due, ready);
        else
            lane.wake.wait(lock, ready);
        if (lane.jobs.empty()) {
            if (!m_stop) {
                retryRemoval(lock, lane);
                continue;
            }
            // a stop: only removes were kept; the held ones get a last try
            lane.late.hurry();
            while (auto item = lane.late.takeDue()) {
                lock.unlock();
                (void)LateRemovals::retry(std::move(*item));
                lock.lock();
            }
            break;
        }
        Job job = std::move(lane.jobs.front());
        lane.jobs.pop_front();
        lane.writing = job.path;
        lane.writingBytes = std::uint64_t(job.data.size());
        lock.unlock();
        qint64 size = -1;
        std::optional<LateRemovals::Item> held;
        const QString error = runJob(lane, job, size, held);
        lock.lock();
        if (held && !queuedWrite(lane, job.path))
            lane.late.add(std::move(*held));
        if (job.kind == Kind::Size && lane.late.contains(job.path))
            size = -1;   // removed, only still held by someone
        // closed before discard()/flush() return (writing still set): the caller may move or
        // remove it next. Never under the lock: close() on a busy disk took 8 s, write() waited.
        // was: open while any job was queued, a size check or remove left it open for good
        if (!queuedWrite(lane, job.path) && lane.files.contains(job.path)) {
            lock.unlock();
            lane.files.erase(job.path);
            lock.lock();
        }
        if (lane.files.contains(job.path))
            lane.open.insert(job.path);
        else
            lane.open.erase(job.path);
        if (auto it = m_bytes.find(job.path); it != m_bytes.end()) {
            it->second -= std::min(it->second, lane.writingBytes);
            if (it->second == 0)
                m_bytes.erase(it);
        }
        lane.writing.reset();
        lane.writingBytes = 0;
        letGo(lane, job.path);
        m_idle.notify_all();
        if (m_stop)
            continue;   // the context goes
        if (job.done)
            QMetaObject::invokeMethod(m_context, [done = std::move(job.done), error] { done(error); }, Qt::QueuedConnection);
        if (job.sized)
            QMetaObject::invokeMethod(m_context, [sized = std::move(job.sized), size] { sized(size); }, Qt::QueuedConnection);
    }
    lock.unlock();
    lane.files.clear();   // worker only, closed without the lock
    lock.lock();
    lane.open.clear();
    lane.writing.reset();
    lane.ended = true;
    m_idle.notify_all();
}

void BlockFileWriter::retryRemoval(std::unique_lock<std::mutex>& lock, Lane& lane)
{
    auto item = lane.late.takeDue();
    if (!item)
        return;
    const QString path = item->path;
    lane.writing = path;   // a discard or flush waits for it
    lock.unlock();
    item = LateRemovals::retry(std::move(*item));
    lock.lock();
    if (item && !queuedWrite(lane, path))
        lane.late.add(std::move(*item));
    lane.writing.reset();
    letGo(lane, path);
    m_idle.notify_all();
}

QString BlockFileWriter::runJob(Lane& lane, const Job& job, qint64& size, std::optional<LateRemovals::Item>& held)
{
    switch (job.kind) {
    case Kind::Write:
        if (m_beforeWrite)
            m_beforeWrite(job.path);
        return writeJob(lane, job);
    case Kind::Barrier:
    case Kind::Close:   // run() closes it
        return {};
    case Kind::Remove:
        lane.files.erase(job.path);   // closed first (Windows: an open file is not removed)
        // was: one try (Windows: a file being read stayed for good)
        held = LateRemovals::remove(job.path, job.rmdirs);
        return {};
    case Kind::Size:
        if (const QFileInfo fi(job.path); fi.exists())
            size = fi.size();
        return {};
    }
    return {};
}

QString BlockFileWriter::writeJob(Lane& lane, const Job& job)
{
    auto& f = lane.files[job.path];
    if (!f) {
        f = std::make_unique<QFile>(job.path);
        // unbuffered: done() means the bytes are with the OS, readable by other handles
        const auto mode = QIODevice::ReadWrite | QIODevice::Unbuffered;
        // the folder made here, not on the main thread (a stalled disk)
        if (!f->open(mode) && job.makeFolder && QDir().mkpath(QFileInfo(job.path).absolutePath()))
            (void)f->open(mode);
        if (!f->isOpen()) {
            const QString error = f->errorString();
            lane.files.erase(job.path);
            return error.isEmpty() ? QStringLiteral("cannot open") : error;
        }
    }
    if (!f->seek(qint64(job.offset)) || f->write(job.data) != job.data.size()) {
        const QString error = f->errorString();
        lane.files.erase(job.path);   // opened again for the next one
        return error.isEmpty() ? QStringLiteral("short write") : error;
    }
    return {};
}

bool BlockFileWriter::queued(const Lane& lane, const QString& path)
{
    return std::ranges::any_of(lane.jobs, [&path](const Job& j) { return j.path == path; });
}

bool BlockFileWriter::queuedWrite(const Lane& lane, const QString& path)
{
    return std::ranges::any_of(lane.jobs, [&path](const Job& j) { return j.path == path && j.kind == Kind::Write; });
}

} // namespace eMule
