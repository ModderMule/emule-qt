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
///   torrent  | eD2K file          | the torrent's piece hashes (pieces wholly in the file, or
///            | file of a torrent  |   with padding): libtorrent judges what add_piece gives it
///
/// One candidate per other network of a download (was: one at a time), proven or not (was: a new
/// one only once every one in use was proven). Unproven it gets kUnproven units (eD2K parts,
/// pieces), none another candidate fills or wrote into: a verdict names one candidate only.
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
/// an ed3k root has no such lookup; a torrent's set search in Ed3kTorrentJoin) → open search
/// results → ed3k Kad, eD2K Kad → torrents of the servers' Meta API → the connected server when
/// idle. No global sweep, no indexers. Off while hiding: the search would name the file.
///
/// When (#300): open search results at once when a download starts (a row of another network
/// found by the same search), the first network lookup after kWarmupMs short of sources, then
/// again after kLookupLadderMs (persisted per file). A lookup no network could run is no lookup.
/// #320: the open search results also with enough sources (they cost nothing); only the network
/// lookups wait for a download short of sources.
///
/// Discarded for now (#320): judge "needs a guess" by speed (ETA or rate under a goal, as torrents
/// by their ETA) instead of the source count: many sources may still be slow. Kept the count:
/// simpler, and the open search results now come at once anyway.

#include "Ed3kCandidateFeeds.h"
#include "Ed3kDownloads.h"
#include "Ed3kEd2kJoin.h"

#include "utils/CandidateName.h"

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace eMule {
class DownloadQueue;
class PartFile;
namespace bt {
class BtSession;
struct BtTorrentRow;
} // namespace bt
} // namespace eMule

namespace eMule::ed3k {

// was: candidateNameMatches, candidateWords declared here; now eMule:: (utils/CandidateName.h)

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

/// A candidate in use, for the GUI (#320).
struct CandidateInfo {
    CandidateHit::Kind kind = CandidateHit::Kind::Ed3k;
    QByteArray id;
    QString name;
    bool proven = false;
    std::uint64_t bytes = 0;    ///< taken from it into the download
    std::uint64_t rate = 0;     ///< its own network's download rate, bytes/s
    int sources = -1;           ///< its own network's sources; -1: not known
};

/// Why a candidate was another file (kept in candidates.json, told to the GUI: append only).
enum class CandidateDrop : int { Part = 0, Block = 1, Whole = 2, Piece = 3 };

/// A candidate dropped for good, for the GUI.
struct DroppedCandidate {
    CandidateHit::Kind kind = CandidateHit::Kind::Ed3k;
    QByteArray id;
    QString name;
    CandidateDrop reason = CandidateDrop::Part;
    qint64 at = 0;              ///< ms
};

/// The lookup of a download on other networks, for the GUI. Times in ms, 0: none.
struct CandidateLookup {
    bool searching = false;
    bool enoughSources = false; ///< no network is asked: the download has enough
    int lookups = 0;            ///< network lookups so far
    qint64 searchedAt = 0;      ///< the last one
    qint64 nextAt = 0;          ///< the next one, at the earliest
    int found = -1;             ///< files the last one tried; -1: none ran since the start
};

class Ed3kCandidates : public QObject {
    Q_OBJECT

public:
    /// Files below this are too easily equal in size by chance.
    static constexpr std::uint64_t kMinSize = kCandidateMinSize;
    /// Units an unproven candidate may fetch.
    static constexpr std::size_t kUnproven = 2;
    /// Wrong candidates of one network before the rest of it are left out.
    static constexpr int kMaxWrong = 3;
    /// Hidden downloads at once.
    static constexpr int kMaxFeeds = 3;
    /// Candidates of one download at once: one per other network (#320).
    static constexpr std::size_t kMaxPerDownload = 2;
    /// A download with this many sources needs no guess (pref ed3kCandidateSources).
    // was: static constexpr int kEnoughSources = 3;
    static constexpr int kEnoughSources = 100;
    /// Short of sources this long before the first network lookup.
    // was: 5 min for every lookup
    static constexpr int kWarmupMs = 30 * 1000;
    /// An ALIAS root without sources this long: candidates may be tried beside it.
    static constexpr int kAliasWaitMs = 5 * 60 * 1000;
    /// A lookup that found nothing usable: the next one after these (the last one: the
    /// search gap, 24 h), as OctoMX's background name searches.
    static constexpr std::array<int, 7> kLookupLadderMs{2 * 60 * 1000,  5 * 60 * 1000,  10 * 60 * 1000, 20 * 60 * 1000,
                                                        30 * 60 * 1000, 60 * 60 * 1000, 6 * 60 * 60 * 1000};
    /// A lookup no network could run (none connected): tried again after this.
    static constexpr int kOfflineRetryMs = 60 * 1000;
    /// Files of one torrent looked for: its largest unfinished ones.
    static constexpr int kTorrentFiles = 5;
    /// A torrent done in less than this needs no guess (its ETA).
    static constexpr int kTorrentNearlyDoneS = 15 * 60;

    /// Global: the UDP sweep (with the TCP request to our server first), once per file and
    /// run; then Server on later lookups.
    // was: { Memory = 0, Ed3kKad, Ed2kKad, Torrents, Server, Done }
    enum class Step : int { Memory = 0, Ed3kKad, Ed2kKad, Torrents, Global, Server, Done };
    /// What a step is asked for: the words (longest first) and the exact size.
    struct Query {
        QString name;
        QStringList words;
        std::uint64_t size = 0;
        bool ed3kTarget = false;
        bool torrentTarget = false;
        QByteArrayList ownTorrent{}; ///< torrentTarget: its infohashes (v1, v2), no hit of its own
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
    /// Torrents as downloads (#300): their files take bytes of candidates, libtorrent judges
    /// them by piece. @p allowed: whether a torrent may be looked up (not I2P, not under the
    /// anonymous key); @p waits: true while ed3k still looks for its set (§4.2). Null: none.
    void setTorrents(bt::BtSession* bt, std::function<bool(const bt::BtTorrentRow&)> allowed = {},
                     std::function<bool(const QString&)> waits = {});
    /// ed3k downloads a helper of another network feeds already (Ed3kAliasHelpers: a claim
    /// beats a guess, and one download needs no second hidden one); null: none.
    void setRootServed(std::function<bool(const ::ed3k::Root&)> served) { m_rootServed = std::move(served); }
    /// The target of file @p fileIndex of torrent @p id (current(), stepOf() …).
    [[nodiscard]] static QByteArray torrentTarget(const QString& id, int fileIndex);
    /// AppContext::partVerdict, queued by the daemon (after Ed3kEd2kJoin's).
    void onPartVerdict(const QByteArray& md4, std::uint32_t part, bool ok);
    /// How long a download runs short of sources before it is looked up (and an ALIAS root
    /// without sources is waited for) / before a whole candidate is fetched with only the root
    /// to judge it (tests shorten them).
    void setDelays(int warmupMs, int provisionalMs)
    {
        m_warmupMs = warmupMs;
        m_aliasWaitMs = warmupMs;
        m_provisionalMs = provisionalMs;
    }
    /// Longest gap between lookups of a file not found (kept over a restart); the ladder's
    /// steps are never longer.
    void setSearchGap(qint64 ms) { m_searchGapMs = ms; }
    void setOfflineRetryForTests(int ms) { m_offlineRetryMs = ms; }

    // -- state ------------------------------------------------------------------

    /// The first candidate in use of a download (md4 or root).
    [[nodiscard]] std::optional<CandidateHit> current(const QByteArray& target) const;
    /// Every candidate in use of a download (#320).
    [[nodiscard]] std::vector<CandidateInfo> candidatesOf(const QByteArray& target) const;
    /// Every download with a candidate in use: target, the download's name, its candidates.
    void forEachCandidate(const std::function<void(const QByteArray&, const QString&, const CandidateInfo&)>& visit) const;
    /// Those of one download / of every file of torrent @p id. Looked up, not searched: asked
    /// per list row (6000 downloads: a walk over all of them per row stalled the core).
    void forCandidatesOf(const QByteArray& target, const std::function<void(const QByteArray&, const QString&, const CandidateInfo&)>& visit) const;
    void forTorrentCandidates(const QString& id, const std::function<void(const QByteArray&, const QString&, const CandidateInfo&)>& visit) const;
    /// The lookup of a running download; nullopt: none (off, hiding, no such download).
    [[nodiscard]] std::optional<CandidateLookup> lookupOf(const QByteArray& target) const;
    /// The candidates of a download that were another file, newest first (at most kMaxDropped).
    [[nodiscard]] std::vector<DroppedCandidate> droppedOf(const QByteArray& target) const;
    static constexpr int kMaxDropped = 5;
    /// The files of torrent @p id looked for now.
    [[nodiscard]] std::vector<QByteArray> targetsOfTorrent(const QString& id) const;
    /// Any candidate of the download proven.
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
    /// One candidate in use (#320: several per download).
    struct Cand {
        CandidateHit hit;
        std::unique_ptr<Ed3kCandidateFeed> feed;   ///< null: an ed3k root (Ed3kEd2kJoin)
        QString feedDir;                 ///< its folder, used once
        bool isConfirmed = false;
        qint64 openedAt = 0;
        qint64 progressAt = 0;
        std::uint64_t lastReceived = 0;
        std::uint64_t bytes = 0;         ///< taken from it
        std::uint64_t both = 0;          ///< ed3k target: passed MD4 and the root
        std::set<std::uint64_t> offered; ///< eD2K target: blocks written from the feed, cut at part borders
        std::set<std::uint32_t> parts;   ///< eD2K target: parts it may write to
        std::vector<std::uint64_t> units;   ///< ed3k target: the unproven units
        int lateFails = 0;
        bool reading = false;
        bool hashing = false;
        std::shared_ptr<std::atomic<bool>> hashCancel;
        bool rootProven = false;         ///< the whole candidate hashed to the root
        std::set<int> unitPieces;        ///< torrent target, unproven: the pieces it may fill
        std::map<int, qint64> sent;      ///< torrent target: pieces handed to libtorrent, waiting for its verdict
        qint64 rateAt = 0;               ///< rate: received() at rateAt
        std::uint64_t rateBase = 0;
        std::uint64_t rate = 0;
    };
    struct Job {
        bool ed3kTarget = false;
        bool torrentTarget = false;      ///< a file of a torrent (#300)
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
        // was: one candidate (current, feed, isConfirmed … here); #320: one per other network
        std::vector<std::unique_ptr<Cand>> cands;
        std::uint64_t bytes = 0;         ///< taken, all candidates
        int wrong[3] = {};
        qint64 retryAt = 0;              ///< no lookup before (none could run)
        bool ranNetwork = false;         ///< this lookup asked a network
        bool swept = false;              ///< this lookup ran the sweep: no Server step after it
        bool memoryDone = false;         ///< open search results looked at, once per job
        int found = -1;                  ///< files the last lookup had to try; -1: none ran
        // torrent target
        QString torrentId;
        int fileIndex = -1;
        std::uint64_t fileOffset = 0;    ///< of the file in the torrent
        std::uint64_t pieceLength = 0;
        int pieceCount = 0;
        std::uint64_t torrentTotal = 0;
        std::vector<CandidateRange> pads;   ///< padding files (zeros), torrent space

        [[nodiscard]] bool anyConfirmed() const
        {
            return std::ranges::any_of(cands, [](const auto& c) { return c->isConfirmed; });
        }
        [[nodiscard]] Cand* candOf(const QString& key) const
        {
            const auto it = std::ranges::find_if(cands, [&key](const auto& c) { return c->hit.key() == key; });
            return it == cands.end() ? nullptr : it->get();
        }
        /// the ed3k root of an eD2K download (Ed3kEd2kJoin's)
        [[nodiscard]] Cand* rootCand() const
        {
            const auto it = std::ranges::find_if(cands, [](const auto& c) { return !c->feed; });
            return it == cands.end() ? nullptr : it->get();
        }
    };
    struct Piece {
        int index = 0;
        QByteArray data;                 ///< empty: unreadable
    };
    struct Chunk {
        std::uint64_t offset = 0;
        QByteArray data;                 ///< empty: unreadable
    };

    static void visitJob(const QByteArray& target, const Job& job,
                         const std::function<void(const QByteArray&, const QString&, const CandidateInfo&)>& visit);
    [[nodiscard]] static CandidateInfo infoOf(const Cand& cand);
    [[nodiscard]] bool active() const;
    [[nodiscard]] PartFile* partFile(const Job& job) const;
    /// Jobs for the downloads running now; the others end.
    void collect(qint64 now);
    /// The lookup's gap since the last one has passed (kLookupLadderMs, at most the search gap).
    [[nodiscard]] bool gapPassed(const Job& job, qint64 now) const;
    /// ms the gap ends; 0: never looked up
    [[nodiscard]] qint64 gapEnd(const QByteArray& target) const;
    /// Another job asks the networks now (one lookup at a time).
    [[nodiscard]] bool networkBusy(const Job& job);
    [[nodiscard]] int sourcesOf(const Job& job) const;
    void advance(Job& job, qint64 now);
    /// No ALIAS (search) to wait for: none found, or its root has no source.
    [[nodiscard]] bool mayTry(const Job& job) const;
    void runStep(Job& job, qint64 now);
    void onFound(const QByteArray& target, std::uint64_t generation, Hits hits);
    /// The next hit opened; false: none left.
    bool openNext(Job& job, qint64 now);
    /// Another candidate may be opened beside those in use: all proven, room left (#320).
    [[nodiscard]] static bool roomForMore(const Job& job);
    /// The early ALIAS of an ed3k download's eD2K candidate, when enough passed both hashes.
    void publishAlias(Job& job, Cand& cand);
    [[nodiscard]] bool wanted(const Job& job, const CandidateHit& hit) const;
    /// false: @p cand was dropped
    bool pump(Job& job, Cand& cand, qint64 now);
    void allow(Job& job, Cand& cand);
    /// What another candidate of the job is told to fetch: of @p n proven ones, @p i's share.
    [[nodiscard]] static std::pair<std::size_t, std::size_t> shareOf(const Job& job, const Cand& cand);
    /// ed3k target: the proven feeds' busy ranges to the download (left to them)
    void fetchedElsewhere(Job& job);
    void readMore(Job& job, Cand& cand);
    void onRead(const QByteArray& target, const QString& key, std::vector<Chunk> chunks);
    void hashWhole(Job& job, Cand& cand);
    /// torrent target: the job of one file, from the layout; false: no piece of it can be judged
    bool setupTorrent(Job& job, const QString& id, int fileIndex) const;
    /// torrent target: pieces of the file whose bytes are all in it or padding
    [[nodiscard]] std::pair<int, int> usablePieces(const Job& job) const;
    [[nodiscard]] CandidateRange pieceInFile(const Job& job, int piece) const;
    /// torrent target: the pieces @p cand may fill now (missing, not handed on yet, no other
    /// one's under test)
    [[nodiscard]] std::vector<int> openPieces(const Job& job, const Cand& cand) const;
    void allowTorrent(Job& job, Cand& cand);
    void readPieces(Job& job, Cand& cand);
    void onPiecesRead(const QByteArray& target, const QString& key, std::vector<Piece> pieces);
    void onPieceResult(const QString& id, int piece, bool passed);
    /// The chunk at @p offset into the eD2K part file, inside cand.parts.
    void writeToPartFile(Job& job, Cand& cand, const Chunk& chunk);
    void confirm(Job& job, Cand& cand);
    void wrong(Job& job, Cand& cand, CandidateDrop reason, const QString& why);
    /// Drops @p cand (gone after). @p unproven: its bytes in unproven parts go too.
    void dropCand(Job& job, Cand& cand, bool unproven);
    /// Every candidate of the job, each unproven one's bytes too.
    void dropAll(Job& job, bool everything = false);
    /// The candidates proven in an earlier run (candidates.json).
    [[nodiscard]] std::vector<CandidateHit> keptProven(const Job& job) const;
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
    QPointer<bt::BtSession> m_bt;
    std::function<bool(const bt::BtTorrentRow&)> m_torrentAllowed;
    std::function<bool(const QString&)> m_torrentWaits;
    std::function<bool(const ::ed3k::Root&)> m_rootServed;
    struct TorrentFile {
        int index = 0;
        QString name;
        std::uint64_t size = 0;
    };
    /// per torrent: the files looked for (largest unfinished, with a judgeable piece)
    std::map<QString, std::vector<TorrentFile>> m_torrentPick;
    QString m_statePath;
    QString m_dir;
    bool m_enabled = false;
    Search m_search;
    OpenFeed m_openFeed;
    QTimer m_tick;
    std::map<QByteArray, Job> m_jobs;
    std::set<QByteArray> m_askers;       ///< jobs with ranNetwork set; stale ones go in networkBusy()
    std::set<QByteArray> m_swept;        ///< targets swept this run (Step::Global), kept past their job
    std::set<QByteArray> m_feeders;      ///< jobs with a feed; stale ones go in openNext()
    QJsonObject m_state;                 ///< target hex → searched, refused, confirmed
    bool m_stateLoaded = false;          ///< else never written: it would lose what is there
    std::uint64_t m_feedSerial = 0;
    std::uint64_t m_generation = 0;
    int m_enoughSources = kEnoughSources;
    int m_aliasPercent = 50;
    // was: int m_warmupMs = 5 * 60 * 1000;
    int m_warmupMs = kWarmupMs;
    int m_aliasWaitMs = kAliasWaitMs;
    int m_provisionalMs = 60 * 1000;
    int m_offlineRetryMs = kOfflineRetryMs;
    qint64 m_searchGapMs = qint64(24) * 3600 * 1000;
};

} // namespace eMule::ed3k
