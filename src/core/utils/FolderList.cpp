#include "utils/FolderList.h"

#include <algorithm>

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QStorageInfo>

#ifdef Q_OS_MACOS
#include <sys/mount.h>
#endif
#ifdef Q_OS_UNIX
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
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
        if (type == "fuse.gvfsd-fuse")
            label = QStringLiteral("GVfs");   // one mount, a folder per network share
        else if (systemMountType(type) || systemMountPath(path, home))
            continue;
        else
            label = QFileInfo(path).fileName();
        if (label.isEmpty())
            continue;
        if (isFolder && !remoteMountType(type) && !isFolder(path))
            continue;   // container file bind (/etc/hosts style)
        seen.insert(path);
        out.append({label, path, true});
    }
    std::ranges::sort(out, [](const FolderEntry& a, const FolderEntry& b) {
        return a.label.compare(b.label, Qt::CaseInsensitive) < 0;
    });
    return out;
}

PathState pathState(const QString& path)
{
    const QFileInfo info(path);
    if (!info.exists())
        return PathState::Missing;
    return info.isDir() ? PathState::Folder : PathState::File;
}

QList<FolderEntry> folderRoots()
{
    QList<FolderEntry> out;
#ifdef Q_OS_MACOS
    out.append({QStringLiteral("/"), QStringLiteral("/"), true});
    // mount table like Finder: skips nobrowse mounts (installer images, system,
    // VeraCrypt aux), keeps mounts outside /Volumes (Mountain Duck, other FUSE/NFS).
    // MNT_NOWAIT: no stat, a dead network mount does not block
    struct statfs* mounts = nullptr;
    const int n = getmntinfo(&mounts, MNT_NOWAIT);
    QList<FolderEntry> vols;
    for (int i = 0; i < n; ++i) {
        const struct statfs& m = mounts[i];
        if (m.f_flags & MNT_DONTBROWSE)
            continue;
        const QString path = QString::fromUtf8(m.f_mntonname);
        if (path == u'/' || std::ranges::find(vols, path, &FolderEntry::path) != vols.end())
            continue;
        QString label = QFileInfo(path).fileName();
        if (label.endsWith(QLatin1String(".localized")))   // Finder hides the suffix
            label.chop(10);
        if (label.isEmpty() || label.startsWith(u'.'))
            continue;
        // arrow assumed like a drive: reading each one wakes a sleeping disk
        vols.append({label, path, true});
    }
    std::ranges::sort(vols, [](const FolderEntry& a, const FolderEntry& b) {
        return a.label.compare(b.label, Qt::CaseInsensitive) < 0;
    });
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

QList<FolderEntry> subfolders(const QString& path)
{
    QList<FolderEntry> out;
    for (const DirName& d : visibleDirs(path))
        out.append({d.name, d.path, hasSubfolders(d.path)});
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
