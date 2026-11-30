#pragma once

/// @file HttpCacheManager.h
/// @brief The brain of HTTP Cache — decides what to publish, to whom, and when.
///
/// PeerCache's successor. The idea it keeps: when several peers all want the same
/// bytes, spend the upstream once and let them fetch it over HTTP. The parts it
/// drops: ISP-specific cache discovery, plaintext on the wire, and one round trip
/// per 180 KB block.
///
/// Uploader flow, once every kTickIntervalMs:
///
///   1. group the upload queue by (file, part), keeping only HTTP-Cache-capable
///      peers that are missing that part;
///   2. seed the grouping from a part somebody is actively requesting, so nothing
///      speculative is ever published;
///   3. if the group is at least minClients and we hold a full part, encrypt it
///      under a fresh random key and POST it to the next cache server in the
///      rotation — chunks are spread over every configured server that is
///      currently healthy, and a sick one simply loses its turn;
///   4. only once that succeeds, hand every capable peer the URL and the key —
///      and release the ed2k slot of any peer that held one, so the freed
///      upstream goes to somebody the cache cannot help.
///
/// Downloader flow: validate the offer hard, fetch it with an HttpCacheClient,
/// let the ordinary MD4 part hash decide whether the bytes were good, and report
/// the outcome back so the uploader learns something.

#include "httpcache/HttpCacheOffer.h"
#include "httpcache/HttpCachePublisher.h"
#include "httpcache/HttpCacheReach.h"
#include "net/Address.h"
#include "prefs/Preferences.h"
#include "stats/NetworkCounters.h"
#include "utils/Types.h"

#include <QHash>
#include <QSet>
#include <QObject>
#include <QString>

#include <array>
#include <functional>
#include <vector>

class QTimer;

namespace eMule {

class HostResolver;
class HttpCacheClient;
class KnownFile;
class PartFile;
class UpDownClient;

class HttpCacheManager : public QObject {
    Q_OBJECT

public:
    /// How often the upload queue is scanned. Long enough that the scan is free,
    /// short enough that a chunk is offered while the peers still want it.
    static constexpr int kTickIntervalMs = 5000;

    /// Consecutive failed fetches after which an entry stops being offered. It is
    /// not deleted from the server: a failure says as much about the downloader
    /// or the network as about the blob, and other peers may be using it happily.
    static constexpr uint32 kMaxEntryFailures = 3;

    /// Invalid links (no data to judge) a peer may send before it is banned.
    static constexpr int kMaxBadLinks = 3;

    /// How long a finished fetch stays attributable, and how many at once. The MD4
    /// verdict arrives whenever the part file next flushes its buffer, which is a
    /// matter of seconds on a live download but unbounded on a stalled one.
    static constexpr qint64 kFetchLedgerSeconds = 3600;
    static constexpr int kFetchLedgerMax = 256;

    /// How long one part sits out after a publish failure that was about that
    /// part rather than about the server — an unreadable block, a body the
    /// server said was short. Long enough that a stuck part is not re-encrypted
    /// and re-POSTed every tick.
    static constexpr qint64 kChunkCooldownSeconds = 600;

    /// Escalating pause after a server-side publish failure, indexed by that
    /// server's own run of consecutive failures. Without this a server answering
    /// 500 collects a fresh 9.28 MB POST every kTickIntervalMs, for as long as it
    /// stays broken.
    static constexpr qint64 kServerBackoffSeconds[] = {60, 300, 900, 1800};

    /// Pause after a refusal that a retry cannot fix on its own: a rejected API
    /// key, a chunk size this server will never accept, an exhausted quota. The
    /// operator has to change something, so the retry is a slow re-probe rather
    /// than a backoff.
    static constexpr qint64 kServerRefusalBackoffSeconds = 1800;

    /// What a failed publish costs: how long to wait, and whether the wait
    /// applies to the whole server or only to the part that just failed.
    struct PublishBackoff {
        bool serverWide = false;
        qint64 seconds = 0;
    };

    /// The retry policy, as a pure function of the failure and the run of
    /// server-side failures before it (0 for the first).
    ///
    /// Public and static so the table above can be pinned by a test without
    /// standing up an upload queue, a listen socket and a set of peers.
    [[nodiscard]] static PublishBackoff backoffFor(const HttpCachePublishResult& result,
                                                   int priorServerFailures);

    /// How one configured cache server is currently behaving.
    ///
    /// Runtime state, never persisted: an outage is a passing thing, and a
    /// restart should try every server again rather than inherit yesterday's
    /// verdict.
    struct ServerHealth {
        qint64 backoffUntil = 0;
        int failures = 0;       ///< run of server-wide failures, indexes kServerBackoffSeconds
        QString fingerprint;    ///< baseUrl + '\n' + apiKey the backoff was taken against
    };

    /// Index into @p servers of the one to publish the next chunk to, or -1 when
    /// none can be used.
    ///
    /// Walks the list from `cursor % size`, skipping entries that are disabled,
    /// missing a base URL or a credential, or inside their own backoff. The walk
    /// is the round-robin and the skip is the failover — deliberately the same
    /// mechanism, so a server dropping out costs nothing but its turn.
    ///
    /// @p eligible, when set, is one more reason to skip a server: process() uses
    /// it to pass over a server on a local address that nobody waiting for this
    /// chunk could reach.
    ///
    /// Public and static for the same reason backoffFor() is: the policy can then
    /// be pinned by a test with no upload queue, no sockets and no peers.
    using ServerFilter = std::function<bool(const HttpCacheServerConfig&)>;
    [[nodiscard]] static int chooseServer(const QList<HttpCacheServerConfig>& servers,
                                          const QHash<QString, ServerHealth>& health,
                                          quint64 cursor, qint64 now,
                                          const ServerFilter& eligible = {});

    /// Could a chunk go to this server right now? Configured, switched on, and
    /// either never failed or past the pause its last failure earned.
    [[nodiscard]] static bool serverIsUsable(const HttpCacheServerConfig& server,
                                             const QHash<QString, ServerHealth>& health,
                                             qint64 now);

    /// Identifies the server a backoff was taken against. Changing a server's key
    /// is the operator answering the "check your configuration" warning, so it
    /// must not have to be waited out.
    [[nodiscard]] static QString serverFingerprint(const HttpCacheServerConfig& server);

    explicit HttpCacheManager(QObject* parent = nullptr);
    ~HttpCacheManager() override;

    void start();
    void stop();

    /// One OP_HTTPCACHE packet, routed here by UpDownClient.
    void handlePacket(UpDownClient* sender, const uint8* data, uint32 size);

    /// A part we filled from a cache chunk has failed its MD4 check.
    ///
    /// Called by PartFile long after the fetch ended (see the ledger note on
    /// m_fetchedFrom), and silently ignored for a part we did not fetch that way.
    /// The ban is PartFile's business; this only tells the uploader, so its own
    /// three-strike counter retires the chunk rather than handing it to the next
    /// downloader.
    void reportPartCorrupt(const std::array<uint8, 16>& fileHash, uint32 partIndex);

    /// A part we filled from a cache chunk has passed its MD4 check.
    ///
    /// Promotes the chunk to a relay entry, so the peers on our own upload queue that
    /// still need that part can be handed the same URL and key for free. Only called
    /// once MD4 genuinely matched — relaying means vouching for the bytes.
    ///
    /// Idempotent, and it has to be: PartFile re-verifies a part whenever it is rewritten
    /// or a late hashset arrives, so this can arrive more than once for the same part.
    void reportPartVerified(const std::array<uint8, 16>& fileHash, uint32 partIndex);

    /// Is this chunk now being passed on to other peers, and was it a borrowed one?
    /// The entry map is otherwise invisible, and "not promoted" and "promoted but not
    /// as a relay" are different bugs.
    [[nodiscard]] bool hasRelayEntryForTest(const std::array<uint8, 16>& fileHash,
                                            uint32 partIndex) const;

    /// Has this peer already been told about that chunk? Used to prove a relayed chunk
    /// is never offered back to whoever handed it over.
    [[nodiscard]] bool wasOfferedToForTest(const std::array<uint8, 16>& fileHash,
                                           uint32 partIndex,
                                           const std::array<uint8, 16>& peerHash) const;

    /// Is this part still attributable to the peer that offered it? The ledger is
    /// otherwise invisible, and "the late report went nowhere" and "the ledger was
    /// never filled" look identical from outside.
    [[nodiscard]] bool hasFetchAttributionForTest(const std::array<uint8, 16>& fileHash,
                                                  uint32 partIndex) const;

    // -- Session counters (Statistics mirrors these into its cumulative totals) --

    /// Everything this session did, in one block. The banked half is
    /// `Preferences::cumHttpCache()`; the two are summed by `combineCounters`.
    [[nodiscard]] const HttpCacheCounters& sessionCounters() const { return m_session; }

    /// Ciphertext bytes we pushed to the cache server.
    [[nodiscard]] uint64 sessionBytesPublished() const { return m_session.bytesPublished; }
    /// Plaintext bytes we pulled back out of it.
    [[nodiscard]] uint64 sessionBytesFetched() const { return m_session.bytesFetched; }
    /// Upstream we did not have to spend: every extra peer served from one upload.
    [[nodiscard]] uint64 sessionBytesSaved() const { return m_session.bytesSaved; }
    /// Distinct parts published.
    [[nodiscard]] uint32 sessionChunksPublished() const
    {
        return static_cast<uint32>(m_session.chunksPublished);
    }
    /// Offers accepted and successfully fetched.
    [[nodiscard]] uint32 sessionChunksFetched() const
    {
        return static_cast<uint32>(m_session.chunksFetched);
    }

    /// Take chunk descriptors that arrived on a Kad source result and fetch any we
    /// still need.
    ///
    /// Gated on httpCache.fetchFromKad, which is on by default. Unlike an ed2k offer
    /// there is no peer
    /// behind these: the URL was chosen by a stranger, and nothing can be blamed if the
    /// bytes turn out wrong. See the note in the implementation.
    void addKadChunks(const std::vector<HttpCacheOffer>& chunks);

    /// Chunks to advertise on this file's Kad source record, newest expiry last,
    /// at most KADHC_MAX_CHUNKS.
    ///
    /// Only chunks we published ourselves: a relayed entry is a borrowed URL on
    /// somebody else's TTL, and a Kad record outlives the chunk, so advertising one
    /// would seed the DHT with dead ends.
    [[nodiscard]] std::vector<HttpCacheOffer>
    kadChunksForFile(const std::array<uint8, 16>& fileHash) const;

    /// Live counts, for the log and the statistics tree.
    [[nodiscard]] int activePublishCount() const { return m_activePublishes; }
    [[nodiscard]] int activeFetchCount() const;
    [[nodiscard]] int liveEntryCount() const { return static_cast<int>(m_entries.size()); }

    /// Would fetching this URL send us somewhere we should not go?
    ///
    /// The gate on every peer- and Kad-supplied URL, so it is public and static to be
    /// testable on its own: a literal host of either family is screened against
    /// isGoodIP() and the IP filter before a connection is spent on it, and a name is
    /// left to URLClient, which vets it once resolved.
    ///
    /// @param sender  who pointed us there; null for a Kad record. A local host is
    ///                only accepted in LAN mode from a local sender (HttpCacheReach.h).
    [[nodiscard]] static bool urlIsAcceptable(const QString& url, const Address& sender);

signals:
    void statsChanged();

private slots:
    void process();

private:
    // Private helpers after the public interface, per the house style.

    /// A chunk we may hand out — either one we published ourselves, or one we fetched
    /// from another peer and verified (relayed == true).
    struct Entry {
        HttpCacheOffer offer;
        QString chunkId;
        /// Which configured server holds the blob. A DELETE is owner-only, so it
        /// needs that server's key — and when the entry is retired, this is what
        /// separates "the server went sick" from "the blob is bad".
        QString serverBaseUrl;
        uint32 failures = 0;
        uint32 offersSent = 0;
        bool offerable = true;
        /// We fetched this chunk rather than publishing it, so we do not own the blob:
        /// chunkId is empty, DELETE is never ours to send, and it lapses on somebody
        /// else's TTL. Also what keeps borrowed chunks out of the Kad record.
        bool relayed = false;
        /// Userhashes already told about this chunk. offerToQueue() runs every
        /// tick for the entry's whole lifetime, so without this a long-lived
        /// chunk would re-offer itself to the same peers forever.
        QSet<QByteArray> offeredTo;
    };

    /// One (file, part) the queue says is worth publishing.
    struct Candidate {
        KnownFile* file = nullptr;
        uint32 partIndex = 0;
        std::vector<UpDownClient*> peers;
    };

    // -- Uploader ------------------------------------------------------------

    [[nodiscard]] bool uploadEnabled() const;

    /// May we relay a chunk somebody else published? Needs no base url and no API key —
    /// a relayed offer costs one packet and no cache account at all.
    [[nodiscard]] bool relayEnabled() const;

    /// May we offer *anything* — ours or borrowed? Gates the re-offer loop, which is
    /// otherwise stranded behind uploadEnabled()'s credential check.
    [[nodiscard]] bool offersEnabled() const;
    [[nodiscard]] std::vector<Candidate> findCandidates() const;
    void publish(const Candidate& candidate, const HttpCacheServerConfig& server);
    void onPublishFinished(const QString& key, const QString& serverBaseUrl,
                           const HttpCachePublishResult& result, const HttpCacheOffer& offer);

    /// Turn a failed publish into a cooldown, so the next tick does not simply
    /// repeat it. Scoped to the chunk or to the one server depending on what the
    /// failure actually says — a server-wide pause never stops the others.
    void notePublishFailure(const QString& key, const QString& serverBaseUrl,
                            const HttpCachePublishResult& result);

    /// Is @p baseUrl inside its own backoff right now? Also used to tell a retired
    /// entry whose server went sick from one whose blob is suspect.
    [[nodiscard]] bool serverIsCoolingDown(const QString& baseUrl) const;
    void offerToQueue(Entry& entry);

    /// Who can reach the host of @p url. A name is looked up in the background:
    /// Unknown until the answer is in, which the next tick simply picks up.
    [[nodiscard]] CacheReach reachOfUrl(const QString& url) const;
    void noteHostReach(const QString& host, CacheReach reach, qint64 now) const;

    /// Peers of @p candidate that could fetch from a host of this reach.
    [[nodiscard]] static size_t reachablePeerCount(const Candidate& candidate, CacheReach reach,
                                                   bool lanMode);
    [[nodiscard]] bool sendOffer(UpDownClient* peer, Entry& entry);
    void handleReport(UpDownClient* sender, const HttpCacheReport& report);

    /// Ask for this file's Kad source record to be republished at the next
    /// opportunity, because the chunks it advertises have changed.
    void nudgeKadRepublish(const std::array<uint8, 16>& fileHash) const;

    /// Fire a Kad file lookup for downloads with missing parts, so chunk records are
    /// found for a file that already has plenty of ed2k sources.
    void lookupKadChunks();

    /// Bytes per second the publisher may use, from prefs or the upload limit.
    [[nodiscard]] uint64 publishRateBytesPerSecond() const;

    // -- Downloader ----------------------------------------------------------

    [[nodiscard]] bool downloadEnabled() const;
    void handleOffer(UpDownClient* sender, const HttpCacheOffer& offer);
    void handleCancel(UpDownClient* sender, const HttpCacheReport& report);
    void onFetchFinished(HttpCacheClient* client, HttpCacheResult result, uint64 bytesFetched);
    void reply(UpDownClient* peer, const HttpCacheReport& report, bool declined);

    // -- Shared --------------------------------------------------------------

    [[nodiscard]] static QString entryKey(const std::array<uint8, 16>& hash, uint32 part);
    void expireEntries();
    void rollDailyBudget();

    QTimer* m_timer = nullptr;

    /// Reach per URL host, literals included so each is logged once. Names are
    /// re-resolved after kHostReachTtlSeconds; a failed lookup is retried sooner.
    struct HostReach {
        CacheReach reach = CacheReach::Unknown;
        qint64 checkedAt = 0;
        bool pending = false;
    };
    static constexpr qint64 kHostReachTtlSeconds = 600;
    static constexpr qint64 kHostReachRetrySeconds = 60;
    mutable QHash<QString, HostReach> m_hostReach;
    HostResolver* m_reachResolver = nullptr;

    /// Published chunks, keyed by fileHash+part.
    QHash<QString, Entry> m_entries;

    /// In-flight fetches, keyed the same way, so two peers offering the same part
    /// cannot start two downloads of it.
    QHash<QString, HttpCacheClient*> m_fetches;

    /// Who gave us a part, kept past the end of the fetch.
    ///
    /// A fetch reports Ok the moment the ciphertext digest matches, which is well
    /// before PartFile buffers the plaintext and runs MD4 over the finished part.
    /// By then the HttpCacheClient is deleted and its m_fetches entry erased, so
    /// the late verdict has nothing left to address. Bounded and swept by age —
    /// a part file that stalls must not let this grow without limit.
    struct FetchedFrom {
        std::array<uint8, 16> peerHash{};
        qint64 at = 0;
        /// Discovered through Kad, so peerHash is meaningless: there is no peer to
        /// report an outcome to and none to hold responsible.
        bool fromKad = false;
        /// Kept so the chunk can be re-offered once MD4 confirms the part. The fetch
        /// is long over by then and its HttpCacheClient — which owned the only other
        /// copy of the url, key and digest — has been deleted.
        HttpCacheOffer offer;
    };
    QHash<QString, FetchedFrom> m_fetchedFrom;

    /// Fetch keys that came from a Kad record rather than from a peer's offer. Needed
    /// before the ledger entry exists, because a *failed* fetch never creates one.
    QSet<QString> m_kadFetches;

    /// @p peerHash gave a link that cannot be, or leads to something else.
    void noteBadLink(const std::array<uint8, 16>& peerHash, const Address& address, const QString& why);
    QHash<QByteArray, int> m_badLinks;   ///< userhash -> invalid links so far

    /// Last Kad chunk lookup per file, keyed by file-hash hex. Lookups are real DHT
    /// traffic, so they are spaced far wider than the tick.
    QHash<QString, qint64> m_kadLookupAt;
    static constexpr qint64 kKadLookupIntervalSeconds = 900;

    /// Chunk URLs a Kad-discovered fetch failed on, so the next lookup does not walk
    /// straight back into them. Bounded — this is a hint, not an audit trail.
    QSet<QString> m_kadBadUrls;
    static constexpr int kKadBadUrlMax = 256;

    int m_activePublishes = 0;

    /// Publishes in progress, keyed by entry key, so the scan does not queue the
    /// same part twice while its POST is still running.
    QHash<QString, bool> m_publishing;

    /// Entry key -> unix time before which that part must not be published again.
    QHash<QString, qint64> m_publishCooldown;

    /// Per-server behaviour, keyed by normalised base URL. A server inside its
    /// backoff is skipped by chooseServer() and the rotation carries on without
    /// it; offering chunks already sitting on it continues regardless, because a
    /// broken POST endpoint says nothing about the blobs it is already serving.
    QHash<QString, ServerHealth> m_serverHealth;

    /// Where the next rotation starts. Advanced on every publish we begin, so
    /// consecutive chunks land on different servers rather than piling onto
    /// whichever one happens to be first in the list.
    quint64 m_publishCursor = 0;

    uint64 m_publishedToday = 0;
    qint64 m_budgetDay = 0;    ///< days since epoch the counter belongs to

    HttpCacheCounters m_session;
};

} // namespace eMule
