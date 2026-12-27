#pragma once

/// @file Ed3kProxyBudget.h
/// @brief Daily budget per hoster of the hoster proxy (proxy.md §3). Engine free.
///
///   sell_max   = share × trafficMax      (unlimited/unknown trafficMax: the fallback cap)
///   sell_today = min(sell_max − sold, trafficLeft − fetched − reserve) − promised
///
/// promised (the caller's: open dues, paid pieces not held, reserves of non-resumable links) is
/// taken off by it; sellToday() is before that. fetched = hoster bytes fetched, for buyers or the
/// user, since trafficLeft was read.
///
/// sold = hoster bytes fetched for buyers this budget day (paid, prefetched, refetched,
/// failed). Budget day = from one hoster refill to the next when known, else local midnight to
/// midnight. No plugin tells a refill time; observe() learns it from trafficLeft jumping back to
/// (nearly) trafficMax between two account reads at most kRefillWindowS apart: the next ones are
/// taken 24 h apart from there.
/// Also kept per site: whether the hoster was seen to resume at an offset, and whether it charges
/// a file whole at its start (wholeFile()). Learned: one file started, nothing else fetched, and
/// trafficLeft fell by its size while less was fetched. Then a file counts whole in sold once per
/// budget day, its bytes no more.

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <optional>

namespace eMule::ed3k {

class Ed3kProxyBudget {
public:
    static constexpr std::uint64_t kPiece = 4ULL << 20;

    /// The user's settings for one hoster (Ed3kHosterAccount proxy fields).
    struct Limits {
        int sharePct = 50;
        std::uint64_t reserve = 0;
        std::uint64_t fallbackCap = 40ULL << 30;
    };
    /// What the resolver read from the account; -1 = unknown.
    struct Traffic {
        qint64 left = -1;
        qint64 max = -1;
        bool unlimited = false;
        bool noRefill = false;   ///< bought traffic: no refill to learn
    };
    /// A hoster file, for what counts per file.
    struct File {
        QString id;                ///< Ed3kProxyStore::fileName
        std::uint64_t size = 0;
    };
    static constexpr qint64 kTrialS = 600;                 ///< a hoster may show late what it charged: bytes only after this
    static constexpr qint64 kChargeLagS = 60;              ///< a read this soon after a charge may not show it
    static constexpr std::uint64_t kTolerance = 4ULL << 20;   ///< hosters round what is left
    static constexpr qint64 kRefillWindowS = 3600;         ///< account reads further apart teach nothing
    static constexpr qint64 kNoResumeS = 7 * 86400;        ///< a seen "can't resume" holds this long (local)

    /// sell_max of §3.
    [[nodiscard]] static std::uint64_t sellMax(const Limits& l, const Traffic& t);
    /// sell_today of §3 without `promised` for @p site at @p now; 0 when spent.
    [[nodiscard]] std::uint64_t sellToday(const QString& site, const Limits& l, const Traffic& t, const QDateTime& now) const;
    /// sellToday less @p promised, rounded down to whole pieces: `quota` of ProxyState / ProxyAd.
    [[nodiscard]] std::uint64_t quota(const QString& site, const Limits& l, const Traffic& t, const QDateTime& now,
                                      std::uint64_t promised = 0) const;
    /// sold today at @p site.
    [[nodiscard]] std::uint64_t sold(const QString& site, const QDateTime& now) const;
    /// Hoster bytes fetched for buyers, of @p file: into sold and fetched. Nothing when the hoster
    /// charges files whole: charge() counted it.
    void addSold(const QString& site, std::uint64_t bytes, const QDateTime& now, const File& file);
    void addSold(const QString& site, std::uint64_t bytes, const QDateTime& now) { addSold(site, bytes, now, File()); }
    /// @p file is about to be opened: its first open today shows how the hoster charges.
    void startFile(const QString& site, const File& file, const QDateTime& now);
    /// First bytes of an open of @p file: counted whole, once a budget day, when the hoster does so.
    void charge(const QString& site, const File& file, const QDateTime& now);
    /// The file was fetched from today (whole file hosters: nothing more to pay for it).
    [[nodiscard]] bool charged(const QString& site, const QString& id, const QDateTime& now) const;
    /// The hoster charges a file whole at its start; nullopt: not known.
    [[nodiscard]] std::optional<bool> wholeFile(const QString& site) const;
    /// A startFile() waits for account reads.
    [[nodiscard]] bool trying(const QString& site) const;
    /// Hoster bytes the user's own downloads fetched.
    void addFetched(const QString& site, std::uint64_t bytes);
    /// trafficLeft was read: fetched counts from here.
    void trafficRead(const QString& site, const QDateTime& now = {});
    /// unix s of @p site's next budget day (PAUSED resume_at).
    [[nodiscard]] qint64 nextDay(const QString& site, const QDateTime& now) const;
    /// An account read of @p site: a refill seen starts a new budget day. True: it did.
    /// @p others: the user's own downloads run there (nothing is learned of wholeFile()).
    bool observe(const QString& site, const Traffic& t, const QDateTime& now, bool others = false);
    /// The hoster resumed at an offset (or couldn't) for a transfer.
    void setResume(const QString& site, bool on, const QDateTime& now);
    /// What setResume() last told; nullopt: never, or a "can't" older than kNoResumeS.
    [[nodiscard]] std::optional<bool> resume(const QString& site, const QDateTime& now) const;

    /// nothing counted (no file needed)
    [[nodiscard]] bool isEmpty() const { return toJson().isEmpty(); }
    [[nodiscard]] QJsonObject toJson() const;
    void fromJson(const QJsonObject& o);
    /// Adds what was saved to what is counted here (a file read late).
    void mergeJson(const QJsonObject& o);

private:
    /// The first start of a file, watched
    struct Trial {
        File file;
        qint64 at = 0;               ///< unix s
        qint64 left = 0;             ///< trafficLeft before it
        std::uint64_t fetched = 0;   ///< of it since
    };
    struct Counted {
        std::uint64_t size = 0;
        std::uint64_t sold = 0;      ///< of it in sold
    };
    struct Site {
        QString day;               ///< dayOf() of sold
        std::uint64_t sold = 0;
        qint64 refillAt = 0;       ///< unix s of the last refill seen; 0: none
        std::optional<bool> resume;
        qint64 resumeAt = 0;       ///< unix s of resume
        QHash<QString, Counted> files;   ///< fetched from on `day`
        std::optional<bool> whole;       ///< wholeFile()
        // not saved: bytes since trafficLeft was read (the first read after a start tells anew)
        std::uint64_t fetched = 0;
        qint64 chargedAt = 0;            ///< unix s of the last whole file counted
        std::uint64_t chargedBytes = 0;  ///< those of the last kChargeLagS
        bool usedSince = false;          ///< something was fetched since the last read
        std::optional<Trial> trial;
        // not saved: the last account read
        qint64 readAt = 0;
        qint64 readLeft = -1;
        qint64 readMax = -1;
    };
    /// key of @p site's budget day at @p now: "r<refill>+<days>", else the local date
    [[nodiscard]] QString dayOf(const QString& site, const QDateTime& now) const;
    /// @p site with sold and files of @p now's budget day
    Site& today(const QString& site, const QDateTime& now);
    /// What the read of @p left says of the running trial.
    static void judge(Site& s, qint64 left, qint64 at);
    QHash<QString, Site> m_sites;
};

} // namespace eMule::ed3k
