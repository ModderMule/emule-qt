#include "utils/FolderMounts.h"

#include <algorithm>

#include <QDir>
#include <QHash>
#include <QReadWriteLock>
#include <QSet>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace eMule {

namespace {

#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
constexpr bool kCaseSensitive = false;
#else
constexpr bool kCaseSensitive = true;
#endif

struct Registry {
    QReadWriteLock lock;
    QList<FolderMount> manual;
    QList<FolderMount> detected;
};

Registry& registry()
{
    static Registry r;
    return r;
}

QString cleanRoot(const QString& path)
{
    QString p = QDir::cleanPath(QDir::fromNativeSeparators(path.trimmed()));
    if (p.size() > 1 && p.endsWith(u'/') && !p.endsWith(QLatin1String(":/")))
        p.chop(1);
    return p;
}

bool under(const QString& path, const QString& root, Qt::CaseSensitivity cs)
{
    if (!path.startsWith(root, cs))
        return false;
    return path.size() == root.size() || root.endsWith(u'/') || path.at(root.size()) == u'/';
}

#ifdef Q_OS_WIN
struct VolumeId {
    DWORD serial = 0;
    QByteArray fsName;
    bool ok = false;
};

// Opens the folder (follows the reparse point) and asks which volume answers
VolumeId volumeOf(const QString& path)
{
    VolumeId id;
    const QString native = QDir::toNativeSeparators(path);
    const HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return id;
    wchar_t fs[MAX_PATH + 1] = {};
    id.ok = GetVolumeInformationByHandleW(h, nullptr, 0, &id.serial, nullptr, nullptr, fs, MAX_PATH + 1) != FALSE;
    CloseHandle(h);
    id.fsName = QString::fromWCharArray(fs).toLower().toUtf8();
    return id;
}

// Walks from the drive root down; stops at the first mount (nothing below it is read).
// @p unsure: folders that did not answer, no word on whether a mount is there
std::optional<FolderMount> findMount(const QString& dir, QHash<QString, std::optional<FolderMount>>& seen,
                                     QHash<QString, VolumeId>& drives, QSet<QString>& unsure)
{
    const QString clean = cleanRoot(dir);
    if (clean.size() < 3 || clean.at(1) != u':' || clean.at(2) != u'/')
        return std::nullopt;   // UNC or relative: a share is its own drive already
    const QString drive = clean.left(3);
    const QString driveKey = drive.toLower();
    QString prefix = drive;
    for (const QString& part : clean.mid(3).split(u'/', Qt::SkipEmptyParts)) {
        if (!prefix.endsWith(u'/'))
            prefix += u'/';
        prefix += part;
        const QString key = prefix.toLower();
        if (const auto it = seen.constFind(key); it != seen.constEnd()) {
            if (*it)
                return *it;
            continue;
        }
        const DWORD attrs = GetFileAttributesW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(prefix).utf16()));
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            seen.insert(key, std::nullopt);
            unsure.insert(key);
            return std::nullopt;   // not there (yet), or the mount is down
        }
        std::optional<FolderMount> found;
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
            if (!drives.contains(driveKey))
                drives.insert(driveKey, volumeOf(drive));
            const VolumeId root = drives.value(driveKey);
            const VolumeId here = volumeOf(prefix);
            // a junction to another folder of the same drive is no mount
            if (root.ok && here.ok && (here.serial != root.serial || here.fsName != root.fsName))
                found = FolderMount{prefix, here.fsName, remoteFileSystemType(here.fsName)};
            else if (!root.ok || !here.ok)
                unsure.insert(key);
        }
        seen.insert(key, found);
        if (found)
            return found;
    }
    return std::nullopt;
}
#endif

} // namespace

bool remoteFileSystemType(const QByteArray& type)
{
    const QByteArray t = type.toLower();
    static const QSet<QByteArray> kNetwork{
        "nfs", "nfs4", "smbfs", "cifs", "smb2", "smb3", "afpfs", "webdav", "davfs",
        "sshfs", "9p", "ncpfs", "ceph", "glusterfs", "afs",
        "macfuse", "osxfuse", "osxfusefs",   // macOS: rclone mount, any macFUSE file system
        "rclone"};                           // Windows: rclone on WinFsp names its volume so
    // FUSE on Linux: rclone, s3fs, gcsfuse, sshfs, gvfs... polled; local ones (stacked
    // or encrypted views of a local disk) keep the watch
    static const QSet<QByteArray> kLocalFuse{
        "fuse.mergerfs", "fuse.encfs", "fuse.gocryptfs", "fuse.cryfs", "fuse.securefs",
        "fuse.bindfs", "fuse.unionfs", "fuse.unionfs-fuse", "fuse.fuse-overlayfs",
        "fuse.squashfuse", "fuse.ciopfs", "fuse.lxcfs", "fuse.portal", "fuse.snapfuse",
        "fuse.appimagefs"};
    if (kNetwork.contains(t))
        return true;
    if (t.startsWith("fuse.") || t.startsWith("fuse-"))
        return !kLocalFuse.contains(t);
    return t == "fuse" || t.startsWith("winfsp");   // WinFsp-FUSE default names
}

void setManualFolderMounts(const QStringList& folders)
{
    QList<FolderMount> list;
    for (const QString& f : folders) {
        const QString root = cleanRoot(f);
        if (root.isEmpty() || root == u'.' || root == u'/')
            continue;
        if (std::ranges::find(list, root, &FolderMount::root) == list.end())
            list.append({root, {}, true});
    }
    QWriteLocker locker(&registry().lock);
    registry().manual = std::move(list);
}

void detectFolderMounts(const QStringList& dirs)
{
#ifdef Q_OS_WIN
    QHash<QString, std::optional<FolderMount>> seen;
    QHash<QString, VolumeId> drives;   // per call: a drive letter may hold another disk later
    QList<FolderMount> found;
    QSet<QString> cleared;   // walked past a former mount: it is gone
    QSet<QString> unsure;
    for (const QString& dir : dirs) {
        if (const auto m = findMount(dir, seen, drives, unsure)) {
            if (std::ranges::find(found, m->root, &FolderMount::root) == found.end())
                found.append(*m);
        }
    }
    for (auto it = seen.cbegin(); it != seen.cend(); ++it)
        if (!it.value() && !unsure.contains(it.key()))
            cleared.insert(it.key());
    QWriteLocker locker(&registry().lock);
    auto& detected = registry().detected;
    detected.removeIf([&](const FolderMount& m) { return cleared.contains(m.root.toLower()); });
    for (const FolderMount& m : found) {
        const auto it = std::ranges::find_if(detected, [&](const FolderMount& d) {
            return d.root.compare(m.root, Qt::CaseInsensitive) == 0;
        });
        if (it != detected.end())
            *it = m;
        else
            detected.append(m);
    }
#else
    Q_UNUSED(dirs)
#endif
}

std::optional<FolderMount> folderMountOf(const QString& path)
{
    if (path.isEmpty())
        return std::nullopt;
    QReadLocker locker(&registry().lock);
    const Registry& r = registry();
    if (r.manual.isEmpty() && r.detected.isEmpty())
        return std::nullopt;
    const auto manual = folderMountIn(r.manual, path, kCaseSensitive);
    const auto detected = folderMountIn(r.detected, path, kCaseSensitive);
    if (manual && detected)
        return manual->root.size() >= detected->root.size() ? manual : detected;
    return manual ? manual : detected;
}

std::optional<FolderMount> folderMountIn(const QList<FolderMount>& mounts, const QString& path,
                                         bool caseSensitive)
{
    const QString p = cleanRoot(path);
    const Qt::CaseSensitivity cs = caseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive;
    const FolderMount* best = nullptr;
    for (const FolderMount& m : mounts)
        if (under(p, m.root, cs) && (!best || m.root.size() > best->root.size()))
            best = &m;
    if (!best)
        return std::nullopt;
    return *best;
}

void clearFolderMounts()
{
    QWriteLocker locker(&registry().lock);
    registry().manual.clear();
    registry().detected.clear();
}

void addDetectedFolderMount(const FolderMount& mount)
{
    FolderMount m = mount;
    m.root = cleanRoot(m.root);
    QWriteLocker locker(&registry().lock);
    registry().detected.append(m);
}

} // namespace eMule
