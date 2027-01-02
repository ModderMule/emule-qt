#pragma once

/// @file KadSearch.h
/// @brief Kademlia search state machine (ported from kademlia/kademlia/Search.h).

#include "httpcache/HttpCacheOffer.h"
#include "kademlia/KadDefines.h"
#include "kademlia/KadOutboundGuard.h"
#include "kademlia/KadSearchDefs.h"
#include "kademlia/KadUDPKey.h"
#include "kademlia/KadTypes.h"
#include "kademlia/KadUInt128.h"
#include "utils/SafeFile.h"
#include "utils/Types.h"

#include <QByteArray>
#include <QString>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <array>
#include <optional>
#include <set>
#include <vector>

namespace eMule {
class KnownFile;
} // namespace eMule

class tst_KadSearch;
class tst_SizeContradiction;
class tst_PowerShare;

namespace eMule::kad {

class Contact;
class LookupHistory;
class KadClientSearcher;

/// Core DHT search state machine.
class Search {
    friend class SearchManager;
    friend class ::tst_KadSearch;   // drives the walk without the 3 s jump-start clock
    friend class ::tst_SizeContradiction;   // feeds size-probe results
    friend class ::tst_PowerShare;          // feeds source-count results

public:
    Search();
    ~Search();
    Search(const Search&) = delete;
    Search& operator=(const Search&) = delete;

    [[nodiscard]] uint32 getSearchID() const { return m_searchID; }
    /// Take an id now for a search that is created later (a queued keyword search).
    /// Every search of the client draws from this one counter — Kad lookups, and
    /// through SearchList the server searches and peer file lists too — so an id
    /// names one search, whatever network it runs on.
    [[nodiscard]] static uint32 reserveSearchID();
    /// An id that came from elsewhere (a stored search) is in use: stay clear of it.
    static void noteSearchIDUsed(uint32 searchID);
    [[nodiscard]] SearchType getSearchType() const { return m_type; }
    void setSearchType(SearchType type);
    void setTargetID(const UInt128& target);
    [[nodiscard]] const UInt128& getTarget() const { return m_target; }
    /// Answering nodes: a store of many files takes several packets per node.
    [[nodiscard]] uint32 getAnswers() const;
    [[nodiscard]] uint32 getKadPacketSent() const { return m_kadPacketSent; }
    [[nodiscard]] uint32 getRequestAnswer() const { return m_totalRequestAnswers; }
    [[nodiscard]] uint32 getNodeLoad() const;
    [[nodiscard]] uint32 getNodeLoadResponse() const { return m_totalLoadResponses; }
    [[nodiscard]] uint32 getNodeLoadTotal() const { return m_totalLoad; }
    [[nodiscard]] const QString& getGUIName() const { return m_guiName; }
    void setGUIName(const QString& name) { m_guiName = name; }
    void setSearchTermData(uint32 size, const uint8* data);
    [[nodiscard]] static QString getTypeName(SearchType type);

    void addFileID(const UInt128& id);

    /// PUBLISH_KEY_REQ limits: MFC's 50 files a packet and 150 a keyword. Three packets stay
    /// inside the receivers' 3-4/min per sender.
    static constexpr size_t kMaxFilesPerKeyPacket = 50;
    static constexpr size_t kMaxFilesPerKeyStore = 150;
    static constexpr size_t kMaxKeyPackets = 3;
    /// Wire size of a publish that fits one datagram at MTU 1280 (1252 bytes of UDP
    /// payload), less the 16-byte obfuscation header.
    static constexpr size_t kKeyPacketWireBudget = 1236;
    /// Files per PUBLISH_KEY_REQ for these serialized entries (#389): the fewest even packets,
    /// up to @p maxPackets, that each fit kKeyPacketWireBudget once packed. If none do, 50
    /// files a packet as MFC: smaller ones would be fragmented as well.
    [[nodiscard]] static std::vector<size_t> splitKeywordEntries(
        const UInt128& target, const std::vector<QByteArray>& entries, size_t maxPackets);
    /// Body of one PUBLISH_KEY_REQ: target, count, entries [first, first + count)
    [[nodiscard]] static QByteArray keywordPublishBody(
        const UInt128& target, const std::vector<QByteArray>& entries, size_t first, size_t count);
    static void preparePacketForTags(SafeMemFile& io, KnownFile* file, uint8 targetKadVersion);

    /// Everything the KADEMLIA2_PUBLISH_SOURCE_REQ tag set depends on, passed
    /// explicitly rather than read from app singletons so the builder can be
    /// unit tested.
    struct SourcePublishParams {
        bool    firewalled        = false;
        bool    directUDPCallback = false;  ///< firewalled but reachable by direct UDP callback
        bool    hasBuddy          = false;
        /// Buddy address in **network** byte order — deliberately unlike FT_SOURCEIP,
        /// which the storing node synthesises in host order (KadUDPListener.cpp, the
        /// FT_SOURCETYPE arm). The asymmetry is the reference implementation's
        /// (srchybrid/kademlia/kademlia/Search.cpp:667 publishes a network-order IP,
        /// srchybrid/DownloadQueue.cpp:1560 consumes it without a swap) and it is load
        /// bearing for interop, so do not "unify" the two tags.
        uint32  buddyIP           = 0;
        uint16  buddyUDPPort      = 0;      ///< MFC Search.cpp:668 GetUDPPort() — NOT the ED2K TCP port
        UInt128 buddyHash;
        uint16  tcpPort           = 0;
        uint16  internKadPort     = 0;
        bool    useExternKadPort  = true;
        bool    largeFile         = false;
        bool    hasFileSize       = false;
        uint64  fileSize          = 0;
        uint8   cryptOptions      = 0;
        QString ipv6Hex;                    ///< our public IPv6 as 32-char hex, empty if none
        QString buddyIPv6Hex;               ///< serving buddy's IPv6 as 32-char hex, empty if none
        uint8   natt              = 0;      ///< TAG_NATT bits, firewalled records only
        /// Emit `bpv` on firewalled records (3/5/7); needs a storer that holds our
        /// receiver key (ipv6-spec §5.6.1).
        bool    pointerRoute      = false;

        /// HTTP Cache chunks to advertise alongside this source record, at most
        /// KADHC_MAX_CHUNKS. Empty unless httpCache.publishToKad is on.
        ///
        /// They ride the ordinary source record rather than a record of their own
        /// because a storing node keys one bucket per publisher IP+port
        /// (srchybrid/kademlia/kademlia/Indexed.cpp:491-496) — a second record from us
        /// would simply overwrite the first — and because a new Kad opcode would be
        /// dropped unread by the stock clients that do the storing.
        std::vector<eMule::HttpCacheOffer> httpCacheChunks;
    };

    /// Fill firewalled / direct callback / buddy from the app-wide state.
    static void fillSourceReachability(SourcePublishParams& sp);

    /// Build the source-publish tag list. Sets @p outCanPublish to false when we
    /// are firewalled with neither a direct UDP callback nor a buddy, in which
    /// case there is nothing worth publishing.
    [[nodiscard]] static std::vector<Tag> buildSourcePublishTags(const SourcePublishParams& params,
                                                                 bool& outCanPublish);
    /// Tags of the pointer record at ~sourceID (ipv6-spec §5.6.1): type 3 + buddy
    /// fields. Empty unless firewalled with a buddy and no direct UDP callback.
    [[nodiscard]] static std::vector<Tag> buildPointerPublishTags(const SourcePublishParams& params);
    /// Key of the pointer record: bitwise NOT of the source ID.
    [[nodiscard]] static UInt128 pointerKey(const UInt128& sourceID);

    /// Buddy named by an accepted pointer record.
    struct PointerHit {
        uint32 buddyIP = 0;                   ///< FT_SERVERIP, network order
        uint16 buddyPort = 0;
        std::array<uint8, 16> buddyHash{};    ///< buddy ID bytes, as parsed from FT_BUDDYHASH
    };
    /// Checks of ipv6-spec §5.6.1 on one result at ~sourceID: type 3, same source ID,
    /// usable buddy fields, and FT_SOURCEIP equal to the file record's.
    [[nodiscard]] static std::optional<PointerHit> acceptPointerRecord(
        const UInt128& answer, const TagList& info, const UInt128& expectedSource,
        uint32 expectedSourceIP);

    /// FT_BUDDYHASH text as stock clients write it: hex of the ID's four 32-bit
    /// words, each low byte first (MFC md4str() over CUInt128's raw x86 memory).
    [[nodiscard]] static QString buddyHashToTagString(const UInt128& buddyID);
    /// Inverse: FT_BUDDYHASH text to the 16 big-endian ID bytes used as buddy ID.
    [[nodiscard]] static bool buddyHashFromTagString(const QString& str, uint8* outBuddyID);
    [[nodiscard]] bool stopping() const { return m_stopping; }
    /// A source publish no node acknowledged leaves its file due again.
    void retryUnstoredSource() const;

    /// Size probe for a download with a wrong size: a File lookup that asks with size 0,
    /// so storing nodes serve every record, and counts the FT_FILESIZE of each source in
    /// (low, high) instead of adding sources. @p done gets the size (0 = none) once two
    /// sources agree or the lookup ends. Set before the first action packet.
    using SizeProbeDone = std::function<void(uint64 size)>;
    void setSizeProbe(uint64 low, uint64 high, SizeProbeDone done);
    [[nodiscard]] bool isSizeProbe() const { return m_sizeProbeLow != 0; }

    /// Source count of a shared file (files/SourceAvailability.h): a File lookup that counts
    /// the distinct sources published for it instead of adding them. @p done gets their ids
    /// once, when the lookup ends. Set before the first action packet.
    using SourceCountDone = std::function<void(const std::set<UInt128>& sources)>;
    void setSourceCount(uint64 fileSize, SourceCountDone done);
    [[nodiscard]] bool isSourceCount() const { return m_sourceCount; }

    /// Pointer lookup (ipv6-spec §5.6.1): a File lookup at ~sourceID, size 0. @p done gets
    /// each distinct accepted pointer, up to kMaxPointerCandidates, then nullopt once the
    /// lookup ends.
    using PointerDone = std::function<void(std::optional<PointerHit>)>;
    static constexpr std::size_t kMaxPointerCandidates = 3;
    void setPointerLookup(const UInt128& sourceID, uint32 sourceIP, PointerDone done);
    [[nodiscard]] bool isPointerLookup() const { return static_cast<bool>(m_pointerDone) || m_pointerLookup; }
    /// StoreFile at ~clientHash publishing the pointer record instead of a file source.
    void setPointerPublish(bool on) { m_pointerPublish = on; }
    [[nodiscard]] bool isPointerPublish() const { return m_pointerPublish; }
    /// This search sent its action packet (search / store request) to that node, so a
    /// result from it is one we asked for.
    [[nodiscard]] bool sentActionTo(uint32 ip, uint16 udpPort) const;
    void updateNodeLoad(uint8 load);

    [[nodiscard]] KadClientSearcher* getNodeSpecialSearchRequester() const { return m_nodeSpecialSearchRequester; }
    void setNodeSpecialSearchRequester(KadClientSearcher* requester) { m_nodeSpecialSearchRequester = requester; }
    [[nodiscard]] LookupHistory* getLookupHistory() const { return m_lookupHistory.get(); }

    // Ownership bookkeeping — exposed for tests asserting no leaks / no double-pins.
    [[nodiscard]] std::size_t deleteListSize() const { return m_deleteList.size(); }
    [[nodiscard]] std::size_t inUseCount() const { return m_inUse.size(); }

    /// Read the indexed HTTP-Cache chunk tag families back out of a source result.
    /// Returns empty for the overwhelming majority of results, which carry none.
    ///
    /// Public alongside buildSourcePublishTags() so a test can put a record through
    /// both halves and the real Kad tag codec, which is what actually pins the format
    /// other clients have to read.
    [[nodiscard]] static std::vector<eMule::HttpCacheOffer>
    parseHttpCacheChunkTags(const TagList& info, const uint8* fileHash);

private:
    /// Append the indexed HTTP-Cache chunk tag families to a source-publish tag list.
    /// Skips any chunk that would breach the size caps or is not a whole part.
    static void appendHttpCacheChunkTags(std::vector<Tag>& tags,
                                         const std::vector<eMule::HttpCacheOffer>& chunks);

    void go(uint32 maxToSend = kAlphaQuery);
    void processResponse(uint32 fromIP, uint16 fromPort, const ContactArray& results,
                         const KadUDPKey& senderKey = KadUDPKey(0));
    void processResult(const UInt128& answer, TagList& info, uint32 fromIP, uint16 fromPort);
    void processResultFile(const UInt128& answer, TagList& info);
    void processResultKeyword(const UInt128& answer, TagList& info, uint32 fromIP, uint16 fromPort);
    void processResultNotes(const UInt128& answer, TagList& info);
    void processSizeProbeResult(const UInt128& answer, const TagList& info);
    void finishSizeProbe(uint64 size);
    void processSourceCountResult(const UInt128& answer, const TagList& info);
    void processPointerResult(const UInt128& answer, const TagList& info);
    void finishPointerLookup(std::optional<PointerHit> hit);
    void jumpStart();
    /// Pin routing-zone contacts fetched with setInUse=true into m_inUse so the
    /// zone cannot free them mid-search. Drops the extra reference when a
    /// contact is already pinned (go() may re-seed m_possible repeatedly).
    void pinFetchedContacts(const ContactMap& fetched);
    /// False: held back, the contact's IP is out of KADEMLIA2_REQ budget (OutboundGuard);
    /// it stays untried for a later round.
    bool sendFindValue(Contact* contact, bool reAskMore = false);
    void prepareToStop();
    // Send action/publish packets to responded contacts. flushRemaining=false
    // streams one packet per jump-start cycle (results flow during the search);
    // flushRemaining=true sends to every remaining responded contact (called at
    // stop). m_storeSent dedups so nothing is sent twice. MFC streams via
    // JumpStart→StorePacket (Search.cpp:311-313) instead of bursting at the end.
    void storePacket(bool flushRemaining);
    [[nodiscard]] uint32 storeLimit() const;
    /// Publishing and routing upkeep leave part of the lookup budget to the user's searches
    [[nodiscard]] OutboundGuard::Priority guardPriority() const;
    /// The opcode storePacket() sends one contact and how many packets; 0 = none to gate
    [[nodiscard]] std::pair<uint8, uint32> actionRequest() const;
    [[nodiscard]] uint8 getRequestContactCount() const;
    [[nodiscard]] uint32 getLifetime() const;
    /// The one summary line of the search, from the destructor.
    void logEnd() const;

    WordList m_words;
    UIntList m_fileIDs;
    std::map<UInt128, bool> m_responded;  // distance → provided closer contacts (MFC m_mapResponded)
    std::map<UInt128, bool> m_storeSent;  // distance → already sent an action packet (streaming dedup)
    std::set<UInt128> m_heldLookups;      // node IDs held back by OutboundGuard, counted once
    std::set<UInt128> m_heldStores;       // distances, as m_storeSent
    bool m_storeDeferred = false;         // a held action packet waits for budget; retried while stopping
    ContactMap m_possible;  // untried candidates, sorted by distance
    ContactMap m_tried;     // ALL contacted nodes (responded + not), sorted by distance
    ContactMap m_best;      // top ALPHA_QUERY closest contacts for auto-query (MFC m_mapBest)
    ContactMap m_inUse;     // routing-zone contacts pinned via incUse(), keyed by distance (MFC m_mapInUse)
    ContactArray m_deleteList;  // listener-allocated result contacts we own (MFC m_listDelete)
    UInt128 m_target;
    UInt128 m_closestDistantFound;
    std::unique_ptr<SearchTerm> m_searchTerm;
    KadClientSearcher* m_nodeSpecialSearchRequester = nullptr;
    std::unique_ptr<LookupHistory> m_lookupHistory;
    Contact* m_requestedMoreNodesContact = nullptr;
    QByteArray m_searchTermsData;
    QString m_guiName;
    time_t m_lastResponse = 0;
    time_t m_created = 0;
    SearchType m_type = SearchType::Node;
    uint32 m_answers = 0;
    uint32 m_keyStoreContacts = 0;  // contacts sent a keyword publish...
    uint32 m_keyStorePackets = 0;   // ...and the packets that took, each answered
    // Size probe: range bounds (exclusive), votes per size, sources already counted
    uint64 m_sizeProbeLow = 0;
    uint64 m_sizeProbeHigh = 0;
    SizeProbeDone m_sizeProbeDone;
    std::map<uint64, uint32> m_sizeVotes;
    std::set<UInt128> m_sizeVoters;
    // Source count
    uint64 m_sourceCountSize = 0;
    SourceCountDone m_sourceCountDone;
    std::set<UInt128> m_countedSources;
    bool m_sourceCount = false;
    // Pointer lookup / publish (ipv6-spec §5.6.1)
    UInt128 m_pointerSource;
    uint32 m_pointerSourceIP = 0;
    PointerDone m_pointerDone;
    std::vector<PointerHit> m_pointerHits;
    bool m_pointerLookup = false;    // stays set after done fired: no file results
    bool m_pointerPublish = false;
    uint32 m_totalRequestAnswers = 0;
    uint32 m_kadPacketSent = 0;
    uint32 m_totalLoad = 0;
    uint32 m_totalLoadResponses = 0;
    uint32 m_searchID = 0;
    bool m_stopping = false;
    time_t m_storePhaseStarted = 0;  // When prepareToStop() triggered storePacket()
    // Counts for logEnd()
    uint32 m_logResponses = 0;
    uint32 m_logContacts = 0;
    uint32 m_logStrangers = 0;
    uint32 m_logActions = 0;
    const char* m_endReason = nullptr;
    std::map<UInt128, std::chrono::steady_clock::time_point> m_requestSentTimes;
};

} // namespace eMule::kad
