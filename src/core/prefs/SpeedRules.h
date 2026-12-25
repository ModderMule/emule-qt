#pragma once

/// @file SpeedRules.h
/// @brief Upload/download limit rules shared by core and GUI.
///
/// UL:DL ratio based on MFC's "don't be a Lam3r" (srchybrid/Preferences.cpp:693-714), plus
/// the throttle floors of the speed controls. KB/s unless named Bytes; 0 = unlimited.
/// Port change: in force the ratio holds eD2K + ed3k only; the core never rewrites the stored
/// global limits, other networks may share them. The GUI limit sliders are linked by it
/// (MFC CPPgConnection::CheckUp/CheckDown, PPgConnection.cpp:386-418).
/// Port change: 4x tier runs to 12 KB/s inclusive, 5x under 20, from there 10x with no
/// upper end (MFC: 4x under 10, 5x under 20, then free). 10x fits common ISP lines (#349).

#include "utils/Types.h"

#include <algorithm>
#include <array>

namespace eMule::SpeedRules {

/// Up to this upload (inclusive) the 3x/4x tiers apply; above it 5x
inline constexpr uint32 kLowTierMaxUpload = 12;
/// From this upload on 10x (ed3k Protocol.md §12 holds 5x below it)
inline constexpr uint32 kTopTierMinUpload = 20;
/// Throttle never goes below these, unless the line capacity is lower
inline constexpr uint32 kThrottleFloorUp = 10;
inline constexpr uint32 kThrottleFloorDown = 40;

/// Download multiple allowed for an upload of @p upBytes per second; 0 = no ratio.
[[nodiscard]] constexpr uint64 ratioCoefBytes(uint64 upBytes)
{
    if (upBytes == 0)
        return 0;   // unlimited upload
    if (upBytes < 4 * 1024)
        return 3;
    if (upBytes <= uint64{kLowTierMaxUpload} * 1024)
        return 4;
    if (upBytes < uint64{kTopTierMinUpload} * 1024)
        return 5;
    return 10;
}

[[nodiscard]] constexpr uint32 ratioCoef(uint32 upKB)
{
    return static_cast<uint32>(ratioCoefBytes(uint64{upKB} * 1024));
}

/// Download limit in force after the ratio, bytes/s (MFC GetMaxDownloadInBytesPerSec)
[[nodiscard]] constexpr uint64 ratioLimitedDownloadBytes(uint64 maxDownBytes, uint64 maxUpBytes)
{
    const uint64 coef = ratioCoefBytes(maxUpBytes);
    if (coef == 0)
        return maxDownBytes;
    const uint64 cap = coef * maxUpBytes;
    return maxDownBytes == 0 ? cap : std::min(cap, maxDownBytes);
}

/// MFC CheckUp: the upload moved, pull the download down to the ratio.
/// 0 = unlimited: no ratio without an upload limit, an unlimited download stays.
[[nodiscard]] constexpr uint32 clampDownForUp(uint32 up, uint32 down)
{
    const uint64 cap = uint64{ratioCoef(up)} * up;
    return cap != 0 && down > cap ? static_cast<uint32>(cap) : down;
}

/// MFC CheckDown: the download moved, push the upload up to carry it.
/// Smallest upload >= @p up whose ratio allows @p down, at most @p capUp (0 = no cap).
[[nodiscard]] constexpr uint32 raiseUpForDown(uint32 up, uint32 down, uint32 capUp = 0)
{
    if (up == 0 || clampDownForUp(up, down) == down)
        return up;
    struct Tier {
        uint32 lo, hi, coef;
    };
    constexpr std::array<Tier, 4> tiers{{{1, 3, 3},
                                         {4, kLowTierMaxUpload, 4},
                                         {kLowTierMaxUpload + 1, kTopTierMinUpload - 1, 5},
                                         {kTopTierMinUpload, UINT32_MAX, 10}}};
    uint32 raised = up;
    for (const Tier& t : tiers) {   // ascending: the first fit is the smallest
        const uint32 need = std::max({up, t.lo, down / t.coef + (down % t.coef != 0 ? 1 : 0)});
        if (need <= t.hi) {
            raised = need;
            break;
        }
    }
    return capUp != 0 ? std::max(up, std::min(raised, capUp)) : raised;
}

/// Lowest upload the throttle goes to
[[nodiscard]] constexpr uint32 floorUp(uint32 capUp)
{
    return capUp != 0 ? std::min(kThrottleFloorUp, capUp) : kThrottleFloorUp;
}

/// Lowest download the throttle goes to
[[nodiscard]] constexpr uint32 floorDown(uint32 capDown)
{
    return capDown != 0 ? std::min(kThrottleFloorDown, capDown) : kThrottleFloorDown;
}

struct Limits {
    uint32 up = 0;
    uint32 down = 0;
    constexpr bool operator==(const Limits&) const = default;
};

/// Slider pair after one was moved: a higher download raises the upload, up to @p capUp;
/// what the upload cannot carry comes off the download.
[[nodiscard]] constexpr Limits linkLimits(Limits l, bool downMoved, uint32 capUp)
{
    if (downMoved)
        l.up = raiseUpForDown(l.up, l.down, capUp);
    l.down = clampDownForUp(l.up, l.down);
    return l;
}

/// Throttle can still lower something
[[nodiscard]] constexpr bool canThrottle(Limits cur, uint32 capUp, uint32 capDown)
{
    return cur.up > floorUp(capUp) || cur.down > floorDown(capDown);
}

/// One throttle click: both halved, held at the floors; a limit already below stays.
/// 0 (unlimited) halves from the capacity.
[[nodiscard]] constexpr Limits throttleStep(Limits cur, uint32 capUp, uint32 capDown)
{
    const uint32 up = cur.up != 0 ? cur.up : capUp;
    const uint32 down = cur.down != 0 ? cur.down : capDown;
    return {std::min(up, std::max(up / 2, floorUp(capUp))),
            std::min(down, std::max(down / 2, floorDown(capDown)))};
}

} // namespace eMule::SpeedRules
