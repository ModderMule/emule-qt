#include "utils/FolderList.h"
#include "utils/FolderMounts.h"
#include "utils/PathUtils.h"

#include <algorithm>

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QStorageInfo>
#include <QUrl>

#ifdef Q_OS_MACOS
#include <sys/mount.h>
#endif
#ifdef Q_OS_UNIX
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace eMule {

namespace {

// Calls @p visit(name, path) for each visible, readable subfolder of @p path until it
// returns false. POSIX: readdir's d_type, a stat only for links and dirs. QDirIterator
// stats every entry, files too: a cold APFS USB disk took >1 min for 150 subfolders
// holding 18k files (the arrow check reads each one); warm 145 ms vs 8 ms.
#ifdef Q_OS_MACOS
constexpr bool kStatDirs = true;    // st_flags tells Finder-hidden
#else
constexpr bool kStatDirs = false;
#endif

template <typename Visit>
void forEachVisibleDir(const QString& path, Visit visit)
{
#ifdef Q_OS_UNIX
    const QByteArray dirPath = QFile::encodeName(path);
    DIR* dir = opendir(dirPath.constData());
    if (!dir)
        return;
    const QString prefix = path.endsWith(u'/') ? path : path + u'/';
    while (const dirent* e = readdir(dir)) {
        if (e->d_name[0] == '.')   // also "." and ".."
            continue;
        if (e->d_type != DT_DIR && e->d_type != DT_LNK && e->d_type != DT_UNKNOWN)
            continue;   // a file: no stat
        const QByteArray full = dirPath + (dirPath.endsWith('/') ? "" : "/") + e->d_name;
        struct stat st {};
        if (e->d_type != DT_DIR || kStatDirs) {
            if (stat(full.constData(), &st) != 0 || !S_ISDIR(st.st_mode))
                continue;   // a file, or a dangling link
        }
#ifdef Q_OS_MACOS
        if (st.st_flags & UF_HIDDEN)   // Finder-hidden, as QDir without Hidden
            continue;
#endif
        if (access(full.constData(), R_OK) != 0)
            continue;
        QString name = QFile::decodeName(e->d_name);
#ifdef Q_OS_MACOS
        name = name.normalized(QString::NormalizationForm_C);   // as QDir hands it; keys match shared dirs
#endif
        if (!visit(name, prefix + name))
            break;
    }
    closedir(dir);
#else
    // Windows: FindNextFile hands the attributes along, no extra read per entry
    QDirIterator it(path, QDir::Dirs | QDir::NoDotAndDotDot);
    while (it.hasNext()) {
        it.next();
        if (!it.fileName().startsWith(u'.') && it.fileInfo().isReadable()
            && !visit(it.fileName(), it.filePath()))
            break;
    }
#endif
}

struct DirName {
    QString name;
    QString path;
};

QList<DirName> visibleDirs(const QString& path)
{
    QList<DirName> out;
    forEachVisibleDir(path, [&out](const QString& name, const QString& full) {
        out.append({name, full});
        return true;
    });
    std::ranges::sort(out, [](const DirName& a, const DirName& b) {
        return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
    });
    return out;
}

void walk(const QString& dir, QStringList& out, QSet<QString>& walked, int cap)
{
    if (out.size() >= cap)
        return;
    const QString canonical = QFileInfo(dir).canonicalFilePath();
    if (canonical.isEmpty() || walked.contains(canonical))
        return;   // dangling link or a loop
    walked.insert(canonical);
    out.append(dir);
    for (const DirName& d : visibleDirs(dir))
        walk(d.path, out, walked, cap);
}

// /proc/mounts escapes space, tab, newline, backslash as \ooo
QString unescapeMount(const QByteArray& field)
{
    QByteArray out;
    out.reserve(field.size());
    for (qsizetype i = 0; i < field.size(); ++i) {
        if (field[i] == '\\' && i + 3 < field.size()) {
            bool ok = false;
            const int c = field.mid(i + 1, 3).toInt(&ok, 8);
            if (ok) {
                out.append(char(c));
                i += 3;
                continue;
            }
        }
        out.append(field[i]);
    }
    return QString::fromUtf8(out);
}

bool systemMountType(const QByteArray& type)
{
    static const QSet<QByteArray> types{
        "proc", "sysfs", "devtmpfs", "devpts", "tmpfs", "ramfs", "cgroup", "cgroup2",
        "securityfs", "pstore", "debugfs", "tracefs", "configfs", "fusectl", "mqueue",
        "hugetlbfs", "bpf", "autofs", "binfmt_misc", "squashfs", "overlay", "nsfs",
        "efivarfs", "rpc_pipefs", "nfsd", "selinuxfs", "fuse.portal", "fuse.snapfuse"};
    return types.contains(type);
}

// GIO's rule: paths of the OS itself are no volumes
bool systemMountPath(const QString& path, const QString& home)
{
    static const QStringList prefixes{
        QStringLiteral("/boot"), QStringLiteral("/proc"), QStringLiteral("/sys"),
        QStringLiteral("/dev"), QStringLiteral("/run"), QStringLiteral("/var"),
        QStringLiteral("/usr"), QStringLiteral("/etc"), QStringLiteral("/opt"),
        QStringLiteral("/snap"), QStringLiteral("/tmp"), QStringLiteral("/lib"),
        QStringLiteral("/home"), QStringLiteral("/root"), QStringLiteral("/srv"),
        QStringLiteral("/sbin"), QStringLiteral("/bin"), QStringLiteral("/nix")};
    // removable media and GVfs shares live below /run
    if (path.startsWith(QLatin1String("/run/media/")))
        return false;
    if (!home.isEmpty() && path.startsWith(home + u'/'))   // ~/nas: the user's own mount
        return false;
    for (const QString& p : prefixes)
        if (path == p || path.startsWith(p + u'/'))
            return true;
    return false;
}

// local mounts by name, then network shares by server and share
void sortRoots(QList<FolderEntry>& roots)
{
    std::ranges::stable_sort(roots, [](const FolderEntry& a, const FolderEntry& b) {
        if (a.server.isEmpty() != b.server.isEmpty())
            return a.server.isEmpty();
        if (const int c = a.server.compare(b.server, Qt::CaseInsensitive); c != 0)
            return c < 0;
        return a.label.compare(b.label, Qt::CaseInsensitive) < 0;
    });
}

// network and FUSE mounts: stat may hang on a dead server; never a single-file bind
bool remoteMountType(const QByteArray& type)
{
    static const QSet<QByteArray> types{"nfs", "nfs4", "cifs", "smb3", "smbfs", "9p",
                                        "afs", "ceph", "glusterfs", "davfs", "sshfs"};
    return types.contains(type) || type.startsWith("fuse");
}

} // namespace

QList<FolderEntry> linuxMountRoots(const QByteArray& procMounts, const QString& home,
                                   const std::function<bool(const QString&)>& isFolder)
{
    QList<FolderEntry> out;
    QSet<QString> seen;
    for (const QByteArray& line : procMounts.split('\n')) {
        const QList<QByteArray> f = line.simplified().split(' ');
        if (f.size() < 3)
            continue;
        const QString path = unescapeMount(f.at(1));
        const QByteArray& type = f.at(2);
        if (path == u'/' || seen.contains(path))
            continue;
        QString label;
        NetworkShare net;
        if (type == "fuse.gvfsd-fuse")
            label = QStringLiteral("GVfs");   // one mount, a folder per network share
        else if (systemMountType(type) || systemMountPath(path, home))
            continue;
        else {
            label = QFileInfo(path).fileName();
            net = networkShare(type, unescapeMount(f.at(0)));
            if (!net.share.isEmpty())
                label = net.share;
        }
        if (label.isEmpty())
            continue;
        if (isFolder && !remoteMountType(type) && !isFolder(path))
            continue;   // container file bind (/etc/hosts style)
        seen.insert(path);
        out.append({label, path, true, net.server});
    }
    sortRoots(out);
    return out;
}

NetworkShare networkShare(const QByteArray& type, const QString& source)
{
    static const QSet<QByteArray> types{"smbfs", "afpfs", "cifs", "smb3", "nfs", "nfs4",
                                        "webdav", "davfs", "fuse.sshfs", "sshfs"};
    if (!types.contains(type) || source.isEmpty())
        return {};
    QString host;
    QString rest;
    if (source.startsWith(QLatin1String("//"))) {
        // "//[domain;]user[:pw]@server/share/sub"
        const qsizetype slash = source.indexOf(u'/', 2);
        host = source.mid(2, slash < 0 ? -1 : slash - 2);
        rest = slash < 0 ? QString() : source.mid(slash + 1);
    } else if (source.contains(QLatin1String("://"))) {
        const QUrl url(source);
        host = url.host();
        rest = url.path();
    } else if (const qsizetype colon = source.indexOf(u':'); colon > 0) {
        // nfs/sshfs "[user@]host:/path"; "[v6]:/path" kept in brackets
        host = source.left(colon);
        // the first ':' can be inside "[v6]"
        if (const qsizetype open = host.lastIndexOf(u'['); open >= 0 && (open == 0 || host.at(open - 1) == u'@')
            && !host.endsWith(u']') && source.indexOf(u']') > colon)
            host = source.left(source.indexOf(u']') + 1);
        rest = source.mid(host.size() + 1);
    }
    host = host.mid(host.lastIndexOf(u'@') + 1);
    if (host.isEmpty())
        return {};
    // the share as the server names it: its last path step, %20 decoded
    QStringList steps = rest.split(u'/', Qt::SkipEmptyParts);
    QString share = steps.isEmpty() ? host : QUrl::fromPercentEncoding(steps.constLast().toUtf8());
    return {host, share};
}

PathState pathState(const QString& path)
{
    const QFileInfo info(path);
    if (!info.exists())
        return PathState::Missing;
    return info.isDir() ? PathState::Folder : PathState::File;
}

FolderStatus folderStatus(const QString& path)
{
    FolderStatus s;
    s.state = pathState(path);
    if (s.state == PathState::Missing && volumeMissing(path))
        s.state = PathState::Offline;
    if (s.state != PathState::Folder)
        return s;
    const QFileInfo info(path);
    s.readable = info.isReadable();
#ifdef Q_OS_UNIX
    s.readable = s.readable && info.isExecutable();   // listing alone opens nothing
#endif
    s.writable = info.isWritable();
    if (const auto bytes = tryFreeDiskSpace(path))
        s.free = static_cast<qint64>(*bytes);
    return s;
}

QList<FolderEntry> folderRoots()
{
    QList<FolderEntry> out;
#ifdef Q_OS_MACOS
    out.append({QStringLiteral("/"), QStringLiteral("/"), true});
    // mount table like Finder: skips nobrowse mounts (installer images, system,
    // VeraCrypt aux), keeps mounts outside /Volumes (Mountain Duck, other FUSE/NFS).
    // MNT_NOWAIT: no stat, a dead network mount does not block
    QList<FolderEntry> vols;
    const QList<MountEntry> mounts = mountEntries();
    for (const MountEntry& m : mounts) {
        if (m.flags & MNT_DONTBROWSE)
            continue;
        const QString path = m.path;
        if (path == u'/' || std::ranges::find(vols, path, &FolderEntry::path) != vols.end())
            continue;
        QString label = QFileInfo(path).fileName();
        if (label.endsWith(QLatin1String(".localized")))   // Finder hides the suffix
            label.chop(10);
        if (label.isEmpty() || label.startsWith(u'.'))
            continue;
        // a NAS share goes under its server like Finder's Locations, wherever it is
        // mounted: two NAS often share names ("Multimedia" on both)
        const NetworkShare net = networkShare(m.fsType, QString::fromUtf8(m.from));
        if (!net.share.isEmpty())
            label = net.share;
        // arrow assumed like a drive: reading each one wakes a sleeping disk
        vols.append({label, path, true, net.server});
    }
    sortRoots(vols);
    out.append(vols);
#elif defined(Q_OS_LINUX)
    out.append({QStringLiteral("/"), QStringLiteral("/"), true});
    // reads the kernel table only: no stat, a dead NFS mount does not block
    if (QFile f(QStringLiteral("/proc/self/mounts")); f.open(QIODevice::ReadOnly))
        out.append(linuxMountRoots(f.readAll(), QDir::homePath(),
                                   [](const QString& p) { return QFileInfo(p).isDir(); }));
#else
    for (const QFileInfo& fi : QDir::drives()) {
        const QString path = fi.absoluteFilePath();
        QString label = path;
        // "Data (E:)" like the shell; "/" stays "/"
        if (label.size() > 1 && label.endsWith(u'/')) {
            label.chop(1);
            if (const QString volume = QStorageInfo(path).name(); !volume.isEmpty())
                label = QStringLiteral("%1 (%2)").arg(volume, label);
        }
        out.append({label, path, true});
    }
#endif
    return out;
}

QStringList visibleSubfolders(const QString& path)
{
    QStringList out;
    for (const DirName& d : visibleDirs(path))
        out.append(d.path);
    return out;
}

QStringList visibleFiles(const QString& path)
{
    QStringList out;
#ifdef Q_OS_UNIX
    const QByteArray dirPath = QFile::encodeName(path);
    DIR* dir = opendir(dirPath.constData());
    if (!dir)
        return out;
    while (const dirent* e = readdir(dir)) {
        if (e->d_name[0] == '.')
            continue;
        if (e->d_type != DT_REG) {
            if (e->d_type != DT_LNK && e->d_type != DT_UNKNOWN)
                continue;
            struct stat st {};
            const QByteArray full = dirPath + '/' + e->d_name;
            if (stat(full.constData(), &st) != 0 || !S_ISREG(st.st_mode))
                continue;
        }
        QString name = QFile::decodeName(e->d_name);
#ifdef Q_OS_MACOS
        name = name.normalized(QString::NormalizationForm_C);
#endif
        out.append(name);
    }
    closedir(dir);
#else
    QDirIterator it(path, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot);
    while (it.hasNext()) {
        it.next();
        out.append(it.fileName());
    }
#endif
    return out;
}

QList<FolderEntry> subfolders(const QString& path)
{
    QList<FolderEntry> out;
    // network share: arrows unread, as Finder; an SMB folder's first read pulls its whole
    // listing, 52 photo folders took 10 s for the arrows, 0.01 s for the names
    const bool net = isOnNetworkShare(path);
    for (const DirName& d : visibleDirs(path))
        out.append({d.name, d.path, net || hasSubfolders(d.path)});
    return out;
}

bool hasSubfolders(const QString& path)
{
    bool found = false;
    forEachVisibleDir(path, [&found](const QString&, const QString&) {
        found = true;
        return false;   // stops at the first
    });
    return found;
}

bool isOnNetworkShare(const QString& dir)
{
    // a folder mount (C:\\Cloud) or one the user listed: QStorageInfo names the drive
    if (const auto mount = folderMountOf(dir))
        return mount->remote;
#ifdef Q_OS_WIN
    if (dir.startsWith(QLatin1String("//")) || dir.startsWith(QLatin1String("\\\\")))
        return true;
    const QStorageInfo info(dir);
    const QString root = info.rootPath();
    if (root.isEmpty())
        return false;
    // rclone/WinFsp is a fixed disk unless --network-mode: its volume name tells
    return GetDriveTypeW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(root).utf16())) == DRIVE_REMOTE
        || remoteFileSystemType(info.fileSystemType());
#else
    // gvfs (desktop smb://), rclone, sshfs: any FUSE not known to be local
    return remoteFileSystemType(QStorageInfo(dir).fileSystemType());
#endif
}

QStringList folderTree(const QString& root, int cap)
{
    QStringList out;
    QSet<QString> walked;
    walk(QDir::cleanPath(root), out, walked, cap);
    return out;
}

QString uncShareRoot(const QString& path)
{
    QString p = path.trimmed();
    p.replace(u'\\', u'/');
    if (!p.startsWith(QLatin1String("//")))
        return {};
    const QStringList parts = p.mid(2).split(u'/');
    if (parts.size() < 2)
        return {};
    const QString& server = parts.at(0);
    const QString& share = parts.at(1);
    // "\\?\C:\" and "\\.\pipe\" are device paths, not shares
    if (server.isEmpty() || share.isEmpty() || server == u'?' || server == u'.')
        return {};
    return QStringLiteral("//%1/%2").arg(server, share);
}

QStringList uncShareRoots(const QStringList& dirs)
{
    QStringList out;
    QSet<QString> seen;
    for (const QString& d : dirs) {
        const QString root = uncShareRoot(d);
        if (!root.isEmpty() && !seen.contains(root.toCaseFolded())) {
            seen.insert(root.toCaseFolded());
            out.append(root);
        }
    }
    std::ranges::sort(out, [](const QString& a, const QString& b) {
        return a.compare(b, Qt::CaseInsensitive) < 0;
    });
    return out;
}

QString uncLabel(const QString& root)
{
    return QString(root).replace(u'/', u'\\');
}

bool isDriveRoot(const QString& path)
{
    return path.size() >= 2 && path.size() <= 3 && path.at(0).isLetter() && path.at(1) == u':'
        && (path.size() == 2 || path.at(2) == u'/' || path.at(2) == u'\\');
}

} // namespace eMule
