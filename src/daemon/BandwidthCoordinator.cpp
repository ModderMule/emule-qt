#include "BandwidthCoordinator.h"

#include "app/AppContext.h"
#include "prefs/Preferences.h"
#include "queue/UsenetQueue.h"
#include "UsenetSession.h"
#include "transfer/DownloadQueue.h"
#include "transfer/UploadBandwidthThrottler.h"
#include "transfer/UploadQueue.h"
#include "utils/Log.h"
#include "utils/Opcodes.h"

#ifdef EMULE_HAVE_BITTORRENT
#include "BtSession.h"
#endif

#ifdef EMULE_HAVE_ED3K
#include "Ed3kSession.h"
#endif

#include <algorithm>
#include <cstdlib>
#include <limits>

namespace eMule {

namespace {

/// Rate windows; matched to Usenet's TickRateWindow (2 s) rather than the queues'
/// MFC averages, so freed bandwidth is lent promptly.
constexpr uint32 kRateWindowMs = 2000;
constexpr uint32 kRecentWindowMs = 500;

/// Log gate: a move smaller than this, in percent of the old cap, is measurement
/// noise; and never more often than kLogMinIntervalMs.
constexpr qint64 kLogChangePercent = 10;
constexpr qint64 kLogMinIntervalMs = 5000;
/// A split that only drifted (same contention) is logged at most this often (was every 5-7 s)
constexpr qint64 kLogDriftIntervalMs = 60'000;
/// The eD2K / ed3k slot split: at most one line per this, and only when it moved
constexpr qint64 kLogSlotsIntervalMs = 60'000;
/// ed3k upload slots: KiB/s each, and the count's bounds (Protocol.md §12.5: 9 KiB/s to 5 MiB/s
/// per slot, at least 2)
constexpr qint64 kEd3kSlotKb = 25;   // Options' slot speed automatic (0)
constexpr qint64 kEd3kSlotKbMin = 9;
// was: §12.5's old 55 KiB/s
// constexpr qint64 kEd3kSlotKbMax = 55;
constexpr qint64 kEd3kSlotKbMax = 5 * 1024;
constexpr qint64 kEd3kMinSlots = 2;
// was: a cap of 20; the share sizes them, as in the node (§12.5)
// constexpr qint64 kEd3kMaxSlots = 20;
/// ed3k slots at most per connection allowed: a third, the rest for downloads and Kad
constexpr qint64 kEd3kConnsPerSlot = 3;

BandwidthCoordinator* s_instance = nullptr;

bool movedMaterially(qint64 oldKb, qint64 newKb)
{
    return std::abs(newKb - oldKb) * 100 > std::max<qint64>(oldKb, 1) * kLogChangePercent;
}

/// Tighter of two KB/s caps where 0 means none.
qint64 tighter(qint64 aKb, qint64 bKb)
{
    if (aKb == 0)
        return bKb;
    return bKb == 0 ? aKb : std::min(aKb, bKb);
}

} // namespace

BandwidthCoordinator::BandwidthCoordinator(usenet::UsenetSession* usenet, bt::BtSession* bt)
    : m_usenet(usenet)
    , m_bt(bt)
{
    m_timer.setInterval(kTickMs);
    QObject::connect(&m_timer, &QTimer::timeout, [this] { tick(); });
}

BandwidthCoordinator::~BandwidthCoordinator()
{
    stop();
}

void BandwidthCoordinator::setHosterUpload(HosterSample sample, HosterRate rate)
{
    m_hosterUp.sample = std::move(sample);
    m_hosterUp.rate = std::move(rate);
    m_hosterUp.bytes.clear();
}

void BandwidthCoordinator::setHosterLimits(int sharePercent, qint64 maxKb)
{
    m_hosterUp.share = sharePercent;
    m_hosterUp.maxKb = std::max<qint64>(0, maxKb);
}

void BandwidthCoordinator::setHosterDownload(HosterSample sample, HosterRate rate)
{
    m_hosterDown.sample = std::move(sample);
    m_hosterDown.rate = std::move(rate);
    m_hosterDown.bytes.clear();
}

void BandwidthCoordinator::setHosterDownLimits(int sharePercent, qint64 maxKb)
{
    m_hosterDown.share = sharePercent;
    m_hosterDown.maxKb = std::max<qint64>(0, maxKb);
}

void BandwidthCoordinator::start()
{
    s_instance = this;
    m_timer.start();
    tick();
}

void BandwidthCoordinator::stop()
{
    if (s_instance == this)
        s_instance = nullptr;
    m_timer.stop();
    thePrefs.setEd2kDownloadBudget(-1);
    thePrefs.setEd2kUploadBudget(-1);
    if (m_usenet && m_usenet->queue())
        m_usenet->queue()->setRateLimit(qint64(thePrefs.usenetMaxDownloadKb()) * 1024);
#ifdef EMULE_HAVE_BITTORRENT
    if (m_bt)
        m_bt->setRateLimits(thePrefs.btMaxDownloadKb(), thePrefs.btMaxUploadKb());
#endif
    if (theApp.uploadQueue)
        theApp.uploadQueue->setForeignSlots(0);
    if (theApp.uploadBandwidthThrottler)
        theApp.uploadBandwidthThrottler->setOwnFloor(0);
    if (m_hosterUp.rate) {
        // the line, or its own cap
        const uint32 line = thePrefs.globalLimitHoster() ? UploadQueue::lineCapKB() : UNLIMITED;
        m_hosterUp.rate(quint64(tighter(line == UNLIMITED ? 0 : line, m_hosterUp.maxKb)) * 1024);
    }
    if (m_hosterDown.rate)
        m_hosterDown.rate(quint64(tighter(thePrefs.globalLimitHoster() ? thePrefs.maxDownload() : 0,
                                          m_hosterDown.maxKb)) * 1024);
#ifdef EMULE_HAVE_ED3K
    if (m_ed3k) {
        m_ed3k->setUploadSlots(0);   // from its upload limit again
        m_ed3k->hide().setForwardShare(0, 0);   // the pref's share again
        m_ed3kSlots = 0;
        // the global limits, unshared (0 = none)
        const uint32 line = UploadQueue::lineCapKB();
        m_ed3k->setLimits(line == UNLIMITED ? 0 : quint64(line) * 1024,
                          DownloadQueue::ratioLimitedDownload(quint64(thePrefs.maxDownload()) * 1024,
                                                              DownloadQueue::ratioUploadBytes()));
    }
#endif
    m_downState = {};
    m_upState = {};
    m_ed2kSlotRate = 0;
    m_ed2kSlotClock.invalidate();
}

const BandwidthCoordinator* BandwidthCoordinator::instance()
{
    return s_instance;
}

void BandwidthCoordinator::tick()
{
    // -- Demand ---------------------------------------------------------------
    // Core runs on this thread, so the queues are read directly. hasActiveTransfers
    // counts sources actually sending, which a throttle slows but never zeroes.
    EngineDemand ed2kDown;
    if (theApp.downloadQueue) {
        ed2kDown.active = theApp.downloadQueue->hasActiveTransfers();
        ed2kDown.rateBytesPerSec = theApp.downloadQueue->datarateOver(kRateWindowMs);
        ed2kDown.recentBytesPerSec = theApp.downloadQueue->datarateOver(kRecentWindowMs);
    }
    EngineDemand ed2kUp;
    if (theApp.uploadQueue) {
        ed2kUp.active = theApp.uploadQueue->hasActiveUploads();
        ed2kUp.rateBytesPerSec = theApp.uploadQueue->datarateOver(kRateWindowMs);
        ed2kUp.recentBytesPerSec = theApp.uploadQueue->datarateOver(kRecentWindowMs);
    }

    // A stopped engine is idle: it lends its whole share
    usenet::UsenetQueue* usenetQueue = m_usenet ? m_usenet->queue() : nullptr;
    const bool usenetRunning = usenetQueue && m_usenet->isRunning();
    EngineDemand usenetDown;
    if (usenetRunning)
        usenetDown = {usenetQueue->hasActiveDownloads(), usenetQueue->currentRate(),
                      usenetQueue->recentRate()};

    EngineDemand btDown;
    EngineDemand btUp;
#ifdef EMULE_HAVE_BITTORRENT
    if (m_bt && m_bt->isRunning()) {
        const bt::BtDemand d = m_bt->demand();
        btDown = {d.downActive, d.downRate, d.downRecent};
        btUp = {d.upActive, d.upRate, d.upRecent};
    }
#endif

    sampleEd2kSlots();

    // ed3k joins eD2K's demand; its file upload is in eD2K's rate already (the throttler counts it)
    const bool ed3kRunning = sampleEd3k();
    if (ed3kRunning) {
        // was: m_ed3kDownRate > 0; the node's chatter alone kept eD2K's demand active
        ed2kDown.active = ed2kDown.active || m_ed3kFileDownRate > 0;
        ed2kDown.rateBytesPerSec += m_ed3kDownRate;
        ed2kDown.recentBytesPerSec += m_ed3kDownRate;
        ed2kUp.active = ed2kUp.active || m_ed3kFileUpRate > 0;
    }
    const bool emuleUploading = ed2kUp.active;
    if (ed3kRunning && m_ed3kRelayRate > 0) {
        // paid off eD2K's budget, not in its rate: BitTorrent and hosters must not borrow it
        ed2kUp.active = true;
        ed2kUp.rateBytesPerSec += m_ed3kRelayRate;
        ed2kUp.recentBytesPerSec += m_ed3kRelayRate;
    }

    // Out of the global limits: idle to the split, and only its own cap below
    const bool limitUsenet = thePrefs.globalLimitUsenet();
    const bool limitBt = thePrefs.globalLimitBt();
    const bool limitHoster = thePrefs.globalLimitHoster();
    const auto shared = [](bool limited, const EngineDemand& d) { return limited ? d : EngineDemand{}; };
    const EngineDemand usenetShare = shared(limitUsenet, usenetDown);
    const EngineDemand btDownShare = shared(limitBt, btDown);
    const EngineDemand btUpShare = shared(limitBt, btUp);

    // -- Download ---------------------------------------------------------------
    Snapshot s;
    const uint32 maxDown = thePrefs.maxDownload();
    s.maxDownloadKb = maxDown;
    // no limit: the capacity, or eD2K's and Usenet's priority has no line to hold on
    // was: eD2K, Usenet and BitTorrent; hoster downloads ran outside the limit
    // const qint64 downLine = downloadCeilingKb(maxDown, thePrefs.downloadSplitCapacity(),
    //                                           ed2kDown, usenetDown, btDown);
    // const DownloadPlan down = planDownload(downLine, thePrefs.usenetDownloadSharePercent(),
    //                                        thePrefs.btDownloadSharePercent(), ed2kDown,
    //                                        usenetDown, btDown, &m_downState);
    const EngineDemand hosterDown = sampleHoster(m_hosterDown);
    const EngineDemand hosterDownShare = shared(limitHoster, hosterDown);
    const qint64 downLine = downloadCeilingKb(maxDown, thePrefs.downloadSplitCapacity(),
                                              ed2kDown, usenetShare, btDownShare, hosterDownShare);
    const DownloadPlan down = planDownload(downLine, thePrefs.usenetDownloadSharePercent(),
                                           thePrefs.btDownloadSharePercent(), m_hosterDown.share, ed2kDown,
                                           usenetShare, btDownShare, hosterDownShare, &m_downState);
    // replaced: eD2K yields what ed3k receives of their share
    // thePrefs.setEd2kDownloadBudget(down.ed2kBudgetKb);
    // s.ed2kDownKb = down.ed2kBudgetKb >= 0 ? down.ed2kBudgetKb : maxDown;
    // was: const qint64 emuleDownKb = down.ed2kBudgetKb >= 0 ? down.ed2kBudgetKb : qint64(maxDown);
    // eMule's share, under the UL:DL ratio (ed3k Protocol.md §12 MUST); 0 = none. The only
    // place besides DownloadQueue::process() that applies it: the global limit stays as set
    qint64 emuleDownKb = down.ed2kBudgetKb >= 0 ? down.ed2kBudgetKb : qint64(maxDown);
    // was: only with ed3k running; the limit shown for eD2K needs it too
    emuleDownKb = qint64(DownloadQueue::ratioLimitedDownload(quint64(emuleDownKb) * 1024,
                                                             DownloadQueue::ratioUploadBytes()) / 1024);
    qint64 ed2kBudgetKb = down.ed2kBudgetKb;
    s.ed2kDownKb = emuleDownKb;
    if (ed3kRunning && emuleDownKb > 0 && m_ed3kDownRate > 0)
        s.ed2kDownKb = ed2kBudgetKb = std::max<qint64>(1, emuleDownKb - m_ed3kDownRate / 1024);
    thePrefs.setEd2kDownloadBudget(ed2kBudgetKb);
    if (usenetRunning) {
        // its 0 is unlimited, so it always gets the number
        // its own cap (or a running schedule's) on top of the share
        const qint64 capKb = tighter(limitUsenet ? down.usenetCapKb : 0, thePrefs.usenetMaxDownloadKb());
        usenetQueue->setRateLimit(capKb * 1024);
        s.usenetDownKb = capKb;
    }
    s.btDownKb = tighter(limitBt ? down.btCapKb : 0, thePrefs.btMaxDownloadKb());
    s.hosterDownKb = tighter(limitHoster ? down.hosterCapKb : 0, m_hosterDown.maxKb);
    if (m_hosterDown.rate)
        m_hosterDown.rate(quint64(s.hosterDownKb) * 1024);

    // -- Upload -----------------------------------------------------------------
    const uint32 line = UploadQueue::lineCapKB();
    s.uploadLineKb = line == UNLIMITED ? 0 : line;
    // was: eD2K against BitTorrent; hoster uploads had a fixed share of the limit
    // const UploadPlan up = planUpload(s.uploadLineKb, thePrefs.btUploadSharePercent(), ed2kUp,
    //                                  btUp, &m_upState);
    const EngineDemand hosterUp = sampleHoster(m_hosterUp);
    const EngineDemand hosterUpShare = shared(limitHoster, hosterUp);
    const UploadPlan up = planUpload(s.uploadLineKb, thePrefs.btUploadSharePercent(), m_hosterUp.share, ed2kUp,
                                     btUpShare, hosterUpShare, &m_upState);
    thePrefs.setEd2kUploadBudget(up.ed2kBudgetKb);
    s.ed2kUpKb = up.ed2kBudgetKb >= 0 ? up.ed2kBudgetKb : s.uploadLineKb;
    s.btUpKb = tighter(limitBt ? up.btCapKb : 0, thePrefs.btMaxUploadKb());
    s.hosterUpKb = tighter(limitHoster ? up.hosterCapKb : 0, m_hosterUp.maxKb);
    if (m_hosterUp.rate)
        m_hosterUp.rate(quint64(s.hosterUpKb) * 1024);

#ifdef EMULE_HAVE_BITTORRENT
    if (m_bt)
        m_bt->setRateLimits(static_cast<quint32>(s.btDownKb), static_cast<quint32>(s.btUpKb));
#endif

    // ed3k: all of eMule's share; the throttler and eD2K's budget keep the sum inside it
    s.ed3kDownKb = emuleDownKb;
    // was: s.ed3kUpKb = s.ed2kUpKb; ed3k sent first and eD2K's slots got nothing
    s.ed3kUpKb = s.ed2kUpKb;
    qint64 ed2kFloorKb = 0;
#ifdef EMULE_HAVE_ED3K
    if (ed3kRunning && m_ed3k && theApp.uploadQueue) {
        const auto q = m_ed3k->uploadQueueStats();
        // was: eD2K's rate - ed3k's: two windows, so bursts of ed3k made it jump
        const qint64 ed2kOwnKb = m_ed2kSlotRate / 1024;
        const int ed2kSlots = theApp.uploadQueue->uploadQueueLength();
        const int ed3kHolders = q ? int(q->holders) : 0;
        s.ed3kUpKb = ed3kUploadCapKb(s.ed2kUpKb, ed2kSlots, ed3kHolders, ed2kOwnKb);
        ed2kFloorKb = ed2kUploadFloorKb(s.ed2kUpKb, ed2kSlots, ed3kHolders, ed2kOwnKb);
        s.ed2kUpSlots = ed2kSlots;
        s.ed3kUpSlots = ed3kHolders;
        s.ed2kSlotRate = m_ed2kSlotRate;
    }
    if (ed3kRunning && s.uploadLineKb > 0) {
        // forwarded for others: last on the line. Not from ed3k's own uploads (hops.md §5)
        const auto busiest = [](const EngineDemand& d) { return std::max(d.rateBytesPerSec, d.recentBytesPerSec); };
        const qint64 othersKb = (m_ed2kSlotRate + busiest(btUpShare) + busiest(hosterUpShare)) / 1024;
        s.ed3kRelayUpKb = relayUploadCapKb(s.uploadLineKb, thePrefs.ed3kHopShare(), othersKb);
        // ed3k's own uploads make room; half stays (the node ties its downloads to this limit)
        s.ed3kUpKb = std::max<qint64>({s.ed3kUpKb - m_ed3kRelayRate / 1024, s.ed3kUpKb / 2, 1});
        s.ed3kRelayUpKb = std::min(s.ed3kRelayUpKb, s.ed3kUpKb);
    }
#endif
    // ed3k's debt never takes eD2K's floor (ed3k's cap leaves it out too)
    if (theApp.uploadBandwidthThrottler)
        theApp.uploadBandwidthThrottler->setOwnFloor(static_cast<uint32>(std::clamp<qint64>(ed2kFloorKb, 0, std::numeric_limits<uint32>::max() / 1024) * 1024));
    s.ed3kDownRate = ed3kRunning ? m_ed3kDownRate : 0;
    s.ed3kUpRate = ed3kRunning ? m_ed3kUpRate : 0;
    s.ed3kFileDownRate = ed3kRunning ? m_ed3kFileDownRate : 0;
    s.ed3kFileUpRate = ed3kRunning ? m_ed3kFileUpRate : 0;
    s.ed3kRelayRate = ed3kRunning ? m_ed3kRelayRate : 0;
#ifdef EMULE_HAVE_ED3K
    if (m_ed3k) {
        m_ed3k->setLimits(quint64(s.ed3kUpKb) * 1024, quint64(s.ed3kDownKb) * 1024);
        // the node takes a share of its limit; no limit: nothing to hold back
        const bool capped = s.ed3kRelayUpKb > 0;
        m_ed3k->hide().setForwardShare(capped ? std::uint32_t(s.ed3kRelayUpKb) : 0,
                                       capped ? std::uint32_t(s.ed3kUpKb) : 0);
    }
#endif
    // slots from the whole share: a count from the cap would shrink the cap's own holders
    // was: applyEd3kSlots(ed3kRunning, s.ed3kUpKb);
    applyEd3kSlots(ed3kRunning, s.ed2kUpKb);

    const auto held = [](const EngineDemand& d, qint64 capKb, qint64 lineKb) {
        return d.active && lineKb > 0 && capKb > 0 && capKb < lineKb;
    };
    s.contended = held(ed2kDown, down.ed2kBudgetKb, downLine)   // not the ratio
        || held(usenetShare, s.usenetDownKb, downLine)
        || held(btDownShare, down.btCapKb, downLine) || held(hosterDownShare, down.hosterCapKb, downLine)
        || held(ed2kUp, s.ed2kUpKb, s.uploadLineKb)
        || held(btUpShare, up.btCapKb, s.uploadLineKb) || held(hosterUpShare, up.hosterCapKb, s.uploadLineKb);

    m_snapshot = s;
    m_transferring = ed2kDown.active || emuleUploading || usenetDown.active || btDown.active
        || btUp.active || hosterDown.active || hosterUp.active;
    logChange();
    logUploadSlots();
}

void BandwidthCoordinator::sampleEd2kSlots()
{
    if (!theApp.uploadBandwidthThrottler)
        return;
    const quint64 sent = theApp.uploadBandwidthThrottler->slotBytesSent();
    const quint64 bytes = sent >= m_ed2kSlotBytes ? sent - m_ed2kSlotBytes : 0;
    m_ed2kSlotBytes = sent;
    const qint64 ms = m_ed2kSlotClock.isValid() ? m_ed2kSlotClock.restart() : 0;
    if (ms <= 0) {
        m_ed2kSlotClock.start();   // the first sample is the baseline
        return;
    }
    // up at once, down by half a tick: a short dip hands ed3k nothing it must give back
    const qint64 rate = qint64(bytes * 1000 / quint64(ms));
    m_ed2kSlotRate = std::max(rate, (m_ed2kSlotRate + rate) / 2);
}

bool BandwidthCoordinator::sampleEd3k()
{
#ifdef EMULE_HAVE_ED3K
    if (!m_ed3k || !m_ed3k->isRunning()) {
        m_ed3kUpRate = m_ed3kDownRate = m_ed3kFileUpRate = m_ed3kFileDownRate = m_ed3kRelayRate = 0;
        return false;
    }
    // cumulative over restarts; a dead engine may lose its last counts: never negative
    const ed3k::Ed3kTraffic t = m_ed3k->traffic();
    const quint64 sent = t.sent >= m_ed3kSent ? t.sent - m_ed3kSent : 0;
    const quint64 recv = t.recv >= m_ed3kRecv ? t.recv - m_ed3kRecv : 0;
    const quint64 sentFile = t.sentFile >= m_ed3kSentFile ? t.sentFile - m_ed3kSentFile : 0;
    const quint64 recvFile = t.recvFile >= m_ed3kRecvFile ? t.recvFile - m_ed3kRecvFile : 0;
    m_ed3kSent = t.sent;
    m_ed3kRecv = t.recv;
    m_ed3kSentFile = t.sentFile;
    m_ed3kRecvFile = t.recvFile;
    // forwarded for others (hops.md §5): each byte is counted once and sent once. Counted by the
    // engine: from 0 again after a restart
    quint64 relayed = 0;
    if (auto* e = m_ed3k->engine())
        if (const auto sum = e->hopsTotals(m_ed3k->now())) {
            relayed = sum->bytes >= m_ed3kRelayed ? sum->bytes - m_ed3kRelayed : sum->bytes;
            m_ed3kRelayed = sum->bytes;
        }
    if (!m_ed3kClock.isValid()) {
        m_ed3kClock.start();   // the first sample is the baseline
        return true;
    }
    const qint64 ms = m_ed3kClock.restart();
    // past the throttler's loop: in the upload rate, off eD2K's budget
    // was: noteBytesSentOutsideTheLoop, whose debt the loop's carry-over clamp forgave
    // (ed3k + eD2K ran at about twice the limit)
    // file blocks only: the limit is for uploads, packmule caps those (setLimits); its Kad,
    // routing and acks are overhead, uncapped there, and as debt they starved eD2K's slots
    // was: noteForeignBytesSent(sent)
    if (sentFile > 0 && theApp.uploadBandwidthThrottler)
        theApp.uploadBandwidthThrottler->noteForeignBytesSent(
            static_cast<uint32>(std::min<quint64>(sentFile, std::numeric_limits<uint32>::max())));
    // was: not charged at all, eD2K and ed3k ran over the limit by what was forwarded
    if (relayed > 0 && theApp.uploadBandwidthThrottler)
        theApp.uploadBandwidthThrottler->noteRelayedBytesSent(
            static_cast<uint32>(std::min<quint64>(relayed, std::numeric_limits<uint32>::max())));
    if (ms > 0) {
        // half the last value: a 500 ms tick alone is noisy
        m_ed3kUpRate = (m_ed3kUpRate + qint64(sent * 1000 / quint64(ms))) / 2;
        m_ed3kDownRate = (m_ed3kDownRate + qint64(recv * 1000 / quint64(ms))) / 2;
        m_ed3kFileUpRate = (m_ed3kFileUpRate + qint64(sentFile * 1000 / quint64(ms))) / 2;
        m_ed3kFileDownRate = (m_ed3kFileDownRate + qint64(recvFile * 1000 / quint64(ms))) / 2;
        m_ed3kRelayRate = (m_ed3kRelayRate + qint64(relayed * 1000 / quint64(ms))) / 2;
    }
    return true;
#else
    return false;
#endif
}

EngineDemand BandwidthCoordinator::sampleHoster(HosterLane& lane)
{
    if (!lane.sample)
        return {};
    const auto [active, sent] = lane.sample();
    if (!lane.clock.isValid())
        lane.clock.start();
    const qint64 now = lane.clock.elapsed();
    // a restarted counter starts the window again
    if (!lane.bytes.empty() && sent < lane.bytes.back().second)
        lane.bytes.clear();
    lane.bytes.emplace_back(now, sent);
    while (lane.bytes.size() > 1 && now - lane.bytes.front().first > qint64(kRateWindowMs))
        lane.bytes.pop_front();
    // lockerup reports progress about once a second, JD writes in lumps: the recent window is 1 s, not 0.5
    const auto rateOver = [&](qint64 windowMs) -> qint64 {
        const auto from = std::ranges::find_if(lane.bytes, [&](const auto& p) { return now - p.first <= windowMs; });
        if (from == lane.bytes.end() || now <= from->first)
            return 0;
        return qint64((sent - from->second) * 1000 / quint64(now - from->first));
    };
    return {active, rateOver(kRateWindowMs), rateOver(1000)};
}

std::uint32_t BandwidthCoordinator::ed3kSlotsFor(qint64 upKb, int ed2kHeld)
{
    if (upKb <= 0)
        return 0;
    // was: always kEd3kSlotKb; now Options' slot speed as eD2K's, inside §12.5's bounds
    // const qint64 n = std::max<qint64>(upKb / kEd3kSlotKb, kEd3kMinSlots);
    const qint64 user = qint64(thePrefs.uploadSlotTargetRate());
    const qint64 perSlot = user > 0 ? std::clamp(user, kEd3kSlotKbMin, kEd3kSlotKbMax) : kEd3kSlotKb;
    const qint64 n = std::max<qint64>(upKb / perSlot, kEd3kMinSlots);
    // was: uncapped (50 MB/s gave 909 slots); now eD2K's 150 together with its holders, and
    // a third of the connections.
    // return std::uint32_t(std::min<qint64>(n, std::numeric_limits<std::uint32_t>::max()));
    const qint64 cap = std::max(kEd3kMinSlots,
                                std::min<qint64>(qint64(MAX_UP_CLIENTS_ALLOWED) - std::max(0, ed2kHeld),
                                                 qint64(thePrefs.maxConnections()) / kEd3kConnsPerSlot));
    return std::uint32_t(std::min(n, cap));
}

bool BandwidthCoordinator::ed3kSlotsMoved(std::uint32_t current, std::uint32_t wanted)
{
    if (current == wanted)
        return false;
    if (current == 0 || wanted == 0)
        return true;
    const std::uint32_t diff = current > wanted ? current - wanted : wanted - current;
    return diff >= std::max<std::uint32_t>(1, current / 10);
}

void BandwidthCoordinator::applyEd3kSlots(bool ed3kRunning, qint64 upKb)
{
    int held = 0;
#ifdef EMULE_HAVE_ED3K
    if (m_ed3k && ed3kRunning) {
        // eD2K and ed3k slots counted together on one line: ed3k gets slots for what it
        // sends (about 25 KiB/s each, Protocol.md §12.5: 2 at least), eD2K counts its holders
        // const qint64 perSlot = qint64(kEd3kSlotKb) * 1024;
        // const qint64 want = (m_ed3kUpRate + perSlot - 1) / perSlot;
        // m_ed3k->setUploadSlots(std::uint32_t(std::clamp<qint64>(want, kEd3kMinSlots, kEd3kMaxSlots)));
        // was: from the measured rate, which an idle node keeps at 2; now from the share ed3k
        // may use (all of eD2K's, the throttler keeps the sum in it)
        // was: every tick; the share jitters, so the count moved by a few on almost each one
        // m_ed3k->setUploadSlots(ed3kSlotsFor(upKb));
        const int ed2kHeld = theApp.uploadQueue ? theApp.uploadQueue->uploadQueueLength() : 0;
        if (const std::uint32_t want = ed3kSlotsFor(upKb, ed2kHeld); ed3kSlotsMoved(m_ed3kSlots, want)) {
            m_ed3kSlots = want;
            m_ed3k->setUploadSlots(want);
        }
        // the node's count leaves LAN peers and short slots out, as they hold no eD2K slot
        if (const auto q = m_ed3k->uploadQueueStats())
            held = int(q->holders);
    }
#else
    Q_UNUSED(ed3kRunning)
    Q_UNUSED(upKb)
#endif
    if (theApp.uploadQueue)
        theApp.uploadQueue->setForeignSlots(held);
}

void BandwidthCoordinator::logChange()
{
    const Snapshot& s = m_snapshot;
    // Nothing contended then or now: a run where engines never compete says nothing
    if (!s.contended && !m_logged.contended)
        return;
    // Against what was last *logged*, so drift in small steps still surfaces
    const bool changed = s.contended != m_logged.contended
        || s.maxDownloadKb != m_logged.maxDownloadKb
        || s.uploadLineKb != m_logged.uploadLineKb
        || movedMaterially(m_logged.ed2kDownKb, s.ed2kDownKb)
        || movedMaterially(m_logged.usenetDownKb, s.usenetDownKb)
        || movedMaterially(m_logged.btDownKb, s.btDownKb)
        || movedMaterially(m_logged.hosterDownKb, s.hosterDownKb)
        || movedMaterially(m_logged.ed2kUpKb, s.ed2kUpKb)
        || movedMaterially(m_logged.btUpKb, s.btUpKb)
        || movedMaterially(m_logged.hosterUpKb, s.hosterUpKb);
    if (!changed)
        return;
    const qint64 minMs = s.contended != m_logged.contended ? kLogMinIntervalMs : kLogDriftIntervalMs;
    if (m_logClock.isValid() && m_logClock.elapsed() < minMs)
        return;

    // Verbose: flips with every busy/idle change of the engines (#139)
    if (s.contended) {
        logDebug([&]() -> QString {
            return QStringLiteral("Bandwidth: limits shared — download %1 KB/s: eD2K up to %2, "
                                  "Usenet up to %3, BitTorrent up to %4, hosters up to %5; upload %6 KB/s: eD2K up "
                                  "to %7, BitTorrent up to %8, hosters up to %9 (0 = unlimited)")
                .arg(s.maxDownloadKb).arg(s.ed2kDownKb).arg(s.usenetDownKb).arg(s.btDownKb).arg(s.hosterDownKb)
                .arg(s.uploadLineKb).arg(s.ed2kUpKb).arg(s.btUpKb).arg(s.hosterUpKb);
        });
    } else {
        logDebug(QStringLiteral("Bandwidth: limits no longer shared — each engine may use all of them"));
    }
    m_logged = s;
    m_logClock.start();
}

void BandwidthCoordinator::logUploadSlots()
{
    const Snapshot& s = m_snapshot;
    // eD2K alone, or nobody at ed3k: nothing to split
    if (s.ed3kUpSlots == 0 || s.uploadLineKb == 0)
        return;
    // before a slot's first bytes; one that stops sending is still logged
    if (s.ed3kFileUpRate == 0 && m_slotLogged.ed3kFileUpRate == 0)
        return;
    if (m_slotLogClock.isValid() && m_slotLogClock.elapsed() < kLogSlotsIntervalMs)
        return;
    const bool moved = !m_slotLogClock.isValid()
        || s.ed2kUpSlots != m_slotLogged.ed2kUpSlots || s.ed3kUpSlots != m_slotLogged.ed3kUpSlots
        || movedMaterially(m_slotLogged.ed3kUpKb, s.ed3kUpKb)
        || movedMaterially(m_slotLogged.ed2kSlotRate, s.ed2kSlotRate)
        || movedMaterially(m_slotLogged.ed3kFileUpRate, s.ed3kFileUpRate);
    if (!moved)
        return;
    logDebug([&]() -> QString {
        return QStringLiteral("Bandwidth: upload slots — share %1 KB/s: eD2K %2 slots at %3 KB/s, "
                              "ed3k %4 slots at %5 KB/s (up to %6)")
            .arg(s.ed2kUpKb).arg(s.ed2kUpSlots).arg(s.ed2kSlotRate / 1024)
            .arg(s.ed3kUpSlots).arg(s.ed3kFileUpRate / 1024).arg(s.ed3kUpKb);
    });
    m_slotLogged = s;
    m_slotLogClock.start();
}

} // namespace eMule
