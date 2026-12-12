#pragma once

/// @file DiskPool.h
/// @brief The pool for one-off disk work that a hung drive or offline share may hold.
///
/// Own threads, never deleted: what is stuck there neither takes the global pool's threads
/// nor holds up the exit (a QThreadPool's destructor waits). The app object can be gone when
/// a job ends: check QCoreApplication::instance() before posting back.

#include <QThread>
#include <QThreadPool>

#include <algorithm>

namespace eMule {

[[nodiscard]] inline QThreadPool& diskPool()
{
    static QThreadPool* const pool = [] {
        auto* p = new QThreadPool;
        p->setMaxThreadCount(std::max(4, QThread::idealThreadCount()));
        return p;
    }();
    return *pool;
}

} // namespace eMule
