/// @file LogRelay.cpp
/// @brief The daemon's log buffer and its IPC forward — implementation.

#include "LogRelay.h"

#include <QDateTime>

#include <algorithm>

namespace eMule::Ipc {

LogRelay::LogRelay(QObject* parent)
    : QObject(parent)
{
}

LogRelay::~LogRelay() = default;

void LogRelay::append(const QString& category, QtMsgType severity, const QString& message)
{
    const qint64 ts = QDateTime::currentSecsSinceEpoch();
    const LogChannel channel = logChannelOf(category, severity);
    {
        std::lock_guard lock(m_mutex);
        auto& buffer = m_buffers[static_cast<size_t>(channel)];
        buffer.push_back({m_nextId++, category, severity, message, ts, channel});
        if (static_cast<int>(buffer.size()) > kMaxBuffered)
            buffer.pop_front();
    }

    // One posted flush per burst: forty workers logging in the same millisecond
    // cost the main thread one wakeup, not forty.
    if (!m_flushQueued.exchange(true))
        QMetaObject::invokeMethod(this, &LogRelay::flush, Qt::QueuedConnection);
}

std::vector<LogEntry> LogRelay::since(int64_t lastId, int channels) const
{
    std::vector<LogEntry> result;
    {
        std::lock_guard lock(m_mutex);
        for (int c = 0; c < kLogChannelCount; ++c) {
            if (!(channels & (1 << c)))
                continue;
            const auto& buffer = m_buffers[static_cast<size_t>(c)];
            const auto first = std::ranges::upper_bound(buffer, lastId, {}, &LogEntry::id);
            result.insert(result.end(), first, buffer.end());
        }
    }
    std::ranges::sort(result, {}, &LogEntry::id);
    return result;
}

std::array<int64_t, kLogChannelCount> LogRelay::newestIds() const
{
    std::array<int64_t, kLogChannelCount> ids{};
    std::lock_guard lock(m_mutex);
    for (size_t c = 0; c < ids.size(); ++c) {
        if (!m_buffers[c].empty())
            ids[c] = m_buffers[c].back().id;
    }
    return ids;
}

QCborArray LogRelay::toRows(const std::vector<LogEntry>& entries, int channels)
{
    QCborArray rows;
    for (const auto& entry : entries) {
        if (!(channels & logChannelBit(entry.channel)))
            continue;
        rows.append(QCborArray{static_cast<qint64>(entry.id), entry.category,
                               static_cast<qint64>(entry.severity), entry.message,
                               entry.timestamp});
    }
    return rows;
}

// ---------------------------------------------------------------------------
// LogFeed
// ---------------------------------------------------------------------------

void LogFeed::setChannels(int channels)
{
    m_channels = channels;
    m_told = 0;
}

std::vector<IpcMessage> LogFeed::frames(const std::vector<LogEntry>& entries)
{
    std::vector<IpcMessage> out;
    if (const QCborArray rows = LogRelay::toRows(entries, m_channels); !rows.isEmpty()) {
        // One frame for the burst: a line each cost the GUI a dispatch and a repaint
        out.emplace_back(IpcMsgType::PushLogBatch, 0).append(rows);
    }
    int seen = 0;
    for (const auto& entry : entries)
        seen |= logChannelBit(entry.channel);
    if (const int news = seen & ~m_channels & ~m_told) {
        m_told |= news;
        out.emplace_back(IpcMsgType::PushLogActivity, 0).append(qint64(news));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void LogRelay::flush()
{
    // Cleared before the read: a line appended from here on posts the next flush
    // rather than waiting in the buffer for one that already ran.
    m_flushQueued = false;
    const auto entries = since(m_lastForwarded);
    if (entries.empty())
        return;
    m_lastForwarded = entries.back().id;
    emit ready(entries);
}

} // namespace eMule::Ipc
