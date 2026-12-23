/// @file tst_SpeedRules.cpp
/// @brief UL:DL ratio (3x/4x, 5x past 12, 10x from 20), linked sliders, throttle floors; the core's stored-pair clamp.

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
    void clampDownForUp_mfcCheckUp();
    void raiseUpForDown_mfcCheckDown();
    void raiseUpForDown_alwaysCarriesTheDownload();
    void throttle_halvesDownToTheFloors();
    void throttle_capacityBelowTheFloors();
    void enforceSpeedRatio_holdsTheStoredPair();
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

void tst_SpeedRules::clampDownForUp_mfcCheckUp()
{
    QCOMPARE(clampDownForUp(3, 500), 9u);
    QCOMPARE(clampDownForUp(5, 500), 20u);
    QCOMPARE(clampDownForUp(10, 500), 40u);
    QCOMPARE(clampDownForUp(12, 500), 48u);
    QCOMPARE(clampDownForUp(13, 500), 65u);
    QCOMPARE(clampDownForUp(10, 30), 30u);       // already below
    QCOMPARE(clampDownForUp(19, 500), 95u);
    QCOMPARE(clampDownForUp(20, 500), 200u);     // 10x, not free as in MFC
    QCOMPARE(clampDownForUp(200, 3000), 2000u);
    QCOMPARE(clampDownForUp(200, 500), 500u);
    QCOMPARE(clampDownForUp(100, 0), 1000u);      // unlimited download capped
    QCOMPARE(clampDownForUp(0, 500), 500u);      // unlimited upload
    QCOMPARE(clampDownForUp(5, 0), 20u);         // unlimited download capped all the same
    QCOMPARE(clampDownForUp(500, 900, 600), 600u);   // capacity
}

void tst_SpeedRules::raiseUpForDown_mfcCheckDown()
{
    QCOMPARE(raiseUpForDown(1, 12), 4u);    // (12+2)/3
    QCOMPARE(raiseUpForDown(5, 40), 10u);   // (40+3)/4
    QCOMPARE(raiseUpForDown(5, 48), 12u);   // 4x tier end
    QCOMPARE(raiseUpForDown(5, 49), 13u);   // past it: 5x from 13
    QCOMPARE(raiseUpForDown(5, 60), 13u);
    QCOMPARE(raiseUpForDown(5, 66), 14u);   // (66+4)/5
    QCOMPARE(raiseUpForDown(5, 95), 19u);   // 5x tier end
    QCOMPARE(raiseUpForDown(5, 96), 20u);   // past it: 10x from 20
    QCOMPARE(raiseUpForDown(30, 900), 90u);
    QCOMPARE(raiseUpForDown(400, 900), 400u);   // already carries it
    QCOMPARE(raiseUpForDown(5, 60, 8), 8u); // capacity
    QCOMPARE(raiseUpForDown(0, 900), 0u);   // unlimited upload
}

void tst_SpeedRules::raiseUpForDown_alwaysCarriesTheDownload()
{
    for (uint32 down = 1; down <= 400; ++down) {
        for (uint32 up = 1; up <= 80; ++up) {
            const uint32 raised = raiseUpForDown(up, down);
            QVERIFY2(raised >= up, qPrintable(QStringLiteral("%1/%2").arg(up).arg(down)));
            QVERIFY2(clampDownForUp(raised, down) == down,
                     qPrintable(QStringLiteral("up %1 down %2 -> %3").arg(up).arg(down).arg(raised)));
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
        QCOMPARE(clampDownForUp(next.up, next.down), next.down);   // ratio kept
        cur = next;
        QVERIFY(++clicks < 20);
    }
    QCOMPARE(throttleStep({capUp, capDown}, capUp, capDown), (Limits{500, 5000}));
    // stops once either side reached its floor
    QVERIFY(cur.up == kThrottleFloorUp || cur.down == kThrottleFloorDown);
    QVERIFY(!canThrottle({10, 400}, capUp, capDown));
    QVERIFY(!canThrottle({100, 40}, capUp, capDown));
    QVERIFY(canThrottle({11, 41}, capUp, capDown));
    // unlimited halves from the capacity (10x of the upload holds the download)
    QCOMPARE(throttleStep({0, 0}, capUp, capDown), (Limits{500, 5000}));
    QCOMPARE(throttleStep({0, 0}, capUp, 20000), (Limits{500, 5000}));
}

void tst_SpeedRules::throttle_capacityBelowTheFloors()
{
    // 5 up / 30 down line: floors follow the capacity, the ratio wins over the DL floor
    QCOMPARE(floorUp(5), 5u);
    QCOMPARE(floorDown(5, 30), 20u);   // 4x of 5
    QCOMPARE(floorDown(100, 30), 30u);
    QCOMPARE(floorDown(100, 1000), 40u);
    const Limits l = throttleStep({5, 20}, 5, 30);
    QCOMPARE(l, (Limits{5, 20}));
    QVERIFY(!canThrottle({5, 20}, 5, 30));
}

void tst_SpeedRules::enforceSpeedRatio_holdsTheStoredPair()
{
    Preferences prefs;
    prefs.setMaxGraphUploadRate(100);
    prefs.setMaxGraphDownloadRate(1000);

    // upload moved: download pulled down
    prefs.setMaxUpload(5);
    prefs.setMaxDownload(500);
    QVERIFY(prefs.enforceSpeedRatio(false));
    QCOMPARE(prefs.configuredMaxUpload(), 5u);
    QCOMPARE(prefs.configuredMaxDownload(), 20u);

    // download moved: upload pushed up
    prefs.setMaxDownload(60);
    QVERIFY(prefs.enforceSpeedRatio(true));
    QCOMPARE(prefs.configuredMaxUpload(), 13u);
    QCOMPARE(prefs.configuredMaxDownload(), 60u);

    // within the ratio, or unlimited upload: untouched
    QVERIFY(!prefs.enforceSpeedRatio(false));
    prefs.setMaxUpload(0);
    prefs.setMaxDownload(0);
    QVERIFY(!prefs.enforceSpeedRatio(false));
    QCOMPARE(prefs.configuredMaxDownload(), 0u);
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
