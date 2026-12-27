#include "pch.h"
/// @file DriveTable.cpp
/// @brief Which physical drive a path is on.

#include "utils/DriveTable.h"
#include "utils/FolderMounts.h"
#include "utils/PathUtils.h"
#include "utils/TimeUtils.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if defined(Q_OS_WIN)
#include <windows.h>
#include <winioctl.h>
#include <winnetwk.h>
#ifdef _MSC_VER
#pragma comment(lib, "mpr")
#endif
#elif defined(Q_OS_LINUX)
#include <sys/statvfs.h>
#endif

namespace eMule {

namespace {

using Mounts = QList<DriveMount>;

/// The table still waits on the kernel's mount list lock (a hung network mount), so only
/// the first read is on the caller; refreshes run on a thread of their own.
struct MountTable {
    std::mutex mutex;
    std::shared_ptr<const Mounts> mounts;
    std::uint64_t loadedTick = 0;
    bool refreshing = false;
#ifdef Q_OS_WIN
    QSet<QString> shares;   ///< "\\server\share" asked for so far, not in any table there
#endif
};

constexpr std::uint64_t kMountTableRefreshMs = 30'000;

#if defined(Q_OS_LINUX) || defined(Q_OS_WIN)
/// A share that does not answer in time counts as its own drive until it does.
constexpr int kShareSizeWaitMs = 500;

/// Total size of network shares. Asking one that is down can hang for minutes: each ask
/// has a thread of its own, none is started for a share while one is still out.
class ShareSizes {
public:
    /// Asks for the ones not known yet and waits a moment for them. @p roots by key.
    void ask(const QHash<QString, QString>& roots)
    {
        std::unique_lock lock(m_state->mutex);
        // gone from the table: asked again when mounted again
        erase_if(m_state->sizes, [&](const auto& it) { return !it.value().asking && !roots.contains(it.key()); });
        QStringList started;
        for (auto it = roots.cbegin(); it != roots.cend(); ++it) {
            Size& s = m_state->sizes[it.key()];
            if (s.asking || s.bytes > 0)
                continue;
            s.asking = true;
            started.append(it.key());
            std::thread([state = m_state, key = it.key(), root = it.value()] {
                const std::uint64_t bytes = totalOf(root);
                std::lock_guard l(state->mutex);
                state->sizes[key] = {bytes, false};
                state->answered.notify_all();
            }).detach();
        }
        m_state->answered.wait_for(lock, std::chrono::milliseconds(kShareSizeWaitMs), [&] {
            return std::ranges::none_of(started, [&](const QString& key) { return m_state->sizes.value(key).asking; });
        });
    }

    std::uint64_t of(const QString& key) const
    {
        std::lock_guard lock(m_state->mutex);
        return m_state->sizes.value(key).bytes;
    }

private:
    struct Size {
        std::uint64_t bytes = 0;
        bool asking = false;
    };
    struct State {
        std::mutex mutex;
        std::condition_variable answered;
        QHash<QString, Size> sizes;
    };

    static std::uint64_t totalOf(const QString& root)
    {
#ifdef Q_OS_WIN
        const QString dir = root + QLatin1Char('\\');
        ULARGE_INTEGER total{};
        if (!GetDiskFreeSpaceExW(reinterpret_cast<LPCWSTR>(dir.utf16()), nullptr, &total, nullptr))
            return 0;
        return total.QuadPart;
#else
        struct statvfs st {};
        if (::statvfs(QFile::encodeName(root).constData(), &st) != 0)
            return 0;
        return std::uint64_t(st.f_blocks) * st.f_frsize;
#endif
    }

    std::shared_ptr<State> m_state = std::make_shared<State>();
};

/// Leaked: a thread may still be out at exit.
ShareSizes& shareSizes()
{
    static auto* const s = new ShareSizes;
    return *s;
}

QString sizeKey(const DriveMount& m)
{
    return m.path + QLatin1Char('\n') + m.source;
}

void groupAskedShares(Mounts& mounts)
{
    QHash<QString, QString> roots;
    for (const DriveMount& m : std::as_const(mounts))
        if (!shareHostOf(m).isEmpty())
            roots.insert(sizeKey(m), m.path);
    if (roots.isEmpty())
        return;
    shareSizes().ask(roots);
    groupShares(mounts, [](const DriveMount& m) { return shareSizes().of(sizeKey(m)); });
}
#endif

#if defined(Q_OS_LINUX)
/// "sda1" → "sda", "dm-3" on one disk → that disk. Several below (RAID): itself.
QString wholeDiskOf(QString name)
{
    for (int depth = 0; depth < 8; ++depth) {
        const QString dev = QFileInfo(QStringLiteral("/sys/class/block/") + name).canonicalFilePath();
        if (dev.isEmpty())
            return name;
        if (QFileInfo::exists(dev + QStringLiteral("/partition")))
            return QFileInfo(dev).dir().dirName();
        const QStringList below = QDir(dev + QStringLiteral("/slaves")).entryList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot);
        if (below.size() != 1)
            return name;
        name = below.first();
    }
    return name;
}

/// @p device "8:1" or "/dev/mapper/crypt"; empty when it is no block device.
QString diskOfDevice(const QByteArray& device)
{
    const bool isPath = device.startsWith('/');
    const QString path = isPath ? QFile::decodeName(device)
                                : QStringLiteral("/sys/dev/block/") + QString::fromLatin1(device);
    // in a container /dev may lack the node: its name is enough then
    QString name = QFileInfo(path).canonicalFilePath();
    if (name.isEmpty() && isPath)
        name = path;
    name = QFileInfo(name).fileName();
    if (name.isEmpty() || !QFileInfo::exists(QStringLiteral("/sys/class/block/") + name))
        return {};
    return wholeDiskOf(name);
}
#endif

#if defined(Q_OS_WIN)
/// The number of the disk a letter is on; no access to its data, a sleeping disk sleeps on.
std::optional<DWORD> diskNumberOf(const QString& letter)
{
    const QString device = QStringLiteral("\\\\.\\") + letter;
    const HANDLE h = CreateFileW(reinterpret_cast<LPCWSTR>(device.utf16()), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return std::nullopt;
    STORAGE_DEVICE_NUMBER number{};
    DWORD got = 0;
    const bool ok = DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &number, sizeof(number), &got, nullptr);
    CloseHandle(h);
    if (!ok || number.DeviceType != FILE_DEVICE_DISK)
        return std::nullopt;
    return number.DeviceNumber;
}

/// "Z:" → "\\nas\movies", from the connection table.
QString shareOfLetter(const QString& letter)
{
    wchar_t remote[1024] = {};
    DWORD size = 1024;
    if (WNetGetConnectionW(reinterpret_cast<LPCWSTR>(letter.utf16()), remote, &size) != NO_ERROR)
        return {};
    return QString::fromWCharArray(remote).toLower();
}

/// "C:" or "\\server\share"; empty for anything else.
QString windowsRootOf(const QString& path)
{
    const QString native = QDir::toNativeSeparators(path);
    if (native.startsWith(QLatin1String("\\\\"))) {
        const QStringList parts = native.mid(2).split(QLatin1Char('\\'));
        if (parts.size() < 2)
            return {};
        const QString share = QStringLiteral("\\\\") + parts[0] + QLatin1Char('\\') + parts[1];
        return share.toLower();
    }
    if (native.size() >= 2 && native[1] == QLatin1Char(':'))
        return native.left(2).toUpper();
    return {};
}

Mounts readMounts(const QSet<QString>& shares)
{
    Mounts mounts;
    QHash<DWORD, QString> firstOfDisk;
    const DWORD letters = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(letters & (DWORD(1) << i)))
            continue;
        const QString letter = QChar(ushort('A' + i)) + QStringLiteral(":");
        const QString root = letter + QLatin1Char('\\');
        const UINT type = GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16()));
        DriveMount m{letter, letter, {}, {}, letter};
        if (type == DRIVE_REMOTE) {
            // the same drive by letter and by \\server\share
            if (const QString share = shareOfLetter(letter); !share.isEmpty()) {
                m.source = share;
                m.drive = share;
                m.fsType = "cifs";
            }
        } else if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE) {
            // letters go up: a later partition takes the name of the first
            if (const auto disk = diskNumberOf(letter)) {
                const auto first = firstOfDisk.constFind(*disk);
                if (first == firstOfDisk.constEnd())
                    firstOfDisk.insert(*disk, letter);
                else
                    m.drive = *first;
            }
        }
        mounts.append(m);
    }
    for (const QString& share : shares)
        mounts.append(DriveMount{share, share, "cifs", {}, share});
    groupAskedShares(mounts);
    return mounts;
}
#else
Mounts readMounts()
{
    Mounts mounts;
#if defined(Q_OS_LINUX)
    QFile file(QStringLiteral("/proc/self/mountinfo"));
    if (!file.open(QIODevice::ReadOnly))
        return mounts;
    // readAll: a /proc file has size 0, so atEnd() is true before the first read
    mounts = parseMountInfo(file.readAll());
    QHash<QByteArray, QString> disks;
    const auto diskOf = [&disks](const QByteArray& device) {
        auto it = disks.constFind(device);
        if (it == disks.constEnd())
            it = disks.insert(device, diskOfDevice(device));
        return *it;
    };
    for (DriveMount& m : mounts)
        m.drive = linuxDriveOf(m, diskOf);
    groupAskedShares(mounts);
#elif defined(Q_OS_DARWIN) || defined(Q_OS_FREEBSD) || defined(Q_OS_OPENBSD)
    static const QRegularExpression wholeDisk(QStringLiteral("^/dev/(disk\\d+)"));
    QHash<QString, std::uint64_t> totals;   // the kernel's last answer, no share is asked
    for (const MountEntry& e : mountEntries()) {
        DriveMount m{e.path, QFile::decodeName(e.from), e.fsType.toLower(), {}, {}};
        // APFS: /dev/disk3s1 and /dev/disk3s5 are one physical disk
        if (const auto disk = wholeDisk.match(m.source); disk.hasMatch())
            m.drive = disk.captured(1);
        else if (m.source.startsWith(QLatin1StringView("localhost:")) || m.source.startsWith(QLatin1StringView("127.0.0.1:")))
            m.drive = m.source + u' ' + m.path;   // rclone nfsmount: every one is "localhost:/"
        else
            m.drive = m.source;
        totals.insert(m.path, e.totalBytes);
        mounts.append(m);
    }
    groupShares(mounts, [&totals](const DriveMount& m) { return totals.value(m.path); });
#endif
    sortMounts(mounts);
    return mounts;
}
#endif

/// Leaked: a refresh thread may still be stuck reading the table at exit.
MountTable& mountTable()
{
    static auto* const table = new MountTable;
    return *table;
}

std::shared_ptr<const Mounts> freshMounts()
{
#ifdef Q_OS_WIN
    QSet<QString> shares;
    {
        std::lock_guard lock(mountTable().mutex);
        shares = mountTable().shares;
    }
    return std::make_shared<const Mounts>(readMounts(shares));
#else
    return std::make_shared<const Mounts>(readMounts());
#endif
}

/// The table in memory; older than kMountTableRefreshMs: read again behind the caller.
std::shared_ptr<const Mounts> currentMounts()
{
    MountTable& table = mountTable();
    {
        std::lock_guard lock(table.mutex);
        if (table.mounts) {
            if (getTickCount() - table.loadedTick >= kMountTableRefreshMs && !table.refreshing) {
                table.refreshing = true;
                std::thread([&table] {
                    auto fresh = freshMounts();
                    std::lock_guard l(table.mutex);
                    table.mounts = std::move(fresh);
                    table.loadedTick = getTickCount();
                    table.refreshing = false;
                }).detach();
            }
            return table.mounts;
        }
    }
    // one reads, the others wait for it: all get the same answer
    static std::mutex firstRead;
    std::lock_guard first(firstRead);
    {
        std::lock_guard lock(table.mutex);
        if (table.mounts)
            return table.mounts;
    }
    auto fresh = freshMounts();
    std::lock_guard lock(table.mutex);
    table.mounts = std::move(fresh);
    table.loadedTick = getTickCount();
    return table.mounts;
}

/// mountinfo escapes space, tab, newline and backslash as octal.
QByteArray unescapeMountField(const QByteArray& raw)
{
    QByteArray out;
    out.reserve(raw.size());
    for (qsizetype i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3 < raw.size()) {
            bool ok = false;
            const int c = raw.mid(i + 1, 3).toInt(&ok, 8);
            if (ok) {
                out.append(static_cast<char>(c));
                i += 3;
                continue;
            }
        }
        out.append(raw[i]);
    }
    return out;
}

} // namespace

QString driveOfPath(const QString& path)
{
    // C:\\Cloud mounted into a folder is not C:
    if (const auto mount = folderMountOf(path))
        return QStringLiteral("mount:") + mount->root;
#ifdef Q_OS_WIN
    const QString root = windowsRootOf(path);
    if (root.isEmpty())
        return {};
    auto mounts = currentMounts();
    auto it = std::ranges::find(*mounts, root, &DriveMount::path);
    if (it == mounts->cend() && root.startsWith(QLatin1Char('\\'))) {
        // a share seen for the first time: the table is read again with it, once
        MountTable& table = mountTable();
        bool isNew = false;
        {
            std::lock_guard lock(table.mutex);
            isNew = !table.shares.contains(root);
            table.shares.insert(root);
        }
        if (isNew) {
            mounts = freshMounts();
            std::lock_guard lock(table.mutex);
            table.mounts = mounts;
            table.loadedTick = getTickCount();
        }
        it = std::ranges::find(*mounts, root, &DriveMount::path);
    }
    return it == mounts->cend() ? root : it->drive;
#else
    if (!path.startsWith(QLatin1Char('/')))
        return {};
    const auto mounts = currentMounts();
    const DriveMount* mount = mountHolding(*mounts, path);
    return mount ? mount->drive : QString();
#endif
}

QString shareHostOf(const DriveMount& mount)
{
    static const QSet<QByteArray> kSmb{"smbfs", "cifs", "smb2", "smb3", "afpfs"};
    static const QSet<QByteArray> kNfs{"nfs", "nfs4"};
    const QString& src = mount.source;
    QString host;
    if (kSmb.contains(mount.fsType)) {
        const bool unc = src.startsWith(QLatin1String("\\\\"));
        if (!unc && !src.startsWith(QLatin1String("//")))
            return {};
        host = src.mid(2).section(unc ? u'\\' : u'/', 0, 0);
        if (!unc)
            host = host.mid(host.lastIndexOf(u'@') + 1);   // "user:pass@nas"; UNC has none ("nas@SSL")
    } else if (kNfs.contains(mount.fsType)) {
        const qsizetype end = src.indexOf(QLatin1String(":/"));
        if (end <= 0)
            return {};
        host = src.left(end);
    } else {
        return {};
    }
    host = host.toLower();
    // tunnels and WinFsp's stand-ins for a server name: any number of clouds behind one
    static const QSet<QString> kNoServer{
        QStringLiteral("localhost"), QStringLiteral("127.0.0.1"), QStringLiteral("::1"), QStringLiteral("[::1]"),
        QStringLiteral("server"), QStringLiteral("sshfs"), QStringLiteral("sshfs.r"), QStringLiteral("sshfs.k"),
        QStringLiteral("sshfs.kr")};
    if (kNoServer.contains(host))
        return {};
    // one NAS, mounted by its Bonjour name and by its plain one
    for (const QLatin1String tail : {QLatin1String("._smb._tcp.local"), QLatin1String("._afpovertcp._tcp.local"),
                                     QLatin1String(".local")}) {
        if (host.size() > tail.size() && host.endsWith(tail)) {
            host.chop(tail.size());
            break;
        }
    }
    return host;
}

void groupShares(QList<DriveMount>& mounts, const std::function<std::uint64_t(const DriveMount&)>& totalBytes)
{
    const auto groupOf = [&](const DriveMount& m) -> std::pair<QString, quint64> {
        const QString host = shareHostOf(m);
        return {host, host.isEmpty() ? 0 : quint64(totalBytes(m))};
    };
    // named after the first by name, whatever order the shares were mounted in
    QHash<std::pair<QString, quint64>, QString> names;
    std::vector<std::pair<QString, quint64>> groups;
    for (const DriveMount& m : std::as_const(mounts)) {
        const auto& group = groups.emplace_back(groupOf(m));
        if (group.second == 0)
            continue;
        QString& name = names[group];
        if (name.isEmpty() || m.drive < name)
            name = m.drive;
    }
    for (qsizetype i = 0; i < mounts.size(); ++i)
        if (groups[std::size_t(i)].second != 0)
            mounts[i].drive = names.value(groups[std::size_t(i)]);
}

void sortMounts(QList<DriveMount>& mounts)
{
    std::ranges::reverse(mounts);
    std::ranges::stable_sort(mounts, [](const DriveMount& a, const DriveMount& b) { return a.path.size() > b.path.size(); });
}

const DriveMount* mountHolding(const QList<DriveMount>& mounts, const QString& path)
{
#if defined(Q_OS_MACOS)
    constexpr auto cs = Qt::CaseInsensitive;   // as PathUtils
#else
    constexpr auto cs = Qt::CaseSensitive;
#endif
    for (const DriveMount& m : mounts) {
        if (m.path == QLatin1String("/")
            || (path.startsWith(m.path, cs) && (path.size() == m.path.size() || path.at(m.path.size()) == u'/')))
            return &m;
    }
    return nullptr;
}

QList<DriveMount> parseMountInfo(const QByteArray& text)
{
    QList<DriveMount> mounts;
    for (const QByteArray& line : text.split('\n')) {
        // id parent major:minor root mountpoint options [optional...] - type source superoptions
        const QList<QByteArray> fields = line.split(' ');
        if (fields.size() < 5)
            continue;
        DriveMount m;
        m.device = fields[2];
        m.path = QFile::decodeName(unescapeMountField(fields[4]));
        if (const qsizetype dash = fields.indexOf("-", 5); dash > 0) {
            m.fsType = fields.value(dash + 1).toLower();
            m.source = QFile::decodeName(unescapeMountField(fields.value(dash + 2)));
        }
        mounts.append(m);
    }
    return mounts;
}

QString linuxDriveOf(const DriveMount& mount, const std::function<QString(const QByteArray&)>& diskOf)
{
    if (mount.fsType == "zfs")   // every dataset has a device number of its own
        return QStringLiteral("zfs:") + mount.source.section(u'/', 0, 0);
    if (const QString disk = diskOf(mount.device); !disk.isEmpty())
        return disk;
    // btrfs: a number of its own too, the source names the disk
    if (mount.source.startsWith(QLatin1String("/dev/"))) {
        if (const QString disk = diskOf(QFile::encodeName(mount.source)); !disk.isEmpty())
            return disk;
    }
    return QStringLiteral("dev:") + QString::fromLatin1(mount.device);
}

} // namespace eMule
