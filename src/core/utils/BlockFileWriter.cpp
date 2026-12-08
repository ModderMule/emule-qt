#include "pch.h"
/// @file BlockFileWriter.cpp
/// @brief Block writes into part files on one worker thread, off the main thread.

#include "utils/BlockFileWriter.h"

#include <QFile>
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
        m_jobs.clear();
    }
    m_wake.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

void BlockFileWriter::write(const QString& path, std::uint64_t offset, QByteArray data, Done done)
{
    {
        std::lock_guard lock(m_mutex);
        m_bytes[path] += std::uint64_t(data.size());
        m_jobs.push_back(Job{path, offset, std::move(data), std::move(done)});
    }
    m_wake.notify_one();
}

void BlockFileWriter::discard(const QString& path)
{
    std::unique_lock lock(m_mutex);
    const auto dropped = std::ranges::remove_if(m_jobs, [&path](const Job& j) { return j.path == path; });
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
        m_jobs.push_back(Job{path, 0, {}, std::move(then), true});
    }
    m_wake.notify_one();
    return true;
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
        if (m_stop)
            break;
        Job job = std::move(m_jobs.front());
        m_jobs.pop_front();
        m_writing = job.path;
        bool last = false;
        lock.unlock();
        const QString error = job.barrier ? QString() : writeJob(job);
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
        if (job.done)
            QMetaObject::invokeMethod(m_context, [done = std::move(job.done), error] { done(error); }, Qt::QueuedConnection);
    }
    lock.unlock();
    m_files.clear();   // worker only, closed without the lock
    lock.lock();
    m_writing.reset();
    m_idle.notify_all();
}

QString BlockFileWriter::writeJob(const Job& job)
{
    auto& f = m_files[job.path];
    if (!f) {
        f = std::make_unique<QFile>(job.path);
        // unbuffered: done() means the bytes are with the OS, readable by other handles
        if (!f->open(QIODevice::ReadWrite | QIODevice::Unbuffered)) {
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
