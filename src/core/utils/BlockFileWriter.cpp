#include "pch.h"
/// @file BlockFileWriter.cpp
/// @brief Block writes into part files on one worker thread, off the main thread.

#include "utils/BlockFileWriter.h"
#include "utils/ShutdownFlag.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>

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
    , m_thread([this] { run(); })
{
}

BlockFileWriter::~BlockFileWriter()
{
    endSoon();
    if (m_thread.joinable())
        m_thread.join();
}

void BlockFileWriter::write(const QString& path, std::uint64_t offset, QByteArray data, Done done, bool makeFolder)
{
    {
        std::lock_guard lock(m_mutex);
        m_late.forget(path);   // a new file now
        m_bytes[path] += std::uint64_t(data.size());
        m_jobs.push_back(Job{.path = path, .offset = offset, .data = std::move(data), .done = std::move(done), .makeFolder = makeFolder});
    }
    m_wake.notify_one();
}

void BlockFileWriter::discard(const QString& path)
{
    std::unique_lock lock(m_mutex);
    // a queued remove or size check stays
    const auto dropped = std::ranges::remove_if(m_jobs, [&path](const Job& j) {
        return j.path == path && (j.kind == Kind::Write || j.kind == Kind::Barrier);
    });
    m_jobs.erase(dropped.begin(), dropped.end());
    // kept open for the writes just dropped: closed first (Windows renames an open file not)
    if (m_open.contains(path) && m_writing != path) {
        m_jobs.push_front(Job{.path = path, .kind = Kind::Close});
        m_wake.notify_one();
    }
    m_idle.wait(lock, [&] { return m_writing != path && !m_open.contains(path); });
    m_bytes.erase(path);
}

void BlockFileWriter::dropQueued(const QString& path)
{
    {
        std::lock_guard lock(m_mutex);
        const auto dropped = std::ranges::remove_if(m_jobs, [&path](const Job& j) {
            return j.path == path && (j.kind == Kind::Write || j.kind == Kind::Barrier);
        });
        m_jobs.erase(dropped.begin(), dropped.end());
        if (m_writing == path && m_writingBytes > 0)
            m_bytes[path] = m_writingBytes;
        else
            m_bytes.erase(path);
        if (m_open.contains(path) && m_writing != path)
            m_jobs.push_front(Job{.path = path, .kind = Kind::Close});
    }
    m_wake.notify_one();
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
            if (!w.m_idle.wait_until(wait, until, [&w] { return w.m_ended; }))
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
        if (w->m_writing)
            out << *w->m_writing;
        for (const QString& path : w->m_open)
            if (!out.contains(path))
                out << path;
        for (const Job& job : w->m_jobs)
            if (!out.contains(job.path))
                out << job.path;
    }
    return out;
}

void BlockFileWriter::flush(const QString& path)
{
    std::unique_lock lock(m_mutex);
    m_idle.wait(lock, [&] { return m_stop || (m_writing != path && !queued(path)); });
}

bool BlockFileWriter::whenWritten(const QString& path, Done then)
{
    {
        std::lock_guard lock(m_mutex);
        if (m_stop || (m_writing != path && !queued(path)))
            return false;
        m_jobs.push_back(Job{.path = path, .done = std::move(then), .kind = Kind::Barrier});
    }
    m_wake.notify_one();
    return true;
}

void BlockFileWriter::remove(const QString& path, QStringList rmdirs)
{
    {
        std::lock_guard lock(m_mutex);
        const auto dropped = std::ranges::remove_if(m_jobs, [&path](const Job& j) {
            return j.path == path && (j.kind == Kind::Write || j.kind == Kind::Barrier);
        });
        m_jobs.erase(dropped.begin(), dropped.end());
        // only a write in progress counts on (was: all of them, for good: queuedBytes() stuck)
        if (m_writing == path && m_writingBytes > 0)
            m_bytes[path] = m_writingBytes;
        else
            m_bytes.erase(path);
        m_jobs.push_back(Job{.path = path, .kind = Kind::Remove, .rmdirs = std::move(rmdirs)});
    }
    m_wake.notify_one();
}

void BlockFileWriter::sizeOf(const QString& path, Sized sized)
{
    {
        std::lock_guard lock(m_mutex);
        m_jobs.push_back(Job{.path = path, .kind = Kind::Size, .sized = std::move(sized)});
    }
    m_wake.notify_one();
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

void BlockFileWriter::endSoon()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
        // removes still run: a part file let go of must not stay
        const auto dropped = std::ranges::remove_if(m_jobs, [](const Job& j) { return j.kind != Kind::Remove; });
        m_jobs.erase(dropped.begin(), dropped.end());
    }
    m_wake.notify_all();
}

void BlockFileWriter::run()
{
    std::unique_lock lock(m_mutex);
    for (;;) {
        const auto ready = [this] { return m_stop || !m_jobs.empty() || m_late.anyDue(); };
        if (const auto due = m_late.nextDue())
            m_wake.wait_until(lock, *due, ready);
        else
            m_wake.wait(lock, ready);
        if (m_jobs.empty()) {
            if (!m_stop) {
                retryRemoval(lock);
                continue;
            }
            // a stop: only removes were kept; the held ones get a last try
            m_late.hurry();
            while (auto item = m_late.takeDue()) {
                lock.unlock();
                (void)LateRemovals::retry(std::move(*item));
                lock.lock();
            }
            break;
        }
        Job job = std::move(m_jobs.front());
        m_jobs.pop_front();
        m_writing = job.path;
        m_writingBytes = std::uint64_t(job.data.size());
        lock.unlock();
        qint64 size = -1;
        std::optional<LateRemovals::Item> held;
        const QString error = runJob(job, size, held);
        lock.lock();
        if (held && !queuedWrite(job.path))
            m_late.add(std::move(*held));
        if (job.kind == Kind::Size && m_late.contains(job.path))
            size = -1;   // removed, only still held by someone
        // closed before discard()/flush() return (m_writing still set): the caller may move or
        // remove it next. Never under the lock: close() on a busy disk took 8 s, write() waited.
        // was: open while any job was queued, a size check or remove left it open for good
        if (!queuedWrite(job.path) && m_files.contains(job.path)) {
            lock.unlock();
            m_files.erase(job.path);
            lock.lock();
        }
        if (m_files.contains(job.path))
            m_open.insert(job.path);
        else
            m_open.erase(job.path);
        if (auto it = m_bytes.find(job.path); it != m_bytes.end()) {
            it->second -= std::min(it->second, m_writingBytes);
            if (it->second == 0)
                m_bytes.erase(it);
        }
        m_writing.reset();
        m_writingBytes = 0;
        m_idle.notify_all();
        if (m_stop)
            continue;   // the context goes
        if (job.done)
            QMetaObject::invokeMethod(m_context, [done = std::move(job.done), error] { done(error); }, Qt::QueuedConnection);
        if (job.sized)
            QMetaObject::invokeMethod(m_context, [sized = std::move(job.sized), size] { sized(size); }, Qt::QueuedConnection);
    }
    lock.unlock();
    m_files.clear();   // worker only, closed without the lock
    lock.lock();
    m_open.clear();
    m_writing.reset();
    m_ended = true;
    m_idle.notify_all();
}

void BlockFileWriter::retryRemoval(std::unique_lock<std::mutex>& lock)
{
    auto item = m_late.takeDue();
    if (!item)
        return;
    const QString path = item->path;
    m_writing = path;   // a discard or flush waits for it
    lock.unlock();
    item = LateRemovals::retry(std::move(*item));
    lock.lock();
    if (item && !queuedWrite(path))
        m_late.add(std::move(*item));
    m_writing.reset();
    m_idle.notify_all();
}

QString BlockFileWriter::runJob(const Job& job, qint64& size, std::optional<LateRemovals::Item>& held)
{
    switch (job.kind) {
    case Kind::Write:
        return writeJob(job);
    case Kind::Barrier:
    case Kind::Close:   // run() closes it
        return {};
    case Kind::Remove:
        m_files.erase(job.path);   // closed first (Windows: an open file is not removed)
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

QString BlockFileWriter::writeJob(const Job& job)
{
    auto& f = m_files[job.path];
    if (!f) {
        f = std::make_unique<QFile>(job.path);
        // unbuffered: done() means the bytes are with the OS, readable by other handles
        const auto mode = QIODevice::ReadWrite | QIODevice::Unbuffered;
        // the folder made here, not on the main thread (a stalled disk)
        if (!f->open(mode) && job.makeFolder && QDir().mkpath(QFileInfo(job.path).absolutePath()))
            (void)f->open(mode);
        if (!f->isOpen()) {
            const QString error = f->errorString();
            m_files.erase(job.path);
            return error.isEmpty() ? QStringLiteral("cannot open") : error;
        }
    }
    if (!f->seek(qint64(job.offset)) || f->write(job.data) != job.data.size()) {
        const QString error = f->errorString();
        m_files.erase(job.path);   // opened again for the next one
        return error.isEmpty() ? QStringLiteral("short write") : error;
    }
    return {};
}

bool BlockFileWriter::queued(const QString& path) const
{
    return std::ranges::any_of(m_jobs, [&path](const Job& j) { return j.path == path; });
}

bool BlockFileWriter::queuedWrite(const QString& path) const
{
    return std::ranges::any_of(m_jobs, [&path](const Job& j) { return j.path == path && j.kind == Kind::Write; });
}

} // namespace eMule
