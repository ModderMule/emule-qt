#pragma once

/// @file SharedFileUpgrade.h
/// @brief Brings files shared by an older build up to date, once, in the background.
///
/// Every known.met record carries the version its file was last brought to (FT_UPGRADEVER).
/// A build that learns something new about shared files adds a line to kSteps in the .cpp
/// and raises kSharedFileVersion: files with an older stamp get the work of every step they
/// missed, in one go. A new file is stamped with the current version when it is hashed.
///
/// Old files wait kStartDelay plus a random part of kStartSpread after the start, one read at
/// a time per drive, at half of the hashing disk load (Preferences::hashingDiskLoad).
/// Off with files.upgradeSharedFiles (YAML-only). A stop loses nothing: what was read is
/// stamped, the rest has its turn at the next start.

#include "files/KnownFileList.h"   // MD4Key

#include <QDeadlineTimer>
#include <QObject>
#include <QString>

#include <chrono>
#include <functional>
#include <map>
#include <vector>

class tst_SharedFileList;

namespace eMule {

class KnownFile;

/// The version of a file with nothing left to do.
inline constexpr uint32 kSharedFileVersion = 5;

class SharedFileUpgrade : public QObject {
    friend class ::tst_SharedFileList;

public:
    /// What a step does to a file; flags, or'ed over the steps a file missed.
    enum Work : uint32 {
        None = 0,
        MediaInfo = 1,   ///< read the media header again (KnownFile::readMetaData)
    };

    static constexpr std::chrono::minutes kStartDelay{5};
    static constexpr std::chrono::minutes kStartSpread{10};

    /// @p find: the shared, complete file of a hash, or null. @p finished: a pass is done.
    SharedFileUpgrade(std::function<KnownFile*(const MD4Key&)> find, std::function<void()> finished,
                      QObject* parent = nullptr);

    /// The work @p file missed; None: it only needs the new stamp. No disk.
    [[nodiscard]] static uint32 workFor(const KnownFile& file);
    /// Half of the hashing disk load, in percent.
    [[nodiscard]] static int diskLoad();

    /// @p file was shared. Queued when it missed work, else stamped. Main thread, no disk.
    void add(KnownFile& file);
    /// Starts the next read of every idle drive once the start delay is over.
    void step();

    [[nodiscard]] bool isIdle() const { return m_drives.empty(); }
    [[nodiscard]] int left() const;

private:
    struct Item {
        QString path;
        MD4Key key;
    };
    struct Drive {
        std::vector<Item> queue;   ///< taken from the back
        bool sorted = true;
        bool busy = false;
    };

    void startBatch(const QString& name, Drive& drive);
    /// Waits, in short steps, for what DiskLoadLimiter's longest pause leaves of a slow read.
    static void waitOut(qint64 busyNs);

    std::function<KnownFile*(const MD4Key&)> m_find;
    std::function<void()> m_finished;
    std::map<QString, Drive> m_drives;   ///< only those with work left
    QDeadlineTimer m_startAt;
    int m_done = 0;
    bool m_told = false;
};

} // namespace eMule
