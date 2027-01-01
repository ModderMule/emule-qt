#include "pch.h"
/// @file DriveWatch.cpp

#include "utils/DriveWatch.h"

#include "utils/DiskPool.h"
#include "utils/FolderList.h"
#include "utils/Log.h"
#include "utils/PathUtils.h"
#include "utils/SharedDirState.h"

#include <QFileInfo>
#include <QPointer>
#include <QRegularExpression>

#include <algorithm>
#include <utility>

namespace eMule {

namespace {
constexpr int kLookMs = 30'000;
} // namespace

DriveWatch::DriveWatch(std::function<QStringList()> folders, QObject* parent)
    : QObject(parent)
    , m_folders(std::move(folders))
    , m_mountTable(&mountedVolumes)
{
    m_timer.setInterval(kLookMs);
    connect(&m_timer, &QTimer::timeout, this, &DriveWatch::look);
}

void DriveWatch::start()
{
    m_timer.start();
    look();
}

void DriveWatch::look()
{
    updateDrives();
    for (auto it = m_drives.begin(); it != m_drives.end(); ++it) {
        Drive& d = it.value();
        if (d.probing) {
            // one job per drive: a dead share holds one thread, not one per look
            if (!d.lost && d.asked.elapsed() >= m_stuckMs)
                setLost(it.key(), d);
            continue;
        }
        d.probing = true;
        d.asked.start();
        const QString mount = m_mounts.contains(it.key()) ? it.key() : QString();
        diskPool().start([self = QPointer<DriveWatch>(this), probe = m_probe, drive = it.key(),
                          folder = d.folders.constFirst(), mount] {
            const bool gone = probe(folder, mount);
            postToMainThread([self, drive, gone] {
                if (self)
                    self->onAnswer(drive, gone);
            });
        });
    }
}

bool DriveWatch::isLost(const QString& path) const
{
    const QString key = SharedDirState::dirKey(path);
    for (auto it = m_drives.cbegin(); it != m_drives.cend(); ++it) {
        const QString drive = SharedDirState::dirKey(it.key());
        if (it->lost && (key == drive || SharedDirState::isBelowKey(key, drive)))
            return true;
    }
    return false;
}

QStringList DriveWatch::topFolders(const QStringList& folders)
{
    QStringList out;
    const SharedDirState::DirIndex all(folders);
    QSet<QString> seen;
    for (const QString& f : folders) {
        const QString key = SharedDirState::dirKey(f);
        if (key.isEmpty() || seen.contains(key))
            continue;
        seen.insert(key);
        bool below = false;
        for (QString up = SharedDirState::parentKey(key); !up.isEmpty() && !below; up = SharedDirState::parentKey(up))
            below = all.containsKey(up);
        if (!below)
            out << SharedDirState::cleanDir(f);
    }
    return out;
}

QString DriveWatch::driveByName(const QString& folder)
{
    const QString path = SharedDirState::cleanDir(folder);
#ifdef Q_OS_WIN
    if (const QString share = uncShareRoot(path); !share.isEmpty())
        return share.toLower();   // names ignore case: one share, one drive
    if (path.size() >= 2 && isDriveRoot(path.left(2)))
        return path.left(2).toUpper() + u'/';
    return {};
#else
    static const QRegularExpression kMounted(
        QStringLiteral("^(/Volumes/[^/]+|/mnt/[^/]+|/(?:run/)?media/[^/]+(?:/[^/]+)?)"));
    return kMounted.match(path).captured(1);
#endif
}

bool DriveWatch::driveGone(const QString& folder, const QString& mount)
{
    const QString now = mountedVolumeOf(folder);
    if (now.size() < mount.size())
        return true;   // unmounted; what is at the path now is the disk below
    if (!now.isEmpty())
        return !QFileInfo(now).isDir();   // mounted, server dead
    return volumeMissing(folder);
}

void DriveWatch::setTimesForTests(int confirmMs, int stuckMs)
{
    m_confirmMs = confirmMs;
    m_stuckMs = stuckMs;
}

// ---------------------------------------------------------------------------

void DriveWatch::onAnswer(const QString& drive, bool gone)
{
    const auto it = m_drives.find(drive);
    if (it == m_drives.end())
        return;   // no longer in use
    it->probing = false;
    if (gone) {
        if (it->lost)
            return;
        if (++it->misses >= 2)
            setLost(drive, *it);
        else
            QTimer::singleShot(m_confirmMs, this, &DriveWatch::look);
        return;
    }
    it->misses = 0;
    if (std::exchange(it->lost, false)) {
        logInfo(QStringLiteral("Drive available again: %1").arg(drive));
        emit back(drive);
    }
}

void DriveWatch::setLost(const QString& drive, Drive& d)
{
    d.lost = true;
    const QStringList folders = d.folders;
    logWarning(QStringLiteral("Drive not available: %1 (folders in use: %2)")
                   .arg(drive, folders.join(QStringLiteral(", "))));
    emit lost(drive, folders);
}

void DriveWatch::updateDrives()
{
    const QStringList folders = m_folders();
    bool changed = folders != m_known;
    if (changed) {
        m_known = folders;
        m_index = SharedDirState::DirIndex(folders);
    }
    const auto used = [this](const QString& mount) { return m_index.contains(mount) || m_index.hasBelow(mount); };
    for (const QString& mount : m_mountTable())
        if (!m_mounts.contains(mount) && used(mount)) {
            m_mounts << mount;
            changed = true;
        }
    if (!changed)
        return;   // tens of thousands of shared folders: sorted once, not at each look
    m_mounts.removeIf([&used](const QString& mount) { return !used(mount); });

    // a mount inside another one's folder is a drive of its own
    QList<std::pair<QString, QString>> deepestFirst;   // key, mount
    for (const QString& mount : std::as_const(m_mounts))
        deepestFirst.append({SharedDirState::dirKey(mount), mount});
    std::ranges::sort(deepestFirst, [](const auto& a, const auto& b) { return a.first.size() > b.first.size(); });
    QHash<QString, QStringList> byDrive;
    for (const QString& folder : folders) {
        const QString key = SharedDirState::dirKey(folder);
        const auto it = std::ranges::find_if(deepestFirst, [&key](const auto& m) {
            return key == m.first || SharedDirState::isBelowKey(key, m.first);
        });
        if (const QString drive = it != deepestFirst.end() ? it->second : driveByName(folder); !drive.isEmpty())
            byDrive[drive] << folder;
    }
    for (const QString& drive : m_drives.keys())
        if (!byDrive.contains(drive) && m_drives.take(drive).lost)
            emit back(drive);   // not ours any more
    for (auto it = byDrive.cbegin(); it != byDrive.cend(); ++it)
        m_drives[it.key()].folders = topFolders(it.value());
}

} // namespace eMule
