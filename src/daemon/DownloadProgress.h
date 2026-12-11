#pragma once

/// @file DownloadProgress.h
/// @brief The taskbar / Dock progress over every network's downloads: eD2K, ed3k, torrents,
/// Usenet and hoster. Paused and complete downloads are left out; so are hoster proxy fetches
/// for other nodes (Ed3kProxy, not hoster items), and hoster items whose file is Gone. Single
/// transfer mode pauses its networks' unjoined jobs, so those drop out too.

#include "SingleTransfer.h"

#include <QCborMap>

namespace eMule::DownloadProgress {

struct Totals {
    qint64 size = 0;
    qint64 done = 0;
    qint64 transferring = 0;   ///< sources sending now
    qint64 errors = 0;         ///< downloads in error
};

/// Adds @p job unless paused or complete. @p skipChecking: a torrent's check reads 0 done
void add(Totals& totals, const SingleTransfer::Job& job, bool skipChecking = false);

/// Sums every network's unfinished, unpaused downloads.
[[nodiscard]] Totals collect();

/// GetStats' progressDownSize, progressDownDone, progressTransferring, progressErrors.
void insert(QCborMap& stats);

} // namespace eMule::DownloadProgress
