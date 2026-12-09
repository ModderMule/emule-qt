/// @file tst_StatsHistory.cpp
/// @brief Tests for stats/StatsHistory — sample cadence, ring eviction, seq replay.
///
/// theApp is empty in these tests, so every sample carries zeros. That is exactly
/// what makes the bookkeeping testable in isolation: what matters here is which
/// samples exist, what they are numbered, and which ones a viewer gets back.

#include "TestFixtures.h"
#include "TestHelpers.h"
#include "prefs/Preferences.h"
#include "stats/Statistics.h"
#include "stats/StatsHistory.h"

#include <QTest>

using namespace eMule;
using eMule::testing::ScopedStatistics;

namespace {

/// Restores graphsUpdateSec, which these tests drive directly.
class ScopedGraphInterval {
public:
    explicit ScopedGraphInterval(uint32 secs)
        : m_saved(thePrefs.graphsUpdateSec())
    {
        thePrefs.setGraphsUpdateSec(secs);
    }
    ~ScopedGraphInterval() { thePrefs.setGraphsUpdateSec(m_saved); }

    ScopedGraphInterval(const ScopedGraphInterval&) = delete;
    ScopedGraphInterval& operator=(const ScopedGraphInterval&) = delete;

private:
    uint32 m_saved;
};

/// Feed @p count seconds of samples starting at @p from.
void sampleSeconds(StatsHistory& hist, uint32 from, uint32 count)
{
    for (uint32 i = 0; i < count; ++i)
        hist.sample(from + i);
}

} // namespace

class tst_StatsHistory : public QObject {
    Q_OBJECT

private slots:
    void speed_seqStartsAtOneAndIsMonotonic();
    void speed_sinceReturnsOnlyNewer();
    void speed_ringEvictsOldestAndAdvancesOldestSeq();
    void stats_sinceReturnsOnlyNewer();
    void stats_firstSampleIsImmediate();
    void stats_intervalSpacesSamples();
    void stats_zeroIntervalDisablesStatsButNotSpeed();
    void stats_ringEvictsAtCapacity();
    void reset_clearsBothAndChangesEpoch();
    void fieldsAreCarriedThroughSince();
    void usenetRateSource_isSampledClampedAndClearable();
    void btRateSource_feedsBothScopesAndToolbarTotals();
    void ed3kRateSource_feedsBothScopesAndToolbarDownload();
    void hosterRates_ownApartFromProxy();
    void speed_hosterFetchesInTheToolbarTotal();
    void speed_hosterUploadsInTheToolbarTotal();
    void sampleCbor_roundTripsAllFields();
    void sampleCbor_readsOldSeventeenFields();
    void sampleCbor_readsNineteenFieldsWithoutHoster();
};

void tst_StatsHistory::speed_seqStartsAtOneAndIsMonotonic()
{
    StatsHistory hist;
    QCOMPARE(hist.lastSpeedSeq(), 0u);
    QCOMPARE(hist.oldestSpeedSeq(), 0u);

    sampleSeconds(hist, 1000, 3);

    QCOMPARE(hist.lastSpeedSeq(), 3u);
    QCOMPARE(hist.oldestSpeedSeq(), 1u);

    const auto all = hist.speedSince(0);
    QCOMPARE(all.size(), size_t{3});
    QCOMPARE(all[0].seq, 1u);
    QCOMPARE(all[1].seq, 2u);
    QCOMPARE(all[2].seq, 3u);
}

void tst_StatsHistory::speed_sinceReturnsOnlyNewer()
{
    StatsHistory hist;
    sampleSeconds(hist, 1000, 5);

    QCOMPARE(hist.speedSince(2).size(), size_t{3});
    QCOMPARE(hist.speedSince(2).front().seq, 3u);

    // A viewer that is already current gets nothing back.
    QVERIFY(hist.speedSince(hist.lastSpeedSeq()).empty());
    QVERIFY(hist.speedSince(999).empty());
}

void tst_StatsHistory::speed_ringEvictsOldestAndAdvancesOldestSeq()
{
    StatsHistory hist;
    const auto cap = static_cast<uint32>(StatsHistory::kSpeedCapacity);
    sampleSeconds(hist, 0, cap + 10);

    QCOMPARE(hist.lastSpeedSeq(), cap + 10);
    QCOMPARE(hist.speedSince(0).size(), StatsHistory::kSpeedCapacity);

    // The first 10 aged out, so oldestSeq is what tells a viewer holding seq 5
    // that it can no longer just append.
    QCOMPARE(hist.oldestSpeedSeq(), 11u);
    QVERIFY(hist.oldestSpeedSeq() > 5 + 1);
}

void tst_StatsHistory::stats_sinceReturnsOnlyNewer()
{
    const ScopedGraphInterval interval(1);
    StatsHistory hist;
    sampleSeconds(hist, 1000, 5);
    QCOMPARE(hist.lastStatsSeq(), 5u);

    const auto after2 = hist.statsSince(2);
    QCOMPARE(after2.size(), size_t{3});
    QCOMPARE(after2.front().seq, 3u);

    // A viewer that is already current gets nothing back — otherwise every poll
    // would re-append the newest sample and the trace would run at N times speed.
    QVERIFY(hist.statsSince(hist.lastStatsSeq()).empty());
    QVERIFY(hist.statsSince(999).empty());
}

void tst_StatsHistory::stats_firstSampleIsImmediate()
{
    const ScopedGraphInterval interval(3);
    StatsHistory hist;

    hist.sample(1000);
    QCOMPARE(hist.lastStatsSeq(), 1u);
    QCOMPARE(hist.oldestStatsSeq(), 1u);
}

void tst_StatsHistory::stats_intervalSpacesSamples()
{
    const ScopedGraphInterval interval(3);
    StatsHistory hist;

    sampleSeconds(hist, 1000, 9);   // t = 1000..1008

    // One at t=1000, then every third second: 1003 and 1006.
    QCOMPARE(hist.lastStatsSeq(), 3u);
    QCOMPARE(hist.lastSpeedSeq(), 9u);

    const auto samples = hist.statsSince(0);
    QCOMPARE(samples.size(), size_t{3});
    QCOMPARE(samples[0].timestamp, 1000u);
    QCOMPARE(samples[1].timestamp, 1003u);
    QCOMPARE(samples[2].timestamp, 1006u);
}

void tst_StatsHistory::stats_zeroIntervalDisablesStatsButNotSpeed()
{
    const ScopedGraphInterval interval(0);
    StatsHistory hist;

    sampleSeconds(hist, 1000, 10);

    QCOMPARE(hist.lastStatsSeq(), 0u);
    QVERIFY(hist.statsSince(0).empty());
    QCOMPARE(hist.lastSpeedSeq(), 10u);   // the toolbar graph keeps running
}

void tst_StatsHistory::stats_ringEvictsAtCapacity()
{
    const ScopedGraphInterval interval(1);
    StatsHistory hist;

    const auto cap = static_cast<uint32>(StatsHistory::kStatsCapacity);
    sampleSeconds(hist, 0, cap + 5);

    QCOMPARE(hist.lastStatsSeq(), cap + 5);
    QCOMPARE(hist.statsSince(0).size(), StatsHistory::kStatsCapacity);
    QCOMPARE(hist.oldestStatsSeq(), 6u);
}

void tst_StatsHistory::reset_clearsBothAndChangesEpoch()
{
    const ScopedGraphInterval interval(1);
    StatsHistory hist;

    sampleSeconds(hist, 1000, 5);
    const uint32 epochBefore = hist.epoch();
    QVERIFY(hist.lastStatsSeq() > 0);

    hist.reset();

    QCOMPARE(hist.lastStatsSeq(), 0u);
    QCOMPARE(hist.lastSpeedSeq(), 0u);
    QCOMPARE(hist.oldestStatsSeq(), 0u);
    QCOMPARE(hist.oldestSpeedSeq(), 0u);
    QVERIFY(hist.statsSince(0).empty());
    QVERIFY(hist.speedSince(0).empty());

    // The renumbering is why the epoch has to move: a viewer sitting on seq 5 would
    // otherwise see nothing new until the sequence climbed past 5 again, and would
    // then splice the new run onto the old trace.
    QVERIFY(hist.epoch() != epochBefore);

    sampleSeconds(hist, 2000, 2);
    QCOMPARE(hist.lastStatsSeq(), 2u);
}

void tst_StatsHistory::fieldsAreCarriedThroughSince()
{
    const ScopedGraphInterval interval(1);
    StatsHistory hist;

    hist.sample(4242);

    const auto samples = hist.statsSince(0);
    QCOMPARE(samples.size(), size_t{1});
    QCOMPARE(samples[0].seq, 1u);
    QCOMPARE(samples[0].timestamp, 4242u);

    // theApp is empty here, so every series reads zero rather than garbage.
    QCOMPARE(samples[0].downCurrent, 0.0f);
    QCOMPARE(samples[0].upCurrent, 0.0f);
    QCOMPARE(samples[0].upNoOverhead, 0.0f);
    QCOMPARE(samples[0].connActive, 0u);
    QCOMPARE(samples[0].downTransferring, 0u);
    QCOMPARE(samples[0].usenetDown, 0.0f);   // no source installed
    QCOMPARE(samples[0].btDown, 0.0f);
    QCOMPARE(samples[0].btUp, 0.0f);
}

// Core cannot see the Usenet engine, so the daemon hands it a reader. The
// daemon clears it before the engine goes away; a cleared source reads 0.
void tst_StatsHistory::usenetRateSource_isSampledClampedAndClearable()
{
    const ScopedGraphInterval interval(1);
    StatsHistory hist;

    float rate = 512.0f;
    hist.setUsenetDownRateSource([&rate] { return rate; });
    hist.sample(100);
    rate = -5.0f;                       // a rate is never negative on a graph
    hist.sample(101);
    hist.setUsenetDownRateSource({});
    hist.sample(102);

    const auto samples = hist.statsSince(0);
    QCOMPARE(samples.size(), size_t{3});
    QCOMPARE(samples[0].usenetDown, 512.0f);
    QCOMPARE(samples[1].usenetDown, 0.0f);
    QCOMPARE(samples[2].usenetDown, 0.0f);

    // The toolbar's speed samples carry the total, Usenet included.
    const auto speed = hist.speedSince(0);
    QCOMPARE(speed.size(), size_t{3});
    QCOMPARE(speed[0].down, 512.0f);
    QCOMPARE(speed[1].down, 0.0f);
    QCOMPARE(speed[2].down, 0.0f);
}

// BitTorrent has its own lines in both scopes and counts into the toolbar totals,
// down and up, on top of Usenet's download.
void tst_StatsHistory::btRateSource_feedsBothScopesAndToolbarTotals()
{
    const ScopedGraphInterval interval(1);
    StatsHistory hist;

    EngineRates bt{300.0f, 40.0f};
    hist.setUsenetDownRateSource([] { return 100.0f; });
    hist.setBtRateSource([&bt] { return bt; });
    hist.sample(100);
    bt = {-1.0f, -2.0f};                 // clamped like Usenet's
    hist.sample(101);
    hist.setBtRateSource({});
    hist.sample(102);

    const auto samples = hist.statsSince(0);
    QCOMPARE(samples.size(), size_t{3});
    QCOMPARE(samples[0].btDown, 300.0f);
    QCOMPARE(samples[0].btUp, 40.0f);
    QCOMPARE(samples[1].btDown, 0.0f);
    QCOMPARE(samples[1].btUp, 0.0f);
    QCOMPARE(samples[2].btDown, 0.0f);

    const auto speed = hist.speedSince(0);
    QCOMPARE(speed.size(), size_t{3});
    QCOMPARE(speed[0].down, 400.0f);     // Usenet + BitTorrent
    QCOMPARE(speed[0].up, 40.0f);
    QCOMPARE(speed[1].down, 100.0f);
    QCOMPARE(speed[1].up, 0.0f);
    QCOMPARE(speed[2].down, 100.0f);
}

// ed3k has its own lines in both scopes (fields 17/18); the toolbar adds its download
// only (its sent bytes are in eD2K's upload rate already).
void tst_StatsHistory::ed3kRateSource_feedsBothScopesAndToolbarDownload()
{
    const ScopedGraphInterval interval(1);
    StatsHistory hist;

    EngineRates e3{20.0f, 8.0f};
    hist.setEd3kRateSource([&e3] { return e3; });
    hist.sample(100);
    e3 = {-1.0f, -1.0f};
    hist.sample(101);
    hist.setEd3kRateSource({});
    hist.sample(102);

    const auto samples = hist.statsSince(0);
    QCOMPARE(samples.size(), size_t{3});
    QCOMPARE(samples[0].ed3kDown, 20.0f);
    QCOMPARE(samples[0].ed3kUp, 8.0f);
    QCOMPARE(samples[1].ed3kDown, 0.0f);
    QCOMPARE(samples[1].ed3kUp, 0.0f);
    QCOMPARE(samples[2].ed3kDown, 0.0f);

    const auto speed = hist.speedSince(0);
    QCOMPARE(speed[0].down, 20.0f);
    QCOMPARE(speed[0].up, 0.0f);
}

// Hoster lines from the counters' growth between samples: own downloads (hoster + proxies,
// not ed3k peers) apart from fetched for / sent to proxy buyers. A reset starts over.
void tst_StatsHistory::hosterRates_ownApartFromProxy()
{
    const ScopedGraphInterval interval(2);
    ScopedStatistics stats;
    StatsHistory hist;
    HosterCounters& h = stats->hosterSession();

    hist.sample(100);   // the base: no rate yet
    h.hosterBytes += 2048;
    h.proxyBytes += 2048;
    h.peerBytes += 100 * 1024;   // in the ed3k line
    h.proxyFetchedBytes += 8192;
    h.proxySentBytes += 4096;
    hist.sample(102);
    h = HosterCounters{};   // statistics reset
    hist.sample(104);
    h.proxySentBytes += 2048;
    hist.sample(106);

    const auto samples = hist.statsSince(0);
    QCOMPARE(samples.size(), size_t{4});
    QCOMPARE(samples[0].hosterDown, 0.0f);
    QCOMPARE(samples[1].hosterDown, 2.0f);       // 4 KiB in 2 s
    QCOMPARE(samples[1].hosterProxyDown, 4.0f);
    QCOMPARE(samples[1].hosterProxyUp, 2.0f);
    QCOMPARE(samples[2].hosterDown, 0.0f);
    QCOMPARE(samples[2].hosterProxyUp, 0.0f);
    QCOMPARE(samples[3].hosterProxyUp, 1.0f);
    QCOMPARE(samples[3].hosterProxyDown, 0.0f);
}

// Toolbar / status bar: hoster fetches (own, for proxy peers); proxy pieces and ed3k peers
// are ed3k file bytes, never twice
void tst_StatsHistory::speed_hosterFetchesInTheToolbarTotal()
{
    ScopedStatistics stats;
    StatsHistory hist;
    HosterCounters& h = stats->hosterSession();

    hist.sample(100);
    QCOMPARE(hist.hosterDownRate(), 0.0f);
    h.hosterBytes += 2048;
    h.proxyFetchedBytes += 2048;
    h.proxyBytes += 10240;
    h.peerBytes += 10240;
    hist.sample(101);
    QCOMPARE(hist.hosterDownRate(), 4.0f);
    QCOMPARE(hist.speedSince(0).back().down, 4.0f);
    hist.sample(103);
    QCOMPARE(hist.hosterDownRate(), (4.0f / 3.0f));   // the window: 4 KiB over 3 s
    for (uint32 t = 104; t <= 106; ++t)
        hist.sample(t);
    QCOMPARE(hist.hosterDownRate(), 0.0f);   // aged out
    h = HosterCounters{};   // statistics reset
    hist.sample(107);
    QCOMPARE(hist.hosterDownRate(), 0.0f);
    h.hosterBytes += 1024;
    hist.sample(108);
    QCOMPARE(hist.hosterDownRate(), 1.0f);
}

// lockerup uploads: in the toolbar's upload line and the session total, a reset starts over
void tst_StatsHistory::speed_hosterUploadsInTheToolbarTotal()
{
    ScopedStatistics stats;
    StatsHistory hist;
    uint64 sent = 0;
    hist.setHosterUpSource([&sent] { return sent; });

    hist.sample(100);
    QCOMPARE(hist.hosterUpRate(), 0.0f);
    sent += 8192;
    hist.sample(102);
    QCOMPARE(hist.hosterUpRate(), 4.0f);
    QCOMPARE(hist.speedSince(0).back().up, 4.0f);
    QCOMPARE(hist.speedSince(0).back().down, 0.0f);
    QCOMPARE(hist.hosterUpBytes(), uint64(8192));
    hist.reset();
    QCOMPARE(hist.hosterUpBytes(), uint64(0));
    sent += 1024;
    QCOMPARE(hist.hosterUpBytes(), uint64(1024));
    hist.setHosterUpSource({});
    hist.sample(103);
    QCOMPARE(hist.hosterUpRate(), 0.0f);
    QCOMPARE(hist.hosterUpBytes(), uint64(0));
}

// GetStatsHistory sends a sample positionally: 22 fields, hoster last.
void tst_StatsHistory::sampleCbor_roundTripsAllFields()
{
    StatsGraphSample s;
    s.seq = 7;
    s.timestamp = 1234;
    s.downCurrent = 1.5f;
    s.upFriend = 2.5f;
    s.connActive = 9;
    s.downTransferring = 3;
    s.usenetDown = 4.0f;
    s.btDown = 5.0f;
    s.btUp = 6.0f;
    s.ed3kDown = 7.0f;
    s.ed3kUp = 8.0f;
    s.hosterDown = 9.0f;
    s.hosterProxyDown = 10.0f;
    s.hosterProxyUp = 11.0f;
    const QCborArray a = statsSampleToCbor(s);
    QCOMPARE(a.size(), qsizetype(kStatsSampleFields));
    QCOMPARE(a.at(17).toDouble(), 7.0);
    QCOMPARE(a.at(18).toDouble(), 8.0);
    QCOMPARE(a.at(21).toDouble(), 11.0);
    const auto back = statsSampleFromCbor(a);
    QVERIFY(back);
    QCOMPARE(back->seq, 7u);
    QCOMPARE(back->timestamp, 1234u);
    QCOMPARE(back->downCurrent, 1.5f);
    QCOMPARE(back->upFriend, 2.5f);
    QCOMPARE(back->connActive, 9u);
    QCOMPARE(back->downTransferring, 3u);
    QCOMPARE(back->btUp, 6.0f);
    QCOMPARE(back->ed3kDown, 7.0f);
    QCOMPARE(back->ed3kUp, 8.0f);
    QCOMPARE(back->hosterDown, 9.0f);
    QCOMPARE(back->hosterProxyDown, 10.0f);
    QCOMPARE(back->hosterProxyUp, 11.0f);
}

// A core before ed3k sends 17 fields: still read, ed3k as 0; shorter is dropped.
void tst_StatsHistory::sampleCbor_readsOldSeventeenFields()
{
    StatsGraphSample s;
    s.seq = 3;
    s.btUp = 6.0f;
    QCborArray a = statsSampleToCbor(s);
    while (a.size() > kStatsSampleFieldsOld)
        a.removeLast();
    const auto back = statsSampleFromCbor(a);
    QVERIFY(back);
    QCOMPARE(back->seq, 3u);
    QCOMPARE(back->btUp, 6.0f);
    QCOMPARE(back->ed3kDown, 0.0f);
    QCOMPARE(back->ed3kUp, 0.0f);
    a.removeLast();
    QVERIFY(!statsSampleFromCbor(a));
}

// A core before the hoster lines sends 19 fields: ed3k read, hoster as 0.
void tst_StatsHistory::sampleCbor_readsNineteenFieldsWithoutHoster()
{
    StatsGraphSample s;
    s.ed3kUp = 8.0f;
    s.hosterProxyUp = 3.0f;
    QCborArray a = statsSampleToCbor(s);
    while (a.size() > 19)
        a.removeLast();
    const auto back = statsSampleFromCbor(a);
    QVERIFY(back);
    QCOMPARE(back->ed3kUp, 8.0f);
    QCOMPARE(back->hosterProxyUp, 0.0f);
}

QTEST_MAIN(tst_StatsHistory)
#include "tst_StatsHistory.moc"
