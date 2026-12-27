/// @file DownloadMover.cpp
/// @brief "Move to folder" of downloads of any network — implementation.

#include "DownloadMover.h"

#include "BtBridge.h"
#include "Ed3kDownloadsBridge.h"
#include "Ed3kHosterBridge.h"
#include "UsenetBridge.h"
#include "app/CoreOps.h"
#include "prefs/Preferences.h"
#include "queue/UsenetQueue.h"
#include "utils/PathUtils.h"

#include <QDir>

namespace eMule {

namespace {

/// Usenet "Move to" root: the chosen folder, or the Usenet folder of the temp dir on its disk
QString usenetMoveRoot(const QString& dir, const QString& moveDir)
{
    if (samePath(moveDir, dir))
        return dir;
    return samePath(moveDir, thePrefs.tempDirs().value(0)) ? thePrefs.usenetTempDir()
                                                           : QDir(moveDir).filePath(QStringLiteral("Usenet"));
}

} // namespace

QList<MovedDownload> moveDownloads(int network, const QStringList& ids, const QString& dir)
{
    // part files of these are found in the temp dirs: dir must be fit to be one
    const bool tempDir = network == 1 || network == 3 || network == 4;
    // a temp dir on the chosen folder's disk takes them: no new temp dir there
    const QString moveDir = tempDir ? ops::moveTargetDir(dir) : dir;
    const ops::Status fit = tempDir ? ops::checkTempDir(moveDir) : ops::Status{};
    QList<MovedDownload> results;
    QStringList adopt;   // temp dirs the moved files are in now
    for (const QString& id : ids) {
        QString error = fit.message;
        QString folder = moveDir;
        // a complete release: its files go to the chosen folder itself, no temp dir
        if (network == 3 && UsenetBridge::queue()) {
            const auto* item = UsenetBridge::queue()->findItem(id);
            if (item && item->status == usenet::UsenetItemStatus::Complete) {
                results.append({id, UsenetBridge::queue()->moveItem(id, dir)});
                continue;
            }
        }
        if (fit.ok()) {
            switch (network) {
            case 0: {
                const ops::Status st = ops::moveDownload(id, dir);
                error = st.ok() ? QString() : st.message;
                break;
            }
            case 1: error = Ed3kDownloadsBridge::moveTo(id, dir, moveDir); break;
            case 2: error = BtBridge::moveTo(id, dir); break;
            case 3:
                error = UsenetBridge::queue() ? UsenetBridge::queue()->moveItem(id, usenetMoveRoot(dir, moveDir))
                                              : QStringLiteral("Usenet engine unavailable");
                break;
            case 4: error = Ed3kHosterBridge::moveTo(id, moveDir, dir, &folder); break;
            default: error = QStringLiteral("unknown network"); break;
            }
        }
        // empty: nothing unfinished went there (a done hoster file)
        if (error.isEmpty() && !folder.isEmpty() && !adopt.contains(folder))
            adopt << folder;
        results.append({id, error});
    }
    if (tempDir)
        for (const QString& d : adopt)
            ops::adoptTempDir(d);
    return results;
}

} // namespace eMule
