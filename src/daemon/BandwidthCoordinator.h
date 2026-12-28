#pragma once

/// @file BandwidthCoordinator.h
/// @brief Divides the global download and upload limits between eD2K, Usenet and
/// BitTorrent, twice a second.
///
/// Priority eD2K > Usenet > BitTorrent. BitTorrent is split against eD2K and Usenet
/// together (its share holds while they are busy, it borrows what they leave idle);
/// what is left for those two is then split between them by the Usenet share. Upload
/// is eD2K against BitTorrent only — Usenet does not upload. All arithmetic is
/// computePairSplit() (core/transfer/BandwidthSplit).
///
/// Uploads to file hosters come last on the upload line (eD2K > BitTorrent > hosters): their
/// share is a floor while the others are busy, and they borrow what the others leave idle.
/// Downloads from hosters (the JD sidecar) likewise come last on the download line
/// (eD2K > Usenet > BitTorrent > hosters).
///
/// A network the user took out of the global limits (Preferences::globalLimitUsenet/Bt/Hoster)
/// is left out of the split: it reserves nothing and has only its own cap.
///
/// Publishes: thePrefs.setEd2kDownloadBudget/setEd2kUploadBudget (runtime only),
/// UsenetQueue::setRateLimit, BtSession::setRateLimits, Ed3kSession::setLimits, the hoster
/// upload's rate hook.
///
/// ed3k (packmule) rides on eD2K's share (socket-modes.md "Mode A in eMuleQt"): it may use
/// all of it (ed3k_set_limits), its traffic joins eD2K's demand, its upload goes to the
/// throttler (noteForeignBytesSent, file bytes only: in the upload rate, off the budget in
/// full, spread, never from eD2K's floor setOwnFloor) and eD2K's download budget drops by
/// what ed3k receives.
///
/// What ed3k forwards for others comes last of all (relayUploadCapKb): it takes what eD2K,
/// BitTorrent and hosters leave of the line, and is paid off eD2K's budget too
/// (noteRelayedBytesSent). ed3k's own uploads give way to it (hops.md §5: a neighbour must not
/// see them in what it gets).

#include "transfer/BandwidthSplit.h"
namespace eMule::usenet {
class UsenetSession;
}

#include <QElapsedTimer>
#include <QTimer>

#include <cstdint>
#include <deque>
#include <functional>
#include <utility>

namespace eMule {

namespace bt {
class BtSession;
}
namespace ed3k {
class Ed3kSession;
}

class BandwidthCoordinator {
public:
    /// What is in force, KB/s. 0 = unlimited.
    struct Snapshot {
        qint64 maxDownloadKb = 0;
        qint64 ed2kDownKb = 0;
        qint64 usenetDownKb = 0;
        qint64 btDownKb = 0;
        qint64 hosterDownKb = 0;
        /// the upload line before the split (USS or maxUpload)
        qint64 uploadLineKb = 0;
        qint64 ed2kUpKb = 0;
        qint64 btUpKb = 0;
        qint64 hosterUpKb = 0;
        /// ed3k's limits (eD2K's share before ed3k's use is taken off) and wire rates, B/s
        qint64 ed3kDownKb = 0;
        qint64 ed3kUpKb = 0;
        qint64 ed3kDownRate = 0;
        qint64 ed3kUpRate = 0;
        /// ed3k's file block rates, B/s: what the status bar and graphs show (the wire
        /// rates above hold Kad, routing and the acks of uploads)
        qint64 ed3kFileDownRate = 0;
        qint64 ed3kFileUpRate = 0;
        /// forwarded for others: its cap (0 = none) and rate, B/s
        qint64 ed3kRelayUpKb = 0;
        qint64 ed3kRelayRate = 0;
        /// upload slots held in each network and what eD2K's send, B/s (with ed3k running)
        int ed2kUpSlots = 0;
        int ed3kUpSlots = 0;
        qint64 ed2kSlotRate = 0;
        /// a busy engine is held below its line by another one
        bool contended = false;

        bool operator==(const Snapshot&) const = default;
    };

    /// Either session may be null (BitTorrent not built, or a test).
    BandwidthCoordinator(usenet::UsenetSession* usenet, bt::BtSession* bt);
    ~BandwidthCoordinator();

    BandwidthCoordinator(const BandwidthCoordinator&) = delete;
    BandwidthCoordinator& operator=(const BandwidthCoordinator&) = delete;

    /// The ed3k node, or null (not built, a test). Set before start().
    void setEd3k(ed3k::Ed3kSession* session) { m_ed3k = session; m_ed3kSlots = 0; }

    /// Uploads to file hosters: whether one runs, bytes sent so far (cumulative)
    using HosterSample = std::function<std::pair<bool, quint64>()>;
    /// their cap, bytes/s; 0 = unlimited
    using HosterRate = std::function<void(quint64)>;
    /// Both empty: none. @p sharePercent the floor of the upload line while all are busy,
    /// @p maxKb an own cap on top (0 = none).
    void setHosterUpload(HosterSample sample, HosterRate rate);
    void setHosterLimits(int sharePercent, qint64 maxKb);
    /// Downloads from file hosters: the same with bytes received; @p sharePercent of the
    /// download line, @p maxKb an own cap on top (0 = none).
    void setHosterDownload(HosterSample sample, HosterRate rate);
    void setHosterDownLimits(int sharePercent, qint64 maxKb);

    void start();
    /// Gives every engine the whole line back.
    void stop();

    /// One recompute; the timer calls it every kTickMs.
    void tick();

    [[nodiscard]] const Snapshot& snapshot() const { return m_snapshot; }

    /// Any engine, hosters too, had work at the last tick (keeps the system awake).
    [[nodiscard]] bool transferring() const { return m_transferring; }

    /// The running one, or null; for the stats pushes.
    [[nodiscard]] static const BandwidthCoordinator* instance();

    /// ed3k upload slots for an upload share of upKb KB/s: 25 each, at least 2 (Protocol.md
    /// §12.5: 9 KiB/s to 5 MiB/s per slot); 0 = no limit, the node chooses. At most
    /// MAX_UP_CLIENTS_ALLOWED less eD2K's ed2kHeld slots, and a third of maxConnections.
    [[nodiscard]] static std::uint32_t ed3kSlotsFor(qint64 upKb, int ed2kHeld = 0);
    /// Whether a new slot count is applied over the one in force: on/off always, else a move
    /// of 10 % or more (at least 1); the share jitters every tick, each apply re-ranks the queue.
    [[nodiscard]] static bool ed3kSlotsMoved(std::uint32_t current, std::uint32_t wanted);

    static constexpr int kTickMs = 500;

private:
    void logChange();
    /// The eD2K / ed3k upload split while ed3k has slot holders, to the verbose log.
    void logUploadSlots();
    /// What eD2K's slots send (B/s) into m_ed2kSlotRate.
    void sampleEd2kSlots();
    /// ed3k's wire bytes since the last tick: smoothed rates (B/s) into m_ed3k*Rate, sent
    /// bytes to the throttler. False: not running.
    bool sampleEd3k();
    /// A hoster lane: its hooks, limits and the byte counter's last 2 s
    struct HosterLane {
        HosterSample sample;
        HosterRate rate;
        int share = 25;
        qint64 maxKb = 0;
        std::deque<std::pair<qint64, quint64>> bytes;   ///< (ms, bytes) of the last 2 s
        QElapsedTimer clock;
    };
    /// A hoster lane's demand from its byte counter (2 s and 1 s windows).
    static EngineDemand sampleHoster(HosterLane& lane);
    // /// ed3k's upload slot count from its rate, and its held slots into eD2K's slot gate.
    // void applyEd3kSlots(bool ed3kRunning);
    /// ed3k's upload slot count from the upload share it may use (upKb, 0 = no limit), and
    /// its held slots into eD2K's slot gate (LAN peers and short slots apart).
    void applyEd3kSlots(bool ed3kRunning, qint64 upKb);

    usenet::UsenetSession* m_usenet = nullptr;
    bt::BtSession* m_bt = nullptr;
    ed3k::Ed3kSession* m_ed3k = nullptr;
    std::uint32_t m_ed3kSlots = 0;   ///< the count last given to m_ed3k (0 = from its limit)
#ifdef EMULE_HAVE_ED3K
    quint64 m_ed3kSent = 0;
    quint64 m_ed3kRecv = 0;
    quint64 m_ed3kSentFile = 0;
    quint64 m_ed3kRecvFile = 0;
    quint64 m_ed3kRelayed = 0;
    QElapsedTimer m_ed3kClock;
#endif
    qint64 m_ed3kUpRate = 0;
    qint64 m_ed3kDownRate = 0;
    qint64 m_ed3kFileUpRate = 0;
    qint64 m_ed3kFileDownRate = 0;
    qint64 m_ed3kRelayRate = 0;
    qint64 m_ed2kSlotRate = 0;
    quint64 m_ed2kSlotBytes = 0;
    QElapsedTimer m_ed2kSlotClock;
    HosterLane m_hosterUp;
    HosterLane m_hosterDown;
    QTimer m_timer;

    DownloadPlanState m_downState;
    UploadPlanState m_upState;

    Snapshot m_snapshot;
    bool m_transferring = false;
    Snapshot m_logged;
    QElapsedTimer m_logClock;
    Snapshot m_slotLogged;
    QElapsedTimer m_slotLogClock;
};

} // namespace eMule
