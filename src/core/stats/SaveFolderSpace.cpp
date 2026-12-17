#include "pch.h"
/// @file SaveFolderSpace.cpp
/// @brief Free space in the default save folder of each download network — implementation.

#include "stats/SaveFolderSpace.h"

#include "prefs/Preferences.h"
#include "utils/DiskPool.h"
#include "utils/PathUtils.h"

#include <QCborMap>
#include <QDir>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QMutex>
#include <QStringList>

namespace eMule {

namespace {

/// A network's folder as configured; fallback: where it goes when that one is gone
struct WantedFolder {
    SaveFolderSpace row;
    QString fallback;
    bool operator==(const WantedFolder&) const = default;
};

/// Default folder of each network that is on; key order is the display order.
/// Reads prefs only: the Usenet folder may sit on a hung mount (rclone, NAS).
std::vector<WantedFolder> wantedFolders()
{
    std::vector<WantedFolder> out;
    const QString incoming = thePrefs.incomingDir();
    out.push_back({{QStringLiteral("incoming"), incoming, {}}, {}});
    if (thePrefs.btEnabled()) {
        const QString bt = thePrefs.btDownloadDir();
        out.push_back({{QStringLiteral("torrent"), bt.isEmpty() ? incoming : bt, {}}, {}});
    }
    if (thePrefs.usenetEnabled()) {
        // as usenetDirForCategory(0), its exists() test left to the worker
        const QString un = thePrefs.usenetDownloadDir();
        out.push_back({{QStringLiteral("usenet"), un.isEmpty() ? incoming : un, {}},
                       un.isEmpty() ? QString() : incoming});
    }
    if (thePrefs.hosterDownloadsOn())
        out.push_back({{QStringLiteral("hoster"), incoming, {}}, {}});   // extracts into incoming/<package>
    return out;
}

} // namespace

std::vector<SaveFolderSpace> saveFolderSpace()
{
    struct Cache {
        QMutex mutex;
        QHash<QString, SaveFolderSpace> rows;   ///< by key: resolved path + free
        std::vector<WantedFolder> wanted;
        QElapsedTimer age;
        bool running = false;
    };
    static constexpr qint64 kRefreshMs = 5000;
    static Cache& cache = *new Cache;   // leaked: a hung job may outlive the statics

    const std::vector<WantedFolder> wanted = wantedFolders();

    QMutexLocker lock(&cache.mutex);
    const bool stale = !cache.age.isValid() || cache.age.elapsed() > kRefreshMs || cache.wanted != wanted;
    if (stale && !cache.running) {
        cache.running = true;
        // all disk reads here: exists() and statfs may block on a network mount
        diskPool().start([wanted] {
            QHash<QString, SaveFolderSpace> resolved;
            QHash<QString, std::optional<qint64>> byPath;
            for (const auto& w : wanted) {
                SaveFolderSpace r = w.row;
                if (!w.fallback.isEmpty() && !QDir(r.path).exists())
                    r.path = w.fallback;
                if (!byPath.contains(r.path)) {
                    const auto bytes = tryFreeDiskSpace(r.path);
                    byPath.insert(r.path, bytes ? std::optional<qint64>(static_cast<qint64>(*bytes))
                                                : std::nullopt);
                }
                r.free = byPath.value(r.path);
                resolved.insert(r.key, r);
            }
            QMutexLocker done(&cache.mutex);
            cache.rows = std::move(resolved);
            cache.wanted = wanted;
            cache.age.start();
            cache.running = false;
        });
    }
    std::vector<SaveFolderSpace> rows;
    rows.reserve(wanted.size());
    const bool current = cache.wanted == wanted;
    for (const auto& w : wanted) {
        const auto it = cache.rows.constFind(w.row.key);
        rows.push_back(current && it != cache.rows.cend() ? *it : w.row);
    }
    return rows;
}

QCborMap saveFolderSpaceToCbor(const std::vector<SaveFolderSpace>& rows)
{
    QCborMap out;
    for (const auto& r : rows) {
        QCborMap entry{{QStringLiteral("path"), r.path}};
        if (r.free)
            entry.insert(QStringLiteral("free"), *r.free);
        out.insert(r.key, entry);
    }
    return out;
}

QJsonObject saveFolderSpaceToJson(const std::vector<SaveFolderSpace>& rows)
{
    QJsonObject out;
    for (const auto& r : rows) {
        QJsonObject entry{{QStringLiteral("path"), r.path}};
        if (r.free)
            entry.insert(QStringLiteral("free"), *r.free);
        out.insert(r.key, entry);
    }
    return out;
}

} // namespace eMule
