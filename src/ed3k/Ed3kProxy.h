#pragma once

/// @file Ed3kProxy.h
/// @brief Hoster proxy, proxy side (proxy.md; contract libs/packmule/docs/proxy.md): this node
/// fetches hoster links for ed3k buyers with its own premium accounts and sells the bytes per
/// 4 MiB piece. packmule runs the wire, payment and commitments; this class runs the resolver
/// (Check, Open at an offset), the daily budget per hoster (§3), the encrypted blob store
/// (§10.1, Ed3kProxyStore) and the ads (proxyHoster).
///
/// - a hoster is sold only while its stored login is premium and its proxy switch is on (§2)
/// - every link fetched for a buyer gets a Hoster log line (§10.3: the account's owner sees
///   what it fetches)
/// - the store is never opened, previewed or listed as a shared file; reads decrypt on the fly
///
/// Daemon thread. Lives next to Ed3kHosterJoin and uses its resolver and account checks.

#include "Ed3kProxyBudget.h"
#include "Ed3kProxyLinkFilter.h"
#include "Ed3kProxyStore.h"
#include "Ed3kResolver.h"
#include "prefs/Preferences.h"

#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QPointer>
#include <QSemaphore>
#include <QString>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <set>

class tst_Ed3kProxy;

namespace ed3k {
class Engine;
} // namespace ed3k

namespace eMule {
class HostResolver;
} // namespace eMule

namespace eMule::ed3k {

class Ed3kSession;
class Ed3kHosterJoin;
struct PolledEvent;

class Ed3kProxy : public QObject {
    Q_OBJECT

public:
    using Key = Ed3kProxyStore::Key;

    /// @p configDir: metadata in <configDir>/ed3k/proxy.json, the store by default in <configDir>/ed3k/proxy.
    Ed3kProxy(Ed3kSession& session, Ed3kHosterJoin& hoster, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kProxy() override;

    /// The user's hoster prefs (accounts with their proxy fields, cache, floor); @p on: hoster
    /// downloads on (ed3k + hosters). Applied live: ads, cap and seeding follow.
    void setConfig(const Ed3kHosterPrefs& prefs, bool on);
    /// §10.2: whether a followed filter list (or the own one) refuses the file of a root.
    /// @p any: some list hides or refuses at all (else a new link's root isn't looked up).
    void setFilter(std::function<bool(const Key& root)> refuses, std::function<bool()> any);
    /// Whether fetches can be paid: credits configured and the ledger readable (a bidder's hold is
    /// read, credit.md §5.2). Else no ads. Unset: yes.
    void setCanSell(std::function<bool()> can) { m_canSell = std::move(can); }
    /// The credit status changed.
    void creditChanged() { publishAds(); }
    /// What packmule needs for late receipts after a restart (§6.2): after paid pieces, back at start.
    void saveState();
    /// Credits were configured anew: the core has none of it any more.
    void reloadState();
    /// Starts once the node runs: proxyConfig, the stored blobs, the ads.
    void start();
    void stop();
    [[nodiscard]] bool isStarted() const { return m_started; }

    /// The blob store (null before the first setConfig).
    [[nodiscard]] const Ed3kProxyStore* store() const { return m_store.get(); }
    /// An upload queue root served as proxy (a blob's link id, or a whole blob's root):
    /// its name and size, both empty while the Check runs. nullopt: not ours.
    [[nodiscard]] std::optional<std::pair<QString, std::uint64_t>> uploadOf(const Key& root) const;
    /// @p bytes more of @p root (as uploadOf()) went out to @p node: into its blob's figures.
    void addUploaded(const Key& root, const QByteArray& node, std::uint64_t bytes);
    [[nodiscard]] bool seedDefault() const { return m_prefs.proxyCacheSeed; }

    /// Where a link fetched for a node stands (Hoster window, read-only)
    enum class ServedState { Checking, Fetching, Waiting, Complete, Ended };
    /// A link fetched for a node: one row per node and link, kept a while after its stream
    /// ended (a node asks for one link at a time).
    struct ServedRow {
        std::uint64_t id = 0;     ///< stable while listed
        QByteArray node;          ///< the asking node, 16 bytes
        QString link;
        QString host;
        QString name;             ///< empty until the Check
        std::uint64_t size = 0;   ///< 0 until the Check
        std::uint64_t done = 0;   ///< bytes held in the cache
        ServedState state = ServedState::Checking;
        QString error;            ///< fetchError(), while nothing is fetched
    };
    /// Links fetched for nodes, oldest first.
    [[nodiscard]] QList<ServedRow> served() const;
    /// A hoster open of the blob runs now (Proxy cache rows).
    [[nodiscard]] bool isFetching(const Key& linkId, std::uint64_t size) const;
    /// Why the blob's last fetch failed: "captcha", "login", "quota", "gone", "private", "plugin"
    /// or "hoster"; empty: it did not, or bytes came since. This run only.
    [[nodiscard]] QString fetchError(const Key& linkId, std::uint64_t size) const;
    /// A served() row names the blob.
    [[nodiscard]] bool isServed(const Key& linkId, std::uint64_t size) const;
    /// The user removes a blob (the engine forgets it). False: none.
    bool removeBlob(const Key& linkId, std::uint64_t size);
    /// Seeding of one blob on/off. False: none.
    bool setSeed(const Key& linkId, std::uint64_t size, bool on);
    /// A decrypted copy into @p folder (user act; background). False: not whole or no folder.
    bool exportCopy(const Key& linkId, std::uint64_t size, const QString& folder);

    /// Budget of @p host now (for the ad and tests): sell_today rounded down to pieces.
    [[nodiscard]] std::uint64_t quotaOf(const QString& host) const;
    [[nodiscard]] const Ed3kProxyBudget& budget() const { return m_budget; }

    /// §4 link checks (http-source.md §5 "Target address"): may the link's host address be
    /// fetched? Global unicast; IPv4-mapped, NAT64 and 6to4 judged by their IPv4; a named
    /// network also allows private ranges. Else REFUSED{FILTERED}.
    [[nodiscard]] static bool linkTargetAllowed(const QHostAddress& ip, bool namedNetwork);
    static constexpr std::uint64_t kOverlap = 64ULL << 10;   ///< held bytes fetched again and compared
    /// Where a new hoster open for piece @p index starts (§8 resume).
    struct Open {
        std::uint64_t from = 0;                ///< byte offset of the open
        std::uint64_t known = 0;               ///< the blob holds [from, known) already: compared; 0: nothing
        std::optional<std::uint32_t> verify;   ///< committed piece re-fetched first, its cv compared
    };
    /// Resumable: kOverlap before the end of what is held of @p index (its tail) or right before it,
    /// else at @p index. Not resumable: from 0.
    /// @p full: those bytes differed: the committed piece before is re-fetched whole, its cv says
    /// whether the file changed.
    // was: that piece at every open, 4 MiB each time
    [[nodiscard]] static Open openFor(const Ed3kProxyStore::Blob& blob, std::uint32_t index, bool resumable, bool full = false);
    /// §8: a re-Check of a held link telling another file: another size (pieces held), or
    /// another checksum (both known). Then CHANGED and the blob goes.
    [[nodiscard]] static bool changedAtHoster(const Ed3kProxyStore::Blob& held, std::uint64_t size, const QString& checksum);

    /// §8: does the hoster resume? @p told: the plugin for this link; @p seen: what transfers of
    /// the hoster showed. Seen not to wins; unknown: no.
    [[nodiscard]] static bool resumableOf(std::optional<bool> told, std::optional<bool> seen);
    /// §10.2 deny list: @p patterns split by ';' (wildcards; plain text: contained) match @p text.
    [[nodiscard]] static bool denied(const QString& patterns, const QString& text);
    /// A fetch for others runs at a hoster (bandwidth demand).
    [[nodiscard]] bool fetching() const { return !m_fetches.empty(); }

signals:
    /// The store changed (rows, seeding): the GUI's Proxy cache view.
    void cacheChanged();

private:
    friend class ::tst_Ed3kProxy;
    /// A buyer's ask waiting for the resolver's Check.
    struct Ask {
        std::uint64_t ask = 0;
        Key linkId{};
        QString link;
        QString host;          ///< canonical host from the engine
        QString site;          ///< the hoster's main domain (budget, account)
        std::optional<std::uint64_t> size;
        Ed3kResolver::TaskId task = 0;
        qint64 started = 0;    ///< ms
        bool probe = false;    ///< the Check told no size: task is an open, for its headers
        ResolverEvent found;   ///< probe: what the Check told
        std::uint64_t probed = 0;   ///< probe: bytes counted into sold
        bool looked = false;        ///< the filter lists were asked (Ed3kProxyLinkFilter)
    };
    /// The first piece of an open: the blob has [.., known) of it or before it, the work file
    /// [from, ..); both have [from, known).
    struct Head {
        std::uint32_t index = 0;
        std::uint64_t from = 0;
        std::uint64_t known = 0;
    };
    /// One resolver open of a blob, from piece `from` on. Parked (task 0): its bytes stay in the
    /// work file, a resumable one goes on from there when the next piece is asked.
    struct Fetch {
        Ed3kResolver::TaskId task = 0;
        bool stopping = false;        ///< cancelled, its final event is still to come
        Key linkId{};
        std::uint64_t size = 0;
        QString link;
        QString host;
        QString site;
        QString dir;                  ///< work dir, data.part in it
        QString path;                 ///< the resolver's file
        std::uint64_t from = 0;       ///< byte offset the open starts at
        std::uint64_t base = 0;       ///< pieces from here on come from it (from, or before it: head)
        std::optional<Head> head;     ///< its first piece starts in the blob
        std::uint64_t onDisk = 0;     ///< bytes from the front of path
        std::uint64_t counted = 0;    ///< of them counted into sold
        std::uint64_t limit = 0;      ///< told the resolver: no byte beyond
        bool opened = false;          ///< ev.from confirmed
        bool charged = false;         ///< this open's bytes began to come
        bool done = false;
        bool toEnd = false;           ///< not resumable: fetched whole in one go (§5, §8)
        std::uint32_t high = 0;       ///< highest piece asked
        std::set<std::uint32_t> wanted;   ///< pieces asked for, not given yet
        std::set<std::uint32_t> reading;  ///< pieces being copied into the blob
        std::set<std::uint32_t> taken;    ///< copied, their bytes gone from the work file
        qint64 startedAt = 0;         ///< ms
        qint64 lastAsk = 0;           ///< ms of the last ProxyFetch for it
        qint64 accountAt = 0;         ///< ms of the last account re-read (§3: every 10 min)
        int readFails = 0;            ///< copies in a row that could not be read or stored
        int fails = 0;                ///< §5: opens that failed without a byte between
        qint64 failedAt = 0;          ///< ms of the first of them
    };
    using FetchId = std::uint64_t;
    /// What a fetch that ends has of pieces not handed in, on its way into the blob as tails
    struct Keep {
        struct Part {
            std::uint32_t index = 0;
            std::uint32_t len = 0;      ///< from the piece's start
        };
        Key linkId{};
        std::uint64_t size = 0;
        Key key{};
        QString path;                   ///< the blob's file
        QString dir;                    ///< work dir, goes once this is done
        bool removeDir = false;
        std::uint64_t bytes = 0;        ///< at most so much more on disk
        // the worker's, read once done
        QList<Part> kept;
        QSemaphore done;
    };
    /// A resumable link accepted: at a hoster charging whole files its size is promised until it
    /// is first fetched from that day
    struct Charge {
        Key linkId{};
        std::uint64_t size = 0;
        QString site;
        std::set<std::uint64_t> asks;
    };
    /// served(): one per node and link
    struct Served {
        QByteArray node;
        Key linkId{};
        QString link;
        QString host;
        QString name;
        std::uint64_t size = 0;
        bool accepted = false;   ///< the Check passed
        std::optional<std::uint64_t> ask;   ///< its live stream
        qint64 endedAt = 0;      ///< ms the stream ended
    };
    /// Info kept from asks for fetches of the same blob (name, host).
    struct Known {
        QString link;
        QString name;
        QString host;
        QString site;
        QString checksum;
        bool resumable = false;
    };
    /// §3: a non-resumable link's remaining size, promised at accept; what is fetched comes off it
    /// (and into sold). Held while an ask or its fetch lives, over a budget day too.
    struct Reserve {
        Key linkId{};
        std::uint64_t size = 0;
        QString site;
        std::uint64_t left = 0;
        std::set<std::uint64_t> asks;   ///< accepted, queued ones too
    };
    /// A piece waiting for a free stream at its hoster.
    struct Waiting {
        Key linkId{};
        std::uint64_t size = 0;
        std::uint32_t index = 0;
        QString link;
        qint64 since = 0;   ///< ms
    };

    void onEvent(const PolledEvent& event, bool* handled);
    void onResolverEvent(Ed3kResolver::TaskId task, const ResolverEvent& ev);
    void onAsk(std::uint64_t ask, const Key& linkId, const QString& link, const QString& host, std::optional<std::uint64_t> size);
    /// served(): a stream of @p node for @p linkId began / passed the Check / ended
    void servedAsked(std::uint64_t ask, const QByteArray& node, const Key& linkId, const QString& link, const QString& host);
    void servedChecked(std::uint64_t ask, const QString& name, std::uint64_t size);
    void servedEnded(std::uint64_t ask);
    /// Rows ended long ago go; at most kServedMax
    void sweepServed();
    /// After the link checks: the resolver's Check.
    void startCheck(Ask a);
    /// The Check told no size: an open, held at its first byte, tells it.
    void startProbe(Ask a, const ResolverEvent& found);
    void probed(Ed3kResolver::TaskId task, const ResolverEvent& ev);
    void checked(Ask a, const ResolverEvent& ev);
    /// §10.2: checked() goes on once the filter lists were asked of what Kad says the link is.
    void lookThenChecked(Ask a, const ResolverEvent& ev);
    /// "md5:…" of a Check's result; empty: none the spec names.
    [[nodiscard]] static QString checksumOf(const ResolverEvent& ev);
    void makeLinkFilter();
    void onEnded(std::uint64_t ask);
    /// @p delta hoster bytes fetched into a blob: into sold, a reserve first (§3).
    void countSold(Fetch& f, std::uint64_t delta);
    void onFetch(const Key& linkId, std::uint64_t size, std::uint32_t index, const QString& link);
    /// §10.1: the cap holds with this piece and those on their way; others' idle blobs go for it.
    bool roomFor(const Ed3kProxyStore::Blob& blob, std::uint32_t index, bool resumable);
    /// Opens @p f at the hoster (its work file holds onDisk bytes, or a sparse front of `from`).
    bool openFetch(FetchId id);
    /// Streams free for the proxy at @p site (streamsAt less its own and the user's opens).
    [[nodiscard]] int freeStreams(const QString& site) const;
    /// Pieces that waited for a stream, again.
    void drainWaiting();
    void onFetchEvent(FetchId id, const ResolverEvent& ev);
    /// §5: the open of @p id failed: again in kRetryMs, ≤ kTries in kTriesMs; a non-resumable stream
    /// that broke isn't. False: failed for good.
    bool tryAgain(FetchId id);
    /// Progress of the user's own opens at hosters proxied here: into fetched (§3).
    void countUser(Ed3kResolver::TaskId task, const ResolverEvent& ev);
    /// The transfer stops at the last piece asked (§5); parked once the resolver confirmed.
    void park(FetchId id);
    void applyLimit(Fetch& f);
    /// Pieces of @p f on disk go into the blob and to the engine.
    void pump(FetchId id);
    void pieceCopied(FetchId id, std::uint32_t index, std::optional<QByteArray> plain);
    /// Piece @p at..+len of the work file @p src, its head from the blob @p dst. @p differs: the
    /// bytes both have are not the same (or the blob's can't be read).
    [[nodiscard]] static std::optional<QByteArray> readPiece(const QString& src, std::uint64_t at, std::uint64_t len,
                                                             const std::optional<Head>& head, const QString& dst, const Key& key,
                                                             const Ed3kProxyStore::Cipher& cipher, bool* differs);
    /// The held bytes before the fetch differ from the hoster's: again, comparing a whole piece.
    void headDiffers(FetchId id);
    /// Pieces begun by @p f go into the blob as tails, while the cache has room.
    void keepTails(const Fetch& f);
    void keepDone(const std::shared_ptr<Keep>& keep);
    /// Waits for the keeps under way, at most @p ms.
    void settleKeeps(int ms);
    /// A work dir goes, once nothing is read from it.
    void dropWork(const QString& dir);
    void givePiece(const Key& linkId, std::uint64_t size, std::uint32_t index, const QByteArray& plain);
    void failPiece(const Key& linkId, std::uint64_t size, std::uint32_t index, std::uint32_t state, std::uint64_t value,
                   std::uint64_t resumeAt = 0);
    /// @p keep: what it has of pieces begun stays in the blob.
    void endFetch(FetchId id, bool keep = true);
    /// §3: what the reserves besides @p id would free; nullopt: one is being fetched.
    [[nodiscard]] std::optional<std::uint64_t> reservesFreed(const QString& id) const;
    /// §3: what @p ask (blob @p id) frees by taking the place of the queued reserves; nullopt: it doesn't.
    [[nodiscard]] std::optional<std::uint64_t> displacedBy(std::uint64_t ask, const QString& id) const;
    /// §3: bytes in an open due, or paid and not held, at @p site; reserves are apart.
    [[nodiscard]] std::uint64_t promisedAt(const QString& site) const;
    /// §3: what the reserves of non-resumable links at @p site still promise, and links accepted at a
    /// hoster charging whole files, not fetched from today.
    [[nodiscard]] std::uint64_t reservedAt(const QString& site) const;
    /// quotaOf(), and what accepted links still need of files charged whole: paid for already.
    [[nodiscard]] std::uint64_t engineQuota(const QString& site) const;
    /// The engine's budget of @p site, as bytes arrive (before their piece goes to it).
    void tellQuota(const QString& site);
    /// A reserve nobody asks for and nothing fetches: released; a blob not whole goes (§8).
    void settleReserve(const QString& blobId);
    /// Seconds until the reserved non-resumable fetch may end; 0: unknown.
    [[nodiscard]] std::uint64_t reserveEndsAt() const;
    [[nodiscard]] FetchId fetchOf(Ed3kResolver::TaskId task) const;
    /// The account was read: refill, resume hint, ads.
    void onAccount(const QString& host, const ResolverEvent& ev);
    void rereadAccount(const QString& site);
    /// The store's moved blobs, the cap.
    void sweepStore();
    /// §10.2: a followed filter list refuses the file of @p root.
    [[nodiscard]] bool judgedOut(const std::optional<Key>& root) const { return root && m_refuses && m_refuses(*root); }
    /// A WantBlock of a link id or a seeded root: decrypted read. True: answered.
    bool answerBlock(std::uint64_t id, const Key& root, std::uint64_t offset, std::uint32_t len);
    /// proxyHoster for every hoster (premium + on: its ad; else off).
    void publishAds();
    /// The blobs to the engine (proxyBlob each).
    void announceBlobs();
    void announceBlob(const Ed3kProxyStore::Blob& b);
    /// The account entry of @p site usable for selling: on, premium.
    [[nodiscard]] std::optional<Ed3kProxyBudget::Limits> limitsOf(const QString& site, Ed3kProxyBudget::Traffic* traffic) const;
    [[nodiscard]] bool inUse(const Ed3kProxyStore::Blob& b) const;
    void refuse(std::uint64_t ask, std::uint32_t reason, std::uint64_t resumeAt = 0);
    void pause(std::uint64_t ask, std::uint64_t resumeAt);
    void saveBudget();
    void loadState();
    [[nodiscard]] QString statePath() const;
    void loadBudget();
    void sweepAsks();
    [[nodiscard]] QString workDir(const QString& name) const;
    [[nodiscard]] static qint64 nowMs();
    [[nodiscard]] static qint64 nowS();
    [[nodiscard]] ::ed3k::Engine* engine() const;

    Ed3kSession& m_session;
    QPointer<Ed3kHosterJoin> m_hoster;
    QString m_configDir;
    Ed3kHosterPrefs m_prefs;
    bool m_on = false;
    bool m_started = false;
    std::unique_ptr<Ed3kProxyStore> m_store;
    QString m_storeDir;
    Ed3kProxyBudget m_budget;
    QByteArray m_budgetSaved;   ///< JSON last queued
    /// free bytes of the store's disk, read on a worker (§10.1 floor); none read yet: enough
    std::uint64_t m_diskFree = std::numeric_limits<std::uint64_t>::max();
    std::optional<QString> m_diskFreeReading;   ///< the folder a read is out for (a hung mount: one at most)
    void readDiskFree();
    [[nodiscard]] QString budgetPath() const;
    bool m_budgetLocked = false;   ///< its file could not be read yet
    std::map<Ed3kResolver::TaskId, Ask> m_asks;
    std::map<FetchId, Fetch> m_fetches;
    FetchId m_nextFetch = 1;
    std::map<Ed3kResolver::TaskId, QString> m_ending;   ///< cancelled opens → their work dir, until the final event
    std::list<std::shared_ptr<Keep>> m_keeps;
    std::set<QString> m_compareWhole;              ///< Ed3kProxyStore::fileName: headDiffers(), its next open
    std::map<QString, Charge> m_charges;           ///< Ed3kProxyStore::fileName → resumable links accepted
    std::map<QString, Reserve> m_reserves;         ///< Ed3kProxyStore::fileName → non-resumable reserve
    QList<Waiting> m_waiting;
    std::function<bool()> m_canSell;               ///< setCanSell
    std::function<bool(const Key&)> m_refuses;     ///< setFilter
    std::unique_ptr<Ed3kProxyLinkFilter> m_linkFilter;   ///< lists on a link not fetched yet
    struct UserOpen {
        QString site;
        std::uint64_t bytes = 0;
    };
    std::map<Ed3kResolver::TaskId, UserOpen> m_userOpens;   ///< the user's own opens, what was counted
    QHash<QString, bool> m_toldResume;             ///< site → what its plugin says of the account
    QHash<QString, qint64> m_accountReadAt;        ///< site → ms of the last rereadAccount()
    std::map<std::uint64_t, int> m_lookups;        ///< ask → DNS token of its link check
    std::unique_ptr<HostResolver> m_dns;
    std::map<QString, Known> m_known;       ///< Ed3kProxyStore::fileName → what asks told
    /// host → what its ad told (to switch off, to see changes)
    struct Ad {
        std::uint64_t floor = 0;
        std::uint64_t maxSize = 0;
        std::uint64_t quota = 0;
        bool resumable = false;
        bool operator==(const Ad&) const = default;
    };
    std::map<QString, Ad> m_ads;
    std::map<QString, std::uint64_t> m_resumeAt;   ///< host → next budget day told (proxyHosterResume)
    QTimer m_stateTimer;                    ///< coalesces saveState()
    bool m_stateDirty = false;
    bool m_stateLoaded = false;             ///< given back to this engine (credits were on), or none saved
    QTimer m_timer;                         ///< ask timeouts, ads, sweep
    std::map<std::uint64_t, Served> m_served;   ///< ServedRow::id → row
    std::uint64_t m_nextServed = 1;
    std::map<QString, QString> m_fetchErrors;   ///< Ed3kProxyStore::fileName → fetchError()
};

} // namespace eMule::ed3k
