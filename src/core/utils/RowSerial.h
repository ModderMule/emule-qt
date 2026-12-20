#pragma once

/// @file RowSerial.h
/// @brief Change counter of list rows: a GUI asks for what changed since the last serial it saw.

#include "utils/Types.h"

#include <atomic>
#include <chrono>

namespace eMule {

/// The serial of one row's last visible change. Serials come from one counter for the whole
/// core. It starts at the clock, so one kept from an earlier core run is always too old.
class RowSerial {
public:
    RowSerial() : m_value(next()) {}
    /// A copy is another row
    RowSerial(const RowSerial&) : m_value(next()) {}
    RowSerial& operator=(const RowSerial&) { touch(); return *this; }

    void touch() const { m_value.store(next(), std::memory_order_relaxed); }
    [[nodiscard]] uint64 value() const { return m_value.load(std::memory_order_relaxed); }

    static uint64 next() { return s_last.fetch_add(1, std::memory_order_relaxed) + 1; }
    [[nodiscard]] static uint64 current() { return s_last.load(std::memory_order_relaxed); }

    /// Any row of any list may have changed (preferences): whole lists next (RowDelta).
    static void resyncAll() { s_epoch.fetch_add(1, std::memory_order_relaxed); }
    [[nodiscard]] static uint64 epoch() { return s_epoch.load(std::memory_order_relaxed); }

private:
    static uint64 startValue()
    {
        using namespace std::chrono;
        // 2^20 serials per ms of run time; stays inside int64 (CBOR integer)
        return uint64(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count()) << 20;
    }
    static inline std::atomic<uint64> s_last{startValue()};
    static inline std::atomic<uint64> s_epoch{0};

    mutable std::atomic<uint64> m_value;
};

} // namespace eMule
