/// @file DownloadProgress.cpp
/// @brief Taskbar / Dock progress over every network — implementation.

#include "DownloadProgress.h"

#include "BtBridge.h"
#include "Ed3kDownloadsBridge.h"
#include "Ed3kHosterBridge.h"
#include "UsenetBridge.h"

#include "app/AppContext.h"
#include "files/PartFile.h"
#include "transfer/DownloadQueue.h"

#include <algorithm>

namespace eMule::DownloadProgress {

void add(Totals& totals, const SingleTransfer::Job& job, bool skipChecking)
{
    using S = SingleTransfer::RowState;
    if (job.state == S::Paused || job.state == S::Complete
        || (skipChecking && job.state == S::Checking))
        return;
    totals.size += std::max<qint64>(0, job.size);
    totals.done += std::clamp<qint64>(job.done, 0, std::max<qint64>(0, job.size));
    totals.transferring += job.transferring;
    if (job.state == S::Error)
        ++totals.errors;
}

Totals collect()
{
    Totals t;

    // eD2K (MFC CDownloadQueue::Process global stats, paused files left out)
    if (const auto* dq = theApp.downloadQueue) {
        for (const auto* f : dq->files()) {
            if (f->isPaused() || f->isStopped())
                continue;
            const PartFileStatus st = f->status();
            if (st == PartFileStatus::Complete)
                continue;
            t.size += static_cast<qint64>(f->fileSize());
            t.done += static_cast<qint64>(f->completedSize());
            t.transferring += f->transferringSrcCount();
            if (st == PartFileStatus::Error)
                ++t.errors;
        }
    }

    for (const auto& job : Ed3kDownloadsBridge::progressJobs())
        add(t, job);
    for (const QString& id : BtBridge::jobIds(false))
        if (const auto job = BtBridge::transferJob(id))
            add(t, *job, true);
    for (const QString& id : UsenetBridge::jobIds(false))
        if (const auto job = UsenetBridge::transferJob(id))
            add(t, *job);
    // Gone items left out (were errors: owners() + transferJob(), red bar)
    for (const auto& job : Ed3kHosterBridge::progressJobs())
        add(t, job);
    return t;
}

void insert(QCborMap& stats)
{
    const Totals t = collect();
    stats.insert(QStringLiteral("progressDownSize"), t.size);
    stats.insert(QStringLiteral("progressDownDone"), t.done);
    stats.insert(QStringLiteral("progressTransferring"), t.transferring);
    stats.insert(QStringLiteral("progressErrors"), t.errors);
}

} // namespace eMule::DownloadProgress
