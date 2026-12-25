/// @file tst_SpeedRules.cpp
/// @brief UL:DL ratio (3x/4x, 5x past 12, 10x from 20), its base, linked sliders, throttle floors.

#include "TestHelpers.h"

#include "prefs/Preferences.h"
#include "prefs/SpeedRules.h"
#include "transfer/DownloadQueue.h"

#include <QTest>

using namespace eMule;
using namespace eMule::SpeedRules;

class tst_SpeedRules : public QObject {
    Q_OBJECT

private slots:
    void ratioCoef_mfcTiers();
    void linkLimits_holdsThePair();
    void raiseUpForDown_smallestThatCarries();
    void throttle_halvesDownToTheFloors();
    void throttle_capacityBelowTheFloors();
    void ratioBase_capOrRecentAverage();
};

void tst_SpeedRules::ratioCoef_mfcTiers()
{
    // 3x under 4, 4x up to 12 inclusive, 5x under 20, 10x from there with no upper end
    QCOMPARE(ratioCoef(0), 0u);
    QCOMPARE(ratioCoef(1), 3u);
    QCOMPARE(ratioCoef(3), 3u);
    QCOMPARE(ratioCoef(4), 4u);
    QCOMPARE(ratioCoef(10), 4u);
    QCOMPARE(ratioCoef(12), 4u);
    QCOMPARE(ratioCoef(13), 5u);
    QCOMPARE(ratioCoef(19), 5u);
    QCOMPARE(ratioCoef(20), 10u);
    QCOMPARE(ratioCoef(100000), 10u);
    QCOMPARE(ratioCoefBytes(4 * 1024 - 1), uint64{3});
    QCOMPARE(ratioCoefBytes(12 * 1024), uint64{4});
    QCOMPARE(ratioCoefBytes(12 * 1024 + 1), uint64{5});
    QCOMPARE(ratioCoefBytes(20 * 1024 - 1), uint64{5});
    QCOMPARE(ratioCoefBytes(20 * 1024), uint64{10});
}

void tst_SpeedRules::linkLimits_holdsThePair()
{
    // download moved: the upload follows, up to its capacity
    QCOMPARE(linkLimits({50, 900}, true, 200), (Limits{90, 900}));
    QCOMPARE(linkLimits({50, 3000}, true, 200), (Limits{200, 2000}));
    QCOMPARE(linkLimits({150, 900}, true, 200), (Limits{150, 900}));
    // upload moved: the download follows
    QCOMPARE(linkLimits({50, 900}, false, 200), (Limits{50, 500}));
    QCOMPARE(linkLimits({12, 900}, false, 200), (Limits{12, 48}));
    QCOMPARE(linkLimits({50, 300}, false, 200), (Limits{50, 300}));
    // unlimited on either side: nothing to hold
    QCOMPARE(linkLimits({0, 900}, true, 200), (Limits{0, 900}));
    QCOMPARE(linkLimits({50, 0}, false, 200), (Limits{50, 0}));
}

void tst_SpeedRules::raiseUpForDown_smallestThatCarries()
{
    for (uint32 down = 1; down <= 400; ++down) {
        for (uint32 up = 1; up <= 80; ++up) {
            uint32 want = up;
            while (clampDownForUp(want, down) != down)
                ++want;
            QCOMPARE(raiseUpForDown(up, down), want);
        }
    }
}

void tst_SpeedRules::throttle_halvesDownToTheFloors()
{
    constexpr uint32 capUp = 1000;
    constexpr uint32 capDown = 10000;
    Limits cur{capUp, capDown};
    int clicks = 0;
    while (canThrottle(cur, capUp, capDown)) {
        const Limits next = throttleStep(cur, capUp, capDown);
        QVERIFY(next.up <= cur.up && next.down <= cur.down);
        QVERIFY(next.up >= kThrottleFloorUp && next.down >= kThrottleFloorDown);
        cur = next;
        QVERIFY(++clicks < 20);
    }
    QCOMPARE(throttleStep({capUp, capDown}, capUp, capDown), (Limits{500, 5000}));
    // stops once both sides reached their floor
    QCOMPARE(cur, (Limits{kThrottleFloorUp, kThrottleFloorDown}));
    QVERIFY(canThrottle({10, 400}, capUp, capDown));
    QCOMPARE(throttleStep({10, 400}, capUp, capDown), (Limits{10, 200}));
    QVERIFY(canThrottle({100, 40}, capUp, capDown));
    QCOMPARE(throttleStep({5, 400}, capUp, capDown), (Limits{5, 200}));   // never raised to the floor
    QVERIFY(!canThrottle({10, 40}, capUp, capDown));
    QVERIFY(canThrottle({11, 41}, capUp, capDown));
    // unlimited halves from the capacity (each side on its own)
    QCOMPARE(throttleStep({0, 0}, capUp, capDown), (Limits{500, 5000}));
    QCOMPARE(throttleStep({0, 0}, capUp, 20000), (Limits{500, 10000}));
}

void tst_SpeedRules::throttle_capacityBelowTheFloors()
{
    // 5 up / 30 down line: floors follow the capacity
    QCOMPARE(floorUp(5), 5u);
    QCOMPARE(floorDown(30), 30u);
    QCOMPARE(floorDown(1000), 40u);
    QCOMPARE(throttleStep({5, 30}, 5, 30), (Limits{5, 30}));
    QVERIFY(!canThrottle({5, 30}, 5, 30));
}

void tst_SpeedRules::ratioBase_capOrRecentAverage()
{
    constexpr uint64 cap = 100 * 1024;
    QCOMPARE(DownloadQueue::ratioBase(cap, 0, true, cap), cap);              // no data
    QCOMPARE(DownloadQueue::ratioBase(cap, 60 * 1024, true, cap), cap);      // within 50 %
    QCOMPARE(DownloadQueue::ratioBase(cap, 140 * 1024, true, cap), cap);
    QCOMPARE(DownloadQueue::ratioBase(cap, 40 * 1024, true, cap), uint64{40 * 1024});
    QCOMPARE(DownloadQueue::ratioBase(cap, 40 * 1024, false, cap), cap);     // nobody waits
    QCOMPARE(DownloadQueue::ratioBase(cap, 200 * 1024, false, cap), uint64{200 * 1024});
    QCOMPARE(DownloadQueue::ratioBase(0, 40 * 1024, true, 0), uint64{40 * 1024});
    QCOMPARE(DownloadQueue::ratioBase(0, 40 * 1024, false, 0), uint64{0}); // no ratio
    QCOMPARE(DownloadQueue::ratioBase(0, 0, true, 0), uint64{0});
    // BitTorrent holds 60 % of the line: a low avg is measured against eMule's 40
    constexpr uint64 share = 40 * 1024;
    QCOMPARE(DownloadQueue::ratioBase(cap, 35 * 1024, true, share), cap);
    QCOMPARE(DownloadQueue::ratioBase(cap, 20 * 1024, true, share), cap);           // exactly half
    QCOMPARE(DownloadQueue::ratioBase(cap, 15 * 1024, true, share), uint64{15 * 1024});
    QCOMPARE(DownloadQueue::ratioBase(cap, 15 * 1024, false, share), cap);
    QCOMPARE(DownloadQueue::ratioBase(cap, 60 * 1024, true, share), cap);           // above the share, not the line
}

QTEST_GUILESS_MAIN(tst_SpeedRules)
#include "tst_SpeedRules.moc"
