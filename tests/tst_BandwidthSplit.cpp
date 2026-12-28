/// @file tst_BandwidthSplit.cpp
/// @brief The global limits divided between eD2K, Usenet and BitTorrent
///        (planDownload/planUpload, transfer/BandwidthSplit).
///
/// Pure arithmetic. Priority eD2K > Usenet > BitTorrent: BitTorrent keeps its share
/// only while the others are busy, and takes the whole line when they are idle.

#include "TestHelpers.h"

#include "transfer/BandwidthSplit.h"

#include <QTest>

#include <algorithm>

using namespace eMule;

namespace {

constexpr qint64 kCeiling = 4000;   // KB/s
constexpr qint64 kKB = 1024;

EngineDemand idle() { return {}; }
EngineDemand busy(qint64 kbPerSec) { return {true, kbPerSec * kKB, kbPerSec * kKB}; }

/// Where the engines settle when each draws min(appetite, its cap) and the plan is
/// recomputed from what they drew. Appetite 0 = idle engine.
struct Settled {
    DownloadPlan plan;
    qint64 ed2kKb = 0;
    qint64 usenetKb = 0;
    qint64 btKb = 0;
};

Settled settleDownload(qint64 ed2kWant, qint64 usenetWant, qint64 btWant, int usenetShare = 50,
                       int btShare = 25)
{
    Settled s;
    DownloadPlanState state;
    for (int round = 0; round < 16; ++round) {
        const EngineDemand ed2k{ed2kWant > 0, s.ed2kKb * kKB, s.ed2kKb * kKB};
        const EngineDemand usenet{usenetWant > 0, s.usenetKb * kKB, s.usenetKb * kKB};
        const EngineDemand bt{btWant > 0, s.btKb * kKB, s.btKb * kKB};
        s.plan = planDownload(kCeiling, usenetShare, btShare, ed2k, usenet, bt, &state);
        const qint64 ed2kCap = s.plan.ed2kBudgetKb >= 0 ? s.plan.ed2kBudgetKb : kCeiling;
        s.ed2kKb = std::min(ed2kWant, ed2kCap);
        s.usenetKb = std::min(usenetWant, s.plan.usenetCapKb);
        s.btKb = std::min(btWant, s.plan.btCapKb);
    }
    return s;
}

} // namespace

class tst_BandwidthSplit : public QObject {
    Q_OBJECT

private slots:
    void unlimitedDividesNothing();
    void combineMergesDemand();
    void btIdleLeavesEd2kAndUsenetAlone();
    void btBorrowsTheWholeLineWhenOthersIdle();
    void allSaturatedHoldTheShares();
    void ed2kAloneRunsFree();
    void btYieldsToEd2kButBorrowsWhatItLeaves();
    void capsNeverZeroOnATinyLine();
    void noLimitDividesTheCapacityWhileEnginesCompete();
    void uploadUnlimitedOrBtIdleHasNoBudget();
    void uploadSaturatedHoldsTheShare();
    void uploadBtBorrowsIdleLine();
    void hosterUploadBorrowsIdleLine();
    void hosterUploadSaturatedHoldsTheShare();
    void hosterIdleLeavesTheTwoEngineSplit();
    void hosterDownloadBorrowsIdleLine();
    void hosterDownloadSaturatedHoldsTheShare();
    void hosterDownloadIdleLeavesTheThreeEngineSplit();
    void hosterDownloadCountsForTheCapacityCeiling();
    void ed3kUploadSharesSlotsWithEd2k();
    void ed2kFloorStaysOutOfEd3kCap();
    void relaysTakeWhatTheOthersLeave();
    void ed3kGetsWhatEd2kSlotsCannotTake();
};

void tst_BandwidthSplit::unlimitedDividesNothing()
{
    const DownloadPlan p = planDownload(0, 50, 25, busy(500), busy(500), busy(500));
    QCOMPARE(p, DownloadPlan{});
    QCOMPARE(p.ed2kBudgetKb, -1);
    QCOMPARE(p.btCapKb, 0);
}

void tst_BandwidthSplit::combineMergesDemand()
{
    const EngineDemand c = EngineDemand::combine(idle(), busy(10));
    QVERIFY(c.active);
    QCOMPARE(c.rateBytesPerSec, 10 * kKB);
    QVERIFY(!EngineDemand::combine(idle(), idle()).active);
}

void tst_BandwidthSplit::btIdleLeavesEd2kAndUsenetAlone()
{
    // Same as the two-engine split on the whole line
    const DownloadPlan three = planDownload(kCeiling, 50, 25, busy(800), busy(800), idle());
    const PairSplit two = computePairSplit(kCeiling, 50, busy(800), busy(800));
    QCOMPARE(three.ed2kBudgetKb, two.firstCapKb);
    QCOMPARE(three.usenetCapKb, two.secondCapKb);
}

void tst_BandwidthSplit::btBorrowsTheWholeLineWhenOthersIdle()
{
    const Settled s = settleDownload(0, 0, 100000);
    QCOMPARE(s.plan.btCapKb, kCeiling);
    QCOMPARE(s.btKb, kCeiling);
    // idle eD2K is held at the line less BitTorrent's reserve, back within ~2 s
    QCOMPARE(s.plan.ed2kBudgetKb, kCeiling - kCeiling / 4);
}

void tst_BandwidthSplit::allSaturatedHoldTheShares()
{
    const Settled s = settleDownload(100000, 100000, 100000);
    // BitTorrent at its 25 %, the other two halve the rest
    QCOMPARE(s.btKb, kCeiling / 4);
    QCOMPARE(s.ed2kKb + s.usenetKb + s.btKb, kCeiling);
    QVERIFY(std::abs(s.ed2kKb - s.usenetKb) <= 1);
}

void tst_BandwidthSplit::ed2kAloneRunsFree()
{
    const DownloadPlan p = planDownload(kCeiling, 50, 25, busy(3000), idle(), idle());
    QCOMPARE(p.ed2kBudgetKb, -1);
}

void tst_BandwidthSplit::btYieldsToEd2kButBorrowsWhatItLeaves()
{
    // eD2K wants 1000 of 4000: BitTorrent gets the other ~3000, not just its 25 %
    const Settled s = settleDownload(1000, 0, 100000);
    QCOMPARE(s.ed2kKb, 1000);
    QVERIFY2(s.btKb >= kCeiling - 1000 - 1000 / 4 - 1, qPrintable(QString::number(s.btKb)));
    QVERIFY(s.ed2kKb + s.btKb <= kCeiling);
    // eD2K hungry: BitTorrent pushed back to its share
    const Settled hungry = settleDownload(100000, 0, 100000);
    QCOMPARE(hungry.btKb, kCeiling / 4);
    QCOMPARE(hungry.ed2kKb, kCeiling - kCeiling / 4);
}

void tst_BandwidthSplit::capsNeverZeroOnATinyLine()
{
    for (qint64 ceiling : {1, 2, 3}) {
        const DownloadPlan p = planDownload(ceiling, 50, 25, busy(100), busy(100), busy(100));
        QVERIFY(p.ed2kBudgetKb >= 1);
        QVERIFY(p.usenetCapKb >= 1);
        QVERIFY(p.btCapKb >= 1);
        const UploadPlan u = planUpload(ceiling, 25, busy(100), busy(100));
        QVERIFY(u.ed2kBudgetKb >= 1);
        QVERIFY(u.btCapKb >= 1);
    }
}

void tst_BandwidthSplit::uploadUnlimitedOrBtIdleHasNoBudget()
{
    QCOMPARE(planUpload(0, 25, busy(100), busy(100)), UploadPlan{});
    const UploadPlan p = planUpload(1000, 25, busy(900), idle());
    QCOMPARE(p.ed2kBudgetKb, -1);
}

void tst_BandwidthSplit::uploadSaturatedHoldsTheShare()
{
    PairState state;
    qint64 ed2k = 0, bt = 0;
    UploadPlan p;
    for (int round = 0; round < 16; ++round) {
        p = planUpload(1000, 25, {true, ed2k * kKB, ed2k * kKB}, {true, bt * kKB, bt * kKB}, &state);
        ed2k = p.ed2kBudgetKb;
        bt = p.btCapKb;
    }
    QCOMPARE(bt, 250);
    QCOMPARE(ed2k, 750);
}

void tst_BandwidthSplit::uploadBtBorrowsIdleLine()
{
    const UploadPlan p = planUpload(1000, 25, idle(), busy(10));
    QCOMPARE(p.btCapKb, 1000);
}

void tst_BandwidthSplit::hosterUploadBorrowsIdleLine()
{
    // eD2K and BitTorrent idle: the hosters take the whole line, eD2K gets a budget
    const UploadPlan p = planUpload(1000, 25, 25, idle(), idle(), busy(10));
    QCOMPARE(p.hosterCapKb, 1000);
    QCOMPARE(p.ed2kBudgetKb, 1000 - 32);   // the busy hoster side's minimum reserve
    // eD2K at a trickle: it keeps only what it uses (+ its minimum), the rest is lent
    const UploadPlan q = planUpload(1000, 25, 25, busy(10), idle(), busy(10));
    QVERIFY(q.hosterCapKb >= 900);
    QCOMPARE(planUpload(0, 25, 25, busy(100), busy(100), busy(100)), UploadPlan{});
}

void tst_BandwidthSplit::hosterUploadSaturatedHoldsTheShare()
{
    UploadPlanState state;
    qint64 ed2k = 0, bt = 0, hoster = 0;
    UploadPlan p;
    for (int round = 0; round < 16; ++round) {
        p = planUpload(1000, 25, 25, {true, ed2k * kKB, ed2k * kKB}, {true, bt * kKB, bt * kKB},
                       {true, hoster * kKB, hoster * kKB}, &state);
        ed2k = p.ed2kBudgetKb;
        bt = p.btCapKb;
        hoster = p.hosterCapKb;
    }
    QCOMPARE(hoster, 250);
    QCOMPARE(ed2k + bt, 750);
    QCOMPARE(bt, 187);
}

void tst_BandwidthSplit::hosterDownloadBorrowsIdleLine()
{
    // the others idle: hoster downloads take the whole line, eD2K gets a budget
    const DownloadPlan p = planDownload(1000, 50, 25, 25, idle(), idle(), idle(), busy(10));
    QCOMPARE(p.hosterCapKb, 1000);
    QCOMPARE(p.ed2kBudgetKb, 1000 - 32);   // the busy hoster side's minimum reserve
    // eD2K at a trickle: the rest is lent to the hosters
    const DownloadPlan q = planDownload(1000, 50, 25, 25, busy(10), idle(), idle(), busy(10));
    QVERIFY(q.hosterCapKb >= 900);
    // no limit: nothing divided
    QCOMPARE(planDownload(0, 50, 25, 25, busy(100), busy(100), busy(100), busy(100)), DownloadPlan{});
}

void tst_BandwidthSplit::hosterDownloadSaturatedHoldsTheShare()
{
    // all four saturated: hosters keep 25 %, BitTorrent 25 % of the rest, Usenet half of what is left
    DownloadPlanState state;
    qint64 ed2k = 0, usenet = 0, bt = 0, hoster = 0;
    DownloadPlan p;
    for (int round = 0; round < 16; ++round) {
        p = planDownload(1000, 50, 25, 25, {true, ed2k * kKB, ed2k * kKB}, {true, usenet * kKB, usenet * kKB},
                         {true, bt * kKB, bt * kKB}, {true, hoster * kKB, hoster * kKB}, &state);
        ed2k = p.ed2kBudgetKb;
        usenet = p.usenetCapKb;
        bt = p.btCapKb;
        hoster = p.hosterCapKb;
    }
    QCOMPARE(hoster, 250);
    QCOMPARE(bt, 187);
    QCOMPARE(ed2k + usenet + bt, 750);
}

void tst_BandwidthSplit::hosterDownloadIdleLeavesTheThreeEngineSplit()
{
    DownloadPlanState four;
    DownloadPlanState three;
    qint64 ed2k = 0, usenet = 0, bt = 0;
    for (int round = 0; round < 16; ++round) {
        const EngineDemand e{true, ed2k * kKB, ed2k * kKB};
        const EngineDemand u{true, usenet * kKB, usenet * kKB};
        const EngineDemand b{true, bt * kKB, bt * kKB};
        const DownloadPlan withHoster = planDownload(1000, 50, 25, 25, e, u, b, idle(), &four);
        const DownloadPlan without = planDownload(1000, 50, 25, e, u, b, &three);
        QCOMPARE(withHoster.ed2kBudgetKb, without.ed2kBudgetKb);
        QCOMPARE(withHoster.usenetCapKb, without.usenetCapKb);
        QCOMPARE(withHoster.btCapKb, without.btCapKb);
        ed2k = without.ed2kBudgetKb;
        usenet = without.usenetCapKb;
        bt = without.btCapKb;
    }
}

void tst_BandwidthSplit::hosterDownloadCountsForTheCapacityCeiling()
{
    // no limit: the capacity is divided once two compete, hosters included
    QCOMPARE(downloadCeilingKb(0, 5000, busy(10), idle(), idle(), busy(10)), 5000);
    QCOMPARE(downloadCeilingKb(0, 5000, idle(), idle(), idle(), busy(10)), 0);
    QCOMPARE(downloadCeilingKb(800, 5000, idle(), idle(), idle(), busy(10)), 800);
}

void tst_BandwidthSplit::hosterIdleLeavesTheTwoEngineSplit()
{
    // no hoster upload: the plan is eD2K against BitTorrent alone
    UploadPlanState state;
    PairState pair;
    qint64 ed2k = 0, bt = 0;
    for (int round = 0; round < 16; ++round) {
        const EngineDemand e{true, ed2k * kKB, ed2k * kKB};
        const EngineDemand b{true, bt * kKB, bt * kKB};
        const UploadPlan three = planUpload(1000, 25, 25, e, b, idle(), &state);
        const UploadPlan two = planUpload(1000, 25, e, b, &pair);
        QCOMPARE(three.ed2kBudgetKb, two.ed2kBudgetKb);
        QCOMPARE(three.btCapKb, two.btCapKb);
        ed2k = two.ed2kBudgetKb;
        bt = two.btCapKb;
    }
}

void tst_BandwidthSplit::ed3kUploadSharesSlotsWithEd2k()
{
    QCOMPARE(ed3kUploadCapKb(0, 3, 2, 100), 0);       // unlimited stays so
    QCOMPARE(ed3kUploadCapKb(300, 0, 1, 0), 300);     // no eD2K slot: all of it
    QCOMPARE(ed3kUploadCapKb(300, 1, 1, 150), 150);   // one slot each: half (the live 2-node rig)
    QCOMPARE(ed3kUploadCapKb(300, 1, 0, 150), 150);   // ed3k counts as one before its first holder
    QCOMPARE(ed3kUploadCapKb(400, 3, 1, 300), 100);   // a slot's part
    QCOMPARE(ed3kUploadCapKb(300, 1, 1, 40), 251);    // what a slow eD2K slot leaves, less room to grow
    QCOMPARE(ed3kUploadCapKb(300, 1, 1, 0), 291);     // a starved eD2K slot keeps room to grow
    QCOMPARE(ed3kUploadCapKb(1, 5, 1, 0), 1);         // never 0 (= none)
}

// eD2K's floor (half its slot part) is what the throttler keeps from ed3k's debt; ed3k's
// cap must leave it, or the debt piles up and the line overshoots
// forwarded for others: last on the line, and it gives way to a network that grows
void tst_BandwidthSplit::relaysTakeWhatTheOthersLeave()
{
    QCOMPARE(relayUploadCapKb(0, 25, 100), 0);        // no limit: none
    QCOMPARE(relayUploadCapKb(1000, 25, 0), 250);     // an idle line: the share
    QCOMPARE(relayUploadCapKb(1000, 25, 800), 138);   // what is left, less 1/16 to grow into
    QCOMPARE(relayUploadCapKb(1000, 25, 1000), kRelayMinKb);
    QCOMPARE(relayUploadCapKb(1000, 25, 5000), kRelayMinKb);
    QCOMPARE(relayUploadCapKb(40, 25, 0), 10);        // never over the share
    QCOMPARE(relayUploadCapKb(1, 1, 0), 1);           // never 0 (= none)
    // eD2K wants the whole line and pays for what is forwarded: within 5 s it has it
    qint64 relay = 250;
    for (int tick = 0; tick < 10; ++tick)
        relay = relayUploadCapKb(1000, 25, 1000 - relay);
    QCOMPARE(relay, kRelayMinKb);
}

void tst_BandwidthSplit::ed2kFloorStaysOutOfEd3kCap()
{
    QCOMPARE(ed2kUploadFloorKb(0, 6, 10, 0), 0);      // unlimited
    QCOMPARE(ed2kUploadFloorKb(300, 0, 10, 0), 0);    // no eD2K slot
    QCOMPARE(ed2kUploadFloorKb(300, 1, 1, 150), 75);    // half of a half
    QCOMPARE(ed2kUploadFloorKb(400, 6, 10, 150), 75);   // 6 of 16 slots = 150, half of it
    QCOMPARE(ed2kUploadFloorKb(300, 1, 1, 40), 49);    // a slow slot: what ed3k's cap leaves
    for (const int ed2kSlots : {1, 3, 6, 20}) {
        for (const int holders : {0, 1, 10, 145}) {
            for (const qint64 own : {0, 5, 40, 150, 400}) {
                const qint64 share = 424;
                QVERIFY(ed3kUploadCapKb(share, ed2kSlots, holders, own)
                        <= share - ed2kUploadFloorKb(share, ed2kSlots, holders, own));
            }
        }
    }
}

// eD2K slots that can't take their part leave it to ed3k; once they can, they are back at it
// within seconds, and the sum never passes the share. One round is a coordinator tick (500 ms).
void tst_BandwidthSplit::ed3kGetsWhatEd2kSlotsCannotTake()
{
    constexpr qint64 share = 2003;
    constexpr int ed2kSlots = 50;
    const qint64 ed3kPart = share / (ed2kSlots + 1);
    qint64 own = 0;
    qint64 cap = 0;
    const auto run = [&](qint64 ed2kCanTake, int ticks) {
        for (int i = 0; i < ticks; ++i) {
            cap = ed3kUploadCapKb(share, ed2kSlots, 1, own);
            own = std::min(ed2kCanTake, share - cap);   // ed3k takes all it may
            QVERIFY(own + cap <= share);
            QVERIFY(cap >= ed3kPart);
        }
    };
    run(750, 20);
    QCOMPARE(own, 750);                  // all eD2K can take
    QVERIFY(cap >= (share - 750) * 8 / 10);   // was 271 KB/s, the rest of the line idle
    run(share, 20);
    QCOMPARE(cap, ed3kPart);             // every slot can take its part: even parts
    QCOMPARE(own, share - ed3kPart);
    run(0, 20);
    run(share, 20);
    QCOMPARE(cap, ed3kPart);             // also from nothing
}

void tst_BandwidthSplit::noLimitDividesTheCapacityWhileEnginesCompete()
{
    // a limit is the ceiling whoever is active
    QCOMPARE(downloadCeilingKb(800, 4000, busy(10), idle(), idle()), 800);
    // none: one engine alone, or an unknown capacity, stays unlimited
    QCOMPARE(downloadCeilingKb(0, 4000, idle(), idle(), idle()), 0);
    QCOMPARE(downloadCeilingKb(0, 4000, idle(), busy(9000), idle()), 0);
    QCOMPARE(downloadCeilingKb(0, 0, busy(10), busy(10), busy(10)), 0);
    QCOMPARE(downloadCeilingKb(0, 4000, busy(10), idle(), busy(10)), 4000);
}

QTEST_GUILESS_MAIN(tst_BandwidthSplit)
#include "tst_BandwidthSplit.moc"
