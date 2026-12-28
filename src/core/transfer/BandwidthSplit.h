#pragma once

/// @file BandwidthSplit.h
/// @brief One bandwidth ceiling divided between two consumers by demand.
///
/// Pure arithmetic, shared by every split the daemon runs: eD2K/Usenet download,
/// (eD2K+Usenet)/BitTorrent download and eD2K/BitTorrent upload. A group of engines
/// takes part as one consumer through EngineDemand::combine, which is how a
/// lower-priority engine is nested under the ones above it.

#include <QtGlobal>

namespace eMule {

/// What one consumer is asking of the shared line.
struct EngineDemand {
    /// Has work that wants bandwidth right now. Structural, never derived from the
    /// rate: an engine throttled to a trickle would otherwise read as uninterested
    /// and never get its share back.
    bool active = false;
    qint64 rateBytesPerSec = 0;     ///< measured over ~2 s
    qint64 recentBytesPerSec = 0;   ///< measured over ~0.5 s; spots an engine pressing its cap

    /// Two engines acting as one consumer: active if either is, rates summed.
    [[nodiscard]] static EngineDemand combine(const EngineDemand& a, const EngineDemand& b)
    {
        return {a.active || b.active, a.rateBytesPerSec + b.rateBytesPerSec,
                a.recentBytesPerSec + b.recentBytesPerSec};
    }
};

/// What a split remembers between ticks: each side's last reserve and cap, so a
/// side pressing its cap can claim its share in a few ticks instead of 25 % at a time.
struct PairState {
    qint64 firstReserveKb = 0;
    qint64 secondReserveKb = 0;
    qint64 firstCapKb = 0;          ///< 0 = none published yet
    qint64 secondCapKb = 0;

    bool operator==(const PairState&) const = default;
};

/// A ceiling divided between two sides. All values KB/s.
struct PairSplit {
    qint64 ceilingKb = 0;           ///< 0 = unlimited: nothing divided, both caps 0
    qint64 firstCapKb = 0;          ///< 0 = unlimited (only when ceilingKb is 0)
    qint64 secondCapKb = 0;

    bool operator==(const PairSplit&) const = default;
};

/// Split @p ceilingKb between two sides. @p secondSharePercent (1–99) is the
/// second side's floor while both are busy; the first gets the rest.
///
/// The share is a floor while both sides are busy, never a cap on one whose
/// counterpart is idle or under-using: each side is held back only because the
/// other is active, and only by what the other measurably reserves. Pure apart
/// from @p state (may be null = stateless).
[[nodiscard]] PairSplit computePairSplit(qint64 ceilingKb, int secondSharePercent,
                                         const EngineDemand& first, const EngineDemand& second,
                                         PairState* state = nullptr);

/// The download line divided between all three engines. KB/s.
struct DownloadPlan {
    /// Preferences::setEd2kDownloadBudget(); -1 = no rival busy, the raw ceiling
    qint64 ed2kBudgetKb = -1;
    /// 0 = unlimited (only when the ceiling is 0)
    qint64 usenetCapKb = 0;
    qint64 btCapKb = 0;
    /// downloads from file hosters (the JD sidecar); 0 = unlimited (only when the ceiling is)
    qint64 hosterCapKb = 0;

    bool operator==(const DownloadPlan&) const = default;
};

struct DownloadPlanState {
    PairState bt;           ///< eD2K+Usenet first, BitTorrent second
    PairState usenet;       ///< eD2K first, Usenet second
    PairState hoster;       ///< eD2K+Usenet+BitTorrent first, hoster downloads second

    bool operator==(const DownloadPlanState&) const = default;
};

/// What planDownload divides, KB/s. The limit; without one the line @p capacityKb, but only
/// while two engines compete: one alone stays unlimited. 0 = nothing to divide.
[[nodiscard]] qint64 downloadCeilingKb(qint64 limitKb, qint64 capacityKb, const EngineDemand& ed2k,
                                       const EngineDemand& usenet, const EngineDemand& bt);
/// The same with hoster downloads as a fourth engine.
[[nodiscard]] qint64 downloadCeilingKb(qint64 limitKb, qint64 capacityKb, const EngineDemand& ed2k,
                                       const EngineDemand& usenet, const EngineDemand& bt,
                                       const EngineDemand& hoster);

/// Priority eD2K > Usenet > BitTorrent: BitTorrent is split against eD2K and Usenet
/// together, then what they get is split between them by @p usenetSharePercent.
/// @p ceilingKb 0 = unlimited.
[[nodiscard]] DownloadPlan planDownload(qint64 ceilingKb, int usenetSharePercent,
                                        int btSharePercent, const EngineDemand& ed2k,
                                        const EngineDemand& usenet, const EngineDemand& bt,
                                        DownloadPlanState* state = nullptr);

/// Priority eD2K > Usenet > BitTorrent > hoster downloads, nested as planUpload's hosters: the
/// hoster side is split against the other three together by @p hosterSharePercent (a floor while
/// all are busy, it borrows what they leave idle), then the rest as above.
[[nodiscard]] DownloadPlan planDownload(qint64 ceilingKb, int usenetSharePercent, int btSharePercent,
                                        int hosterSharePercent, const EngineDemand& ed2k,
                                        const EngineDemand& usenet, const EngineDemand& bt,
                                        const EngineDemand& hoster, DownloadPlanState* state = nullptr);

/// The upload line divided between eD2K and BitTorrent (Usenet does not upload). KB/s.
struct UploadPlan {
    /// Preferences::setEd2kUploadBudget(); -1 = BitTorrent idle, the whole line
    qint64 ed2kBudgetKb = -1;
    /// 0 = unlimited (only when the line is)
    qint64 btCapKb = 0;
    /// uploads to file hosters; 0 = unlimited (only when the line is)
    qint64 hosterCapKb = 0;

    bool operator==(const UploadPlan&) const = default;
};

struct UploadPlanState {
    PairState hoster;       ///< eD2K+BitTorrent first, hoster uploads second
    PairState bt;           ///< eD2K first, BitTorrent second

    bool operator==(const UploadPlanState&) const = default;
};

/// @p lineKb 0 = unlimited.
[[nodiscard]] UploadPlan planUpload(qint64 lineKb, int btSharePercent, const EngineDemand& ed2k,
                                    const EngineDemand& bt, PairState* state = nullptr);

/// Priority eD2K > BitTorrent > hoster uploads, nested as planDownload: the hoster side is
/// split against eD2K and BitTorrent together by @p hosterSharePercent (a floor while all are
/// busy, it borrows what they leave idle), then the rest between eD2K and BitTorrent.
[[nodiscard]] UploadPlan planUpload(qint64 lineKb, int btSharePercent, int hosterSharePercent,
                                    const EngineDemand& ed2k, const EngineDemand& bt,
                                    const EngineDemand& hoster, UploadPlanState* state = nullptr);

/// ed3k's upload cap inside eMule's share @p shareKb (KB/s, 0 = unlimited → 0): a slot
/// share like MFC's (each holder of either network an equal part, ed3k at least one), or
/// what eD2K's slots can't take when that is more: the share less eD2K's own rate and room
/// for it to grow (1/8 of the rate, at least 1/16 of its part, per tick). An eD2K that can
/// take its part is back at it within seconds.
/// ed3k's bytes are paid off eD2K's budget, so a cap of the whole share starved eD2K's slots.
[[nodiscard]] qint64 ed3kUploadCapKb(qint64 shareKb, int ed2kSlots, int ed3kHolders, qint64 ed2kOwnKb);

/// eD2K's upload floor inside eMule's share while ed3k uploads too: what ed3kUploadCapKb()
/// leaves it, at most half its slot part. The throttler never pays ed3k's debt from it
/// (setOwnFloor), so eD2K's slots keep sending through ed3k's bursts; 0 without eD2K slots
/// or limit.
[[nodiscard]] qint64 ed2kUploadFloorKb(qint64 shareKb, int ed2kSlots, int ed3kHolders, qint64 ed2kOwnKb);

/// What ed3k may forward for others (hops.md §5), KB/s; lowest priority on the line: what the
/// other networks (@p othersKb: eD2K's slots, BitTorrent, hosters) leave of @p lineKb less 1/16
/// they can grow into, so it gives way within ticks. At most @p sharePercent of the line, at
/// least kRelayMinKb inside that share. ed3k's own uploads must not be in @p othersKb: §5,
/// neighbours would see them. 0 = no limit (line 0).
inline constexpr qint64 kRelayMinKb = 16;   // one neighbour's base rate; less and nobody gets a path
[[nodiscard]] qint64 relayUploadCapKb(qint64 lineKb, int sharePercent, qint64 othersKb);

} // namespace eMule
