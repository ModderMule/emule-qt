#include "BandwidthSplit.h"

#include <algorithm>

namespace eMule {

namespace {

/// What a side holds back from the other: what it uses over ~2 s plus a quarter,
/// so the loan never becomes the thing capping it. Never more than its floor,
/// which is what makes the share hold once both are saturated.
///
/// The minimum is small (32 KB/s or 1/16 of the floor): a busy side at a trickle
/// used to keep a quarter of its floor idle. Restarting from there is the pressing
/// rule's job — a side at >= 90 % of its cap doubles its reserve each tick, so it
/// is back at its share within ~2 s.
qint64 reserve(const EngineDemand& d, qint64 floorKb, qint64 prevReserveKb, qint64 prevCapKb)
{
    if (!d.active)
        return 0;
    const qint64 avgKb = std::max<qint64>(0, d.rateBytesPerSec) / 1024;
    const qint64 recentKb = std::max<qint64>(0, d.recentBytesPerSec) / 1024;
    const qint64 minKb = std::min(floorKb, std::max<qint64>({1, 32, floorKb / 16}));
    qint64 want = std::max(avgKb + avgKb / 4, minKb);
    const bool pressing = prevCapKb > 0 && std::max(avgKb, recentKb) * 10 >= prevCapKb * 9;
    if (pressing)
        want = std::max(want, prevReserveKb * 2);
    return std::min(want, floorKb);
}

} // namespace

PairSplit computePairSplit(qint64 ceilingKb, int secondSharePercent, const EngineDemand& first,
                           const EngineDemand& second, PairState* state)
{
    PairSplit split;
    split.ceilingKb = std::max<qint64>(0, ceilingKb);

    // Unlimited: nothing to divide, both run free
    if (split.ceilingKb == 0) {
        if (state)
            *state = {};
        return split;
    }

    const qint64 ceiling = split.ceilingKb;
    const int percent = std::clamp(secondSharePercent, 1, 99);

    // Each floor at least 1 KB/s: a cap of 0 reads as unlimited to every consumer,
    // so a tiny ceiling must round up, never down.
    const qint64 secondFloor =
        std::clamp<qint64>(ceiling * percent / 100, 1, std::max<qint64>(1, ceiling - 1));
    const qint64 firstFloor = std::max<qint64>(1, ceiling - secondFloor);

    const qint64 firstReserve = reserve(first, firstFloor, state ? state->firstReserveKb : 0,
                                        state ? state->firstCapKb : 0);
    const qint64 secondReserve = reserve(second, secondFloor, state ? state->secondReserveKb : 0,
                                         state ? state->secondCapKb : 0);

    // Symmetric: each side is held back only by what the other reserves. An idle
    // side reserves nothing and lends its whole share.
    split.firstCapKb = std::max<qint64>(1, ceiling - secondReserve);
    split.secondCapKb = std::max<qint64>(1, ceiling - firstReserve);

    if (state) {
        state->firstReserveKb = firstReserve;
        state->secondReserveKb = secondReserve;
        state->firstCapKb = split.firstCapKb;
        state->secondCapKb = split.secondCapKb;
    }
    return split;
}

qint64 downloadCeilingKb(qint64 limitKb, qint64 capacityKb, const EngineDemand& ed2k,
                         const EngineDemand& usenet, const EngineDemand& bt)
{
    if (limitKb > 0)
        return limitKb;
    const int active = int(ed2k.active) + int(usenet.active) + int(bt.active);
    return active > 1 ? std::max<qint64>(0, capacityKb) : 0;
}

qint64 downloadCeilingKb(qint64 limitKb, qint64 capacityKb, const EngineDemand& ed2k, const EngineDemand& usenet,
                         const EngineDemand& bt, const EngineDemand& hoster)
{
    if (limitKb > 0)
        return limitKb;
    const int active = int(ed2k.active) + int(usenet.active) + int(bt.active) + int(hoster.active);
    return active > 1 ? std::max<qint64>(0, capacityKb) : 0;
}

DownloadPlan planDownload(qint64 ceilingKb, int usenetSharePercent, int btSharePercent,
                          const EngineDemand& ed2k, const EngineDemand& usenet,
                          const EngineDemand& bt, DownloadPlanState* state)
{
    DownloadPlan plan;
    const PairSplit outer = computePairSplit(ceilingKb, btSharePercent,
                                             EngineDemand::combine(ed2k, usenet), bt,
                                             state ? &state->bt : nullptr);
    const PairSplit inner = computePairSplit(outer.firstCapKb, usenetSharePercent, ed2k, usenet,
                                             state ? &state->usenet : nullptr);
    plan.usenetCapKb = inner.secondCapKb;
    plan.btCapKb = outer.secondCapKb;
    // -1 tracks a ceiling change live (DownloadQueue re-reads it every 100 ms);
    // a number only while a rival holds something back
    if (outer.ceilingKb > 0 && (usenet.active || bt.active))
        plan.ed2kBudgetKb = inner.firstCapKb;
    return plan;
}

DownloadPlan planDownload(qint64 ceilingKb, int usenetSharePercent, int btSharePercent, int hosterSharePercent,
                          const EngineDemand& ed2k, const EngineDemand& usenet, const EngineDemand& bt,
                          const EngineDemand& hoster, DownloadPlanState* state)
{
    const PairSplit outer = computePairSplit(ceilingKb, hosterSharePercent,
                                             EngineDemand::combine(EngineDemand::combine(ed2k, usenet), bt), hoster,
                                             state ? &state->hoster : nullptr);
    DownloadPlan plan = planDownload(outer.firstCapKb, usenetSharePercent, btSharePercent, ed2k, usenet, bt, state);
    plan.hosterCapKb = outer.secondCapKb;
    // the inner split gives a budget only for a busy Usenet or BitTorrent
    if (outer.ceilingKb > 0 && hoster.active && plan.ed2kBudgetKb < 0)
        plan.ed2kBudgetKb = outer.firstCapKb;
    return plan;
}

UploadPlan planUpload(qint64 lineKb, int btSharePercent, const EngineDemand& ed2k,
                      const EngineDemand& bt, PairState* state)
{
    UploadPlan plan;
    const PairSplit split = computePairSplit(lineKb, btSharePercent, ed2k, bt, state);
    plan.btCapKb = split.secondCapKb;
    if (split.ceilingKb > 0 && bt.active)
        plan.ed2kBudgetKb = split.firstCapKb;
    return plan;
}

UploadPlan planUpload(qint64 lineKb, int btSharePercent, int hosterSharePercent,
                      const EngineDemand& ed2k, const EngineDemand& bt, const EngineDemand& hoster,
                      UploadPlanState* state)
{
    const PairSplit outer = computePairSplit(lineKb, hosterSharePercent, EngineDemand::combine(ed2k, bt),
                                             hoster, state ? &state->hoster : nullptr);
    UploadPlan plan = planUpload(outer.firstCapKb, btSharePercent, ed2k, bt, state ? &state->bt : nullptr);
    plan.hosterCapKb = outer.secondCapKb;
    // the inner split gives a budget only for a busy BitTorrent
    if (outer.ceilingKb > 0 && hoster.active && plan.ed2kBudgetKb < 0)
        plan.ed2kBudgetKb = outer.firstCapKb;
    return plan;
}

qint64 ed3kUploadCapKb(qint64 shareKb, int ed2kSlots, int ed3kHolders, qint64 ed2kOwnKb)
{
    if (shareKb <= 0)
        return 0;
    if (ed2kSlots <= 0)
        return shareKb;
    const qint64 mine = std::max(ed3kHolders, 1);
    const qint64 fair = shareKb * mine / (mine + ed2kSlots);
    const qint64 own = std::max<qint64>(ed2kOwnKb, 0);
    // was: shareKb - ed2kOwnKb * 5 / 4: eD2K sending nothing (starved) handed ed3k all of it
    // was: half of eD2K's slot part kept on top of its rate: slots that could not take their
    // part left up to half the line idle, with ed3k held at its slot part
    // const qint64 left = shareKb - std::max<qint64>(ed2kOwnKb, 0) - floorKb;
    const qint64 room = std::max({own / 8, (shareKb - fair) / 16, qint64{1}});
    return std::clamp<qint64>(std::max(fair, shareKb - own - room), 1, shareKb);
}

qint64 ed2kUploadFloorKb(qint64 shareKb, int ed2kSlots, int ed3kHolders, qint64 ed2kOwnKb)
{
    if (shareKb <= 0 || ed2kSlots <= 0)
        return 0;
    const qint64 mine = std::max(ed3kHolders, 1);
    const qint64 fair = shareKb * mine / (mine + ed2kSlots);   // ed3k's slot part
    // never more than ed3k's cap leaves, or its debt piles up and the line overshoots
    return std::min((shareKb - fair) / 2, shareKb - ed3kUploadCapKb(shareKb, ed2kSlots, ed3kHolders, ed2kOwnKb));
}

qint64 relayUploadCapKb(qint64 lineKb, int sharePercent, qint64 othersKb)
{
    if (lineKb <= 0)
        return 0;
    const qint64 most = std::max<qint64>(lineKb * std::clamp(sharePercent, 1, 100) / 100, 1);
    const qint64 left = lineKb - std::max<qint64>(othersKb, 0) - lineKb / 16;
    return std::min(most, std::max(left, kRelayMinKb));
}

} // namespace eMule
