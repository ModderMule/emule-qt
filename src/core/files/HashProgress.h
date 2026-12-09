#pragma once

/// @file HashProgress.h
/// @brief How far hashing the shared files has come, and how long the rest takes.

#include "utils/Types.h"

#include <QtTypes>

#include <algorithm>
#include <deque>
#include <unordered_map>
#include <vector>

namespace eMule {

/// Opening a file costs time too: counted as that many bytes, or a share of small files
/// (read first on a cold start) would look far slower than the disk is.
inline constexpr uint64 kHashFileCost = 256 * 1024;
[[nodiscard]] constexpr uint64 hashWork(uint64 fileSize) { return fileSize + kHashFileCost; }

/// The hash queue since it was last empty. done / left in hashWork() bytes.
struct HashProgress {
    /// One hashing worker: disks are read in parallel.
    struct Disk {
        const void* id = nullptr;
        uint64 done = 0;
        uint64 left = 0;
    };
    int files = 0;   ///< waiting or being read
    std::vector<Disk> disks;

    /// 0-100; 100 only when no file is left.
    [[nodiscard]] int percent() const
    {
        if (files == 0)
            return 100;
        double done = 0.0;
        double left = 0.0;
        for (const Disk& d : disks) {
            done += static_cast<double>(d.done);
            left += static_cast<double>(d.left);
        }
        return done + left > 0.0 ? std::clamp(static_cast<int>(done * 100.0 / (done + left)), 0, 99) : 0;
    }
};

/// Time left from the speed of the last minute, per disk: the slowest one decides.
class HashEtaEstimator {
public:
    static constexpr qint64 kWindowMs = 60'000;
    static constexpr qint64 kMinSpanMs = 3'000;

    void sample(const HashProgress& progress, qint64 nowMs)
    {
        m_seconds = 0;
        if (progress.files == 0) {
            m_points.clear();
            return;
        }
        for (const HashProgress::Disk& d : progress.disks) {
            auto& points = m_points[d.id];
            // a new run, or nobody sampled for a while
            if (!points.empty() && (d.done < points.back().done || nowMs - points.back().ms > kWindowMs))
                points.clear();
            if (d.left == 0) {
                points.clear();   // idle time is no speed
                continue;
            }
            points.push_back({nowMs, d.done});
            while (nowMs - points.front().ms > kWindowMs)
                points.pop_front();

            const qint64 span = nowMs - points.front().ms;
            const uint64 read = d.done - points.front().done;
            if (span < kMinSpanMs || read == 0) {
                m_seconds = -1;   // one unknown disk: the whole is unknown
                continue;
            }
            const double secs = static_cast<double>(d.left) * static_cast<double>(span)
                                / static_cast<double>(read) / 1000.0;
            if (m_seconds >= 0)
                m_seconds = std::max(m_seconds, static_cast<qint64>(std::min(secs, 1e9)));
        }
    }

    /// -1: not known yet.
    [[nodiscard]] qint64 secondsLeft() const { return m_seconds; }

private:
    struct Point {
        qint64 ms = 0;
        uint64 done = 0;
    };
    std::unordered_map<const void*, std::deque<Point>> m_points;
    qint64 m_seconds = 0;
};

} // namespace eMule
