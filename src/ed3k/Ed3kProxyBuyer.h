#pragma once

/// @file Ed3kProxyBuyer.h
/// @brief Hoster proxy, downloader side (proxy.md §4-§9; contract libs/packmule/docs/proxy.md): a hoster
/// file downloaded piece by piece, paid with credits, from nodes that offer fetches of its hoster.
///
/// - finds proxies (PROXY records of the link's host, proxies known from earlier), ranks them, opens
///   one stream each (at most Config::maxProxies), asks whole pieces, keeps their commitments
/// - always asks rootless (the link id as root), also when the file's root is known: the bid then
///   stays on the link id and never bids at ordinary sources of the file. A verified root is told
///   afterwards (proxyRooted)
/// - §7 samples, disputes, drops: Ed3kProxyPlan; blocks go to the host (blockReady), which writes them
/// - §6.3/§6.4: an ALIAS SAME record of a node that is no proxy of the file, with the block hashes from
///   a source at another site than every proxy, and 3 publisher sites or an own piece from the link
///   that fits, is an independent root; the host's own hoster checksum is the other (independent()).
///   Then late receipts, sent again for keepDays. Without sites or piece it is a hint only
/// - §7.1 mirrors (setMirrors): other links of the file, shown to be it by own Checks, Kad records or a
///   proven root, downloaded from too; one piece of each is compared first
/// - money: nothing without Wallet::ready; never above maxPrice per MiB or dayCap per local day
/// - kept in <config>/ed3k/hoster/proxy-buy.json (owner-only, made on the first need): spending of the
///   day, proxies dropped with their evidence, late receipts to send
///
/// Daemon thread. Owned by Ed3kHosterJoin's daemon wiring; ids are hoster item ids.

#include "Ed3kFfi.h"
#include "Ed3kProxyPlan.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <vector>

namespace eMule::ed3k {

namespace ffi = ::ed3k;

class Ed3kSession;
struct PolledEvent;

/// What the buyer asks of the engine (a seam for tests).
class Ed3kProxyEngine {
public:
    virtual ~Ed3kProxyEngine() = default;
    [[nodiscard]] virtual bool running() const = 0;
    virtual std::optional<std::uint64_t> search(const std::string& host) = 0;
    virtual std::optional<std::uint64_t> request(const ffi::ProxyRequestInfo& r) = 0;
    virtual bool ask(std::uint64_t stream, std::span<const ffi::Range> ranges) = 0;
    virtual void close(std::uint64_t stream) = 0;
    virtual bool rooted(std::uint64_t stream, const ffi::Root& root, std::span<const ffi::Key32> cvs) = 0;
    virtual std::optional<std::uint64_t> rootHashes(const ffi::Source& s, const ffi::Root& root, std::uint64_t size) = 0;
    virtual std::optional<std::uint64_t> lateReceipt(const ffi::Source& s, const ffi::Key32& linkId, std::uint64_t bytes) = 0;
    /// credit.md §5.2: the hold wanted at each uploader of the bid on @p root, in bytes at its price.
    virtual void holdBytes(const ffi::Root& root, std::uint64_t bytes) = 0;
    virtual std::optional<std::uint32_t> aliasStart(const ffi::Key32& linkId) = 0;
    /// The same by the file's checksum: scheme "md5", "sha1" or "sha256".
    virtual std::optional<std::uint32_t> aliasStartHash(std::string_view scheme, std::span<const std::uint8_t> id)
    {
        Q_UNUSED(scheme)
        Q_UNUSED(id)
        return std::nullopt;
    }
    /// The candidates of a search that ended, publishers as node ids; ends it.
    struct Alias {
        ffi::Root root;
        std::uint64_t size = 0;
        std::vector<ffi::NodeId> publishers;
        std::uint32_t sites = 0;   ///< publisher sites
    };
    virtual std::vector<Alias> aliasTake(std::uint32_t search) = 0;
    virtual void aliasEnd(std::uint32_t search) = 0;
    virtual std::optional<std::uint64_t> sources(const ffi::Root& root) = 0;
};

/// The engine of a session.
[[nodiscard]] std::unique_ptr<Ed3kProxyEngine> makeProxyEngine(Ed3kSession& session);

/// The user's own premium account as the third source of §7 (a seam for tests). ownFetched() or
/// ownFailed() of the buyer answers fetch(), later.
class Ed3kProxyOwn {
public:
    virtual ~Ed3kProxyOwn() = default;
    /// A piece of item @p id could be fetched now: premium, traffic left beyond the user's reserve,
    /// resumable, a stream free.
    [[nodiscard]] virtual bool can(quint32 id) const = 0;
    virtual bool fetch(quint32 id, std::uint32_t piece, std::uint64_t size) = 0;
    /// No answer wanted any more (stop, removed).
    virtual void cancel(quint32 id) = 0;
};

class Ed3kProxyBuyer : public QObject {
    Q_OBJECT

public:
    using Node = Ed3kProxyPlan::Node;
    using Key = Ed3kProxyPlan::Key;
    using From = Ed3kProxyPlan::From;

    /// Where a download stands; the join words it as an item state and reason.
    enum class Phase : int {
        Idle = 0,
        Searching,
        NoProxies,     ///< none offers this hoster now; tried again
        OverPrice,     ///< arg: the lowest floor, µ per MiB
        NoCredits,     ///< arg: "off", "unread", "balance"
        Hiding,        ///< refused while hiding (the link would be tied to the node)
        Checking,      ///< proxies check the link
        Queued,        ///< arg: best rank
        Downloading,   ///< arg: proxies at work
        Paused,        ///< until: the first proxy's budget returns
        SpendCap,      ///< until: the next day
        TooLarge,      ///< arg: the cap in bytes; one proxy and nothing to compare with (§6.3)
        Disputed,      ///< two proxies sent other bytes; waits for a third
        Verifying,     ///< whole, an independent root is looked for
        Changed,       ///< the hoster replaced the file (§8); start over by hand
        Gone,          ///< the proxies' hoster says the file is gone
        BadLink,
        LedgerDown,    ///< no credit ledger node answers: nothing can be paid, goes on once one does
        Unreachable,   ///< the proxies went away; asked again at until
    };

    struct Config {
        std::uint64_t maxPrice = 3'000'000;       ///< µ per MiB
        std::uint64_t rootlessCap = 8ULL << 30;   ///< bytes; 0 = no cap
        std::uint64_t dayCap = 0;    ///< µ per local day; 0 = no cap
        bool samples = true;
        bool linkLookups = true;     ///< ed3kHosterFindOnEd3k: the links' and checksums' ALIAS records are searched
        int maxProxies = 3;
        bool operator==(const Config&) const = default;
    };
    /// The credits there are to spend.
    struct Wallet {
        bool configured = false;
        std::optional<std::uint64_t> balance;   ///< µ, as last read
        bool overdrawn = false;
        bool hiding = false;
        bool ledgerDown = false;   ///< no ledger node answers
    };
    /// What the GUI's details show of one proxy.
    struct ProxyInfo {
        QString node;
        QString site;
        std::uint64_t floor = 0;
        std::uint64_t price = 0;     ///< µ per MiB of the running turn; 0: none
        std::uint64_t paid = 0;      ///< µ for this file
        int pieces = 0;
        QString state;               ///< "connected", "checking", "queued", "turn", "waiting", "dropped", "idle"
        QString note;                ///< why dropped
        std::int64_t resumeAt = 0;   ///< unix s
        bool sampled = false;
        bool ownSampled = false;     ///< compared with the own account's fetch and agreed
        QString host;                ///< the mirror it fetches; empty: the file's own link
    };
    /// A link of the file besides its own.
    struct MirrorInfo {
        QString host;
        QString state;   ///< "used", "waiting" (compared first), "no" (nothing shows it), "left", "out"
        QString by;      ///< "root", "checksum", "kad"; empty: nothing
        QString note;
        int pieces = 0;
    };
    struct Info {
        Phase phase = Phase::Idle;
        std::uint64_t spent = 0;         ///< µ
        std::uint64_t spentToday = 0;    ///< µ, all files
        int samplesOpen = 0;
        int disputes = 0;
        int ownChecked = 0;              ///< pieces fetched with the own account to compare
        int ownInconclusive = 0;         ///< of them other, but too late to count (the hoster may have replaced the file)
        QString agreedChecksum;          ///< confidence only
        bool kadOnly = false;            ///< the file rests on links only Kad records pair
        std::vector<ProxyInfo> proxies;
        std::vector<MirrorInfo> mirrors;
    };

    /// @p stateFile: proxy-buy.json. The session one: events and engine of @p session.
    Ed3kProxyBuyer(std::unique_ptr<Ed3kProxyEngine> engine, QString stateFile, QObject* parent = nullptr);
    Ed3kProxyBuyer(Ed3kSession& session, const QString& configDir, QObject* parent = nullptr);
    ~Ed3kProxyBuyer() override;

    void setConfig(const Config& c);
    void setWallet(std::function<Wallet()> f) { m_wallet = std::move(f); }
    /// Called with each link id this buyer bids on (true) and lets go of (false): another bidder
    /// (Ed3kCredit) keeps off that root.
    void setBidGuard(std::function<void(const ffi::Root&, bool)> f) { m_bidGuard = std::move(f); }
    /// The host has the piece from elsewhere (peers under a verified root).
    void setElsewhere(std::function<bool(quint32 id, std::uint32_t piece)> f) { m_elsewhere = std::move(f); }

    /// Whether the links of buy @p id are looked up (its own choice); unset: Config::linkLookups.
    void setLinkLookups(std::function<bool(quint32 id)> f) { m_linkLookups = std::move(f); }

    /// Samples by the user's own account; null: none.
    void setOwn(Ed3kProxyOwn* own) { m_own = own; }
    /// Asks the host to Check the links of an item again (ownCheck() follows).
    void setRecheck(std::function<void(quint32 id)> f) { m_recheck = std::move(f); }
    /// Piece @p piece of @p id fetched from the hoster on @p day. @p proves: from the link, or a link the
    /// hosters' checksums show to be the same file; @p fromLink: from the link itself. @p url: the link
    /// fetched from, when one of the mirrors.
    void ownFetched(quint32 id, std::uint32_t piece, const Key& cv, std::uint32_t day, bool proves, bool fromLink, const QString& url = {});
    void ownFailed(quint32 id);
    /// §6.3 "Publishing the link": an own piece from the link, picked at random after the root was
    /// proven, agreed with it.
    [[nodiscard]] bool ownVouched(quint32 id) const;
    /// The mirrors an own fetch vouched for the same way.
    [[nodiscard]] QStringList ownVouchedMirrors(quint32 id) const;
    /// Other links of the item (after start()).
    void setMirrors(quint32 id, const QStringList& urls);
    /// The own resolver's Check of the item's link or a mirror.
    void ownCheck(quint32 id, const QString& url, std::uint64_t size, const QString& type, const QString& value);
    /// Checksums (type, value) that prove the file: of its own link, then of mirrors pieces came from.
    [[nodiscard]] QList<std::pair<QString, QString>> checksums(quint32 id) const;

    /// Downloads @p link for item @p id; goes on from @p saved (json()). @p size 0: unknown. @p claimed:
    /// an ALIAS root to prove first; its publishers.
    /// @p proofOnly: the file is done, only a proof of it is looked for; nothing is downloaded.
    bool start(quint32 id, const QString& link, std::uint64_t size, const QJsonObject& saved,
               const std::optional<ffi::Root>& claimed = {}, const std::vector<ffi::NodeId>& publishers = {}, bool proofOnly = false, std::uint32_t claimSites = 0);
    /// Closes the streams, keeps nothing; json() first.
    void stop(quint32 id);
    /// The node stops: every stream is gone.
    void stopAll();
    [[nodiscard]] bool active(quint32 id) const { return m_buys.contains(id); }
    [[nodiscard]] QJsonObject json(quint32 id) const;
    [[nodiscard]] Info info(quint32 id) const;
    /// The same of a saved one (not running).
    [[nodiscard]] static Info infoOf(const QJsonObject& saved);
    /// A player reads at @p offset: those pieces first.
    void focus(quint32 id, std::uint64_t offset);
    /// Being fetched from a proxy now: peers need not be asked for it.
    [[nodiscard]] bool fetching(quint32 id, std::uint32_t piece) const;
    /// Bytes on disk from proxies, and the pieces they are.
    [[nodiscard]] std::uint64_t bytesHere(quint32 id) const;
    [[nodiscard]] std::vector<std::uint32_t> piecesHere(quint32 id) const;
    /// End of the pieces held from @p offset on without a gap.
    [[nodiscard]] std::uint64_t heldFrom(quint32 id, std::uint64_t offset) const;
    /// @p saved without its pieces (the file is gone); dropped proxies stay dropped.
    [[nodiscard]] static QJsonObject withoutPieces(const QJsonObject& saved);
    /// The computed root of a whole file (proxyRoot of the commitments).
    [[nodiscard]] std::optional<ffi::Root> computedRoot(quint32 id) const;
    /// Whole: look for an independent root by ALIAS (verified() or unverified() follows).
    void verify(quint32 id);
    /// The host's own hoster checksum matched the whole file: independent, late receipts go out.
    void independent(quint32 id);
    /// The host's checksum did not match: a single proxy is dropped for good, several are kept as
    /// suspects (their commitments stay as evidence). True: the mirrors were not one file, it goes on with
    /// one link (§7.1).
    bool mismatch(quint32 id);

    /// Kad PROXY lookup of @p url's hoster, no download (links window: "via ed3k proxy");
    /// hostProxiesFound() follows. Nothing while one ran lately or the node is off. Its offers are
    /// kept kSearchEveryS: a download of that hoster soon after starts from them, no new search.
    void lookHost(const QString& url);
    /// Proxies a lookHost() found for @p url's hoster while fresh; nullopt: not looked up (yet).
    [[nodiscard]] std::optional<int> hostProxies(const QString& url) const;

    /// µ spent on proxies today.
    [[nodiscard]] std::uint64_t spentToday() const;
    [[nodiscard]] int lateReceipts() const { return int(m_late.size()); }
    [[nodiscard]] bool droppedForGood(const Node& n) const;

    /// An engine event; true: a proxy event of ours.
    void onEvent(const ffi::Event& event);
    /// Timers (retry, late receipts); tests call it with their clock.
    void tick();
    /// Unix seconds; tests replace it.
    void setClock(std::function<std::int64_t()> f) { m_clock = std::move(f); }
    /// 0..n-1; tests replace it.
    void setRandom(std::function<std::uint32_t(std::uint32_t)> f) { m_random = std::move(f); }

    /// The link as it may go to a proxy (§12): no user info, no fragment. Empty: not http(s).
    [[nodiscard]] static QString publicLink(const QString& link);

signals:
    /// Phase, rank or spending changed. @p until: unix s, 0: none.
    void phaseChanged(quint32 id, int phase, const QString& arg, qint64 until);
    /// The size is known (from the first proxy).
    void sized(quint32 id, quint64 size, const QString& name);
    /// Bytes checked against a commitment; @p rooted: under a verified root.
    void blockReady(quint32 id, quint64 offset, const QByteArray& data, bool rooted);
    /// The pieces' bytes are to be thrown away (proxy dropped, file changed).
    void piecesLost(quint32 id, const QList<quint32>& pieces);
    /// Something worth saving (a piece, a commitment).
    void progressed(quint32 id);
    /// Every piece is here.
    void whole(quint32 id);
    /// An independent root, verified against every piece held.
    void verified(quint32 id, const QByteArray& root);
    /// Nothing proved the file (verify()), or the claimed root of start() (its size stays a claim).
    void unverified(quint32 id);
    /// A lookHost() ended; @p host as the engine names it.
    void hostProxiesFound(const QString& host, int count);

private:
    struct Stream {
        quint32 id = 0;
        Node node{};
        std::uint32_t link = 0;
        bool slot = false;
        bool ready = false;              ///< CHECKING ended
        std::uint32_t rank = 0;
        bool ranked = false;
        std::int64_t lostAt = 0;         ///< its connection is lost since, the core tries to come back; 0: it is there
        std::uint64_t price = 0;         ///< µ per MiB of the turn
        std::vector<ffi::Range> queue;   ///< blocks of assigned pieces not asked yet
        std::set<std::uint64_t> out;     ///< block offsets outstanding
        std::map<std::uint32_t, std::uint64_t> left;   ///< piece → bytes to come
        std::set<std::uint32_t> writes;  ///< pieces whose bytes go to disk
    };
    /// A link of the file, by its number in the plan.
    struct Mirror {
        QString url;
        std::string host;
        ffi::Key32 id{};
        std::optional<std::uint64_t> lookup;
        std::int64_t searchAt = 0;       ///< next search
        std::optional<std::uint32_t> alias;   ///< its record, for the pairing
        std::int64_t aliasAt = 0;        ///< next one
        std::uint64_t holdMib = 0;       ///< wanted per proxy (setHold)
    };
    struct Buy {
        quint32 id = 0;
        std::vector<Mirror> links;       ///< as plan.links(); an empty url: not given this time
        Ed3kProxyPlan plan;
        std::map<From, Ed3kProxyPlan::Offer> offers;
        std::map<From, ffi::Source> sources;
        std::set<From> lost;             ///< went away, not seen since
        std::int64_t capUntil = 0;
        std::int64_t sampleWait = 0;
        std::uint32_t focus = 0;
        std::int64_t conflictAt = 0;     ///< mirrors disagree since then
        std::optional<std::uint32_t> changedLink;   ///< CHANGED: its pieces wait for a Check of the others
        std::int64_t changedUntil = 0;
        std::optional<std::uint32_t> changedClaim;  ///< CHANGED of a link its own Check told a checksum of: Checked again first (§6.3)
        std::int64_t changedClaimUntil = 0;
        Phase phase = Phase::Idle;
        QString arg;
        std::int64_t until = 0;
        bool ledgerDown = false;         ///< no new piece is asked
        std::set<std::uint64_t> sizesLeft;   ///< sizes given up for what a proxy's Check told
        bool stopped = false;            ///< Changed, Gone, TooLarge: by hand again
        bool wholeTold = false;
        bool proofOnly = false;
        std::optional<std::uint32_t> ownPiece;   ///< being fetched with the own account
        int ownFails = 0;
        std::int64_t ownRetryAt = 0;
        bool vouching = false;           ///< ownPiece was picked under the proven root (vouch())
        bool vouchOff = false;           ///< that piece did not fit: the link has another file now
        std::set<std::uint32_t> vouched; ///< links such a piece fitted for
        bool rootUntold = false;         ///< verified() waits for that piece, until verifyUntil
        std::vector<Key> heldCvs;        ///< of the claimed root, an own fetch decides on them (§6.4)
        // §6.3 / §6.4
        std::optional<std::uint32_t> alias;
        std::optional<ffi::Root> claimed;
        std::uint32_t claimSites = 0;    ///< publisher sites of its record
        std::uint32_t claimLink = 0;     ///< the link the record is of
        bool hashTried = false;          ///< a record of its checksum looked for
        std::optional<ffi::Root> hint;   ///< a claim its hashes were got of, confidence only (§6.3)
        std::vector<Key> hintCvs;
        std::vector<ffi::NodeId> publishers;
        std::optional<std::uint64_t> sourceLookup;
        std::optional<std::uint64_t> hashStream;
        std::vector<ffi::Source> hashSources;   ///< still to try
        std::int64_t verifyUntil = 0;    ///< 0: none running
        std::int64_t verifyAt = 0;       ///< next try while it downloads
        bool verifyFinal = false;        ///< verify(): tells unverified()
        std::optional<ffi::Root> root;   ///< proven
        std::vector<Key> cvs;            ///< of it
        std::map<Node, std::uint64_t> counted;   ///< bytes whose kib is signed or queued as a late receipt
    };
    struct Late {
        Node node{};
        QString ep4;
        QString ep6;
        Key linkId{};
        std::uint64_t bytes = 0;
        std::int64_t until = 0;
        std::int64_t nextTry = 0;        ///< not before: a proxy's bytes are spread over days (§6.2)
        std::optional<std::uint64_t> stream;
    };
    struct History {
        int pieces = 0;
        bool dropped = false;
        QString reason;
        QJsonArray evidence;
    };

    void setPhase(Buy& b, Phase p, const QString& arg = {}, std::int64_t until = 0);
    /// Streams up to what the wallet and config allow.
    void connectProxies(Buy& b);
    void searchProxies(Buy& b);
    /// @p proxies of link @p link as offers of @p b (dropped ones left out).
    void takeOffers(Buy& b, std::uint32_t link, const std::vector<ffi::ProxyOfferInfo>& proxies);
    void fill(std::uint64_t stream);
    void closeStreams(Buy& b);
    /// Streams lost for kLostS: asked anew now, not when the core's next try is due.
    void renewLost(Buy& b);
    void dropStream(std::uint64_t stream, bool close);
    void apply(Buy& b, const Ed3kProxyPlan::Outcome& o);
    void blame(Buy& b, const Node& n, const QString& reason);
    void checkWhole(Buy& b);
    void update(Buy& b);
    void onStatus(std::uint64_t stream, const ffi::event::ProxyStatus& s);
    /// §4, §8: the file has @p size, as a proxy's Check told, and nothing of it is here: on with it.
    /// False: another file than this download's.
    bool takeSize(Buy& b, const From& n, std::uint64_t stream, std::uint64_t size);
    void onBlock(std::uint64_t stream, const ffi::event::ProxyBlock& p);
    void onSigned(const ffi::event::CreditSigned& s);
    /// §6.3/§6.4: sources of the claimed root, then hashes of one at another site.
    void proveClaim(Buy& b);
    void nextHashSource(Buy& b);
    void proven(Buy& b, const std::vector<ffi::Key32>& cvs);
    void proofFailed(Buy& b);
    /// The hint becomes the claim again once an own piece fits it.
    void judgeHint(Buy& b);
    /// A record of the file's checksum names a root too (hoster.md §4.1).
    bool searchByHash(Buy& b);
    /// §7.1: Kad records of the links, the compare sample, what links disagree on.
    /// The hoster replaced the file of @p link (§8): the link leaves, or the download stops.
    void linkChanged(quint32 id, std::uint32_t link);
    void tendMirrors(Buy& b);
    [[nodiscard]] std::function<std::uint32_t(std::uint32_t)> random() const;
    /// The links are @p b's own ones; nullopt: no such one.
    [[nodiscard]] std::optional<std::uint32_t> linkAt(const Buy& b, const QString& url) const;
    [[nodiscard]] bool searching(const Buy& b) const;
    /// The own account fetches what planSamples() gave it; plans first.
    void sample(Buy& b);
    void fetchOwn(Buy& b);
    /// §6.3 "Publishing the link": a random piece with the own account, under the proven root.
    /// True: one runs.
    bool vouch(Buy& b);
    /// verified() goes out.
    void tellRoot(Buy& b);
    void cancelOwn(Buy& b);
    [[nodiscard]] bool ownCan(const Buy& b) const;
    void queueLate(Buy& b);
    void sendLate();
    /// §6.3: over the cap with nothing to compare with: no piece is asked.
    [[nodiscard]] bool capped(const Buy& b) const;
    /// The ledger is down: what is paid for or under way still comes, nothing new is downloaded.
    void pauseForLedger(Buy& b);
    /// A not resumable proxy at work: ending its turn would throw the file away (§8); it goes on
    /// as far as the hold made before covers.
    [[nodiscard]] bool unbroken(const Buy& b) const;
    /// Capped, but @p node may send one piece for the own account to compare.
    [[nodiscard]] bool probe(const Buy& b, const From& from) const;
    [[nodiscard]] bool sole(const Buy& b) const;
    [[nodiscard]] std::uint64_t inFlightCost(const Buy& b) const;
    [[nodiscard]] std::uint64_t pendingCost() const;
    [[nodiscard]] int affordable() const;
    /// The hold per proxy: what it may still send of the file within 6 h, 20 to 256 MiB, as far as
    /// 90 % of the balance go for every proxy of every download.
    void setHold(Buy& b);
    /// Queues @p bytes of @p node as late receipts: at most 10 GiB a day, within kKeepS.
    void queueLate(const Buy& b, const Ed3kProxyPlan::Proxy& p, std::uint64_t bytes);
    [[nodiscard]] std::set<From> connected(const Buy& b) const;
    [[nodiscard]] Buy* buy(quint32 id);
    [[nodiscard]] const Buy* buy(quint32 id) const;
    [[nodiscard]] std::int64_t now() const;
    [[nodiscard]] std::int64_t nextDay() const;
    bool load(int tries);   ///< false: the file is there but locked
    void save();

    std::unique_ptr<Ed3kProxyEngine> m_engine;
    QString m_stateFile;
    Config m_config;
    std::function<Wallet()> m_wallet;
    Ed3kProxyOwn* m_own = nullptr;
    std::function<void(const ffi::Root&, bool)> m_bidGuard;
    std::function<bool(quint32, std::uint32_t)> m_elsewhere;
    std::function<bool(quint32)> m_linkLookups;
    [[nodiscard]] bool looksUp(const Buy& b) const { return m_linkLookups ? m_linkLookups(b.id) : m_config.linkLookups; }
    std::function<void(quint32)> m_recheck;
    std::function<std::int64_t()> m_clock;
    std::function<std::uint32_t(std::uint32_t)> m_random;
    std::map<quint32, std::unique_ptr<Buy>> m_buys;
    std::map<std::uint64_t, Stream> m_streams;
    std::vector<Late> m_late;
    std::map<Node, History> m_history;
    /// Kad answers per host, lookHost()'s and downloads': a download soon after takes them (no new search)
    struct HostFound {
        std::vector<ffi::ProxyOfferInfo> offers;
        std::int64_t at = 0;   ///< unix s
        bool running = false;  ///< a lookHost() lookup waits
    };
    std::map<std::uint64_t, std::string> m_hostLookups;   ///< lookHost(): lookup → host
    std::map<std::string, HostFound> m_hostFound;
    QString m_day;                  ///< local day of m_spent
    std::uint64_t m_spent = 0;      ///< µ today
    /// (node, receipt day) → cumulative µ signed
    std::map<std::pair<Node, std::uint32_t>, std::uint64_t> m_signed;
    bool m_dirty = false;
    bool m_locked = false;   ///< the state file could not be read yet
    QTimer m_timer;
};

} // namespace eMule::ed3k
