#include "pch.h"
/// @file BlockFileWriter.cpp
/// @brief Block writes into part files on one worker thread, off the main thread.

#include "utils/BlockFileWriter.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>

#include <algorithm>

namespace eMule {

BlockFileWriter::BlockFileWriter(QObject* context)
    : m_context(context)
    , m_thread([this] { run(); })
{
}

BlockFileWriter::~BlockFileWriter()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
        // removes still run: a part file let go of must not stay
        const auto dropped = std::ranges::remove_if(m_jobs, [](const Job& j) { return j.kind != Kind::Remove; });
        m_jobs.erase(dropped.begin(), dropped.end());
    }
    m_wake.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

void BlockFileWriter::write(const QString& path, std::uint64_t offset, QByteArray data, Done done, bool makeFolder)
{
    {
        std::lock_guard lock(m_mutex);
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
    m_idle.wait(lock, [&] { return m_writing != path; });
    m_bytes.erase(path);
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
        const auto dropped = std::ranges::remove_if(m_jobs, [&path](const Job& j) { return j.path == path && j.kind == Kind::Write; });
        m_jobs.erase(dropped.begin(), dropped.end());
        if (m_writing != path)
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

void BlockFileWriter::run()
{
    std::unique_lock lock(m_mutex);
    for (;;) {
        m_wake.wait(lock, [this] { return m_stop || !m_jobs.empty(); });
        if (m_jobs.empty())
            break;   // a stop: only removes were kept
        Job job = std::move(m_jobs.front());
        m_jobs.pop_front();
        m_writing = job.path;
        bool last = false;
        lock.unlock();
        qint64 size = -1;
        const QString error = runJob(job, size);
        {
            std::lock_guard peek(m_mutex);
            last = !queued(job.path);
        }
        // closed before discard()/flush() return (m_writing still set): the caller may move or
        // remove it next. Never under the lock: close() on a busy disk took 8 s, write() waited.
        if (last)
            m_files.erase(job.path);
        lock.lock();
        if (!queued(job.path))
            m_bytes.erase(job.path);
        else if (auto it = m_bytes.find(job.path); it != m_bytes.end())
            it->second -= std::min(it->second, std::uint64_t(job.data.size()));
        m_writing.reset();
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
    m_writing.reset();
    m_idle.notify_all();
}

QString BlockFileWriter::runJob(const Job& job, qint64& size)
{
    switch (job.kind) {
    case Kind::Write:
        return writeJob(job);
    case Kind::Barrier:
        return {};
    case Kind::Remove:
        m_files.erase(job.path);   // closed first (Windows: an open file is not removed)
        if (QFile::exists(job.path) && !QFile::remove(job.path))
            return QStringLiteral("cannot remove");
        for (const QString& dir : job.rmdirs)
            QDir().rmdir(dir);   // only an empty one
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

} // namespace eMule
