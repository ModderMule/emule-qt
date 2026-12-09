#pragma once

// Endgame source trim, shared by eD2K (PartFile) and ed3k (Ed3kJoinBase) downloads:
// near the end the slow and the incomplete sources go, the fast ones finish alone.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace eMule::endgame {

inline constexpr std::uint64_t kSlowFactor = 5;        // "much slower"
inline constexpr std::uint32_t kGraceMs = 10'000;      // rate not settled before
inline constexpr std::uint32_t kIntervalMs = 2'000;    // how often to trim
inline constexpr std::size_t kMinKept = 2;
inline constexpr std::uint64_t kBlocksLeft = 3;        // endgame at this many blocks
inline constexpr std::uint64_t kSecondsLeft = 30;      // or this long at the current rate

/// In the last stretch: a few blocks, 99.9 %, or under kSecondsLeft at @p rate.
[[nodiscard]] constexpr bool reached(std::uint64_t left, std::uint64_t size, std::uint64_t rate,
                                     std::uint64_t blockSize)
{
    return size > 0 && left > 0
        && (left <= kBlocksLeft * blockSize || left <= size / 1000 || left <= rate * kSecondsLeft);
}

template <typename Id>
struct Candidate {
    Id id{};
    std::uint64_t rate = 0;   ///< bytes per second now
    bool hasAll = false;      ///< has every part still wanted
    bool droppable = true;    ///< false: never dropped (HTTP source)
};

/// Sources to drop, slowest first. Only while a source with every wanted part delivers
/// (the keeper); the next-fastest complete one stays as backup. Dropped: those lacking a
/// wanted part, those kSlowFactor slower than the keeper, and the slowest beyond one per
/// block left (at least kMinKept). Pass settled sources only (kGraceMs).
template <typename Id>
[[nodiscard]] std::vector<Id> toDrop(std::vector<Candidate<Id>> sources, std::uint64_t blocksLeft)
{
    using C = Candidate<Id>;
    std::ranges::stable_sort(sources, {}, &C::rate);
    const C* keeper = nullptr;
    const C* backup = nullptr;
    for (auto it = sources.rbegin(); it != sources.rend(); ++it) {
        if (!it->hasAll)
            continue;
        if (!keeper)
            keeper = &*it;
        else if (!backup)
            backup = &*it;
    }
    if (!keeper || keeper->rate == 0)
        return {};

    const auto maxKept = std::max<std::uint64_t>(kMinKept, blocksLeft);
    auto kept = static_cast<std::uint64_t>(std::ranges::count_if(sources, &C::hasAll));
    std::vector<Id> drop;
    for (const auto& s : sources) {
        if (&s == keeper || &s == backup || !s.droppable)
            continue;
        if (!s.hasAll) {
            drop.push_back(s.id);
        } else if (s.rate * kSlowFactor <= keeper->rate || kept > maxKept) {
            drop.push_back(s.id);
            --kept;
        }
    }
    return drop;
}

} // namespace eMule::endgame
