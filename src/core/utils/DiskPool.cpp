#include "pch.h"
/// @file DiskPool.cpp
/// @brief Posting back from pools that outlive the app object.

#include "utils/DiskPool.h"

#include <QCoreApplication>

#include <mutex>
#include <utility>

namespace eMule {

namespace {

struct AppGate {
    std::mutex mutex;
    bool alive = false;
};

/// Leaked: a worker may ask after the statics are gone
AppGate& appGate()
{
    static auto* const gate = new AppGate;
    return *gate;
}

void appGoing()
{
    const std::lock_guard lock(appGate().mutex);
    appGate().alive = false;
}

// Runs for each app object made; the post routine runs in its destructor, the app still whole
void appStarted()
{
    qAddPostRoutine(&appGoing);
    const std::lock_guard lock(appGate().mutex);
    appGate().alive = true;
}

Q_COREAPP_STARTUP_FUNCTION(appStarted)

} // namespace

bool postToMainThread(std::function<void()> fn)
{
    // held over the post: the app cannot go meanwhile
    const std::lock_guard lock(appGate().mutex);
    QCoreApplication* const app = appGate().alive ? QCoreApplication::instance() : nullptr;
    return app && QMetaObject::invokeMethod(app, std::move(fn), Qt::QueuedConnection);
}

} // namespace eMule

