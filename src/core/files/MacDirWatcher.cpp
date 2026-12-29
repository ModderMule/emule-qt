#include "pch.h"
/// @file MacDirWatcher.cpp
/// @brief macOS directory watches that keep no list of the files in them — implementation.

#include "files/MacDirWatcher.h"

#ifdef Q_OS_MACOS

#include <QFile>
#include <QFileInfo>
#include <QMetaObject>

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>

namespace eMule {

namespace {

/// Collected this long: one burst is one report. SharedDirWatcher waits for quiet far longer.
constexpr CFTimeInterval kLatencySecs = 0.2;

/// Two folders that differ by case only share one: a report too many, none lost.
QString foldedKey(const QString& path)
{
    return path.normalized(QString::NormalizationForm_C).toCaseFolded();
}

/// A folder touched this shortly before may still have events on their way.
constexpr std::chrono::seconds kLateEvents{5};

bool changedJustNow(const QString& path)
{
    struct stat st{};
    if (::stat(QFile::encodeName(path).constData(), &st) != 0)
        return false;
    return std::abs(std::time(nullptr) - st.st_mtimespec.tv_sec) <= kLateEvents.count();
}

/// Names and change times of what is in @p path, in any order; never 0.
std::uint64_t contentsOf(const QString& path)
{
    std::uint64_t sum = 1;
    if (DIR* d = ::opendir(QFile::encodeName(path).constData())) {
        while (const dirent* e = ::readdir(d)) {
            const QByteArrayView name(e->d_name);
            struct stat st{};
            // "." and "..": the folder's own times move with what changes in it or beside it
            if (name == "." || name == ".." || ::fstatat(::dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
                continue;
            sum += qHashMulti(0, name, st.st_ino, st.st_size, st.st_ctimespec.tv_sec, st.st_ctimespec.tv_nsec);
        }
        ::closedir(d);
    }
    return sum != 0 ? sum : 1;
}

} // namespace

struct MacDirWatcher::Stream {
    MacDirWatcher* owner = nullptr;
    dispatch_queue_t queue = nullptr;
    FSEventStreamRef ref = nullptr;

    ~Stream()
    {
        if (ref) {
            FSEventStreamStop(ref);
            FSEventStreamInvalidate(ref);
        }
        if (queue) {
            // a callback may still run
            dispatch_sync_f(queue, nullptr, [](void*) {});
        }
        if (ref)
            FSEventStreamRelease(ref);
        if (queue)
            dispatch_release(queue);
    }

    static void onEvents(ConstFSEventStreamRef, void* info, size_t count, void* paths,
                         const FSEventStreamEventFlags* flags, const FSEventStreamEventId*)
    {
        MacDirWatcher* owner = static_cast<Stream*>(info)->owner;
        const auto* names = static_cast<const char* const*>(paths);
        std::vector<std::pair<QString, std::uint32_t>> events;
        events.reserve(count);
        for (size_t i = 0; i < count; ++i)
            events.emplace_back(QFile::decodeName(names[i]), flags[i]);
        QMetaObject::invokeMethod(&owner->m_context, [owner, events = std::move(events)] {
            for (const auto& [path, flag] : events)
                owner->onEvent(path, flag);
        }, Qt::QueuedConnection);
    }
};

MacDirWatcher::MacDirWatcher(std::function<void(const QString&)> changed)
    : m_changed(std::move(changed))
{
}

// The stream first: its queue posts to m_context
MacDirWatcher::~MacDirWatcher()
{
    m_stream.reset();
}

QStringList MacDirWatcher::add(const QStringList& dirs)
{
    QStringList failed;
    QStringList added;
    bool more = false;
    for (const QString& dir : dirs) {
        if (m_keys.contains(dir))
            continue;
        const QFileInfo fi(dir);
        const QString path = fi.isDir() ? fi.canonicalFilePath() : QString();
        if (path.isEmpty()) {
            failed.append(dir);
            continue;
        }
        const QString key = foldedKey(path);
        Watched& w = m_watched[key];
        more = more || w.dirs.isEmpty();
        if (w.dirs.isEmpty() && changedJustNow(path)) {
            w.before = contentsOf(path);
            w.beforeUntil = QDeadlineTimer(kLateEvents);
        }
        w.path = path;
        w.dirs.append(dir);
        m_keys.insert(dir, key);
        added.append(dir);
    }
    if (more && !restart()) {
        for (const QString& dir : std::as_const(added))
            remove(dir);
        failed += added;
        restart();   // the others as before
    }
    return failed;
}

void MacDirWatcher::remove(const QString& dir)
{
    const QString key = m_keys.take(dir);
    const auto it = m_watched.find(key);
    if (it == m_watched.end())
        return;
    it->dirs.removeOne(dir);
    // the stream still names it until the next restart: not looked up then
    if (it->dirs.isEmpty())
        m_watched.erase(it);
    if (m_watched.isEmpty())
        m_stream.reset();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

bool MacDirWatcher::restart()
{
    // From here on the new stream tells; the old one hands over what came before
    const FSEventStreamEventId since = FSEventsGetCurrentEventId();
    if (m_stream && m_stream->ref)
        FSEventStreamFlushSync(m_stream->ref);
    if (m_watched.isEmpty()) {
        m_stream.reset();
        return true;
    }

    CFMutableArrayRef paths = CFArrayCreateMutable(kCFAllocatorDefault, m_watched.size(), &kCFTypeArrayCallBacks);
    for (const Watched& w : std::as_const(m_watched)) {
        CFStringRef path = w.path.toCFString();
        CFArrayAppendValue(paths, path);
        CFRelease(path);
    }
    auto stream = std::make_unique<Stream>();
    stream->owner = this;
    stream->queue = dispatch_queue_create("emule.dirwatch", DISPATCH_QUEUE_SERIAL);
    FSEventStreamContext context{0, stream.get(), nullptr, nullptr, nullptr};
    stream->ref = FSEventStreamCreate(kCFAllocatorDefault, &Stream::onEvents, &context, paths, since, kLatencySecs,
                                      kFSEventStreamCreateFlagWatchRoot);
    CFRelease(paths);
    if (!stream->ref)
        return false;
    FSEventStreamSetDispatchQueue(stream->ref, stream->queue);
    if (!FSEventStreamStart(stream->ref))
        return false;
    m_stream = std::move(stream);
    return true;
}

void MacDirWatcher::onEvent(const QString& path, std::uint32_t flags)
{
    if (flags & kFSEventStreamEventFlagHistoryDone)
        return;
    QString key = foldedKey(path);
    while (key.size() > 1 && key.endsWith(u'/'))
        key.chop(1);
    if (flags & kFSEventStreamEventFlagRootChanged) {
        rootMoved(key);
        return;
    }
    if (flags & kFSEventStreamEventFlagMustScanSubDirs) {
        // events were merged or dropped: anything below may have changed
        const QString below = key.endsWith(u'/') ? key : key + u'/';
        const QStringList keys = m_watched.keys();
        for (const QString& k : keys)
            if (k == key || k.startsWith(below))
                report(k);
        return;
    }
    report(key);
}

void MacDirWatcher::report(const QString& key)
{
    const auto it = m_watched.find(key);
    if (it == m_watched.end() || isOld(*it))
        return;
    const QStringList dirs = it->dirs;   // the callback may add or remove
    for (const QString& dir : dirs)
        m_changed(dir);
}

bool MacDirWatcher::isOld(Watched& w)
{
    if (w.before == 0)
        return false;
    if (!w.beforeUntil.hasExpired() && contentsOf(w.path) == w.before)
        return true;
    w.before = 0;
    return false;
}

void MacDirWatcher::rootMoved(const QString& key)
{
    const auto it = m_watched.constFind(key);
    if (it == m_watched.cend())
        return;
    const QStringList dirs = it->dirs;
    // gone: forgotten, so it is watched anew once it is back
    if (!QFileInfo(it->path).isDir())
        for (const QString& dir : dirs)
            remove(dir);
    for (const QString& dir : dirs)
        m_changed(dir);
}

} // namespace eMule

#endif // Q_OS_MACOS
