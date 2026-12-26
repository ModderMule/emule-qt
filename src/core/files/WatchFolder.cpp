#include "pch.h"
/// @file WatchFolder.cpp
/// @brief A folder files dropped into are picked up from — implementation.

#include "files/WatchFolder.h"

#include "files/SharedDirWatcher.h"
#include "utils/DiskPool.h"
#include "utils/PathUtils.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QSet>
#include <QThreadPool>
#include <QTimer>

#include <utility>

namespace eMule {

namespace {

/// `name`, `name (2)`, `name (3)`…: two drops can honestly share a filename.
QString uniqueIn(const QString& dir, const QString& fileName)
{
    QDir target(dir);
    if (!target.exists(fileName))
        return target.filePath(fileName);

    const QFileInfo info(fileName);
    const QString base = info.completeBaseName();
    const QString suffix = info.suffix().isEmpty() ? QString() : QLatin1Char('.') + info.suffix();

    for (int n = 2; n < 10000; ++n) {
        const QString candidate = QStringLiteral("%1 (%2)%3").arg(base).arg(n).arg(suffix);
        if (!target.exists(candidate))
            return target.filePath(candidate);
    }
    return target.filePath(fileName + QStringLiteral(".dup"));
}

/// Top level only, never the two output folders: a scanner reading its own output
/// re-adds every file forever. Size and mtime are read here. Pool-safe
QFileInfoList listDrops(const QString& dir, const QString& pattern)
{
    QFileInfoList entries = QDir(dir).entryInfoList({pattern}, QDir::Files);
    for (QFileInfo& info : entries)
        info.stat();
    return entries;
}

} // namespace

WatchFolder::WatchFolder(QObject* parent)
    : QObject(parent)
    , m_rescan(new QTimer(this))
{
    m_rescan->setInterval(kRescanMs);
    connect(m_rescan, &QTimer::timeout, this, &WatchFolder::scanLater);
}

WatchFolder::~WatchFolder() = default;

void WatchFolder::applyPreferences()
{
    // sanitised by Preferences: a folder at or below temp, incoming or config comes back
    // empty, the scanner would read files the daemon itself writes
    const QString wanted = wantedDir();
    if (wanted == m_dir)
        return;

    stopWatching();
    m_dir = wanted;
    m_seen.clear();

    if (m_dir.isEmpty())
        return;

    // a dead drive must not hold up the settings save: made and listed on a worker
    const bool slow = onSlowVolume(m_dir);
    if (slow) {
        diskPool().start([self = QPointer(this), dir = m_dir] {
            if (QDir().mkpath(dir))
                return;
            postToMainThread([self, dir] {
                if (!self || self->m_dir != dir)
                    return;
                self->log(QStringLiteral("cannot use the watch folder %1").arg(dir), true);
                self->stopWatching();
                self->m_dir.clear();
            });
        });
    } else if (!QDir().mkpath(m_dir)) {
        log(QStringLiteral("cannot use the watch folder %1").arg(m_dir), true);
        m_dir.clear();
        return;
    }

    // adds the watch off-thread; scan() does its own settle, so report fast
    m_watcher = new SharedDirWatcher(this);
    // m_rescan polls already: not twice
    m_watcher->setTimings(200, 1000, 0);
    connect(m_watcher, &SharedDirWatcher::directoryChanged, this, &WatchFolder::scanLater);
    connect(m_watcher, &SharedDirWatcher::overflow, this, &WatchFolder::scanLater);
    m_watcher->setRoots({m_dir});
    m_rescan->start();

    log(QStringLiteral("watching %1 for %2 files").arg(m_dir, pattern().mid(1)), false);

    // nothing ever fires an event for what was already there
    if (slow)
        scanLater();
    else
        scan();
}

void WatchFolder::scan()
{
    if (m_dir.isEmpty() || !ready())
        return;
    const QFileInfoList entries = listDrops(m_dir, pattern());
    sift(entries, QDateTime::currentDateTimeUtc());
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void WatchFolder::scanLater()
{
    if (m_dir.isEmpty() || !ready())
        return;
    if (m_listing) {
        m_listAgain = true;
        return;
    }
    m_listing = true;
    diskPool().start([self = QPointer(this), dir = m_dir, filter = pattern()] {
        const QDateTime now = QDateTime::currentDateTimeUtc();
        QFileInfoList entries = listDrops(dir, filter);
        postToMainThread([self, dir, now, entries = std::move(entries)] {
            if (!self)
                return;
            self->m_listing = false;
            if (self->m_dir == dir && self->ready())
                self->sift(entries, now);
            if (std::exchange(self->m_listAgain, false))
                self->scanLater();
        });
    });
}

void WatchFolder::sift(const QFileInfoList& entries, const QDateTime& now)
{
    QSet<QString> present;

    for (const QFileInfo& info : entries) {
        const QString path = info.absoluteFilePath();
        present.insert(path);

        Sighting& sighting = m_seen[path];
        if (!sighting.firstSeen.isValid()) {
            sighting.firstSeen = now;
            sighting.size = info.size();
            sighting.modified = info.lastModified();
            continue;   // never on first sight: it may still be being written
        }

        if (sighting.size != info.size() || sighting.modified != info.lastModified()) {
            // still growing: restart the clock rather than read a fragment
            sighting.size = info.size();
            sighting.modified = info.lastModified();
            sighting.firstSeen = now;
            continue;
        }

        if (sighting.firstSeen.msecsTo(now) < kSettleMs)
            continue;

        consume(path);
    }

    // forget files that are gone, so a name reused later starts a fresh settle
    for (auto it = m_seen.begin(); it != m_seen.end();)
        it = present.contains(it.key()) ? std::next(it) : m_seen.erase(it);
}

void WatchFolder::consume(const QString& path)
{
    QString error;
    switch (take(path, error)) {
    case Take::Done:
        fileTo(path, kProcessedDir);
        return;
    case Take::Rejected:
        fileTo(path, kFailedDir);
        return;
    case Take::Later:
        return;
    case Take::Retry:
        break;
    }
    // bounded: a file that can never be added is not retried for as long as the daemon runs
    Sighting& sighting = m_seen[path];
    if (++sighting.attempts >= kMaxAttempts) {
        log(QStringLiteral("giving up on \"%1\" — %2").arg(QFileInfo(path).fileName(), error), true);
        fileTo(path, kFailedDir);
    }
}

void WatchFolder::fileTo(const QString& path, const char* subdir)
{
    const QString target = QDir(m_dir).filePath(QLatin1String(subdir));
    if (!QDir().mkpath(target)) {
        log(QStringLiteral("cannot create %1").arg(target), true);
        return;
    }

    const QString destination = uniqueIn(target, QFileInfo(path).fileName());
    if (!QFile::rename(path, destination)) {
        log(QStringLiteral("could not move %1 into %2").arg(QFileInfo(path).fileName(), QLatin1String(subdir)), true);
        return;
    }

    m_seen.remove(path);
}

void WatchFolder::stopWatching()
{
    m_rescan->stop();
    delete m_watcher;
    m_watcher = nullptr;
}

} // namespace eMule
