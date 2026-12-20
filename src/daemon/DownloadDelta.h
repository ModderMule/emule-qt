#pragma once

/// @file DownloadDelta.h
/// @brief GetDownloads with a serial: only the rows changed since the client's last reply.

#include "RowDelta.h"
#include "utils/Types.h"

#include <QCborMap>

#include <functional>

namespace eMule {

class DownloadQueue;
class PartFile;

/// One per client connection. Sends rather too much than too little:
///  - every row whose serial moved (RowSerial),
///  - every busy row (PartFile::isRowBusy or @p busyElsewhere), and once more after it went idle,
///  - all others in turn, each within kRefreshMs, for a change nobody counted.
class DownloadDelta {
public:
    using RowOf = std::function<QCborMap(const PartFile&)>;
    using BusyElsewhere = std::function<bool(const PartFile&)>;

    static constexpr qint64 kRefreshMs = RefreshTurn::kRefreshMs;

    /// {serial, full, count, rows, removed}. @p since: serial of the client's last reply,
    /// 0 = none. full: the rows are the whole list. @p nowMs: monotonic.
    [[nodiscard]] QCborMap reply(const DownloadQueue& queue, uint64 since, qint64 nowMs,
                                 const RowOf& rowOf, const BusyElsewhere& busyElsewhere = {});

private:
    RefreshTurn m_turn;
};

} // namespace eMule
