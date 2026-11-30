#pragma once

/// @file Ed3kCandidates.h
/// @brief Candidate files (pref ed3kCandidates): a download short of sources also takes bytes
/// from a file of another network with the same size and a like name.
///
/// A candidate is a guess, weaker than an ALIAS record (alias.md): nobody who holds the file
/// says that it is the same. So nothing of it counts before it passed a hash of the download's
/// own network, and the hash the user added always wins:
///
///   download | candidate          | judge
///   eD2K     | ed3k root          | MD4 of the part (Ed3kEd2kJoin::offerCandidate)
///   eD2K     | file of a torrent  | MD4 of the part
///   ed3k     | eD2K file          | block value under the root, else the root of the whole file
///   ed3k     | file of a torrent  | the same
///
/// One candidate at a time per download. Unproven it gets kUnproven units (eD2K parts, pieces).
/// The first unit that passes proves it, the first that fails drops it for good (refused, kept
/// in candidates.json): its hidden download is deleted, its bytes in unproven parts are gaps
/// again, the download goes on by its own hash. A proven one that fails later is dropped the
/// same way. Nobody is banned: it was our guess.
///
/// ALIAS: once aliasPercent (50 %) of the file passed both hashes (eD2K ↔ ed3k pairs only) the `ed2k`
/// record goes out before the download is complete, as a fact checked here (alias.md §3). A
/// finished file gets one anyway (Ed3kShared).
///
/// Order, a step only when the one before found nothing: ALIAS (Ed3kEd2kJoin, eD2K downloads;
/// an ed3k root has no such lookup) → open search results → ed3k Kad, eD2K Kad → torrents of
/// the servers' Meta API → the connected server when idle. No global sweep, no indexers.
/// Off while hiding: the search would name the file.

#include "Ed3kCandidateFeeds.h"
#include "Ed3kDownloads.h"
#include "Ed3kEd2kJoin.h"

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace eMule {
class DownloadQueue;
class PartFile;
} // namespace eMule

namespace eMule::ed3k {

/// Same extension, and 60 % of the shorter name's words in the other.
[[nodiscard]] bool candidateNameMatches(const QString& a, const QString& b);
/// The words of a name without its extension, normalised (NFKC, case folded).
[[nodiscard]] QStringList candidateWords(const QString& name);

/// A found file that may be the same.
struct CandidateHit {
    enum class Kind : int { Ed3k = 0, Ed2k = 1, Torrent = 2 };
    Kind kind = Kind::Ed3k;
    QByteArray id;      ///< root, MD4, or the row's hash (torrent)
    QString name;       ///< the file's, without folders
    std::uint64_t size = 0;
    int sources = 0;
    QByteArray md4;     ///< Ed3k: the eD2K hash its publisher names, if any
    QString magnet;     ///< Torrent: to open it again after a restart
    std::function<void(std::function<void(QByteArray)>)> fetch;   ///< Torrent: its .torrent or magnet

    [[nodiscard]] QString key() const { return QStringLiteral("%1:%2").arg(int(kind)).arg(QString::fromLatin1(id.toHex())); }
};

class Ed3kCandidates : public QObject {
    Q_OBJECT

public:
    /// Files below this are too easily equal in size by chance.
    static constexpr std::uint64_t kMinSize = 1024 * 1024;
    /// Units an unproven candidate may fetch.
    static constexpr std::size_t kUnproven = 2;
    /// Wrong candidates of one network before the rest of it are left out.
    static constexpr int kMaxWrong = 3;
    /// Hidden downloads at once.
    static constexpr int kMaxFeeds = 3;
    /// A download with this many sources needs no guess (pref ed3kCandidateSources).
    // was: static constexpr int kEnoughSources = 3;
    static constexpr int kEnoughSources = 100;

    enum class Step : int { Memory = 0, Ed3kKad, Ed2kKad, Torrents, Server, Done };
    /// What a step is asked for: the words (longest first) and the exact size.
    struct Query {
        QString name;
        QStringList words;
        std::uint64_t size = 0;
        bool ed3kTarget = false;
    };
    using Hits = std::vector<CandidateHit>;
    using Found = std::function<void(Hits)>;
    /// Runs a step; false: not available now (skipped). @p found once, maybe at once.
    using Search = std::function<bool(Step, const Query&, Found)>;
    /// The hidden download of a hit; null: cannot be opened.
    using OpenFeed = std::function<std::unique_ptr<Ed3kCandidateFeed>(const CandidateHit&, const Query&, const QString& dir)>;

    /// @p join: null without eD2K. @p dir: where hidden downloads go, wiped here.
    Ed3kCandidates(Ed3kSession& session, DownloadQueue* queue, Ed3kEd2kJoin* join, Ed3kDownloads& downloads,
                   const QString& configDir, const QString& dir, QObject* parent = nullptr);
    ~Ed3kCandidates() override;

    /// Pref ed3kCandidates. Off: hidden downloads deleted, unproven guesses given up.
    void setEnabled(bool on);
    [[nodiscard]] bool isEnabled() const { return m_enabled; }
    /// Prefs ed3kCandidateSources, ed3kCandidateAliasPercent (0: no early ALIAS).
    void setLimits(int sources, int aliasPercent);
    void setSearch(Search search) { m_search = std::move(search); }
    void setOpenFeed(OpenFeed open) { m_openFeed = std::move(open); }
    /// AppContext::partVerdict, queued by the daemon (after Ed3kEd2kJoin's).
    void onPartVerdict(const QByteArray& md4, std::uint32_t part, bool ok);
    /// How long a download runs short of sources before it is looked up / before a whole
    /// candidate is fetched with only the root to judge it (tests shorten them).
    void setDelays(int warmupMs, int provisionalMs)
    {
        m_warmupMs = warmupMs;
        m_provisionalMs = provisionalMs;
    }
    /// Gap between lookups of a file not found (kept over a restart).
    void setSearchGap(qint64 ms) { m_searchGapMs = ms; }

    // -- state ------------------------------------------------------------------

    /// The candidate in use of a download (md4 or root).
    [[nodiscard]] std::optional<CandidateHit> current(const QByteArray& target) const;
    [[nodiscard]] bool isConfirmed(const QByteArray& target) const;
    [[nodiscard]] bool isRefused(const QByteArray& target, const CandidateHit& hit) const;
    /// The step reached; Done: waits for the next lookup.
    [[nodiscard]] Step stepOf(const QByteArray& target) const;
    /// Bytes taken from candidates this run.
    [[nodiscard]] std::uint64_t bytesOf(const QByteArray& target) const;
    /// Everything due now (also on a timer).
    void tick();

signals:
    void confirmed(const QByteArray& target, const QString& key);
    /// The candidate was another file: discarded, refused.
    void refused(const QByteArray& target, const QString& key);

private:
    struct Job {
        bool ed3kTarget = false;
        QByteArray target;               ///< md4 or root
        ::ed3k::Root root;               ///< ed3k target
        QString name;
        std::uint64_t size = 0;
        qint64 since = 0;                ///< short of sources since
        qint64 aliasIdle = 0;            ///< its ALIAS root has no source since
        Step step = Step::Done;          ///< the step to run next
        bool searching = false;
        std::uint64_t generation = 0;    ///< of the search
        std::deque<CandidateHit> hits;
        std::set<QString> tried;         ///< this lookup
        std::optional<CandidateHit> current;
        std::unique_ptr<Ed3kCandidateFeed> feed;   ///< null: an ed3k root (Ed3kEd2kJoin)
        QString feedDir;                 ///< its folder, used once
        bool isConfirmed = false;
        qint64 openedAt = 0;
        qint64 progressAt = 0;
        std::uint64_t lastReceived = 0;
        std::uint64_t bytes = 0;         ///< taken
        std::uint64_t both = 0;          ///< ed3k target: of the candidate in use, passed MD4 and the root
        std::set<std::uint64_t> offered; ///< eD2K target: blocks written from the feed, cut at part borders
        std::set<std::uint32_t> parts;   ///< eD2K target: parts it may write to
        std::vector<std::uint64_t> units;   ///< ed3k target: the unproven units
        int lateFails = 0;
        int wrong[3] = {};
        bool reading = false;
        bool hashing = false;
        std::shared_ptr<std::atomic<bool>> hashCancel;
        bool rootProven = false;         ///< the whole candidate hashed to the root
    };
    struct Chunk {
        std::uint64_t offset = 0;
        QByteArray data;                 ///< empty: unreadable
    };

    [[nodiscard]] bool active() const;
    [[nodiscard]] PartFile* partFile(const Job& job) const;
    /// Jobs for the downloads running now; the others end.
    void collect(qint64 now);
    [[nodiscard]] int sourcesOf(const Job& job) const;
    void advance(Job& job, qint64 now);
    /// No ALIAS (search) to wait for: none found, or its root has no source.
    [[nodiscard]] bool mayTry(const Job& job) const;
    void runStep(Job& job, qint64 now);
    void onFound(const QByteArray& target, std::uint64_t generation, Hits hits);
    /// The next hit opened; false: none left.
    bool openNext(Job& job, qint64 now);
    /// The early ALIAS of an ed3k download's eD2K candidate, when enough passed both hashes.
    void publishAlias(Job& job);
    [[nodiscard]] bool wanted(const Job& job, const CandidateHit& hit) const;
    void pump(Job& job, qint64 now);
    void allow(Job& job);
    void readMore(Job& job);
    void onRead(const QByteArray& target, const QString& key, std::vector<Chunk> chunks);
    void hashWhole(Job& job);
    /// The chunk at @p offset into the eD2K part file, inside job.parts.
    void writeToPartFile(Job& job, const Chunk& chunk);
    void confirm(Job& job);
    void wrong(Job& job, const QString& why);
    /// Drops the candidate in use. @p unproven: its bytes in unproven parts go too.
    void dropCurrent(Job& job, bool unproven);
    void endJob(const QByteArray& target);
    /// false: there but not readable (Windows: a virus scanner has it)
    bool load(int tries);
    void save();
    [[nodiscard]] QJsonObject stateOf(const QByteArray& target) const;
    void changeState(const QByteArray& target, const std::function<void(QJsonObject&)>& change);

    Ed3kSession& m_session;
    QPointer<DownloadQueue> m_queue;
    QPointer<Ed3kEd2kJoin> m_join;
    QPointer<Ed3kDownloads> m_downloads;
    QString m_statePath;
    QString m_dir;
    bool m_enabled = false;
    Search m_search;
    OpenFeed m_openFeed;
    QTimer m_tick;
    std::map<QByteArray, Job> m_jobs;
    QJsonObject m_state;                 ///< target hex → searched, refused, confirmed
    bool m_stateLoaded = false;          ///< else never written: it would lose what is there
    std::uint64_t m_feedSerial = 0;
    std::uint64_t m_generation = 0;
    int m_enoughSources = kEnoughSources;
    int m_aliasPercent = 50;
    int m_warmupMs = 5 * 60 * 1000;
    int m_provisionalMs = 60 * 1000;
    qint64 m_searchGapMs = qint64(24) * 3600 * 1000;
};

} // namespace eMule::ed3k
