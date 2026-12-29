#include "pch.h"
/// @file SharedDirWatcher.cpp
/// @brief Tells the shared file list which shared directories changed on disk.

#include "files/SharedDirWatcher.h"
#include "files/MacDirWatcher.h"
#include "files/WinDirWatcher.h"
#include "utils/FolderList.h"
#include "utils/FolderMounts.h"
#include "utils/Log.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QSet>
#include <QStorageInfo>
#include <QThread>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace eMule {

namespace {
// How long the destructor waits for a worker stuck in an OS call before leaving it.
constexpr unsigned long kStopWaitMs = 2000;
} // namespace

SharedDirWatcher::SharedDirWatcher(QObject* parent)
    : QObject(parent)
    , m_thread(new QThread)
    , m_worker(new SharedDirWatchWorker)
{
    qRegisterMetaType<DirListing>();
    m_thread->setObjectName(QStringLiteral("SharedDirWatcher"));
    m_worker->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_worker, &SharedDirWatchWorker::directoryChanged,
            this, [this](const QString& dir) { onDirectoryEvent(dir); });
    connect(m_worker, &SharedDirWatchWorker::watched, this, &SharedDirWatcher::onWatched);
    connect(m_worker, &SharedDirWatchWorker::rewatched, this, &SharedDirWatcher::onRewatched);
    connect(m_worker, &SharedDirWatchWorker::probed, this, &SharedDirWatcher::onProbed);
    connect(m_worker, &SharedDirWatchWorker::presenceChecked, this, &SharedDirWatcher::onPresenceChecked);
    m_thread->start(QThread::LowPriority);

    m_flushTimer.setInterval(250);
    connect(&m_flushTimer, &QTimer::timeout, this, &SharedDirWatcher::flush);

    m_pollTimer.setInterval(m_pollMs);
    connect(&m_pollTimer, &QTimer::timeout, this, &SharedDirWatcher::poll);

    connect(&m_presenceTimer, &QTimer::timeout, this, qOverload<>(&SharedDirWatcher::checkPresence));
    setPresenceInterval(m_presenceMs);
}

SharedDirWatcher::~SharedDirWatcher()
{
    disconnect(m_worker, nullptr, this, nullptr);
    // the thread deletes itself once done, so a stuck OS call does not hold up the owner
    connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);
    m_thread->quit();
    if (!m_thread->wait(kStopWaitMs))
        logWarning(QStringLiteral("Shared directory watcher still busy in the OS, left to finish"));
}

void SharedDirWatcher::setRoots(const QStringList& dirs)
{
    QHash<QString, Root> next;
    for (const QString& dir : dirs) {
        if (dir.isEmpty() || next.contains(dir))
            continue;
        if (const auto it = m_roots.constFind(dir); it != m_roots.constEnd()) {
            next.insert(dir, *it);
            continue;
        }
        Root root;
        requestWatch(dir, root, true);
        next.insert(dir, root);
    }
    sendWatches(true);

    for (auto it = m_roots.constBegin(); it != m_roots.constEnd(); ++it) {
        if (!next.contains(it.key())) {
            if (it->watched || it->pending)
                QMetaObject::invokeMethod(m_worker, [w = m_worker, dir = it.key()] { w->unwatch(dir); });
            m_pending.remove(it.key());
        }
    }
    m_roots = std::move(next);
    updatePollTimer();
}

QStringList SharedDirWatcher::polledRoots() const
{
    QStringList out;
    for (auto it = m_roots.constBegin(); it != m_roots.constEnd(); ++it)
        if (isPolled(*it))
            out.append(it.key());
    return out;
}

bool SharedDirWatcher::watchesPending() const
{
    return std::ranges::any_of(m_roots, [](const Root& r) { return r.pending; });
}

void SharedDirWatcher::setRemoteCheck(std::function<bool(const QString&)> check)
{
    // queued like the watches, so it is in place before the next one runs
    QMetaObject::invokeMethod(m_worker, [w = m_worker, check = std::move(check)] { w->isRemote = check; });
}

void SharedDirWatcher::setBeforeAddHook(std::function<void(const QString&)> hook)
{
    QMetaObject::invokeMethod(m_worker, [w = m_worker, hook = std::move(hook)] { w->beforeAdd = hook; });
}

void SharedDirWatcher::setBeforeProbeHook(std::function<void(const QString&)> hook)
{
    QMetaObject::invokeMethod(m_worker, [w = m_worker, hook = std::move(hook)] { w->beforeProbe = hook; });
}

void SharedDirWatcher::setLister(std::function<DirListing(const QString&)> lister)
{
    QMetaObject::invokeMethod(m_worker, [w = m_worker, lister = std::move(lister)] { w->lister = lister; });
}

void SharedDirWatcher::setPresenceCheck(std::function<bool(const QString&)> check)
{
    QMetaObject::invokeMethod(m_worker, [w = m_worker, check = std::move(check)] { w->exists = check; });
}

void SharedDirWatcher::setPresenceInterval(int presenceMs)
{
    m_presenceMs = presenceMs;
    if (m_presenceMs > 0)
        m_presenceTimer.start(m_presenceMs);
    else
        m_presenceTimer.stop();
}

void SharedDirWatcher::setPollInterval(int pollMs)
{
    m_pollMs = std::max(pollMs, 0);
    if (m_pollMs > 0) {
        m_pollTimer.setInterval(m_pollMs);   // restarts a running timer
        // roots that came while polling was off: list them now, later polls compare
        for (auto it = m_roots.begin(); it != m_roots.end(); ++it)
            if (isPolled(*it) && !it->listed && !it->probing)
                sendProbe(it.key(), *it);
    }
    updatePollTimer();
}

void SharedDirWatcher::setTimings(int settleMs, int maxHoldMs, int pollMs)
{
    m_settleMs = settleMs;
    m_maxHoldMs = maxHoldMs;
    m_flushTimer.setInterval(std::clamp(settleMs / 4, 10, 250));
    setPollInterval(pollMs);
}

bool SharedDirWatcher::isOnNetworkShare(const QString& dir)
{
    return eMule::isOnNetworkShare(dir);
}

// ---------------------------------------------------------------------------
// SharedDirWatchWorker (worker thread)
// ---------------------------------------------------------------------------

SharedDirWatchWorker::SharedDirWatchWorker(QObject* parent)
    : QObject(parent)
{
#ifdef Q_OS_WIN
    m_winWatcher = std::make_unique<WinDirWatcher>([this](const QString& dir) { emit directoryChanged(dir); });
#elif defined(Q_OS_MACOS)
    m_macWatcher = std::make_unique<MacDirWatcher>([this](const QString& dir) { emit directoryChanged(dir); });
#endif
}

SharedDirWatchWorker::~SharedDirWatchWorker() = default;

void SharedDirWatchWorker::watch(const QList<Request>& requests, bool checkRemote)
{
    QStringList add;
    for (const Request& r : requests)
        if (!isWatched(r.dir) && !add.contains(r.dir))
            add.append(r.dir);
    // Looked at before the watch: one that turns up in between is new to the owner.
    QSet<QString> missing;
    if (checkRemote)
        for (const QString& dir : add)
            if (!isThere(dir))
                missing.insert(dir);
    for (const QString& dir : add)
        if (beforeAdd)
            beforeAdd(dir);
    // a missing directory fails too; the poll picks it up when it appears
    const QStringList failed = addWatches(add);
    if (checkRemote && !isRemote) {
        // Windows folder mounts (C:\\Cloud) first: by drive they look local
        QStringList dirs;
        for (const Request& r : requests)
            dirs.append(r.dir);
        detectFolderMounts(dirs);
    }
    for (const Request& r : requests) {
        const bool remote = checkRemote
            && (isRemote ? isRemote(r.dir) : SharedDirWatcher::isOnNetworkShare(r.dir));
        emit watched(r.dir, !failed.contains(r.dir), remote, missing.contains(r.dir), r.id);
    }
}

void SharedDirWatchWorker::unwatch(const QString& dir)
{
#ifdef Q_OS_WIN
    m_winWatcher->remove(dir);
#elif defined(Q_OS_MACOS)
    m_macWatcher->remove(dir);
#endif
    if (m_watcher && m_watcher->directories().contains(dir))
        m_watcher->removePath(dir);
}

void SharedDirWatchWorker::rewatchIfLost(const QString& dir, quint64 request)
{
    if (isWatched(dir))
        return;
    const bool missing = !isThere(dir);
    if (beforeAdd)
        beforeAdd(dir);
    emit rewatched(dir, addWatches({dir}).isEmpty(), missing, request);
}

void SharedDirWatchWorker::probe(const QString& dir, quint64 request)
{
    if (beforeProbe)
        beforeProbe(dir);
    const QDir d(dir);
    if (!d.exists()) {
        emit probed(dir, 0, {}, request);
        return;
    }
    DirListing listing = lister ? lister(dir) : listFiles(dir);
    // Order-free sum: the OS may list the same content in another order.
    // Subfolders count too, a share tree grows by them.
    quint64 fp = 1;
    for (const ListedFile& f : listing)
        fp += qHashMulti(1, f.info.absoluteFilePath(), f.info.size(),
                         f.info.lastModified().toMSecsSinceEpoch());
    for (const QString& sub : d.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden))
        fp += qHash(sub, 2);
    fp = qHashMulti(fp, listing.size());
    emit probed(dir, fp != 0 ? fp : 1, listing, request);
}

void SharedDirWatchWorker::checkPresence(const QStringList& dirs)
{
    for (const QString& dir : dirs)
        emit presenceChecked(dir, isThere(dir));
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

bool SharedDirWatchWorker::isThere(const QString& dir) const
{
    return exists ? exists(dir) : QFileInfo::exists(dir);
}

DirListing SharedDirWatchWorker::listFiles(const QString& dir)
{
    DirListing out;
    QDirIterator it(dir, QDir::Files | QDir::NoDotAndDotDot | QDir::Hidden);
    while (it.hasNext()) {
        it.next();
        ListedFile f{it.fileInfo(), {}};
        f.info.stat();   // cached for the receiver
        out.append(std::move(f));
    }
    return out;
}

bool SharedDirWatchWorker::isWatched(const QString& dir)
{
#ifdef Q_OS_WIN
    if (m_winWatcher->contains(dir))
        return true;
#elif defined(Q_OS_MACOS)
    if (m_macWatcher->contains(dir))
        return true;
#endif
    return m_watcher && m_watcher->directories().contains(dir);
}

QStringList SharedDirWatchWorker::addWatches(QStringList dirs)
{
    QStringList failed;
#ifdef Q_OS_WIN
    // outer ones first: the ones inside share their watch
    std::ranges::stable_sort(dirs, {}, &QString::size);
    QStringList removable;
    for (const QString& dir : std::as_const(dirs)) {
        if (!WinDirWatcher::takes(dir))
            removable.append(dir);
        else if (!m_winWatcher->add(dir))
            failed.append(dir);
    }
    dirs = std::move(removable);
#elif defined(Q_OS_MACOS)
    failed = m_macWatcher->add(dirs);
    dirs.clear();
#endif
    if (!dirs.isEmpty())
        failed += watcher()->addPaths(dirs);
    return failed;
}

QFileSystemWatcher* SharedDirWatchWorker::watcher()
{
    // Made here, on the worker thread: on Windows the watcher hooks a drive listener
    // into the current thread's event dispatcher and unhooks it from whatever thread
    // deletes it. Made on the main thread, the hook outlived the worker and crashed
    // the main loop.
    if (!m_watcher) {
        m_watcher = new QFileSystemWatcher(this);
        connect(m_watcher, &QFileSystemWatcher::directoryChanged,
                this, &SharedDirWatchWorker::directoryChanged);
    }
    return m_watcher;
}

bool SharedDirWatcher::onDirectoryEvent(const QString& dir, std::optional<DirListing> listing)
{
    if (!m_roots.contains(dir))
        return true;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    auto it = m_pending.find(dir);
    if (it == m_pending.end())
        it = m_pending.insert(dir, Pending{now, now, std::nullopt});
    else
        it->lastMs = now;
    it->listing = std::move(listing);   // any other event outdates the one held

    if (m_pending.size() > kMaxPending) {
        const auto pending = std::exchange(m_pending, {});
        m_flushTimer.stop();
        for (auto p = pending.constBegin(); p != pending.constEnd(); ++p)
            if (p->listing)
                emit directoryListed(p.key(), *p->listing);
        emit overflow();
        return false;
    }
    if (!m_flushTimer.isActive())
        m_flushTimer.start();
    return true;
}

void SharedDirWatcher::flush()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList due;
    QHash<QString, DirListing> listings;
    for (auto it = m_pending.begin(); it != m_pending.end(); ) {
        if (now - it->lastMs >= m_settleMs || now - it->firstMs >= m_maxHoldMs) {
            due.append(it.key());
            if (it->listing)
                listings.insert(it.key(), *std::move(it->listing));
            it = m_pending.erase(it);
        } else {
            ++it;
        }
    }
    if (m_pending.isEmpty())
        m_flushTimer.stop();

    for (const QString& dir : due) {
        // a directory that was deleted and made again has lost its watch
        if (const auto it = m_roots.constFind(dir);
            it != m_roots.constEnd() && it->watched && !it->pending)
            QMetaObject::invokeMethod(m_worker, [w = m_worker, dir, req = it->request] {
                w->rewatchIfLost(dir, req);
            });
        if (const auto it = listings.constFind(dir); it != listings.constEnd())
            emit directoryListed(dir, *it);
        emit directoryChanged(dir);
    }
    if (!due.isEmpty())
        emit directoriesChanged(due);
}

void SharedDirWatcher::poll()
{
    for (auto it = m_roots.begin(); it != m_roots.end(); ++it) {
        if (!isPolled(*it))
            continue;
        // a share that has not answered the last round is not asked again
        if (it->probing) {
            logDebug([&]() -> QString {
                return QStringLiteral("Shared directory still busy from the last poll, skipped: %1").arg(it.key());
            });
            continue;
        }
        // try the watch again: the directory may exist now, or the volume be back
        if (!it->watched)
            requestWatch(it.key(), *it, false);
        sendProbe(it.key(), *it);
    }
    sendWatches(false);
}

void SharedDirWatcher::requestWatch(const QString& dir, Root& root, bool catchUp)
{
    root.pending = true;
    root.catchUp = catchUp;
    root.request = m_nextRequest++;
    root.askedMs = QDateTime::currentMSecsSinceEpoch();
    m_toWatch.append({dir, root.request});
}

void SharedDirWatcher::sendProbe(const QString& dir, Root& root)
{
    root.probing = true;
    root.probeRequest = m_nextRequest++;
    QMetaObject::invokeMethod(m_worker, [w = m_worker, dir, req = root.probeRequest] {
        w->probe(dir, req);
    });
}

void SharedDirWatcher::onProbed(const QString& dir, quint64 fingerprint, const DirListing& listing,
                                quint64 request)
{
    const auto it = m_roots.find(dir);
    if (it == m_roots.end() || it->probeRequest != request)
        return;   // dropped or asked again since
    it->probing = false;
    const bool first = !it->listed;
    const bool same = it->fingerprint == fingerprint;
    it->listed = true;
    it->fingerprint = fingerprint;
    // The first listing is what the scan behind setRoots() saw: nothing to report.
    // The file dates count, so a file rewritten in place is a change too.
    if (first || same)
        return;
    onDirectoryEvent(dir, fingerprint != 0 ? std::optional(listing) : std::nullopt);
}

void SharedDirWatcher::sendWatches(bool checkRemote)
{
    if (m_toWatch.isEmpty())
        return;
    QMetaObject::invokeMethod(m_worker, [w = m_worker, batch = std::exchange(m_toWatch, {}), checkRemote] {
        w->watch(batch, checkRemote);
    });
}

void SharedDirWatcher::onWatched(const QString& dir, bool ok, bool remote, bool missing, quint64 request)
{
    const auto it = m_roots.find(dir);
    if (it == m_roots.end() || it->request != request)
        return;   // dropped or asked again since
    const bool first = it->catchUp;
    const qint64 tookMs = QDateTime::currentMSecsSinceEpoch() - it->askedMs;
    it->pending = false;
    it->catchUp = false;
    it->watched = ok;
    if (first)
        it->remote = remote;
    if (missing) {   // what the first listing and presence check compare with
        it->listed = true;
        it->fingerprint = 0;
        it->present = 0;
    }
    if (ok)
        it->present = 1;

    if (first) {
        if (!ok)
            logDebug([&]() -> QString { return QStringLiteral("Shared directory is polled, not watched: %1").arg(dir); });
        else if (it->remote)
            logDebug([&]() -> QString { return QStringLiteral("Shared directory on a network share is polled too: %1").arg(dir); });
    }
    if (tookMs > kSlowWatchMs)
        logDebug([&]() -> QString { return QStringLiteral("Watching shared directory took %1 ms: %2").arg(tookMs).arg(dir); });
    // first listing of a polled root, the one later polls compare with
    if (first && isPolled(*it) && !it->probing && m_pollMs > 0)
        sendProbe(dir, *it);
    // Polls end here: list once more, what came between the last listing and the watch
    // is in neither. A listing still out was asked for after the watch and does it too.
    const bool pollsEnd = !first && ok && !isPolled(*it);
    if (pollsEnd && it->listed && !it->probing)
        sendProbe(dir, *it);
    const bool report = first ? ok && (missing || tookMs > kSlowWatchMs)   // changes meanwhile were not seen
                              : pollsEnd && !it->listed && !it->probing;   // nothing to compare with
    updatePollTimer();
    if (report)
        onDirectoryEvent(dir);
}

void SharedDirWatcher::onRewatched(const QString& dir, bool ok, bool missing, quint64 request)
{
    const auto it = m_roots.find(dir);
    if (it == m_roots.end() || it->request != request || it->pending)
        return;
    it->watched = ok;
    if (ok) {
        it->present = 1;
    } else if (!it->remote) {
        // gone for the owner: whatever a poll or presence check finds there is new
        it->listed = true;
        it->fingerprint = 0;
        if (missing)
            it->present = 0;
    }
    updatePollTimer();
    // made again after its report, which may have been read before that
    if (ok && !it->remote)
        onDirectoryEvent(dir);
}

void SharedDirWatcher::updatePollTimer()
{
    const bool anyPolled = m_pollMs > 0 && std::ranges::any_of(m_roots, &SharedDirWatcher::isPolled);
    if (anyPolled && !m_pollTimer.isActive())
        m_pollTimer.start();
    else if (!anyPolled)
        m_pollTimer.stop();
}

void SharedDirWatcher::checkPresence()
{
    // Network shares are polled anyway; a stat there may hang.
    QStringList dirs;
    for (auto it = m_roots.begin(); it != m_roots.end(); ++it) {
        if (it->pending || it->remote || it->checking)
            continue;
        it->checking = true;
        dirs.append(it.key());
    }
    if (!dirs.isEmpty())
        QMetaObject::invokeMethod(m_worker, [w = m_worker, dirs] { w->checkPresence(dirs); });
}

void SharedDirWatcher::onPresenceChecked(const QString& dir, bool exists)
{
    const auto it = m_roots.find(dir);
    if (it == m_roots.end())
        return;
    it->checking = false;
    if (it->pending || it->remote)
        return;
    const int was = std::exchange(it->present, exists ? 1 : 0);
    if (was < 0 || was == it->present)
        return;
    // macOS: an unmounted and remounted volume sends no event and keeps the watch
    logInfo(exists ? QStringLiteral("Shared directory is back: %1").arg(dir)
                   : QStringLiteral("Shared directory is gone: %1").arg(dir));
    if (exists && !it->watched) {
        requestWatch(dir, *it, false);
        sendWatches(false);
    }
    onDirectoryEvent(dir);
}

} // namespace eMule
