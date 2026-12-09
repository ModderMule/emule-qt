#pragma once

/// @file Ed3kAliasHelpers.h
/// @brief An ed3k download also takes bytes from the torrent, Usenet post and hoster links of
/// the sets that list its root (file-set.md §6, torrent.md §1, usenet.md §3, hoster.md §5).
///
/// The download stays the ed3k one (its Transfers row); the other network's job is a hidden
/// helper of that one file only: a torrent with the other files skipped, the file's own
/// articles, its own links. Every byte is judged under the root, as from an ed3k source
/// (Ed3kDownloads::offerBlock); without block values the whole file is hashed first.
///
/// Way: member search of the root (MEMBER records) → the sets most sites name, kMaxSets at most
/// → each manifest fetched and checked (ed3k_member_search_check: a set that does not list the
/// root bans its publishers) → its torrent, post (its article list fetched too) and links.
/// One helper per network and download at a time. Unproven a helper gets kUnproven units; the
/// first block that passes proves it, the first that fails drops it for this run.
///
/// Gates: a network not running or not wanted (setAllowed: under the anonymous key only as the
/// network's own anonymous-key switch says, hops.md §1); a root another join of that network
/// holds already (no double download); hoster links the gate refuses (premium only, by
/// default). No lookup under the anonymous key: there is no anonymous member search.
///
/// Hoster links found otherwise (hoster.md §2, §6), under the same gates: links riding on the
/// root's own SOURCE records (sourceLinks), and archives that hold the file: a PACKED search
/// (scheme b3) when no ed3k source delivers, its volumes manifest fetched, every volume with a
/// link the gate lets through → the volumes fetched and the file unpacked (PackedHosterFeed),
/// judged under the root as a whole. Not under the anonymous key.
///
/// Extended option (setAskFiles): a set found with other files asks the user which of them to
/// add as ed3k downloads too (askFiles); each of those gets its own helpers.

#include "Ed3kCandidateFeeds.h"
#include "Ed3kJoinBase.h"
#include "Ed3kSetManifest.h"

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace eMule::ed3k {

class Ed3kDownloads;

class Ed3kAliasHelpers : public Ed3kJoinBase {
    Q_OBJECT

public:
    enum class Network : int { Torrent = 0, Usenet = 1, Hoster = 2 };

    /// One alias of a download: where the other network has the file.
    struct Helper {
        Network network = Network::Torrent;
        ::ed3k::Root set;             ///< the manifest that names it
        QString name;                 ///< the member's
        std::uint64_t size = 0;
        int member = -1;              ///< index in the set's files (a torrent's file without padding)
        Ed3kSetTorrent torrent;       ///< Torrent
        Ed3kArticlePost post;         ///< Usenet
        QStringList links;            ///< Hoster: those the gate let through
        /// Hoster, an archive that holds it (PACKED): its volumes in order; then links is empty
        std::vector<PackedHosterFeed::Volume> volumes;
        QString entry;                ///< the archive's member (empty: by size)
        QString password;
        [[nodiscard]] QString key() const;
    };
    /// The hidden download of a helper; null: cannot be opened now.
    using OpenFeed = std::function<std::unique_ptr<Ed3kCandidateFeed>(const Helper&, const QString& dir)>;
    /// Whether helpers of @p network may run for a download under @p key.
    using Allowed = std::function<bool(Network network, ::ed3k::KeyKind key)>;

    /// Sets fetched per lookup, most sites first (torrent.md §4.2: 3).
    static constexpr int kMaxSets = 3;
    /// Units an unproven helper may fetch.
    static constexpr std::size_t kUnproven = 2;
    /// Lookups that found no helper: again after these (the last repeated).
    static constexpr std::array<qint64, 4> kLookupLadderMs{10LL * 60 * 1000, 60LL * 60 * 1000, 6LL * 3600 * 1000,
                                                           24LL * 3600 * 1000};
    /// A manifest or article list not fetched in this long: the next set.
    static constexpr int kFetchTimeoutMs = 3 * 60 * 1000;
    /// An unproven helper without a byte this long makes room.
    static constexpr qint64 kIdleMs = 30 * 60 * 1000;
    /// Largest article list (usenet.md §2).
    static constexpr std::uint64_t kListMax = 32ULL * 1024 * 1024;

    /// @p dir: where hidden downloads go, wiped here.
    Ed3kAliasHelpers(Ed3kSession& session, Ed3kDownloads& downloads, const QString& configDir, const QString& dir,
                     QObject* parent = nullptr);
    ~Ed3kAliasHelpers() override;

    void start() override;
    void stop() override;

    void setOpenFeed(OpenFeed open) { m_openFeed = std::move(open); }
    void setAllowed(Allowed allowed) { m_allowed = std::move(allowed); }
    /// Hoster links that may be used (pref ed3kJoinPremiumHostersOnly); null: all.
    void setHosterGate(std::function<bool(const QString& link)> gate) { m_hosterGate = std::move(gate); }
    /// Extended pref ed3kJoinAskFiles: ask which other files of a found set to add.
    void setAskFiles(bool on) { m_askFiles = on; }
    /// Roots another join holds already (no double download); null: none.
    void setRootTaken(std::function<bool(const ::ed3k::Root&, Network)> taken) { m_rootTaken = std::move(taken); }
    /// Tests: lookups again after @p lookupMs; whole files judged after @p provisionalMs.
    void setDelays(qint64 lookupMs, int provisionalMs)
    {
        m_lookupMs = lookupMs;
        m_provisionalMs = provisionalMs;
    }

    // -- state ---------------------------------------------------------------------

    /// A helper feeds @p root now (Ed3kCandidates leaves it alone).
    [[nodiscard]] bool serves(const ::ed3k::Root& root) const;
    /// The helper of @p network of @p root in use.
    [[nodiscard]] std::optional<Helper> helperOf(const ::ed3k::Root& root, Network network) const;
    [[nodiscard]] bool isConfirmed(const ::ed3k::Root& root, Network network) const;
    /// Bytes taken from helpers of @p root this run.
    [[nodiscard]] std::uint64_t bytesOf(const ::ed3k::Root& root) const;
    /// Member searches started (tests).
    [[nodiscard]] int lookups() const { return m_lookupCount; }
    /// A source lookup of @p root gave plain links of the whole file (Ed3kJoinBase::sourceLinksFound).
    void sourceLinks(const ::ed3k::Root& root, const QStringList& links);
    /// A PACKED record found otherwise (tests): its manifest fetched and read like one of a search.
    bool tryPacked(const ::ed3k::Root& download, const ::ed3k::Root& manifest, std::uint64_t size, const QString& password = {});
    /// PACKED searches started (tests).
    [[nodiscard]] int packedLookups() const { return m_packedCount; }
    /// A set found otherwise (tests, a link): fetched and read like one of a lookup.
    bool trySet(const ::ed3k::Root& download, const ::ed3k::Root& set, std::uint64_t size);
    /// Everything due now (also on a timer).
    void tick();

    [[nodiscard]] static QString networkName(Network network);

signals:
    /// A helper's first block passed under the root.
    void helperConfirmed(const ::ed3k::Root& root, int network);
    /// A helper's bytes failed under the root: dropped for this run.
    void helperRefused(const ::ed3k::Root& root, int network);
    /// setAskFiles: the set @p set (titled @p title) of the download @p root has other files.
    void askFiles(const ::ed3k::Root& root, const QString& downloadName, const ::ed3k::Root& set, const QString& title,
                  const QStringList& networks, const std::vector<eMule::ed3k::Ed3kSetEntry>& files);

protected:
    [[nodiscard]] std::vector<std::uint64_t> wantedBlocks(const Download& d) const override;
    void onFileBlock(const Download& d, const ::ed3k::event::Block& b) override;
    void onBlobFetched(const QString& owner, int member, const ::ed3k::Root& root, const QByteArray& data) override;
    [[nodiscard]] std::optional<FileRead> sharedRead(const Shared& s, std::uint64_t offset, std::uint32_t len) const override;
    void onOtherEvent(const ::ed3k::Event& event) override;
    [[nodiscard]] bool hasOwner(const QString& owner) const override;
    void saveOwner(const QString& owner) override;

private:
    /// member codes of the blobs: manifest of set i, article list of set i
    static constexpr int kManifestBase = 1000;
    static constexpr int kListBase = 2000;
    static constexpr int kPackedBase = 3000;

    struct SetCandidate {
        ::ed3k::Root root;
        std::uint64_t size = 0;
        std::vector<::ed3k::Key32> publishers;
    };
    struct PackedCandidate {
        ::ed3k::Root root;                   ///< the volumes manifest
        std::uint64_t size = 0;
        QString password;
    };
    struct Feed {
        Helper helper;
        std::unique_ptr<Ed3kCandidateFeed> feed;
        QString dir;
        bool confirmed = false;
        bool reading = false;
        bool hashing = false;
        bool rootProven = false;
        qint64 openedAt = 0;
        qint64 progressAt = 0;
        std::uint64_t lastReceived = 0;
        std::uint64_t bytes = 0;
        std::vector<std::uint64_t> units;    ///< unproven: the units it may fetch
    };
    struct Job {
        ::ed3k::Root root;
        QString owner;
        QString name;
        std::uint64_t size = 0;
        ::ed3k::KeyKind key = ::ed3k::KeyKind::Node;
        std::optional<std::uint32_t> search;
        bool searching = false;              ///< lookup sent, MemberSets not yet
        std::deque<SetCandidate> sets;       ///< still to fetch
        std::optional<SetCandidate> fetching;
        int fetchIndex = 0;
        qint64 fetchSince = 0;
        /// a post's article list being fetched: the member index in it
        std::optional<std::pair<Helper, ::ed3k::Root>> listFetch;
        int lookups = 0;
        qint64 nextLookup = 0;
        std::vector<Helper> found;           ///< not opened yet
        std::map<Network, Feed> feeds;
        std::set<QString> refused;           ///< helper keys (this run)
        std::set<QByteArray> asked;          ///< sets the user was asked about
        std::optional<std::uint32_t> packedSearch;
        std::deque<PackedCandidate> packedSets;
        std::optional<PackedCandidate> packedFetch;
        qint64 packedSince = 0;
        int packedIndex = 0;
        bool delivering = false;             ///< an ed3k source sends bytes now
        std::uint64_t bytes = 0;
    };

    [[nodiscard]] bool active() const;
    void collect(qint64 now);
    void lookUp(Job& job, qint64 now);
    void onMemberSets(std::uint32_t search, std::uint32_t count);
    /// the next set of the lookup; the lookup ends when none is left
    void fetchNext(Job& job, qint64 now);
    void endLookup(Job& job, qint64 now);
    void onManifest(Job& job, const ::ed3k::Root& set, const QByteArray& data);
    void onArticleList(Job& job, const QByteArray& data);
    void lookUpPacked(Job& job);
    void onPackedFound(std::uint32_t search);
    void fetchPacked(Job& job, qint64 now);
    void endPacked(Job& job);
    void onPackedManifest(Job& job, const ::ed3k::Root& manifest, const QByteArray& data);
    [[nodiscard]] QStringList gated(const QStringList& links) const;
    void addFound(Job& job, Helper helper);
    void openFeeds(Job& job, qint64 now);
    void pump(Job& job, Feed& f, qint64 now);
    void allow(Job& job, Feed& f);
    void readMore(Job& job, Feed& f);
    void onRead(const ::ed3k::Root& root, Network network, const QString& key,
                const std::vector<std::pair<std::uint64_t, QByteArray>>& chunks);
    void hashWhole(Job& job, Feed& f);
    void confirm(Job& job, Feed& f);
    /// dropped; @p wrong: its bytes failed, refused for this run
    void drop(Job& job, Network network, bool wrong, const QString& why);
    void endJob(const ::ed3k::Root& root);
    [[nodiscard]] Job* jobOf(const QString& owner);
    void fetchedElsewhere(Job& job);

    Ed3kDownloads& m_downloads;
    QString m_dir;
    OpenFeed m_openFeed;
    Allowed m_allowed;
    std::function<bool(const QString&)> m_hosterGate;
    std::function<bool(const ::ed3k::Root&, Network)> m_rootTaken;
    bool m_askFiles = false;
    qint64 m_lookupMs = 0;                  ///< tests: fixed gap; 0: the ladder
    int m_provisionalMs = 60 * 1000;
    int m_lookupCount = 0;
    int m_packedCount = 0;
    std::uint64_t m_feedSerial = 0;
    QTimer m_tick;
    std::map<::ed3k::Root, Job> m_jobs;
    std::map<std::uint32_t, ::ed3k::Root> m_searches;
    std::map<std::uint32_t, ::ed3k::Root> m_packedSearches;
};

} // namespace eMule::ed3k
