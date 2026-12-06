#include "pch.h"
/// @file DiskWaitWatch.cpp
/// @brief Disk reads in flight for one window — implementation.

#include "utils/DiskWaitWatch.h"

namespace eMule {

DiskWaitWatch::DiskWaitWatch(QObject* parent)
    : QObject(parent)
{
    m_delay.setSingleShot(true);
    m_delay.setInterval(kDelayMs);
    connect(&m_delay, &QTimer::timeout, this, [this] { setWaiting(m_pending > 0); });
}

DiskWaitWatch* DiskWaitWatch::of(const QObject* ctx)
{
    for (const QObject* o = ctx; o; o = o->parent())
        if (auto* watch = o->findChild<DiskWaitWatch*>(Qt::FindDirectChildrenOnly))
            return watch;
    return nullptr;
}

QPointer<DiskWaitWatch> DiskWaitWatch::begin(const QObject* ctx)
{
    DiskWaitWatch* watch = of(ctx);
    if (watch)
        watch->begin();
    return watch;
}

void DiskWaitWatch::end(const QPointer<DiskWaitWatch>& watch)
{
    if (watch)
        watch->end();
}

void DiskWaitWatch::begin()
{
    if (m_pending++ == 0 && !m_waiting)
        m_delay.start();
}

void DiskWaitWatch::end()
{
    if (m_pending == 0)
        return;
    if (--m_pending == 0) {
        m_delay.stop();
        setWaiting(false);
    }
}

// ---------------------------------------------------------------------------

void DiskWaitWatch::setWaiting(bool waiting)
{
    if (waiting == m_waiting)
        return;
    m_waiting = waiting;
    emit waitingChanged(waiting);
}

} // namespace eMule
