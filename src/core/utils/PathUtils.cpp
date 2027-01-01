#include "pch.h"
/// @file PathUtils.cpp
/// @brief Portable path utility implementations.

#include "PathUtils.h"
#include "FolderMounts.h"
#include "utils/DiskPool.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QStandardPaths>
#include <QRegularExpression>
#include <QStorageInfo>
#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <filesystem>
#include <system_error>
#include <utility>

#if defined(Q_OS_WIN)
#include <fcntl.h>
#include <io.h>
#include <qt_windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(Q_OS_MACOS) || defined(Q_OS_FREEBSD) || defined(Q_OS_OPENBSD)
#include <sys/param.h>
#include <sys/mount.h>
#endif

namespace eMule {

#if defined(Q_OS_MACOS) || defined(Q_OS_FREEBSD) || defined(Q_OS_OPENBSD)
QList<MountEntry> mountEntries()
{
    QList<MountEntry> out;
    // getfsstat, not getmntinfo: that one fills a static buffer, not thread safe
    const int n = ::getfsstat(nullptr, 0, MNT_NOWAIT);
    if (n <= 0)
        return out;
    std::vector<struct statfs> buf(std::size_t(n) + 4);
    const int got = ::getfsstat(buf.data(), int(buf.size() * sizeof(struct statfs)), MNT_NOWAIT);
    for (int i = 0; i < got; ++i) {
        const struct statfs& m = buf[std::size_t(i)];
        out.append({QFile::decodeName(m.f_mntonname), QByteArray(m.f_mntfromname),
                    QByteArray(m.f_fstypename), std::uint64_t(m.f_flags),
                    std::uint64_t(m.f_blocks) * std::uint64_t(m.f_bsize)});
    }
    return out;
}
#endif

namespace {

struct MountPoint {
    QString path;
    QByteArray fsType;
};

/// Mount points from the kernel's table, longest first. Read without touching any disk
/// (MNT_NOWAIT, /proc/self/mounts): a busy or sleeping disk cannot stall the caller.
/// Cached a short while, any thread. Empty on Windows or when the table cannot be read.
QList<MountPoint> mountPoints()
{
#if defined(Q_OS_WIN)
    return {};
#else
    static constexpr qint64 kRefreshMs = 2000;
    static QMutex mutex;
    static QList<MountPoint> cached;
    static QElapsedTimer readAt;   // monotonic: a clock set back must not freeze the table
    QMutexLocker locker(&mutex);
    if (readAt.isValid() && readAt.elapsed() < kRefreshMs)
        return cached;
    QList<MountPoint> points;
#if defined(Q_OS_MACOS) || defined(Q_OS_FREEBSD) || defined(Q_OS_OPENBSD)
    for (const MountEntry& m : mountEntries())
        points.append({m.path, m.fsType});
#else
    QFile f(QStringLiteral("/proc/self/mounts"));
    if (f.open(QIODevice::ReadOnly)) {
        // "dev mountpoint type ...": spaces in a mount point come as \040
        for (const QByteArray& line : f.readAll().split('\n')) {
            const QList<QByteArray> parts = line.split(' ');
            if (parts.size() < 2)
                continue;
            QByteArray mp = parts.at(1);
            QByteArray out;
            out.reserve(mp.size());
            for (qsizetype i = 0; i < mp.size(); ++i) {
                if (mp.at(i) == '\\' && i + 3 < mp.size()) {
                    bool ok = false;
                    if (const int c = mp.mid(i + 1, 3).toInt(&ok, 8); ok) {
                        out.append(char(c));
                        i += 3;
                        continue;
                    }
                }
                out.append(mp.at(i));
            }
            points.append({QFile::decodeName(out), parts.value(2)});
        }
    }
#endif
    // of two at one path the later one covers the other (autofs below the real share)
    std::ranges::reverse(points);
    std::ranges::stable_sort(points, [](const MountPoint& a, const MountPoint& b) { return a.path.size() > b.path.size(); });
    cached = points;
    readAt.start();
    return cached;
#endif
}

/// The mount point holding @p path by its name alone, no disk asked. Empty when it is
/// only the root ("/") or unknown: a symlink or a folder of the root disk may lead
/// anywhere, the caller asks the disk then.
MountPoint mountPointOf(const QString& path)
{
    if (path.isEmpty() || QDir::isRelativePath(path))
        return {};
    const QString p = QDir::cleanPath(path);
#if defined(Q_OS_MACOS)
    constexpr auto cs = Qt::CaseInsensitive;
#else
    constexpr auto cs = Qt::CaseSensitive;
#endif
    for (const MountPoint& m : mountPoints()) {
        const QString& mp = m.path;
        if (mp.isEmpty() || mp == QLatin1String("/"))
            continue;
        if (p.compare(mp, cs) == 0 || (p.startsWith(mp, cs) && p.at(mp.size()) == u'/'))
            return m;
    }
    return {};
}

} // namespace

QString mountedVolumeOf(const QString& path)
{
    return mountPointOf(path).path;
}

QStringList mountedVolumes()
{
    QStringList out;
    for (const MountPoint& m : mountPoints())
        if (!m.path.isEmpty() && m.path != QLatin1String("/"))
            out << m.path;
    return out;
}

QString appDirectory(AppDir dir)
{
    QString path;

    switch (dir) {
    case AppDir::Config:
        path = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
        break;
    case AppDir::Temp:
        path = QStandardPaths::writableLocation(QStandardPaths::TempLocation)
               + QStringLiteral("/eMule");
        break;
    case AppDir::Incoming:
        path = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
               + QStringLiteral("/Incoming");
        break;
    case AppDir::Log:
        path = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
               + QStringLiteral("/Logs");
        break;
    case AppDir::Data:
        path = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        break;
    case AppDir::Cache:
        path = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        break;
    }

    if (!path.isEmpty()) {
        QDir d(path);
        if (!d.exists())
            d.mkpath(QStringLiteral("."));
    }

    return path;
}

QString executablePath()
{
    return QCoreApplication::applicationFilePath();
}

QString executableDir()
{
    return QCoreApplication::applicationDirPath();
}

QString ensureTrailingSeparator(const QString& path)
{
    if (path.isEmpty() || path.endsWith(QChar(u'/')))
        return path;
#ifdef Q_OS_WIN
    if (path.endsWith(QChar(u'\\')))
        return path;
#endif
    return path + QChar(u'/');
}

QString removeTrailingSeparator(const QString& path)
{
    if (path.isEmpty())
        return path;

    QString result = path;
    while (result.size() > 1 && (result.endsWith(QChar(u'/'))
#ifdef Q_OS_WIN
           || result.endsWith(QChar(u'\\'))
#endif
           )) {
        result.chop(1);
    }
    return result;
}

QString canonicalPath(const QString& path)
{
    return QDir(path).canonicalPath();
}

bool pathsEqual(const QString& a, const QString& b)
{
    const QString ca = QDir(a).canonicalPath();
    const QString cb = QDir(b).canonicalPath();

    if (ca.isEmpty() || cb.isEmpty())
        return false;

#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // Windows and macOS file systems are typically case-insensitive
    return ca.compare(cb, Qt::CaseInsensitive) == 0;
#else
    return ca == cb;
#endif
}

bool samePath(const QString& a, const QString& b)
{
    if (a.isEmpty() || b.isEmpty())
        return false;
    const QString ca = QDir::cleanPath(QDir::fromNativeSeparators(a));
    const QString cb = QDir::cleanPath(QDir::fromNativeSeparators(b));
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    return ca.compare(cb, Qt::CaseInsensitive) == 0;
#else
    return ca == cb;
#endif
}

QString pathUnder(const QString& base, const QString& path)
{
    if (base.isEmpty() || path.isEmpty())
        return {};
    QString prefix = QDir::cleanPath(QDir::fromNativeSeparators(base));
    if (!prefix.endsWith(u'/'))   // a root keeps its slash: "D:/", "/"
        prefix += u'/';
    const QString p = QDir::cleanPath(QDir::fromNativeSeparators(path));
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    constexpr auto cs = Qt::CaseInsensitive;
#else
    constexpr auto cs = Qt::CaseSensitive;
#endif
    if (p.size() <= prefix.size() || !p.startsWith(prefix, cs))
        return {};
    return p.mid(prefix.size());
}

bool sameOnDisk(const QString& a, const QString& b)
{
    if (a.isEmpty() || b.isEmpty())
        return false;
    std::error_code ec;
    return std::filesystem::equivalent(QFileInfo(a).filesystemFilePath(), QFileInfo(b).filesystemFilePath(), ec) && !ec;
}

bool atOrBelowOnDisk(const QString& root, const QString& path)
{
    if (root.isEmpty() || path.isEmpty())
        return false;
    // each parent asked by identity: a text compare misses another spelling
    for (QString dir = QFileInfo(path).canonicalFilePath(); !dir.isEmpty();) {
        if (sameOnDisk(root, dir))
            return true;
        const QString parent = QFileInfo(dir).path();
        if (parent == dir)
            break;
        dir = parent;
    }
    return false;
}

const QStringList& appSecretFolders()
{
    // node keys; router keys; tracker URLs with passkeys; NZBs and archive passwords
    static const QStringList folders{QStringLiteral("ed3k"), QStringLiteral("I2P"), QStringLiteral("BT"),
                                     QStringLiteral("Usenet")};
    return folders;
}

bool holdsAppSecrets(const QString& configDir, const QString& dir)
{
    if (configDir.isEmpty() || dir.isEmpty())
        return false;
    return sameOnDisk(configDir, dir) || std::ranges::any_of(appSecretFolders(), [&](const QString& sub) {
        return atOrBelowOnDisk(QDir(configDir).filePath(sub), dir);
    });
}

std::uint64_t freeDiskSpace(const QString& path)
{
    return tryFreeDiskSpace(path).value_or(0);
}

bool volumeMissing(const QString& path)
{
    if (path.isEmpty())
        return false;
    // on a mounted volume by name: present, without a stat that waits for a busy disk
    if (!mountedVolumeOf(QFileInfo(path).absoluteFilePath()).isEmpty())
        return false;
    QString probe = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
#if defined(Q_OS_WIN)
    // "//server/share/…": the climb below ends at "/", the current drive's root, which exists
    if (probe.startsWith(QLatin1String("//")) && !probe.startsWith(QLatin1String("//?/"))
        && !probe.startsWith(QLatin1String("//./"))) {
        const qsizetype server = probe.indexOf(u'/', 2);
        const qsizetype share = server < 0 ? -1 : probe.indexOf(u'/', server + 1);
        return !QFileInfo::exists(share < 0 ? probe : probe.left(share));
    }
#endif
    while (!QFileInfo::exists(probe)) {
        const QString parent = QFileInfo(probe).absolutePath();
        if (parent == probe)
            return true;   // a drive or share root gone
        probe = parent;
        // the first folder that exists holds mounted volumes: the one below it is unplugged
        static const QRegularExpression kMountParent(
            QStringLiteral("^(/Volumes|/mnt|/media|/media/[^/]+|/run/media/[^/]+)$"));
        if (kMountParent.match(probe).hasMatch())
            return true;
    }
    return false;
}

#if defined(Q_OS_WIN)
namespace {

/// Opens the folder with @p access: the file system (or server) judges the permissions
bool folderGrants(const QString& dir, DWORD access)
{
    const std::wstring native = QDir::toNativeSeparators(QFileInfo(dir).absoluteFilePath()).toStdWString();
    const HANDLE h = CreateFileW(native.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_SHARING_VIOLATION;   // in use, not refused
    CloseHandle(h);
    return true;
}

} // namespace
#endif

bool folderReadable(const QString& dir)
{
    const QFileInfo info(dir);
#if defined(Q_OS_WIN)
    return info.isDir() && folderGrants(dir, FILE_LIST_DIRECTORY);
#else
    return info.isDir() && info.isReadable() && info.isExecutable();   // listing alone opens nothing
#endif
}

bool folderWritable(const QString& dir)
{
    const QFileInfo info(dir);
#if defined(Q_OS_WIN)
    return info.isDir() && folderGrants(dir, FILE_ADD_FILE);
#else
    return info.isDir() && info.isWritable();
#endif
}

std::optional<std::uint64_t> tryFreeDiskSpace(const QString& path)
{
    if (path.isEmpty())
        return std::nullopt;
    // the climb below would read the boot disk for an unplugged one
    if (volumeMissing(path))
        return std::nullopt;

    // ⚠️ QStorageInfo answers for a path that does not exist by being *invalid*,
    // not by resolving the volume that would hold it. A scratch or incoming
    // directory is created on first use, so asking about one before then would
    // read as "this volume cannot be measured" — and a guard acting on that
    // would park a fresh install forever. Walk up to the nearest ancestor that
    // exists; the volume is the same one either way.
    // Climbed by path rather than with QDir::cdUp(), which refuses to move into
    // a parent that does not exist either — and a scratch tree is usually
    // missing several levels at once on first use.
    QString probe = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    while (!probe.isEmpty()) {
        if (QFileInfo::exists(probe)) {
#if defined(Q_OS_WIN)
            // By directory, not by volume root: a quota or a mount below a share
            // (\\wsl.localhost\...) has less room than the root QStorageInfo asks about.
            const QString dir = QFileInfo(probe).isDir() ? probe : QFileInfo(probe).absolutePath();
            ULARGE_INTEGER avail{};
            if (GetDiskFreeSpaceExW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(dir).utf16()),
                                    &avail, nullptr, nullptr))
                return static_cast<std::uint64_t>(avail.QuadPart);
#endif
            QStorageInfo info(probe);
            if (info.isValid() && info.isReady())
                return static_cast<std::uint64_t>(info.bytesAvailable());
            return std::nullopt;
        }
        const QString parent = QFileInfo(probe).absolutePath();
        if (parent == probe)
            break;                       // reached the root without finding anything
        probe = parent;
    }
    return std::nullopt;
}

namespace {

template <class T>
struct DiskAnswers {
    struct Entry {
        T value{};
        qint64 atMs = 0;
        bool known = false;
        bool running = false;
    };
    QMutex mutex;
    QHash<QString, Entry> map;
};

bool onMainThread()
{
    const QCoreApplication* app = QCoreApplication::instance();
    return app && QThread::currentThread() == app->thread();
}

/// Last answer of @p probe for @p key, remembered @p maxAgeMs and refreshed on the
/// pool; nothing before the first. @p ageMs: how old it is. For the main thread.
template <class T, class Probe>
std::optional<T> cachedAnswer(DiskAnswers<T>& cache, const QString& key, qint64 maxAgeMs, Probe probe,
                              qint64* ageMs = nullptr)
{
    QMutexLocker locker(&cache.mutex);
    auto& e = cache.map[key];
    if ((!e.known || QDateTime::currentMSecsSinceEpoch() - e.atMs >= maxAgeMs)
        && !std::exchange(e.running, true)) {
        diskPool().start([&cache, key, probe] {
            const T v = probe(key);   // may take seconds on a stuck network drive
            QMutexLocker l(&cache.mutex);
            auto& done = cache.map[key];
            done.value = v;
            done.atMs = QDateTime::currentMSecsSinceEpoch();
            done.known = true;
            done.running = false;
        });
    }
    if (ageMs && e.known)
        *ageMs = QDateTime::currentMSecsSinceEpoch() - e.atMs;
    return e.known ? std::optional<T>(std::in_place, e.value) : std::nullopt;
}

/// Asked at once: off the main thread, or on a local disk. A mounted volume (network,
/// cloud, external) can block for minutes.
bool askDirectly(const QString& path)
{
    return !onMainThread() || !onSlowVolume(path);
}

constexpr qint64 kDiskAnswerMs = 15'000;
constexpr qint64 kFileGoneMs = 2'000;
constexpr qint64 kFileSizeMs = 60'000;

} // namespace

bool cachedDirExists(const QString& dir)
{
    if (dir.isEmpty())
        return false;
    const QString key = QDir::cleanPath(dir);
    if (askDirectly(key))
        return QDir(key).exists();
    // leaked: a pool job may still write it during static destruction
    static auto* cache = new DiskAnswers<bool>;
    // taken as there until the first answer
    return cachedAnswer(*cache, key, kDiskAnswerMs, [](const QString& d) { return QDir(d).exists(); })
        .value_or(true);
}

std::optional<qint64> cachedFileSize(const QString& path, qint64 maxAgeMs)
{
    if (path.isEmpty())
        return -1;
    const auto probe = [](const QString& p) {
        const QFileInfo fi(p);
        return fi.exists() ? fi.size() : qint64(-1);
    };
    const QString key = QDir::cleanPath(path);
    if (askDirectly(key))
        return probe(key);
    static auto* cache = new DiskAnswers<qint64>;   // leaked, as above
    qint64 ageMs = 0;
    const auto size = cachedAnswer(*cache, key, maxAgeMs, probe, &ageMs);
    if (!size || *size >= 0)
        return ageMs < kFileSizeMs ? size : std::nullopt;
    if (ageMs < kFileGoneMs)
        return size;
    (void)cachedAnswer(*cache, key, kFileGoneMs, probe);
    return std::nullopt;
}

bool cachedFileExists(const QString& path, qint64 maxAgeMs)
{
    return cachedFileSize(path, maxAgeMs).value_or(0) >= 0;
}

CachedFreeSpace cachedFreeDiskSpace(const QString& path)
{
    if (path.isEmpty())
        return {true, std::nullopt};
    const QString key = QDir::cleanPath(path);
    if (askDirectly(key))
        return {true, tryFreeDiskSpace(key)};
    static auto* cache = new DiskAnswers<std::optional<std::uint64_t>>;
    const auto known = cachedAnswer(*cache, key, kDiskAnswerMs,
                                    [](const QString& p) { return tryFreeDiskSpace(p); });
    return known ? CachedFreeSpace{true, *known} : CachedFreeSpace{};
}

bool onSlowVolume(const QString& path)
{
    if (path.isEmpty())
        return false;
    const QString abs = QFileInfo(path).absoluteFilePath();
    // listed by the user, or a cloud mount in a folder of a local drive
    if (const auto mount = folderMountOf(abs); mount && mount->remote)
        return true;
#if defined(Q_OS_WIN)
    // no mount table there: a share, mapped drive, USB stick or disc is the slow case
    if (abs.startsWith(QLatin1String("//")))
        return true;
    if (abs.size() < 2 || abs.at(1) != u':' || !abs.at(0).isLetter())
        return false;
    const std::wstring root = QStringLiteral("%1:\\").arg(abs.at(0)).toStdWString();
    switch (GetDriveTypeW(root.c_str())) {   // from the drive table, the disk is not asked
    case DRIVE_REMOTE:
    case DRIVE_REMOVABLE:
    case DRIVE_CDROM:
        return true;
    default:
        return false;
    }
#else
    return !mountedVolumeOf(abs).isEmpty();
#endif
}

bool onNetworkVolume(const QString& path)
{
    if (path.isEmpty())
        return false;
    const QString abs = QFileInfo(path).absoluteFilePath();
    if (const auto mount = folderMountOf(abs))
        return mount->remote;
#if defined(Q_OS_WIN)
    if (abs.startsWith(QLatin1String("//")))
        return true;
    if (abs.size() < 2 || abs.at(1) != u':' || !abs.at(0).isLetter())
        return false;
    const std::wstring root = QStringLiteral("%1:\\").arg(abs.at(0)).toStdWString();
    return GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;   // from the drive table
#else
    return remoteFileSystemType(mountPointOf(abs).fsType);
#endif
}

QString cachedVolumeRoot(const QString& dir)
{
    // Not mounted: remembered a short while only, the volume may come back
    static constexpr qint64 kMissingRetryMs = 30'000;
    struct Entry {
        QString root;       // empty: not mounted
        qint64 atMs = 0;
    };
    static QMutex mutex;
    static QHash<QString, Entry> roots;
    // a folder mount is its own volume; QStorageInfo names the drive it sits on (Windows)
    if (const auto mount = folderMountOf(dir))
        return mount->root;
    const QString key = QDir::cleanPath(dir).toCaseFolded();
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    {
        QMutexLocker locker(&mutex);
        if (const auto it = roots.constFind(key); it != roots.constEnd()
            && (!it->root.isEmpty() || nowMs - it->atMs < kMissingRetryMs))
            return it->root;
    }
    // the mount table first: a busy disk answered QStorageInfo after minutes for a big share
    QString root = mountedVolumeOf(dir);
    if (root.isEmpty()) {
        const QStorageInfo info(dir);   // outside the lock: may take seconds
        root = info.isValid() ? info.rootPath() : QString();
    }
    QMutexLocker locker(&mutex);
    roots.insert(key, {root, nowMs});
    return root;
}

QString volumeRootOfPath(const QString& path)
{
    if (path.isEmpty())
        return {};
    // a folder mount first, as cachedVolumeRoot(): the mount table only knows what it sits on
    if (const auto mount = folderMountOf(path))
        return volumeMissing(path) ? QString() : mount->root;
    // the mount table answers for an external disk: no stat on the main thread
    if (QString mp = mountedVolumeOf(QFileInfo(path).absoluteFilePath()); !mp.isEmpty())
        return mp;
    if (volumeMissing(path))
        return {};
    // QStorageInfo of a folder not made yet is invalid: ask its nearest parent
    QString probe = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    while (!QFileInfo::exists(probe)) {
        const QString parent = QFileInfo(probe).absolutePath();
        if (parent == probe)
            return {};
        probe = parent;
    }
    return cachedVolumeRoot(probe);
}

QString tempDirOnVolumeOf(const QStringList& tempDirs, const QString& dir)
{
    for (const QString& t : tempDirs)
        if (!t.isEmpty() && samePath(t, dir))
            return t;
    const QString root = volumeRootOfPath(dir);
    if (root.isEmpty())
        return {};
    for (const QString& t : tempDirs)
        if (!t.isEmpty() && volumeRootOfPath(t) == root)
            return t;
    return {};
}

QString tempDirForDest(const QStringList& tempDirs, const QString& destDir)
{
    if (tempDirs.size() < 2)
        return tempDirs.value(0);   // nothing to choose: no disk is asked
    if (QString t = tempDirOnVolumeOf(tempDirs, destDir); !t.isEmpty())
        return t;
    for (const QString& t : tempDirs)
        if (!t.isEmpty() && !volumeMissing(t))
            return t;
    return tempDirs.first();
}

std::uint64_t diskFileSize(const QString& path)
{
    if (path.isEmpty())
        return 0;
#if defined(Q_OS_WIN)
    DWORD high = 0;
    const DWORD low = GetCompressedFileSizeW(
        reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(path).utf16()), &high);
    if (low != INVALID_FILE_SIZE || GetLastError() == NO_ERROR)
        return (static_cast<std::uint64_t>(high) << 32) | low;
    return static_cast<std::uint64_t>(std::max<qint64>(0, QFileInfo(path).size()));
#else
    struct stat st{};
    if (::stat(QFile::encodeName(path).constData(), &st) != 0)
        return 0;
    return static_cast<std::uint64_t>(st.st_blocks) * 512u;   // st_blocks is 512-byte units
#endif
}

bool isDiskFullError(const QFileDevice& file)
{
    if (file.error() == QFileDevice::ResourceError)
        return true;
#if defined(Q_OS_WIN)
    // The engine stores qt_error_string() of the failed WriteFile and nothing else.
    if (file.error() == QFileDevice::WriteError) {
        const QString text = file.errorString();
        for (const DWORD code : {DWORD(ERROR_DISK_FULL), DWORD(ERROR_HANDLE_DISK_FULL),
                                 DWORD(ERROR_DISK_QUOTA_EXCEEDED)}) {
            if (text == qt_error_string(static_cast<int>(code)))
                return true;
        }
    }
#endif
    return false;
}

QString sanitizeFilename(const QString& name)
{
    QString result = name;

    // Replace characters that are invalid on common file systems
    static constexpr std::array invalidChars = {
        u'/', u'\\', u':', u'*', u'?', u'"', u'<', u'>', u'|'
    };
    for (auto ch : invalidChars) {
        result.replace(QChar(ch), QChar(u'_'));
    }

    // Remove leading/trailing spaces and dots (Windows disallows trailing dots)
    while (!result.isEmpty() && (result.front() == QChar(u' ') || result.front() == QChar(u'.')))
        result.removeFirst();
    while (!result.isEmpty() && (result.back() == QChar(u' ') || result.back() == QChar(u'.')))
        result.removeLast();

    return result;
}

bool preallocateFile(QFile& file, std::uint64_t size)
{
    if (!file.isOpen() || size == 0)
        return false;
#if defined(Q_OS_WIN)
    const HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    if (h == INVALID_HANDLE_VALUE)
        return false;
    FILE_ALLOCATION_INFO info{};
    info.AllocationSize.QuadPart = static_cast<LONGLONG>(size);
    return SetFileInformationByHandle(h, FileAllocationInfo, &info, sizeof(info)) != 0;
#elif defined(Q_OS_MACOS)
    fstore_t store{F_ALLOCATECONTIG | F_ALLOCATEALL, F_PEOFPOSMODE, 0, static_cast<off_t>(size), 0};
    if (fcntl(file.handle(), F_PREALLOCATE, &store) != -1)
        return true;
    store.fst_flags = F_ALLOCATEALL;   // contiguous was too much to ask
    return fcntl(file.handle(), F_PREALLOCATE, &store) != -1;
#elif defined(Q_OS_LINUX)
    // fallocate, not posix_fallocate: that one writes zeroes over the whole file where the
    // file system cannot reserve (FAT, SMB, FUSE), minutes on a large one
    return ::fallocate(file.handle(), 0, 0, static_cast<off_t>(size)) == 0;
#else
    return false;
#endif
}

QString nativeLongPath(const QString& path)
{
#if defined(Q_OS_WIN)
    QString native = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
    if (native.size() >= MAX_PATH && !native.startsWith(QStringLiteral("\\\\?\\"))) {
        if (native.startsWith(QStringLiteral("\\\\")))
            native = QStringLiteral("\\\\?\\UNC") + native.mid(1);
        else
            native.prepend(QStringLiteral("\\\\?\\"));
    }
    return native;
#else
    return path;
#endif
}

bool openReadShared(QFile& file, bool sequential)
{
#if defined(Q_OS_WIN)
    // MFC shares all three (srchybrid/UploadDiskIOThread.cpp:147)
    const QString native = nativeLongPath(file.fileName());
    const HANDLE handle = ::CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                        OPEN_EXISTING, sequential ? FILE_FLAG_SEQUENTIAL_SCAN : 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDONLY | _O_BINARY);
    if (fd == -1) {
        ::CloseHandle(handle);
        return false;
    }
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::_close(fd);   // closes the handle too
        return false;
    }
    return true;
#else
    (void)sequential;
    return file.open(QIODevice::ReadOnly);
#endif
}

bool markFileSparse(QFile& file)
{
#if defined(Q_OS_WIN)
    if (!file.isOpen())
        return false;
    const HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    if (h == INVALID_HANDLE_VALUE)
        return false;
    DWORD returned = 0;   // fails on FAT32 / exFAT
    return DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr) != 0;
#else
    Q_UNUSED(file);
    return false;
#endif
}

bool punchFileHole(QFile& file, qint64 offset, qint64 len)
{
    // whole file system blocks only (macOS refuses others)
    constexpr qint64 kAlign = 16384;
    const qint64 from = (offset + kAlign - 1) / kAlign * kAlign;
    const qint64 to = (offset + len) / kAlign * kAlign;
    if (!file.isOpen() || to <= from)
        return false;
#if defined(Q_OS_WIN)
    const HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(file.handle()));
    if (h == INVALID_HANDLE_VALUE)
        return false;
    FILE_ZERO_DATA_INFORMATION z{};
    z.FileOffset.QuadPart = from;
    z.BeyondFinalZero.QuadPart = to;
    DWORD returned = 0;   // sparse files only give the space back
    return DeviceIoControl(h, FSCTL_SET_ZERO_DATA, &z, sizeof(z), nullptr, 0, &returned, nullptr) != 0;
#elif defined(Q_OS_MACOS)
    fpunchhole_t p{};
    p.fp_offset = from;
    p.fp_length = to - from;
    return ::fcntl(file.handle(), F_PUNCHHOLE, &p) == 0;
#elif defined(Q_OS_LINUX) && defined(FALLOC_FL_PUNCH_HOLE)
    return ::fallocate(file.handle(), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off_t(from), off_t(to - from)) == 0;
#else
    return false;
#endif
}

QString findBundledFile(const char* envVar, const QStringList& names, const QString& buildTreeRel)
{
    if (const QString env = qEnvironmentVariable(envVar); !env.isEmpty() && QFileInfo(env).isFile())
        return env;
    const QDir app(QCoreApplication::applicationDirPath());
    for (const QString& rel : names)
        if (const QString p = app.filePath(rel); QFileInfo(p).isFile())
            return QDir::cleanPath(p);
    if (buildTreeRel.isEmpty())
        return {};
    // the app dir first: Windows builds put the binaries in the build root
    QDir up = app;
    for (int i = 0; i <= 6; ++i) {
        if (const QString p = up.filePath(buildTreeRel); QFileInfo(p).isFile())
            return QDir::cleanPath(p);
        if (!up.cdUp())
            break;
    }
    return {};
}

} // namespace eMule
