#include "pch.h"
/// @file HashReads.cpp
/// @brief Hashing at shutdown: a read of a slow disk is left behind, the next start hashes again.

#include "utils/HashReads.h"
#include "utils/ShutdownFlag.h"

#include <QCoreApplication>
#include <QFile>   // UploadDiskIOThread.h needs it complete
#include <QPointer>
#include <QThread>
#include <QThreadPool>

#include "transfer/UploadDiskIOThread.h"

#include <atomic>
#include <map>
#include <mutex>
#include <vector>

namespace eMule {

namespace {

struct Hashing {
    int scopes = 0;
    int saving = 0;
    bool left = false;
};

// never destroyed: threads left behind may still ask
struct Registry {
    std::mutex mutex;
    std::map<QThread*, Hashing> threads;
    std::vector<QPointer<QThreadPool>> pools;
};

Registry& registry()
{
    static auto* r = new Registry;
    return *r;
}

std::atomic<bool> s_left{false};

// never destroyed, as the registry
struct DrivePools {
    std::mutex mutex;
    std::function<QString(const QString&)> resolver;
    std::map<std::pair<HashReads::Use, QString>, QThreadPool*> pools;   ///< a few drives: kept
};

DrivePools& drivePools()
{
    static auto* d = new DrivePools;
    return *d;
}

} // namespace

HashReads::Scope::Scope()
{
    Registry& r = registry();
    const std::scoped_lock lock(r.mutex);
    ++r.threads[QThread::currentThread()].scopes;
}

HashReads::Scope::~Scope()
{
    haltIfLeft();
    Registry& r = registry();
    const std::scoped_lock lock(r.mutex);
    const auto it = r.threads.find(QThread::currentThread());
    if (it != r.threads.end() && --it->second.scopes == 0)
        r.threads.erase(it);
}

HashReads::Saving::Saving()
{
    Registry& r = registry();
    {
        const std::scoped_lock lock(r.mutex);
        const auto it = r.threads.find(QThread::currentThread());
        if (it == r.threads.end())
            return;
        // under one lock: left behind or saving, never both
        if (!it->second.left)
            ++it->second.saving;
    }
    haltIfLeft();
}

HashReads::Saving::~Saving()
{
    Registry& r = registry();
    const std::scoped_lock lock(r.mutex);
    const auto it = r.threads.find(QThread::currentThread());
    if (it != r.threads.end() && it->second.saving > 0)
        --it->second.saving;
}

bool HashReads::leave(QThread* thread, QDeadlineTimer grace)
{
    if (!shuttingDown())
        return thread->wait();
    if (thread->wait(grace))
        return true;
    Registry& r = registry();
    do {
        const std::scoped_lock lock(r.mutex);
        const auto it = r.threads.find(thread);
        if (it != r.threads.end() && it->second.saving == 0) {
            it->second.left = true;
            s_left.store(true);
            return false;
        }
    } while (!thread->wait(20));   // saving, or about to end
    return true;
}

QThreadPool* HashReads::pool()
{
    static QThreadPool* const p = makePool(QThread::idealThreadCount());
    return p;
}

QThreadPool* HashReads::drivePool(const QString& path, Use use)
{
    DrivePools& d = drivePools();
    const std::scoped_lock lock(d.mutex);
    QThreadPool*& p = d.pools[{use, d.resolver ? d.resolver(path) : UploadDiskIOThread::driveOf(path)}];
    if (!p)
        p = makePool(1);
    return p;
}

void HashReads::setDriveResolver(std::function<QString(const QString&)> resolver)
{
    DrivePools& d = drivePools();
    const std::scoped_lock lock(d.mutex);
    d.resolver = std::move(resolver);
}

QThreadPool* HashReads::makePool(int threads)
{
    // the app's child: a normal exit waits for it
    auto* p = new QThreadPool;
    if (QCoreApplication* app = QCoreApplication::instance()) {
        p->moveToThread(app->thread());
        if (QThread::currentThread() == app->thread())
            p->setParent(app);
    }
    p->setMaxThreadCount(threads);
    Registry& r = registry();
    const std::scoped_lock lock(r.mutex);
    r.pools.emplace_back(p);
    return p;
}

bool HashReads::leavePool(QThreadPool* pool, QDeadlineTimer grace)
{
    if (!shuttingDown())
        return pool->waitForDone();
    pool->clear();
    if (pool->waitForDone(grace))
        return true;
    s_left.store(true);
    return false;
}

bool HashReads::leavePools()
{
    std::vector<QPointer<QThreadPool>> pools;
    {
        Registry& r = registry();
        const std::scoped_lock lock(r.mutex);
        pools = r.pools;
    }
    const QDeadlineTimer grace(kLeaveMs);   // one for all
    bool ended = true;
    for (const auto& p : pools)
        if (p && !leavePool(p, grace))
            ended = false;
    return ended;
}

bool HashReads::left()
{
    return s_left.load();
}

// -- private ------------------------------------------------------------------

void HashReads::haltIfLeft()
{
    {
        Registry& r = registry();
        const std::scoped_lock lock(r.mutex);
        const auto it = r.threads.find(QThread::currentThread());
        if (it == r.threads.end() || !it->second.left)
            return;
    }
    for (;;)
        QThread::sleep(3600);   // the process is about to end
}

} // namespace eMule
