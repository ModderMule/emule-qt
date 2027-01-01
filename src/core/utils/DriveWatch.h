#pragma once

/// @file DriveWatch.h
/// @brief One notice per drive that goes away (disk unplugged, network share offline),
/// however many of our folders are on it.
///
/// A drive is a mount point, a drive letter or "//server/share". Mount points are
/// remembered while mounted: an unmounted ~/mnt/nas leaves an ordinary empty folder behind.

#include "utils/SharedDirState.h"

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <functional>

namespace eMule {

class DriveWatch : public QObject {
    Q_OBJECT

public:
    /// Is the drive of @p folder gone? @p mount: the mount point it was seen on, or empty.
    /// Runs on a worker, may block.
    using Probe = std::function<bool(const QString& folder, const QString& mount)>;

    /// @p folders: every folder in use, asked at each look (main thread)
    explicit DriveWatch(std::function<QStringList()> folders, QObject* parent = nullptr);

    void start();
    /// One look now; answers come later
    void look();

    /// @p path is on a drive reported lost. No disk asked.
    [[nodiscard]] bool isLost(const QString& path) const;

    /// @p folders without those below another one
    [[nodiscard]] static QStringList topFolders(const QStringList& folders);
    /// The drive @p folder names by itself: "D:/", "//nas/share", "/Volumes/X", "/mnt/X",
    /// "/media/user/X". Empty: cannot be told from the name.
    [[nodiscard]] static QString driveByName(const QString& folder);
    [[nodiscard]] static bool driveGone(const QString& folder, const QString& mount);

    void setProbeForTests(Probe probe) { m_probe = std::move(probe); }
    void setMountsForTests(std::function<QStringList()> mounts) { m_mountTable = std::move(mounts); }
    void setTimesForTests(int confirmMs, int stuckMs);

signals:
    /// @p folders: ours on it, without their subfolders
    void lost(const QString& drive, const QStringList& folders);
    void back(const QString& drive);

private:
    struct Drive {
        QStringList folders;
        QElapsedTimer asked;
        bool probing = false;
        bool lost = false;
        int misses = 0;
    };

    void onAnswer(const QString& drive, bool gone);
    void setLost(const QString& drive, Drive& d);
    /// Sorts the folders by drive again when they or the mounts below them changed
    void updateDrives();

    std::function<QStringList()> m_folders;
    std::function<QStringList()> m_mountTable;
    Probe m_probe = &DriveWatch::driveGone;
    QHash<QString, Drive> m_drives;
    QStringList m_known;                  ///< the folders m_drives was made from
    SharedDirState::DirIndex m_index;     ///< of m_known
    QStringList m_mounts;                 ///< mount points with folders of ours, kept when unmounted
    QTimer m_timer;
    int m_confirmMs = 5'000;    ///< gone twice this far apart = lost (wake-up, reconnect)
    int m_stuckMs = 90'000;     ///< no answer for so long = lost; a sleeping disk is back before
};

} // namespace eMule
