#include "pch.h"
/// @file FileDate.cpp
/// @brief Comparing a stored file date with the one on disk.

#include "utils/FileDate.h"

#include "utils/PathUtils.h"

#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QStorageInfo>

#include <cstdint>
#include <cstdlib>
#include <optional>

namespace eMule {

namespace {

constexpr long long kRoundingSecs = 2;
constexpr long long kDstSecs = 3600;

struct ProbeState {
    QMutex mutex;
    std::function<bool(const QString&)> probe;
    QHash<QString, bool> cache;
};

ProbeState& probeState()
{
    static ProbeState state;
    return state;
}

/// nullopt: not mounted (or gone), ask again later
std::optional<bool> probeVolume(const QString& root)
{
    QByteArray type;
#if defined(Q_OS_MACOS) || defined(Q_OS_FREEBSD) || defined(Q_OS_OPENBSD)
    for (const MountEntry& m : mountEntries())   // no disk asked
        if (m.path == root)
            type = m.fsType.toLower();
#else
    if (const QStorageInfo info(root); info.isValid())
        type = info.fileSystemType().toLower();
#endif
    if (type.isEmpty())
        return std::nullopt;
    return type.startsWith("fat") || type == "vfat" || type == "msdos" || type == "exfat";
}

} // namespace

bool isLocalTimeVolume(const QString& directory)
{
    ProbeState& state = probeState();
    {
        QMutexLocker locker(&state.mutex);
        if (state.probe)
            return state.probe(directory);
        if (const auto it = state.cache.constFind(directory); it != state.cache.constEnd())
            return *it;
    }
    // outside the lock: a sleeping disk must not hold up probes of other volumes.
    // An unplugged volume is not cached: it may be FAT once it is back
    const QString root = cachedVolumeRoot(directory);
    if (root.isEmpty())
        return false;
    std::optional<bool> local;
    {
        QMutexLocker locker(&state.mutex);
        if (const auto it = state.cache.constFind(root); it != state.cache.constEnd())
            local = *it;
    }
    // asked once per volume, not per folder: a big share on a busy disk held the core for minutes
    if (!local)
        local = probeVolume(root);
    if (local) {
        QMutexLocker locker(&state.mutex);
        state.cache.insert(root, *local);
        state.cache.insert(directory, *local);
    }
    return local.value_or(false);
}

void setLocalTimeVolumeProbe(std::function<bool(const QString&)> probe)
{
    ProbeState& state = probeState();
    QMutexLocker locker(&state.mutex);
    state.probe = std::move(probe);
    state.cache.clear();
}

bool sameFileDate(time_t stored, time_t onDisk, bool localTimeVolume)
{
    if (stored == onDisk)
        return true;
    // known.met holds 32 bits: a date before 1970 came back as another one at each start
    if (static_cast<std::uint32_t>(stored) == static_cast<std::uint32_t>(onDisk))
        return true;
    const long long diff = std::llabs(static_cast<long long>(stored) - static_cast<long long>(onDisk));
    // Exactly one hour on any volume: MorphXT and older eMule stored NTFS dates
    // shifted by the DST bias (AdjustNTFSDaylightFileTime on by default, issue #46).
    if (!localTimeVolume)
        return diff == kDstSecs;
    return diff <= kRoundingSecs || std::llabs(diff - kDstSecs) <= kRoundingSecs;
}

} // namespace eMule
