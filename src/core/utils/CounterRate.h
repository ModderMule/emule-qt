#pragma once

/// @file CounterRate.h
/// @brief Bytes per second from a growing byte counter: its growth over the last window.
/// No moving average on top, so a new source shows its real speed once the window has passed.

#include <cstdint>
#include <deque>
#include <optional>

namespace eMule {

class CounterRate {
public:
    explicit CounterRate(std::int64_t windowMs = 3000)
        : m_windowMs(windowMs)
    {
    }

    /// The counter read at @p nowMs. Not newer than the last sample: ignored. Shrunk
    /// (restarted counter): history starts again.
    void add(std::int64_t nowMs, std::int64_t total)
    {
        if (!m_samples.empty()) {
            if (nowMs <= m_samples.back().ms)
                return;
            if (total < m_samples.back().total)
                m_samples.clear();
        }
        m_samples.push_back({nowMs, total});
        // oldest kept sample = window start
        while (m_samples.size() > 2 && nowMs - m_samples[1].ms >= m_windowMs)
            m_samples.pop_front();
    }

    /// Growth over the window; nullopt until two samples span @p minSpanMs.
    [[nodiscard]] std::optional<std::int64_t> rate(std::int64_t minSpanMs = 500) const
    {
        if (m_samples.size() < 2)
            return std::nullopt;
        const std::int64_t span = m_samples.back().ms - m_samples.front().ms;
        if (span < minSpanMs)
            return std::nullopt;
        return (m_samples.back().total - m_samples.front().total) * 1000 / span;
    }

private:
    struct Sample {
        std::int64_t ms;
        std::int64_t total;
    };
    std::int64_t m_windowMs;
    std::deque<Sample> m_samples;
};

} // namespace eMule
