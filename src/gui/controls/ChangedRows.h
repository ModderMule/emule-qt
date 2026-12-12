#pragma once

/// @file ChangedRows.h
/// @brief Collects the rows a refresh really changed, for few dataChanged() signals.
///
/// A list refetched every 500 ms told its proxies "all rows changed": each was filtered
/// and sorted again though most were idle. One signal per row is no better, a sort proxy
/// pays per signal. So: runs of neighbours, or one span when they are many and close.

#include <algorithm>
#include <vector>

namespace eMule {

class ChangedRows {
public:
    void add(int row) { m_rows.push_back(row); }

    /// Calls @p emitRange(first, last) for what was added.
    template<class EmitRange>
    void flush(EmitRange emitRange)
    {
        if (m_rows.empty())
            return;
        std::ranges::sort(m_rows);
        constexpr int kFewRuns = 8;
        constexpr int kSparse = 64;   // rows per run: a span would touch too many idle ones
        int runs = 1;
        for (size_t i = 1; i < m_rows.size(); ++i)
            runs += m_rows[i] > m_rows[i - 1] + 1 ? 1 : 0;
        if (runs > kFewRuns && (m_rows.back() - m_rows.front()) / runs < kSparse) {
            emitRange(m_rows.front(), m_rows.back());
        } else {
            for (size_t i = 0; i < m_rows.size();) {
                size_t end = i + 1;
                while (end < m_rows.size() && m_rows[end] <= m_rows[end - 1] + 1)
                    ++end;
                emitRange(m_rows[i], m_rows[end - 1]);
                i = end;
            }
        }
        m_rows.clear();
    }

private:
    std::vector<int> m_rows;
};

} // namespace eMule
