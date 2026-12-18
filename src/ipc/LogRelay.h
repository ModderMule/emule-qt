#pragma once

/// @file LogRelay.h
/// @brief The daemon's log buffer, and the hop that gets its lines onto IPC sockets.
///
/// Qt runs a message handler on whichever thread logged, and a QTcpSocket may only
/// be written from its own thread. The daemon used to broadcast straight from the
/// handler, so every worker-thread log line was a cross-thread socket write — a
/// Usenet add opening ~40 connections at once took the daemon down. The relay
/// buffers on the calling thread and forwards on its own.

#include "IpcMessage.h"
#include "LogChannels.h"

#include <QObject>
#include <QString>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace eMule::Ipc {

/// One buffered log line. Ids are monotonic per relay, i.e. per daemon process.
struct LogEntry {
    int64_t id = 0;
    QString category;
    QtMsgType severity = QtDebugMsg;
    QString message;
    qint64 timestamp = 0;  ///< Unix seconds when the message was generated.
    LogChannel channel = LogChannel::Log;
};

/// Keeps the newest lines of each channel for SyncLogs and forwards new ones, one
/// ready() per burst, always from the relay's own thread.
///
/// Deferred even for a line logged on that thread, as the GUI's LogWidget does.
/// One path keeps the id order strict, and a line logged inside a broadcast
/// ("IPC client disconnected") cannot re-enter the broadcast.
class LogRelay : public QObject {
    Q_OBJECT

public:
    /// Lines kept per channel, so a busy one never pushes out another's. A burst bigger
    /// than this before the relay's thread runs loses its oldest lines from the push
    /// as well as from the replay.
    static constexpr int kMaxBuffered = 1000;

    explicit LogRelay(QObject* parent = nullptr);
    ~LogRelay() override;

    /// Buffer one line and schedule its forward. Thread-safe.
    void append(const QString& category, QtMsgType severity, const QString& message);

    /// Buffered lines of @p channels with id > @p lastId, oldest first. Thread-safe.
    [[nodiscard]] std::vector<LogEntry> since(int64_t lastId, int channels = kAllLogChannels) const;

    /// Id of the newest line per channel, 0: none yet. Thread-safe.
    [[nodiscard]] std::array<int64_t, kLogChannelCount> newestIds() const;

    /// Wire rows: [[logId, category, severity, message, timestamp], …].
    [[nodiscard]] static QCborArray toRows(const std::vector<LogEntry>& entries,
                                           int channels = kAllLogChannels);

signals:
    /// Lines are due for the clients, one signal per flush. Emitted on the relay's
    /// thread, in id order.
    void ready(const std::vector<eMule::Ipc::LogEntry>& entries);

private:
    void flush();

    mutable std::mutex m_mutex;
    std::array<std::deque<LogEntry>, kLogChannelCount> m_buffers;   ///< guarded by m_mutex
    int64_t m_nextId = 1;                   ///< guarded by m_mutex
    int64_t m_lastForwarded = 0;            ///< relay's thread only
    std::atomic_bool m_flushQueued{false};  ///< a flush() is posted and not yet run
};

/// What one client takes of the log: the lines of the tabs it shows, and for the others
/// one word that there is something new.
class LogFeed {
public:
    /// SyncLogs: lines of @p channels from now on. A client that never asks gets all.
    void setChannels(int channels);
    [[nodiscard]] int channels() const { return m_channels; }

    /// The frames for one relay flush: PushLogBatch with the wanted lines and
    /// PushLogActivity for channels not told about yet. Empty: nothing to send.
    [[nodiscard]] std::vector<IpcMessage> frames(const std::vector<LogEntry>& entries);

private:
    int m_channels = kAllLogChannels;
    int m_told = 0;   ///< unwatched channels named in a PushLogActivity since setChannels()
};

} // namespace eMule::Ipc
