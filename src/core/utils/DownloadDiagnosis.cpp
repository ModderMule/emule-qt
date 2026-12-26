/// @file DownloadDiagnosis.cpp
/// @brief Why a download is slow — implementation.

#include "utils/DownloadDiagnosis.h"

namespace eMule {

std::vector<SlowFinding> diagnoseDownload(const DownloadFacts& f)
{
    using S = DownloadFacts::State;
    using R = SlowReason;
    // one of these explains it all
    switch (f.state) {
    case S::Complete: return {};
    case S::Paused:   return {{R::Paused}};
    case S::Stopped:  return {{R::Stopped}};
    case S::Missing:  return {{R::FilesMissing}};
    case S::Error:    return {{R::Error}};
    case S::Checking: return {{R::Checking}};
    case S::Running:  break;
    }

    std::vector<SlowFinding> out;
    const auto add = [&out](R reason, qint64 n = 0, qint64 of = 0) { out.push_back({reason, n, of}); };
    if (!f.networkUp)
        add(R::NetworkOff);
    // the limit is ours to change: before what the sources do
    if (f.limit > 0 && f.totalRate * 10 >= f.limit * 9)
        add(R::LimitReached, f.limit);
    if (f.sources == 0 && f.otherFile == 0)
        add(R::NoSources);
    // while some send, the others waiting are normal
    if (f.sending == 0) {
        if (f.queued > 0)
            add(R::AllQueued, f.queued, f.sources);
        if (f.queueFull > 0)
            add(R::QueuesFull, f.queueFull, f.sources);
        if (f.noParts > 0)
            add(R::NoNeededParts, f.noParts, f.sources);
        if (f.otherFile > 0)
            add(R::OtherFile, f.otherFile);
        if (f.connecting > 0)
            add(R::Connecting, f.connecting, f.sources);
    } else {
        add(R::SourcesSlow, f.sending, f.rate);
    }
    if (f.partsMissing > 0 && f.sources > 0)
        add(R::PartsMissing, f.partsMissing);
    if (f.usesEd2k) {
        if (f.lowToLow > 0)
            add(R::LowToLow, f.lowToLow, f.sources);
        else if (f.serverUp && f.lowId)
            add(R::LowId);
        // both off: NetworkOff said it
        if (f.networkUp && !f.serverUp)
            add(R::NoServer);
        if (f.networkUp && !f.kadUp)
            add(R::NoKad);
    }
    return out;
}

} // namespace eMule
