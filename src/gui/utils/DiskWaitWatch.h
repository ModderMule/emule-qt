#pragma once

/// @file DiskWaitWatch.h
/// @brief Disk reads in flight for one window (local worker or the core over IPC):
/// says "waiting" once one runs past a short delay, so the window can show it.

#include <QObject>
#include <QPointer>
#include <QTimer>

namespace eMule {

class DiskWaitWatch : public QObject {
    Q_OBJECT

public:
    /// A read slower than this counts as waiting
    static constexpr int kDelayMs = 600;

    explicit DiskWaitWatch(QObject* parent);

    [[nodiscard]] bool waiting() const { return m_waiting; }

    /// The watch of @p ctx or its nearest ancestor; nullptr when none has one
    [[nodiscard]] static DiskWaitWatch* of(const QObject* ctx);
    /// begin() on of(@p ctx); hand the result to end() once the read is over
    [[nodiscard]] static QPointer<DiskWaitWatch> begin(const QObject* ctx);
    static void end(const QPointer<DiskWaitWatch>& watch);

    void begin();
    void end();

signals:
    void waitingChanged(bool waiting);

private:
    void setWaiting(bool waiting);

    QTimer m_delay;
    int m_pending = 0;
    bool m_waiting = false;
};

} // namespace eMule
