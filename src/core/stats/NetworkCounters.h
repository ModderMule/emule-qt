#pragma once

/// @file NetworkCounters.h
/// @brief Statistics counter blocks: Usenet, indexers, HTTP Cache, Kademlia, eD2K NAT-T, eD2K transports, BitTorrent, hoster, ed3k.
///
/// Core owns the storage and the modules do the counting: Statistics holds the
/// session half, Preferences the banked cumulative half, and the usenet/indexer
/// modules bump the session half on the daemon thread. So reset, backup, restore
/// and the periodic flush need nothing module-specific. (HttpCacheManager is
/// core itself and keeps its session half; only the banked half comes here.)
///
/// Each block is all uint64 with a single field walk. Persistence, the
/// base + session sum and the IPC keys all go through that walk, so a field
/// cannot be counted but forgotten by one of them. The field names are the
/// YAML and CBOR keys: renaming one orphans stored totals.

#include "utils/Types.h"

#include <QCborMap>
#include <QLatin1StringView>

#include <algorithm>
#include <cstddef>

namespace eMule {

/// How a field folds the session into the banked base.
enum class CounterAgg : uint8 {
    Sum,  ///< base + session
    Max,  ///< high-water mark: a peak, not an amount
};

/// Usenet engine counters. Rates are bytes/s, times milliseconds.
struct UsenetCounters {
    // Traffic
    uint64 wireBytes = 0;          ///< NNTP bytes as read: incl. 430s, probes, handshakes
    uint64 decodedBytes = 0;       ///< yEnc payload written to disk
    uint64 previewBytes = 0;       ///< search Details › Images/NFO; also in wireBytes
    uint64 downloadTimeMs = 0;     ///< time the engine was actually receiving
    uint64 maxDownRate = 0;        ///< Max
    uint64 peakConnections = 0;    ///< Max, open NNTP connections

    // Articles
    uint64 articlesDownloaded = 0;
    uint64 articlesNotFound = 0;   ///< one account answered 430; asked elsewhere
    uint64 articlesMissing = 0;    ///< given up on: no configured server supplied it
    uint64 articlesCorrupt = 0;    ///< yEnc CRC or size mismatch
    uint64 connectionErrors = 0;   ///< provider-side transport faults, not our own shutdown

    // Downloads
    uint64 itemsCompleted = 0;
    uint64 completedBytes = 0;
    uint64 itemsFailed = 0;

    // Post-processing
    uint64 par2Verified = 0;
    uint64 par2Repaired = 0;
    uint64 par2RepairFailed = 0;
    uint64 par2BlocksRepaired = 0;
    uint64 recoveryVolumes = 0;    ///< PAR2 recovery volumes requested after a short verify
    uint64 recoveryBytes = 0;
    uint64 unpackOk = 0;
    uint64 unpackFailed = 0;
    uint64 unpackPassword = 0;
    uint64 directUnpacks = 0;      ///< archive sets extracted while still downloading
    uint64 verifyMs = 0;
    uint64 repairMs = 0;
    uint64 unpackMs = 0;

    // Health checks
    uint64 healthChecks = 0;
    uint64 healthPassed = 0;
    uint64 healthPaused = 0;       ///< found short, added paused
    uint64 healthInconclusive = 0;
    uint64 statProbes = 0;

    // Intake
    uint64 nzbFromFile = 0;        ///< file dialog, drop, command line
    uint64 nzbFromUrl = 0;
    uint64 nzbFromWatch = 0;
    uint64 nzbFromFeed = 0;
    uint64 nzbFromIndexer = 0;
    uint64 nzbDuplicate = 0;
    uint64 nzbAlreadyDownloaded = 0;
    uint64 nzbInvalid = 0;

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = UsenetCounters;
        f("wireBytes", &C::wireBytes, CounterAgg::Sum);
        f("decodedBytes", &C::decodedBytes, CounterAgg::Sum);
        f("previewBytes", &C::previewBytes, CounterAgg::Sum);
        f("downloadTimeMs", &C::downloadTimeMs, CounterAgg::Sum);
        f("maxDownRate", &C::maxDownRate, CounterAgg::Max);
        f("peakConnections", &C::peakConnections, CounterAgg::Max);

        f("articlesDownloaded", &C::articlesDownloaded, CounterAgg::Sum);
        f("articlesNotFound", &C::articlesNotFound, CounterAgg::Sum);
        f("articlesMissing", &C::articlesMissing, CounterAgg::Sum);
        f("articlesCorrupt", &C::articlesCorrupt, CounterAgg::Sum);
        f("connectionErrors", &C::connectionErrors, CounterAgg::Sum);

        f("itemsCompleted", &C::itemsCompleted, CounterAgg::Sum);
        f("completedBytes", &C::completedBytes, CounterAgg::Sum);
        f("itemsFailed", &C::itemsFailed, CounterAgg::Sum);

        f("par2Verified", &C::par2Verified, CounterAgg::Sum);
        f("par2Repaired", &C::par2Repaired, CounterAgg::Sum);
        f("par2RepairFailed", &C::par2RepairFailed, CounterAgg::Sum);
        f("par2BlocksRepaired", &C::par2BlocksRepaired, CounterAgg::Sum);
        f("recoveryVolumes", &C::recoveryVolumes, CounterAgg::Sum);
        f("recoveryBytes", &C::recoveryBytes, CounterAgg::Sum);
        f("unpackOk", &C::unpackOk, CounterAgg::Sum);
        f("unpackFailed", &C::unpackFailed, CounterAgg::Sum);
        f("unpackPassword", &C::unpackPassword, CounterAgg::Sum);
        f("directUnpacks", &C::directUnpacks, CounterAgg::Sum);
        f("verifyMs", &C::verifyMs, CounterAgg::Sum);
        f("repairMs", &C::repairMs, CounterAgg::Sum);
        f("unpackMs", &C::unpackMs, CounterAgg::Sum);

        f("healthChecks", &C::healthChecks, CounterAgg::Sum);
        f("healthPassed", &C::healthPassed, CounterAgg::Sum);
        f("healthPaused", &C::healthPaused, CounterAgg::Sum);
        f("healthInconclusive", &C::healthInconclusive, CounterAgg::Sum);
        f("statProbes", &C::statProbes, CounterAgg::Sum);

        f("nzbFromFile", &C::nzbFromFile, CounterAgg::Sum);
        f("nzbFromUrl", &C::nzbFromUrl, CounterAgg::Sum);
        f("nzbFromWatch", &C::nzbFromWatch, CounterAgg::Sum);
        f("nzbFromFeed", &C::nzbFromFeed, CounterAgg::Sum);
        f("nzbFromIndexer", &C::nzbFromIndexer, CounterAgg::Sum);
        f("nzbDuplicate", &C::nzbDuplicate, CounterAgg::Sum);
        f("nzbAlreadyDownloaded", &C::nzbAlreadyDownloaded, CounterAgg::Sum);
        f("nzbInvalid", &C::nzbInvalid, CounterAgg::Sum);
    }

    bool operator==(const UsenetCounters&) const = default;
};

/// Load we put on newznab indexers — what their API limits cap. An NZB that a
/// feed added is counted once, as UsenetCounters::nzbFromFeed.
struct IndexerCounters {
    uint64 searches = 0;
    uint64 apiRequests = 0;
    uint64 apiErrors = 0;
    uint64 nzbFetches = 0;
    uint64 nzbFetchErrors = 0;
    uint64 feedPolls = 0;
    uint64 feedMatches = 0;

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = IndexerCounters;
        f("searches", &C::searches, CounterAgg::Sum);
        f("apiRequests", &C::apiRequests, CounterAgg::Sum);
        f("apiErrors", &C::apiErrors, CounterAgg::Sum);
        f("nzbFetches", &C::nzbFetches, CounterAgg::Sum);
        f("nzbFetchErrors", &C::nzbFetchErrors, CounterAgg::Sum);
        f("feedPolls", &C::feedPolls, CounterAgg::Sum);
        f("feedMatches", &C::feedMatches, CounterAgg::Sum);
    }

    bool operator==(const IndexerCounters&) const = default;
};

/// HTTP Cache, both directions. Publishing costs upstream once and serves it
/// many times; fetching takes a part off an HTTP server instead of a peer's
/// upload slot. The fetched bytes are eD2K file data, so they are also in the
/// Transfer branch's "Downloaded Data" — this block is the breakdown.
struct HttpCacheCounters {
    // Uploads
    uint64 bytesPublished = 0;     ///< ciphertext pushed to cache servers
    uint64 chunksPublished = 0;
    uint64 bytesSaved = 0;         ///< upstream never spent: extra peers off one upload

    // Downloads
    uint64 bytesFetched = 0;       ///< plaintext of fetches that verified
    uint64 chunksFetched = 0;
    uint64 fetchesFailed = 0;      ///< transport, size or digest failure
    uint64 partsCorrupt = 0;       ///< fetched, then the part failed its MD4 here
    uint64 resumes = 0;            ///< reconnects that picked a fetch up mid-part
    uint64 offersReceived = 0;     ///< chunk offers from peers
    uint64 offersDeclined = 0;     ///< …we said no to: disabled, busy, not wanted, bad
    uint64 kadChunks = 0;          ///< fetches started from a chunk record in Kad

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = HttpCacheCounters;
        f("bytesPublished", &C::bytesPublished, CounterAgg::Sum);
        f("chunksPublished", &C::chunksPublished, CounterAgg::Sum);
        f("bytesSaved", &C::bytesSaved, CounterAgg::Sum);

        f("bytesFetched", &C::bytesFetched, CounterAgg::Sum);
        f("chunksFetched", &C::chunksFetched, CounterAgg::Sum);
        f("fetchesFailed", &C::fetchesFailed, CounterAgg::Sum);
        f("partsCorrupt", &C::partsCorrupt, CounterAgg::Sum);
        f("resumes", &C::resumes, CounterAgg::Sum);
        f("offersReceived", &C::offersReceived, CounterAgg::Sum);
        f("offersDeclined", &C::offersDeclined, CounterAgg::Sum);
        f("kadChunks", &C::kadChunks, CounterAgg::Sum);
    }

    bool operator==(const HttpCacheCounters&) const = default;
};

/// Kademlia activity. Distinct-node counts are not here: they are sketches,
/// kept by kad::KadNodeCensus. Kad stops and restarts within one session and
/// takes its own prefs with it, so the session half lives in Statistics.
struct KadCounters {
    // Routing table
    uint64 contactsAdded = 0;      ///< learned on the wire; nodes.dat loads don't count
    uint64 contactsVerified = 0;   ///< passed the IP verification round trip
    uint64 contactsExpired = 0;    ///< dead (type 4) and dropped
    uint64 contactsReplaced = 0;   ///< pushed out of a full bin by a better one
    uint64 contactsBanned = 0;     ///< dropped by SafeKad
    uint64 peakContacts = 0;       ///< Max

    // Traffic
    uint64 hellosSent = 0;
    uint64 hellosReceived = 0;     ///< HELLO_RES
    uint64 lookupResponses = 0;    ///< KADEMLIA2_RES
    uint64 bootstraps = 0;         ///< BOOTSTRAP_RES

    // Searches started
    uint64 searchesNode = 0;       ///< routing lookups, incl. self-lookup and firewall checks
    uint64 searchesKeyword = 0;
    uint64 searchesSource = 0;
    uint64 searchesNotes = 0;
    uint64 publishes = 0;          ///< store keyword / file / notes

    // Our requests vs the receivers' MFC flood limits (kad::OutboundGuard), per destination IP
    uint64 peakReqPerIP = 0;            ///< Max, KADEMLIA2_REQ to one IP in 60 s (MFC: 10)
    uint64 peakPublishSourcePerIP = 0;  ///< Max, PUBLISH_SOURCE_REQ (MFC: 3)
    uint64 peakPublishKeyPerIP = 0;     ///< Max, PUBLISH_KEY_REQ packets (MFC: 4)
    uint64 requestsHeld = 0;            ///< lookup contacts held back, each once per search
    uint64 storesHeld = 0;              ///< action/publish packets held back, each once per search

    // What HELLOs told us about other nodes
    uint64 udpFirewalledNodes = 0;
    uint64 udpOpenNodes = 0;
    uint64 tcpFirewalledNodes = 0;
    uint64 tcpOpenNodes = 0;

    // Source publishes we stored, by how the publisher is reachable (per publish, not per node)
    uint64 sourcesOpen = 0;            ///< type 1, 4
    uint64 sourcesBuddy = 0;           ///< type 3, 5 with a buddy
    uint64 sourcesDirectCallback = 0;  ///< type 6
    uint64 sourcesNoBuddy = 0;         ///< type 3, 5 without a buddy; type 7

    uint64 connectedMs = 0;        ///< time Kad was connected

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = KadCounters;
        f("contactsAdded", &C::contactsAdded, CounterAgg::Sum);
        f("contactsVerified", &C::contactsVerified, CounterAgg::Sum);
        f("contactsExpired", &C::contactsExpired, CounterAgg::Sum);
        f("contactsReplaced", &C::contactsReplaced, CounterAgg::Sum);
        f("contactsBanned", &C::contactsBanned, CounterAgg::Sum);
        f("peakContacts", &C::peakContacts, CounterAgg::Max);

        f("hellosSent", &C::hellosSent, CounterAgg::Sum);
        f("hellosReceived", &C::hellosReceived, CounterAgg::Sum);
        f("lookupResponses", &C::lookupResponses, CounterAgg::Sum);
        f("bootstraps", &C::bootstraps, CounterAgg::Sum);

        f("searchesNode", &C::searchesNode, CounterAgg::Sum);
        f("searchesKeyword", &C::searchesKeyword, CounterAgg::Sum);
        f("searchesSource", &C::searchesSource, CounterAgg::Sum);
        f("searchesNotes", &C::searchesNotes, CounterAgg::Sum);
        f("publishes", &C::publishes, CounterAgg::Sum);

        f("peakReqPerIP", &C::peakReqPerIP, CounterAgg::Max);
        f("peakPublishSourcePerIP", &C::peakPublishSourcePerIP, CounterAgg::Max);
        f("peakPublishKeyPerIP", &C::peakPublishKeyPerIP, CounterAgg::Max);
        f("requestsHeld", &C::requestsHeld, CounterAgg::Sum);
        f("storesHeld", &C::storesHeld, CounterAgg::Sum);

        f("udpFirewalledNodes", &C::udpFirewalledNodes, CounterAgg::Sum);
        f("udpOpenNodes", &C::udpOpenNodes, CounterAgg::Sum);
        f("tcpFirewalledNodes", &C::tcpFirewalledNodes, CounterAgg::Sum);
        f("tcpOpenNodes", &C::tcpOpenNodes, CounterAgg::Sum);

        f("sourcesOpen", &C::sourcesOpen, CounterAgg::Sum);
        f("sourcesBuddy", &C::sourcesBuddy, CounterAgg::Sum);
        f("sourcesDirectCallback", &C::sourcesDirectCallback, CounterAgg::Sum);
        f("sourcesNoBuddy", &C::sourcesNoBuddy, CounterAgg::Sum);

        f("connectedMs", &C::connectedMs, CounterAgg::Sum);
    }

    bool operator==(const KadCounters&) const = default;
};

/// eD2K NAT traversal (natt::NatRendezvous): LowID<->LowID rendezvous attempts by role.
/// An attempt still running at shutdown is neither connected nor failed.
struct NattCounters {
    uint64 requests = 0;           ///< we asked an introducer (requester)
    uint64 requestsOk = 0;
    uint64 requestsFailed = 0;
    uint64 answers = 0;            ///< a peer asked us through an introducer (target)
    uint64 answersOk = 0;
    uint64 answersFailed = 0;
    uint64 punches = 0;            ///< the peer's endpoint came: punched (both roles)

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = NattCounters;
        f("requests", &C::requests, CounterAgg::Sum);
        f("requestsOk", &C::requestsOk, CounterAgg::Sum);
        f("requestsFailed", &C::requestsFailed, CounterAgg::Sum);
        f("answers", &C::answers, CounterAgg::Sum);
        f("answersOk", &C::answersOk, CounterAgg::Sum);
        f("answersFailed", &C::answersFailed, CounterAgg::Sum);
        f("punches", &C::punches, CounterAgg::Sum);
    }

    bool operator==(const NattCounters&) const = default;
};

/// eD2K file data by the transport of its connection: plain TCP or a QUIC NAT-T stream.
/// The clients behind it are distinct counts, kept by RouteCensus.
struct Ed2kRouteCounters {
    uint64 tcpDownBytes = 0;
    uint64 tcpUpBytes = 0;
    uint64 quicDownBytes = 0;
    uint64 quicUpBytes = 0;

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = Ed2kRouteCounters;
        f("tcpDownBytes", &C::tcpDownBytes, CounterAgg::Sum);
        f("tcpUpBytes", &C::tcpUpBytes, CounterAgg::Sum);
        f("quicDownBytes", &C::quicDownBytes, CounterAgg::Sum);
        f("quicUpBytes", &C::quicUpBytes, CounterAgg::Sum);
    }

    bool operator==(const Ed2kRouteCounters&) const = default;
};

/// One news server account, this session only. Its all-time bytes are the
/// billing meter's (usage.yml), which a statistics reset must never touch.
struct UsenetServerCounters {
    uint64 wireBytes = 0;
    uint64 decodedBytes = 0;
    uint64 articles = 0;
    uint64 notFound = 0;
    uint64 corrupt = 0;
    uint64 errors = 0;

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = UsenetServerCounters;
        f("wireBytes", &C::wireBytes, CounterAgg::Sum);
        f("decodedBytes", &C::decodedBytes, CounterAgg::Sum);
        f("articles", &C::articles, CounterAgg::Sum);
        f("notFound", &C::notFound, CounterAgg::Sum);
        f("corrupt", &C::corrupt, CounterAgg::Sum);
        f("errors", &C::errors, CounterAgg::Sum);
    }

    bool operator==(const UsenetServerCounters&) const = default;
};

/// BitTorrent engine, from libtorrent's session counters. The engine stops and
/// starts within one session, so the session half lives in Statistics. Rates are
/// bytes/s, times milliseconds.
struct BtCounters {
    // Traffic
    uint64 payloadDownBytes = 0;   ///< piece data received
    uint64 payloadUpBytes = 0;     ///< piece data sent
    uint64 wireDownBytes = 0;      ///< all received: payload, protocol, trackers, DHT
    uint64 wireUpBytes = 0;        ///< all sent
    uint64 failedBytes = 0;        ///< in pieces that failed their hash
    uint64 redundantBytes = 0;     ///< received twice, e.g. in end-game mode
    uint64 downloadTimeMs = 0;     ///< time piece data was coming in
    uint64 uploadTimeMs = 0;       ///< time piece data was going out
    uint64 maxDownRate = 0;        ///< Max, payload
    uint64 maxUpRate = 0;          ///< Max, payload
    uint64 peakPeers = 0;          ///< Max, connected peers

    // Torrents
    uint64 torrentsAdded = 0;      ///< by the user; reloads at start don't count
    uint64 torrentsCompleted = 0;  ///< finished downloading this session
    uint64 hashFailures = 0;       ///< pieces

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = BtCounters;
        f("payloadDownBytes", &C::payloadDownBytes, CounterAgg::Sum);
        f("payloadUpBytes", &C::payloadUpBytes, CounterAgg::Sum);
        f("wireDownBytes", &C::wireDownBytes, CounterAgg::Sum);
        f("wireUpBytes", &C::wireUpBytes, CounterAgg::Sum);
        f("failedBytes", &C::failedBytes, CounterAgg::Sum);
        f("redundantBytes", &C::redundantBytes, CounterAgg::Sum);
        f("downloadTimeMs", &C::downloadTimeMs, CounterAgg::Sum);
        f("uploadTimeMs", &C::uploadTimeMs, CounterAgg::Sum);
        f("maxDownRate", &C::maxDownRate, CounterAgg::Max);
        f("maxUpRate", &C::maxUpRate, CounterAgg::Max);
        f("peakPeers", &C::peakPeers, CounterAgg::Max);

        f("torrentsAdded", &C::torrentsAdded, CounterAgg::Sum);
        f("torrentsCompleted", &C::torrentsCompleted, CounterAgg::Sum);
        f("hashFailures", &C::hashFailures, CounterAgg::Sum);
    }

    bool operator==(const BtCounters&) const = default;
};

/// Hoster links (hoster.md), counted by ed3k::Ed3kHosterJoin. The join lives
/// and dies with the ed3k node, so the session half lives in Statistics.
struct HosterCounters {
    // Traffic
    uint64 hosterBytes = 0;        ///< file data from hoster streams, as written
    uint64 peerBytes = 0;          ///< verified blocks ed3k peers sent for a hoster item
    uint64 proxyBytes = 0;         ///< own downloads: pieces hoster proxies sent (proxy.md)
    uint64 downloadTimeMs = 0;     ///< time any item was downloading
    uint64 maxDownRate = 0;        ///< Max, all hoster streams together

    // Links
    uint64 linksAdded = 0;
    uint64 foldersExpanded = 0;    ///< folder links the resolver opened up
    uint64 peerLinksUsed = 0;      ///< a peer's hoster link stood in for the own one

    // Obstacles
    uint64 puzzlesAsked = 0;
    uint64 puzzlesAnswered = 0;
    uint64 hosterWaits = 0;        ///< hoster timer, quota or busy
    uint64 retries = 0;            ///< a stream ended early and was opened again

    // Downloads
    uint64 completed = 0;
    uint64 completedBytes = 0;
    uint64 completedVerified = 0;  ///< under an ed3k root, every block verified
    uint64 failed = 0;
    uint64 gone = 0;               ///< the hoster removed the file

    // Proxy for others (proxy.md): apart from the own downloads above
    uint64 proxyFetchedBytes = 0;  ///< hoster bytes fetched for ed3k buyers (sold)
    uint64 proxySentBytes = 0;     ///< pieces handed to buyers, from the cache too
    uint64 proxyPiecesSent = 0;

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = HosterCounters;
        f("hosterBytes", &C::hosterBytes, CounterAgg::Sum);
        f("peerBytes", &C::peerBytes, CounterAgg::Sum);
        f("proxyBytes", &C::proxyBytes, CounterAgg::Sum);
        f("downloadTimeMs", &C::downloadTimeMs, CounterAgg::Sum);
        f("maxDownRate", &C::maxDownRate, CounterAgg::Max);

        f("linksAdded", &C::linksAdded, CounterAgg::Sum);
        f("foldersExpanded", &C::foldersExpanded, CounterAgg::Sum);
        f("peerLinksUsed", &C::peerLinksUsed, CounterAgg::Sum);

        f("puzzlesAsked", &C::puzzlesAsked, CounterAgg::Sum);
        f("puzzlesAnswered", &C::puzzlesAnswered, CounterAgg::Sum);
        f("hosterWaits", &C::hosterWaits, CounterAgg::Sum);
        f("retries", &C::retries, CounterAgg::Sum);

        f("completed", &C::completed, CounterAgg::Sum);
        f("completedBytes", &C::completedBytes, CounterAgg::Sum);
        f("completedVerified", &C::completedVerified, CounterAgg::Sum);
        f("failed", &C::failed, CounterAgg::Sum);
        f("gone", &C::gone, CounterAgg::Sum);

        f("proxyFetchedBytes", &C::proxyFetchedBytes, CounterAgg::Sum);
        f("proxySentBytes", &C::proxySentBytes, CounterAgg::Sum);
        f("proxyPiecesSent", &C::proxyPiecesSent, CounterAgg::Sum);
    }

    bool operator==(const HosterCounters&) const = default;
};

/// ed3k node (packmule), sampled from its running totals by Ed3kBridge::sampleCounters.
/// The engine restarts within one session, so the session half lives in Statistics.
struct Ed3kCounters {
    // Traffic
    uint64 wireRecv = 0;           ///< all received on the wire
    uint64 wireSent = 0;           ///< all sent on the wire
    uint64 recvFile = 0;           ///< file data received
    uint64 recvOther = 0;          ///< everything else received
    uint64 sentFile = 0;           ///< file data sent
    uint64 sentOther = 0;          ///< everything else sent
    uint64 forwarded = 0;          ///< forwarded on others' paths (hops.md §5), both directions
    uint64 downloadTimeMs = 0;     ///< time data was coming in
    uint64 uploadTimeMs = 0;       ///< time data was going out
    uint64 maxDownRate = 0;        ///< Max
    uint64 maxUpRate = 0;          ///< Max
    // Network
    uint64 peakConnections = 0;    ///< Max
    uint64 peakContacts = 0;       ///< Max, Kad contacts
    uint64 peakPublished = 0;      ///< Max, files with a source record kept stored
    // NAT traversal (§9.5), the dialler's punches
    uint64 punchRounds = 0;        ///< punches asked of relays, up to 3 per dial
    uint64 punchOk = 0;            ///< dials with a punch that connected
    uint64 punchFailed = 0;        ///< dials with a punch that did not

    template<class F> static constexpr void forEachField(F&& f)
    {
        using C = Ed3kCounters;
        f("wireRecv", &C::wireRecv, CounterAgg::Sum);
        f("wireSent", &C::wireSent, CounterAgg::Sum);
        f("recvFile", &C::recvFile, CounterAgg::Sum);
        f("recvOther", &C::recvOther, CounterAgg::Sum);
        f("sentFile", &C::sentFile, CounterAgg::Sum);
        f("sentOther", &C::sentOther, CounterAgg::Sum);
        f("forwarded", &C::forwarded, CounterAgg::Sum);
        f("downloadTimeMs", &C::downloadTimeMs, CounterAgg::Sum);
        f("uploadTimeMs", &C::uploadTimeMs, CounterAgg::Sum);
        f("maxDownRate", &C::maxDownRate, CounterAgg::Max);
        f("maxUpRate", &C::maxUpRate, CounterAgg::Max);
        f("peakConnections", &C::peakConnections, CounterAgg::Max);
        f("peakContacts", &C::peakContacts, CounterAgg::Max);
        f("peakPublished", &C::peakPublished, CounterAgg::Max);
        f("punchRounds", &C::punchRounds, CounterAgg::Sum);
        f("punchOk", &C::punchOk, CounterAgg::Sum);
        f("punchFailed", &C::punchFailed, CounterAgg::Sum);
    }

    bool operator==(const Ed3kCounters&) const = default;
};

/// Adds the node's running totals to an Ed3kCounters block. The engine counts from 0 again
/// after each of its restarts. `recvOther` alone may fall while it runs: a block counts as
/// "other" until it is complete, so it is taken as a signed change.
class Ed3kCounterSampler {
public:
    /// @p now: the node's totals; its time, rate and peak fields are ignored.
    void sample(Ed3kCounters& c, const Ed3kCounters& now)
    {
        const bool restarted = now.recvFile < m_last.recvFile || now.sentFile < m_last.sentFile
                               || now.sentOther < m_last.sentOther;
        for (uint64 Ed3kCounters::* const f : {&Ed3kCounters::wireRecv, &Ed3kCounters::wireSent, &Ed3kCounters::recvFile,
                                               &Ed3kCounters::sentFile, &Ed3kCounters::sentOther, &Ed3kCounters::forwarded,
                                               &Ed3kCounters::punchRounds, &Ed3kCounters::punchOk, &Ed3kCounters::punchFailed})
            c.*f += now.*f >= m_last.*f ? now.*f - m_last.*f : now.*f;
        const uint64 before = restarted ? 0 : m_last.recvOther;
        if (now.recvOther >= before)
            c.recvOther += now.recvOther - before;
        else
            c.recvOther -= std::min(c.recvOther, before - now.recvOther);
        m_last = now;
    }

    /// Totals stored while each fall of `recvOther` was added as a restart (10x the wire):
    /// other data is at most what came in beside the files.
    static void heal(Ed3kCounters& c)
    {
        c.recvOther = std::min(c.recvOther, c.wireRecv > c.recvFile ? c.wireRecv - c.recvFile : 0);
    }

private:
    Ed3kCounters m_last;
};

template<class C>
concept CounterBlock = requires {
    C::forEachField([](const char*, uint64 C::*, CounterAgg) {});
};

template<CounterBlock C>
[[nodiscard]] consteval std::size_t counterFieldCount()
{
    std::size_t n = 0;
    C::forEachField([&n](const char*, uint64 C::*, CounterAgg) { ++n; });
    return n;
}

// A field declared but left out of the walk would be counted and then silently
// dropped by persistence, the sum and IPC alike.
static_assert(sizeof(UsenetCounters) == counterFieldCount<UsenetCounters>() * sizeof(uint64));
static_assert(sizeof(IndexerCounters) == counterFieldCount<IndexerCounters>() * sizeof(uint64));
static_assert(sizeof(HttpCacheCounters) == counterFieldCount<HttpCacheCounters>() * sizeof(uint64));
static_assert(sizeof(KadCounters) == counterFieldCount<KadCounters>() * sizeof(uint64));
static_assert(sizeof(NattCounters) == counterFieldCount<NattCounters>() * sizeof(uint64));
static_assert(sizeof(Ed2kRouteCounters) == counterFieldCount<Ed2kRouteCounters>() * sizeof(uint64));
static_assert(sizeof(BtCounters) == counterFieldCount<BtCounters>() * sizeof(uint64));
static_assert(sizeof(HosterCounters) == counterFieldCount<HosterCounters>() * sizeof(uint64));
static_assert(sizeof(Ed3kCounters) == counterFieldCount<Ed3kCounters>() * sizeof(uint64));
static_assert(sizeof(UsenetServerCounters)
              == counterFieldCount<UsenetServerCounters>() * sizeof(uint64));

/// base + session, field by field: Sum fields add, Max fields keep the larger.
template<CounterBlock C>
[[nodiscard]] constexpr C combineCounters(const C& base, const C& session)
{
    C out;
    C::forEachField([&](const char*, uint64 C::* m, CounterAgg agg) {
        out.*m = agg == CounterAgg::Max ? std::max(base.*m, session.*m)
                                        : base.*m + session.*m;
    });
    return out;
}

/// Raise a Max field to @p value.
constexpr void raiseCounter(uint64& field, uint64 value)
{
    field = std::max(field, value);
}

template<CounterBlock C>
[[nodiscard]] QCborMap countersToCbor(const C& c)
{
    QCborMap map;
    C::forEachField([&](const char* key, uint64 C::* m, CounterAgg) {
        map.insert(QLatin1StringView(key), static_cast<qint64>(c.*m));
    });
    return map;
}

/// A key the sender did not have reads as 0.
template<CounterBlock C>
[[nodiscard]] C countersFromCbor(const QCborMap& map)
{
    C c;
    C::forEachField([&](const char* key, uint64 C::* m, CounterAgg) {
        const qint64 v = map.value(QLatin1StringView(key)).toInteger();
        c.*m = v > 0 ? static_cast<uint64>(v) : 0;
    });
    return c;
}

} // namespace eMule
