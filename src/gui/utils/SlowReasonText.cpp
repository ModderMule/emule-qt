#include "pch.h"
/// @file SlowReasonText.cpp
/// @brief Words for why a download is slow — implementation.

#include "utils/SlowReasonText.h"

#include "utils/ArgStr.h"
#include "utils/StringUtils.h"

#include <QCoreApplication>

namespace eMule {

namespace {

struct SlowReasons {
    Q_DECLARE_TR_FUNCTIONS(eMule::SlowReasons)
};

} // namespace

QString slowReasonText(const SlowFinding& f)
{
    using R = SlowReason;
    const int n = int(std::min<qint64>(f.n, INT_MAX));
    switch (f.reason) {
    case R::Paused:        return SlowReasons::tr("It is paused.");
    case R::Stopped:       return SlowReasons::tr("It is stopped.");
    case R::FilesMissing:  return SlowReasons::tr("The folder of its files is not available. It goes on once the disk is back.");
    case R::Error:         return SlowReasons::tr("It stopped with an error, see its Status.");
    case R::Checking:      return SlowReasons::tr("Its data is being checked, copied or moved.");
    case R::NetworkOff:    return SlowReasons::tr("Its network is not connected.");
    case R::NoSources:     return SlowReasons::tr("No sources found yet.");
    case R::AllQueued:     return SlowReasons::tr("%1 of %2 sources have us in their upload queue: they send once it is our turn.")
                                      .arg(f.n).arg(f.of);
    case R::QueuesFull:    return SlowReasons::tr("%n source(s) have a full upload queue and are asked again later.", nullptr, n);
    case R::NoNeededParts: return SlowReasons::tr("%n source(s) have no part that is still missing.", nullptr, n);
    case R::OtherFile:     return SlowReasons::tr("%n source(s) serve another of your downloads first.", nullptr, n);
    case R::Connecting:    return SlowReasons::tr("%n source(s) did not answer yet.", nullptr, n);
    case R::LowId:         return SlowReasons::tr("You have a Low ID: sources with a Low ID cannot be reached. Check the port forwarding.");
    case R::LowToLow:      return SlowReasons::tr("%n source(s) have a Low ID as you do and cannot be reached.", nullptr, n);
    case R::PartsMissing:  return SlowReasons::tr("%n missing part(s) are on none of the sources now.", nullptr, n);
    case R::LimitReached:  return SlowReasons::tr("The download limit of %1 is used up.").arg(formatByteRate(f.n));
    case R::NoServer:      return SlowReasons::tr("Not connected to an eD2K server: fewer sources are found.");
    case R::NoKad:         return SlowReasons::tr("Kad is not connected: fewer sources are found.");
    case R::SourcesSlow:   return SlowReasons::tr("%1 source(s) send, together %2: that is what they give now.")
                                      .arg(argStr(f.n), argStr(formatByteRate(f.of)));
    }
    return {};
}

} // namespace eMule
