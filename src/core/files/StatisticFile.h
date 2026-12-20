#pragma once

/// @file StatisticFile.h
/// @brief Per-file transfer statistics — replaces MFC CStatisticFile.
///
/// Tracks requests, accepts, and transferred bytes for both the current
/// session and all-time totals. Decoupled from theApp: callers aggregate
/// totals externally.

#include "utils/RowSerial.h"
#include "utils/Types.h"

namespace eMule {

class StatisticFile {
public:
    StatisticFile() = default;

    void mergeFileStats(const StatisticFile& other);

    void addRequest();
    void addAccepted();
    void addTransferred(uint64 bytes);

    [[nodiscard]] uint32 requests() const { return m_requested; }
    [[nodiscard]] uint32 accepts() const { return m_accepted; }
    [[nodiscard]] uint64 transferred() const { return m_transferred; }
    [[nodiscard]] uint32 allTimeRequests() const { return m_allTimeRequested; }
    [[nodiscard]] uint32 allTimeAccepts() const { return m_allTimeAccepted; }
    [[nodiscard]] uint64 allTimeTransferred() const { return m_allTimeTransferred; }

    void setAllTimeRequests(uint32 val) { m_allTimeRequested = val; m_rowSerial.touch(); }
    void setAllTimeAccepts(uint32 val) { m_allTimeAccepted = val; m_rowSerial.touch(); }
    void setAllTimeTransferred(uint64 val) { m_allTimeTransferred = val; m_rowSerial.touch(); }

    /// UTC seconds of the last upload request, 0 = never. Persisted in known.met.
    [[nodiscard]] uint32 lastRequested() const { return m_lastRequested; }
    void setLastRequested(uint32 val) { m_lastRequested = val; }

    /// Last change of a count (KnownFile::rowSerial)
    [[nodiscard]] uint64 rowSerial() const { return m_rowSerial.value(); }

private:
    RowSerial m_rowSerial;
    uint64 m_allTimeTransferred = 0;
    uint64 m_transferred = 0;
    uint32 m_allTimeRequested = 0;
    uint32 m_requested = 0;
    uint32 m_allTimeAccepted = 0;
    uint32 m_accepted = 0;
    uint32 m_lastRequested = 0;
};

} // namespace eMule
