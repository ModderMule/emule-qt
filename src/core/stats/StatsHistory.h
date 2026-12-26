#pragma once

/// @file StatsHistory.h
/// @brief Core-owned sample history for the statistics graphs and the toolbar graph.
///
/// The GUI used to collect these samples for itself, on its own timers. That meant
/// the traces died with the GUI process, and two GUIs attached to one daemon drew
/// two different pictures of the same core. Core samples once; a viewer asks for
/// whatever it is missing (the fromSeq replay in IpcClientHandler, modelled on
/// GetServerMessages).

#include "utils/Types.h"

#include <QCborArray>
#include <QObject>

#include <deque>
#include <functional>
#include <optional>
#include <vector>

namespace eMule {

/// One point of every series the three statistics graphs draw.
///
/// Field order follows MFC CStatisticsDlg::SetCurrentRate
/// (srchybrid/StatisticsDlg.cpp:569-600) — the single place MFC feeds all three
/// scopes.
struct StatsGraphSample {
    uint32 seq = 0;         ///< monotonic, 1-based; 0 means "no sample"
    uint32 timestamp = 0;   ///< epoch seconds

    // Download scope (MFC IDC_SCOPE_D)
    float downAvgSession = 0.0f;
    float downAvgTime    = 0.0f;
    float downCurrent    = 0.0f;

    // Upload scope (MFC IDC_SCOPE_U)
    float upAvgSession  = 0.0f;
    float upAvgTime     = 0.0f;
    float upCurrent     = 0.0f;
    float upNoOverhead  = 0.0f;
    float upFriend      = 0.0f;

    // Connections scope (MFC IDC_STATSSCOPE)
    uint32 connActive       = 0;
    uint32 upActive         = 0;
    uint32 upTotal          = 0;
    uint32 downTransferring = 0;

    // Not in MFC — appended so the MFC order above stays intact. Download scope.
    float usenetDown = 0.0f;   ///< KB/s, NNTP wire rate
    float btDown = 0.0f;       ///< KB/s, BitTorrent payload. Download scope
    float btUp   = 0.0f;       ///< KB/s, BitTorrent payload. Upload scope
    float ed3kDown = 0.0f;     ///< KB/s, ed3k wire rate (BandwidthCoordinator). Download scope
    float ed3kUp   = 0.0f;     ///< KB/s, ed3k wire rate. Upload scope
    float hosterDown = 0.0f;       ///< KB/s, own hoster downloads (hosters + proxies). Download scope
    float hosterProxyDown = 0.0f;  ///< KB/s, fetched from hosters for proxy buyers. Download scope
    float hosterProxyUp = 0.0f;    ///< KB/s, pieces handed to proxy buyers. Upload scope
};

/// Fields of a StatsGraphSample on the wire (GetStatsHistory "samples"), positional in
/// the order above. A sample of an older core has kStatsSampleFieldsOld (no ed3k)
/// or 19 (no hoster).
inline constexpr int kStatsSampleFields = 22;
inline constexpr int kStatsSampleFieldsOld = 17;

/// Down/up rate of an engine core cannot see, in KB/s.
struct EngineRates {
    float down = 0.0f;
    float up   = 0.0f;
};

/// One point of the toolbar download/upload graph.
struct SpeedSample {
    uint32 seq  = 0;
    float  down = 0.0f;   ///< KB/s, eD2K + Usenet + BitTorrent + ed3k + hoster (own, proxy fetches)
    float  up   = 0.0f;   ///< KB/s, eD2K + BitTorrent
};

/// One sample as the positional array of GetStatsHistory (kStatsSampleFields).
[[nodiscard]] QCborArray statsSampleToCbor(const StatsGraphSample& s);
/// The array back; one of an older core (17/19 fields) reads ed3k/hoster as 0. nullopt: too short.
[[nodiscard]] std::optional<StatsGraphSample> statsSampleFromCbor(const QCborArray& a);

/// Ring-buffered sample history for every graph in the UI.
class StatsHistory : public QObject {
    Q_OBJECT

public:
    explicit StatsHistory(QObject* parent = nullptr);

    /// One sample is one pixel in the scopes, so this is the widest plot a viewer can
    /// fill after connecting — StatsGraph::kMaxPoints. MFC starts at 1024 and grows
    /// with the window.
    static constexpr size_t kStatsCapacity = 4096;
    /// 60 min at 1 s — the widest range the options spin offers.
    static constexpr size_t kSpeedCapacity = 3600;

    /// Take one sample. Called from the ~1 s slow path of CoreSession::onTimer().
    ///
    /// Always records a SpeedSample. Records a StatsGraphSample only once
    /// thePrefs.graphsUpdateSec() has elapsed, and not at all while that pref is 0 —
    /// MFC gates SetCurrentRate on GetTrafficOMeterInterval() the same way
    /// (srchybrid/UploadQueue.cpp:947).
    ///
    /// @param nowSecs current epoch seconds; passed in so the cadence is testable
    ///                without waiting on the wall clock.
    void sample(uint32 nowSecs);

    /// Samples newer than @p seq, oldest first. Empty once the caller is current.
    [[nodiscard]] std::vector<StatsGraphSample> statsSince(uint32 seq) const;
    [[nodiscard]] std::vector<SpeedSample> speedSince(uint32 seq) const;

    [[nodiscard]] uint32 lastStatsSeq() const { return m_statsSeq; }
    [[nodiscard]] uint32 lastSpeedSeq() const { return m_speedSeq; }

    /// Sequence of the oldest sample still held; 0 when empty. A viewer whose last
    /// seq is older than this has missed samples that have since aged out, and must
    /// clear what it has instead of appending to it.
    [[nodiscard]] uint32 oldestStatsSeq() const;
    [[nodiscard]] uint32 oldestSpeedSeq() const;

    /// Identifies this history's continuity. A viewer that sees a different value
    /// than last time must drop its own buffer. Changes when the daemon restarts
    /// (new process, new value) and when reset() renumbers the sequences — without
    /// it, a viewer holding seq 500 would sit frozen after a reset waiting for a
    /// sequence that starts again at 1.
    [[nodiscard]] uint32 epoch() const { return m_epoch; }

    /// Drop both histories and restart the sequences (Tools -> Reset statistics).
    void reset();

    /// Where StatsGraphSample::usenetDown comes from, in KB/s. Injected by the
    /// daemon because core must not know Usenet; cleared ({}) before the engine
    /// goes away. Unset reads as 0.
    void setUsenetDownRateSource(std::function<float()> source);

    /// Same for StatsGraphSample::btDown/btUp, which the toolbar totals include too.
    void setBtRateSource(std::function<EngineRates()> source);

    /// Same for StatsGraphSample::ed3kDown/ed3kUp (KB/s). The toolbar adds the download
    /// only: ed3k's sent bytes are in eD2K's upload rate already (BandwidthCoordinator).
    void setEd3kRateSource(std::function<EngineRates()> source);

    /// Hoster download KB/s at the last speed sample: own fetches and those for proxy
    /// peers (Statistics' hoster counters, over the last few seconds). Status bar total.
    [[nodiscard]] float hosterDownRate() const { return m_hosterDown.rate; }
    /// KB/s now, setEd3kRateSource's
    [[nodiscard]] float ed3kDownRate() const { return m_ed3kRates ? m_ed3kRates().down : 0.0f; }

    /// Hoster uploads (lockerup): bytes sent since the daemon started. Cleared ({}) before
    /// the uploader goes away. Unset reads as 0.
    void setHosterUpSource(std::function<uint64()> source);
    /// Hoster upload KB/s at the last speed sample; the toolbar and status bar add it
    [[nodiscard]] float hosterUpRate() const { return m_hosterUp.rate; }
    /// Hoster upload bytes this session (since the last reset())
    [[nodiscard]] uint64 hosterUpBytes() const;

private:
    /// KB/s over the last few seconds of a growing byte counter: hoster data comes in bursts
    struct WindowRate {
        static constexpr uint32 kWindowSecs = 4;
        std::deque<std::pair<uint32, uint64>> at;   ///< (secs, bytes)
        float rate = 0.0f;
        void add(uint32 nowSecs, uint64 bytes);
        void clear() { at.clear(); rate = 0.0f; }
    };

    void takeStatsSample(uint32 nowSecs);
    void takeSpeedSample(uint32 nowSecs);
    /// m_hosterDown / m_hosterUp from the hoster counters' growth
    void sampleHosterRates(uint32 nowSecs);
    [[nodiscard]] EngineRates btRates() const;   ///< clamped ≥ 0; {} without a source
    [[nodiscard]] static EngineRates clamped(const std::function<EngineRates()>& source);
    /// Hoster rates from the Statistics counters since the last stats sample (KB/s).
    void hosterRates(StatsGraphSample& s, uint32 nowSecs);

    std::deque<StatsGraphSample> m_stats;
    std::deque<SpeedSample> m_speed;
    uint32 m_statsSeq = 0;
    uint32 m_speedSeq = 0;
    uint32 m_lastStatsSampleTime = 0;   ///< epoch secs of the last stats sample
    uint32 m_epoch = 0;
    std::function<float()> m_usenetDownRate;
    std::function<EngineRates()> m_btRates;
    std::function<EngineRates()> m_ed3kRates;
    // hoster counters at the last stats sample (own, for proxy buyers, to them)
    uint64 m_hosterOwnAt = 0;
    uint64 m_hosterFetchedAt = 0;
    uint64 m_hosterSentAt = 0;
    uint32 m_hosterAtSecs = 0;   ///< 0: no base yet
    // speed samples: hoster bytes fetched (own, for proxy peers), uploaded by lockerup
    WindowRate m_hosterDown;
    WindowRate m_hosterUp;
    std::function<uint64()> m_hosterUpBytes;
    uint64 m_hosterUpBase = 0;   ///< source bytes at the last reset()
};

} // namespace eMule
