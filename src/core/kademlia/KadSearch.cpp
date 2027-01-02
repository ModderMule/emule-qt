#include "pch.h"
/// @file KadSearch.cpp
/// @brief Kademlia search state machine implementation.

#include "kademlia/KadSearch.h"
#include "kademlia/KadClientSearcher.h"
#include "kademlia/KadEntry.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadIndexed.h"
#include "kademlia/KadFirewallTester.h"
#include "kademlia/KadIO.h"
#include "kademlia/KadLog.h"
#include "kademlia/KadLookupHistory.h"
#include "kademlia/KadNodeCensus.h"
#include "kademlia/KadMiscUtils.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadRoutingZone.h"
#include "kademlia/KadStats.h"
#include "kademlia/KadUDPListener.h"
#include "app/AppContext.h"
#include "httpcache/HttpCacheManager.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "files/KnownFile.h"
#include "files/PartFile.h"
#include "files/SharedFileList.h"
#include "net/natt/NatRendezvous.h"
#include "prefs/Preferences.h"
#include "net/Packet.h"
#include "transfer/DownloadQueue.h"
#include "protocol/Tag.h"
#include "utils/OtherFunctions.h"
#include "utils/ArgStr.h"

#include <QtEndian>

#include <algorithm>
#include <utility>


namespace eMule::kad {

namespace {
uint32 s_nextSearchID = 1;
} // namespace

// ---------------------------------------------------------------------------
// Public methods
// ---------------------------------------------------------------------------

Search::Search()
    : m_lastResponse(time(nullptr))
    , m_created(time(nullptr))
{
    m_searchID = s_nextSearchID++;
    m_closestDistantFound.setValue(UInt128(true)); // max distance
    m_lookupHistory = std::make_unique<LookupHistory>();
}

uint32 Search::reserveSearchID()
{
    return s_nextSearchID++;
}

void Search::noteSearchIDUsed(uint32 searchID)
{
    if (s_nextSearchID <= searchID)
        s_nextSearchID = searchID + 1;
}

Search::~Search()
{
    // A size probe that ran out without two agreeing sources: the most common size
    if (m_sizeProbeDone) {
        uint64 best = 0;
        uint32 bestVotes = 0;
        for (const auto& [size, votes] : m_sizeVotes) {
            if (votes > bestVotes) {
                best = size;
                bestVotes = votes;
            }
        }
        finishSizeProbe(best);
    }
    if (m_sourceCountDone) {
        // Moved out first: the callback may start searches
        SourceCountDone done = std::move(m_sourceCountDone);
        m_sourceCountDone = nullptr;
        done(m_countedSources);
    }
    // Pointer lookup over: end of candidates
    if (m_pointerDone)
        finishPointerLookup(std::nullopt);

    logEnd();

    // Feed the experimental user estimate with the closest node that answered us.
    // Only lookups that converge on a target count. MFC Search.cpp:96-111.
    switch (m_type) {
    case SearchType::NodeComplete:
    case SearchType::File:
    case SearchType::Keyword:
    case SearchType::Notes:
    case SearchType::StoreFile:
    case SearchType::StoreKeyword:
    case SearchType::StoreNotes:
    case SearchType::FindSource:
        if (auto* kad = Kademlia::instance(); kad && !m_responded.empty())
            kad->storeClosestDistance(m_responded.begin()->first);
        break;
    default: // Node, NodeSpecial, NodeFwCheckUDP, FindBuddy
        break;
    }

    // Notify NodeSpecial requester if still waiting.
    // Matches MFC Search.cpp:113-117.
    if (m_nodeSpecialSearchRequester) {
        m_nodeSpecialSearchRequester->kadSearchIPByNodeIDResult(
            KadClientSearchResult::NotFound, 0, 0);
        m_nodeSpecialSearchRequester = nullptr;
    }

    // Release the part file that owns this source search. MFC Search.cpp:130-134.
    // Without this the file keeps a search ID that no longer refers to anything, and
    // PartFile::process()'s `if (!kadFileSearchID())` guard blocks every later source
    // search for the rest of the session — the file only recovers if it is paused.
    if (theApp.downloadQueue) {
        if (auto* partFile = theApp.downloadQueue->fileByKadFileSearchID(getSearchID()))
            partFile->setKadFileSearchID(0);
    }

    // An overloaded keyword is left alone for a while. MFC Search.cpp:158-159.
    if (m_type == SearchType::StoreKeyword && getNodeLoad() > 20) {
        auto* kad = Kademlia::instance();
        if (auto* indexed = Kademlia::getInstanceIndexed(); indexed && kad && kad->isRunning()) {
            indexed->addLoad(m_target, time(nullptr)
                                           + static_cast<time_t>(DAY2S(7) * (getNodeLoad() / 100.0)));
        }
    }

    // Release the routing-zone contacts we pinned; the zone owns them.
    // MFC Search.cpp:149-150.
    for (auto& [dist, contact] : m_inUse) {
        if (contact)
            contact->decUse();
    }
    // Free the contacts the UDP listener allocated for us. MFC Search.cpp:153-155.
    for (auto* contact : m_deleteList) {
        if (contact && !contact->inUse())
            delete contact;
    }
}

void Search::setSearchType(SearchType type)
{
    m_type = type;
    if (m_lookupHistory)
        m_lookupHistory->setSearchType(static_cast<uint32>(type));
}

void Search::setTargetID(const UInt128& target)
{
    m_target = target;
}

void Search::setSearchTermData(uint32 size, const uint8* data)
{
    m_searchTermsData = QByteArray(reinterpret_cast<const char*>(data), static_cast<qsizetype>(size));
}

QString Search::getTypeName(SearchType type)
{
    switch (type) {
    case SearchType::Node:            return QStringLiteral("Node");
    case SearchType::NodeComplete:    return QStringLiteral("NodeComplete");
    case SearchType::File:            return QStringLiteral("File");
    case SearchType::Keyword:         return QStringLiteral("Keyword");
    case SearchType::Notes:           return QStringLiteral("Notes");
    case SearchType::StoreFile:       return QStringLiteral("StoreFile");
    case SearchType::StoreKeyword:    return QStringLiteral("StoreKeyword");
    case SearchType::StoreNotes:      return QStringLiteral("StoreNotes");
    case SearchType::FindBuddy:       return QStringLiteral("FindBuddy");
    case SearchType::FindSource:      return QStringLiteral("FindSource");
    case SearchType::NodeSpecial:     return QStringLiteral("NodeSpecial");
    case SearchType::NodeFwCheckUDP:  return QStringLiteral("NodeFwCheckUDP");
    }
    return QStringLiteral("Unknown");
}

void Search::addFileID(const UInt128& id)
{
    m_fileIDs.push_back(id);
}

void Search::preparePacketForTags(SafeMemFile& packet, KnownFile* file, uint8 targetKadVersion)
{
    if (!file) {
        packet.writeUInt8(0);
        return;
    }

    // Build tag list matching MFC PreparePacketForTags.
    // We write manually (count + tags) instead of writeKadTagList because
    // the AICH tag requires BSOB format which writeKadTag doesn't handle.
    std::vector<Tag> tags;

    // TAG_FILENAME (0x01) — always included (MFC line 1338)
    tags.emplace_back(FT_FILENAME, file->fileName());

    // TAG_FILESIZE (0x02) — single uint64 tag (MFC uses CKadTagUInt with uint64)
    tags.emplace_back(FT_FILESIZE, static_cast<uint64>(file->fileSize()));

    // TAG_SOURCES (0x15) — complete sources count
    tags.emplace_back(QByteArrayLiteral(TAG_SOURCES), static_cast<uint32>(file->completeSourcesCount()));

    // TAG_KADAICHHASHPUB (0x36) — AICH hash as BSOB (MFC: Kad >= v9)
    bool hasAICH = targetKadVersion >= KADEMLIA_VERSION9_50a
                   && file->fileIdentifier().hasAICHHash();

    // TAG_FILETYPE (0x03)
    // The published term: archives and CD images go as "Pro" (MFC Search.cpp:1354).
    if (const QString term = ed2kFileTypeSearchTerm(getED2KFileTypeID(file->fileName())); !term.isEmpty())
        tags.emplace_back(FT_FILETYPE, term);

    // TAG_FILERATING (0xF7)
    if (file->getFileRating() > 0)
        tags.emplace_back(FT_FILERATING, file->getFileRating());

    // Media metadata tags (MFC: only if verified metadata exists)
    if (file->metaDataVer() > 0) {
        constexpr uint8 metaTags[] = {
            FT_MEDIA_ARTIST, FT_MEDIA_ALBUM, FT_MEDIA_TITLE,
            FT_MEDIA_LENGTH, FT_MEDIA_BITRATE, FT_MEDIA_CODEC
        };
        for (uint8 id : metaTags) {
            if (const Tag* t = file->getTag(id)) {
                // Skip empty strings and zero integers (MFC behavior)
                if (t->isStr() && t->strValue().isEmpty())
                    continue;
                if (t->isInt() && t->intValue() == 0)
                    continue;
                tags.push_back(*t);
            }
        }
    }

    // Write count (regular tags + AICH BSOB if present)
    uint8 totalCount = static_cast<uint8>(tags.size()) + (hasAICH ? 1 : 0);
    packet.writeUInt8(totalCount);

    // Write regular tags
    for (const auto& tag : tags)
        io::writeKadTag(packet, tag);

    // Write AICH BSOB tag separately (writeKadTag can't write BSOB)
    if (hasAICH) {
        const auto& aich = file->fileIdentifier().getAICHHash();
        QByteArray hashData(reinterpret_cast<const char*>(aich.getRawHash()),
                            static_cast<qsizetype>(AICHHash::getHashSize()));
        io::writeKadTagBsob(packet, QByteArrayLiteral(TAG_KADAICHHASHPUB), hashData);
    }
}

QByteArray Search::keywordPublishBody(const UInt128& target, const std::vector<QByteArray>& entries,
                                      size_t first, size_t count)
{
    SafeMemFile packet;
    io::writeUInt128(packet, target);
    packet.writeUInt16(static_cast<uint16>(count));
    for (size_t i = first; i < first + count; ++i)
        packet.write(entries[i].constData(), entries[i].size());
    return packet.buffer();
}

std::vector<size_t> Search::splitKeywordEntries(const UInt128& target,
                                                const std::vector<QByteArray>& entries,
                                                size_t maxPackets)
{
    const size_t files = entries.size();
    const size_t fewest = (files + kMaxFilesPerKeyPacket - 1) / kMaxFilesPerKeyPacket;
    std::vector<size_t> split;

    for (size_t packets = fewest; packets > 0 && packets <= std::min(maxPackets, files); ++packets) {
        split.clear();
        size_t first = 0;
        bool fits = true;
        for (size_t p = 0; p < packets && fits; ++p) {
            const size_t count = files / packets + (p < files % packets ? 1 : 0);
            const auto wire = KademliaUDPListener::buildWirePacket(
                static_cast<char>(KADEMLIA2_PUBLISH_KEY_REQ)
                + keywordPublishBody(target, entries, first, count));
            fits = wire && wire->size + 2 <= kKeyPacketWireBudget;   // + protocol, opcode
            split.push_back(count);
            first += count;
        }
        if (fits)
            return split;
    }

    split.clear();
    for (size_t left = files; left > 0; left -= split.back())
        split.push_back(std::min(left, kMaxFilesPerKeyPacket));
    return split;
}

void Search::fillSourceReachability(SourcePublishParams& sp)
{
    auto* prefs = Kademlia::getInstancePrefs();
    // The app-wide state, as MFC (Search.cpp:646): an eD2K HighID is reachable
    // even while Kad still reports firewalled.
    auto* kadInst = Kademlia::instance();
    sp.firewalled = theApp.isFirewalled();
    if (sp.firewalled) {
        if (natt::NatRendezvous::quicAvailable())
            sp.natt = KADNATT_QUIC;
        sp.directUDPCallback = kadInst && kadInst->isRunning()
            && UDPFirewallTester::isOpenAndVerified();
        if (!sp.directUDPCallback) {
            auto* clientList = Kademlia::getClientList();
            if (auto* buddy = clientList ? clientList->getBuddy() : nullptr) {
                sp.hasBuddy = true;
                // Network order: FT_SERVERIP is the one IP tag in this packet
                // that is not host order. MFC publishes GetBuddy()->GetIP()
                // (network) at srchybrid/kademlia/kademlia/Search.cpp:667 and
                // reads it back without the htonl it applies to the source IP
                // (srchybrid/DownloadQueue.cpp:1519 vs :1560). Our own storing
                // node already read it that way, so this side was the odd one
                // out and buddy callbacks landed on a byte-reversed address.
                sp.buddyIP = buddy->userAddress().toNetworkUint32();
                // MFC Search.cpp:668 publishes the buddy's *UDP* port —
                // the Kad buddy-callback packet is sent there, not to the
                // ED2K TCP port.
                sp.buddyUDPPort = buddy->udpPort();
                // FT_BUDDYHASH: KadID XOR all-ones (MFC: md4str(uBuddyID))
                sp.buddyHash = UInt128(true);
                sp.buddyHash.xorWith(prefs ? prefs->kadId() : RoutingZone::localKadId());
                if (!buddy->userIPv6().isNull())
                    sp.buddyIPv6Hex = QString::fromLatin1(
                        QByteArray(reinterpret_cast<const char*>(buddy->userIPv6().ipv6Bytes().data()), 16).toHex());
            }
        }
    }
}

std::vector<Tag> Search::buildSourcePublishTags(const SourcePublishParams& p, bool& outCanPublish)
{
    // Mirrors MFC Search.cpp StorePacket() STOREFILE case (:640-690).
    std::vector<Tag> tags;
    outCanPublish = true;
    uint8 cryptOptions = p.cryptOptions;
    uint8 sourceType = 0;   // 7 only matters below
    bool pointerRecord = false;   // firewalled record that may carry bpv

    auto addCommonPortAndSize = [&] {
        tags.emplace_back(FT_SOURCEPORT, static_cast<uint32>(p.tcpPort));
        if (!p.useExternKadPort)
            tags.emplace_back(FT_SOURCEUPORT, static_cast<uint32>(p.internKadPort));
        if (p.hasFileSize)
            tags.emplace_back(FT_FILESIZE, p.fileSize);
    };

    if (p.firewalled && p.directUDPCallback) {
        // Source type 6: firewalled but reachable by direct UDP callback.
        tags.emplace_back(FT_SOURCETYPE, static_cast<uint32>(6));
        // Bit 3 of FT_ENCRYPTION *is* the type-6 claim, and it is the only thing on the
        // wire that separates a usable type-6 record from a dead one: a receiver drops
        // the source outright without it (DownloadQueue.cpp case 6; MFC
        // srchybrid/DownloadQueue.cpp:1590). Setting it here rather than trusting the
        // caller's byte means the tag can never contradict the type.
        cryptOptions = static_cast<uint8>(cryptOptions | 0x08);
        addCommonPortAndSize();
    } else if (p.firewalled && p.hasBuddy) {
        // Source type 3 (firewalled <=4GB) or 5 (firewalled >4GB): the buddy
        // relays the callback for us.
        tags.emplace_back(FT_SOURCETYPE, static_cast<uint32>(p.largeFile ? 5 : 3));
        tags.emplace_back(FT_SERVERIP, p.buddyIP);
        tags.emplace_back(FT_SERVERPORT, static_cast<uint32>(p.buddyUDPPort));
        tags.emplace_back(FT_BUDDYHASH, buddyHashToTagString(p.buddyHash));
        addCommonPortAndSize();
        pointerRecord = true;
    } else if (p.firewalled && !p.ipv6Hex.isEmpty() && p.hasFileSize) {
        // No IPv4 route, but a public IPv6: type 7, routes in tags (ipv6-spec §5.6).
        // bpv rides along when set: a pointer from an earlier buddy may still answer.
        // No type 7 with bpv alone — before a buddy there is no pointer to find (§5.6.1).
        // Was 3/5 w/o buddy tags, which made unfirewalled stock peers look up buddy 000…0.
        // Legacy switches drop 7. Size is a MUST, the type no longer carries it.
        sourceType = 7;
        pointerRecord = true;
        tags.emplace_back(FT_SOURCETYPE, static_cast<uint32>(7));
        cryptOptions = static_cast<uint8>(cryptOptions & ~0x08);
        addCommonPortAndSize();
    } else if (p.firewalled) {
        // Firewalled with neither a direct callback, a buddy nor an IPv6 — a published
        // source nobody can reach is worse than none. It also drops the HTTP Cache
        // chunks we hold, which *are* reachable: they sit on the cache server, not here.
        // ToDo: no dummy source can carry them out — a storing node stamps FT_SOURCEIP
        // from the UDP sender and refuses tcpPort 0, so the only opening is claiming a
        // type we cannot honour, and no searcher filters that back out. Spec §11.3.
        outCanPublish = false;
        return tags;
    } else {
        // Not firewalled: source type 1 (normal) or 4 (>4GB).
        tags.emplace_back(FT_SOURCETYPE, static_cast<uint32>(p.largeFile ? 4 : 1));
        addCommonPortAndSize();
    }

    tags.emplace_back(FT_ENCRYPTION, static_cast<uint32>(cryptOptions));

    // Intentional: on 3/5 too, not only 6: searchers learn QUIC before the hello; buddy path ignores it
    if (p.firewalled && p.natt != 0 && sourceType != 7)   // 7: no rendezvous, no NAT-T
        tags.emplace_back(QByteArrayLiteral(TAG_NATT), static_cast<uint32>(p.natt));

    // IPv6 (string-named hex tags, matching the reference CKadTagStr encoding) — lets a
    // v6-capable peer reach this source over IPv6. Additive: legacy peers skip them.
    if (!p.ipv6Hex.isEmpty())
        tags.emplace_back(QByteArrayLiteral(TAG_IPV6), p.ipv6Hex);
    if (!p.buddyIPv6Hex.isEmpty() && sourceType != 7)
        tags.emplace_back(QByteArrayLiteral(TAG_SERVINGBUDDYIPV6), p.buddyIPv6Hex);
    // Pointer route: current buddy at ~sourceID (ipv6-spec §5.6.1)
    if (p.pointerRoute && pointerRecord)
        tags.emplace_back(QByteArrayLiteral(TAG_BUDDYPOINTER), static_cast<uint32>(KAD_POINTER_VERSION));

    appendHttpCacheChunkTags(tags, p.httpCacheChunks);

    return tags;
}

std::vector<Tag> Search::buildPointerPublishTags(const SourcePublishParams& p)
{
    // ipv6-spec §5.6.1: plain type 3, no size — no legacy client searches this key
    std::vector<Tag> tags;
    if (!p.firewalled || p.directUDPCallback || !p.hasBuddy || p.buddyIP == 0 || p.buddyUDPPort == 0)
        return tags;
    tags.emplace_back(FT_SOURCETYPE, static_cast<uint32>(3));
    tags.emplace_back(FT_SERVERIP, p.buddyIP);
    tags.emplace_back(FT_SERVERPORT, static_cast<uint32>(p.buddyUDPPort));
    tags.emplace_back(FT_BUDDYHASH, buddyHashToTagString(p.buddyHash));
    tags.emplace_back(FT_SOURCEPORT, static_cast<uint32>(p.tcpPort));
    if (!p.useExternKadPort)
        tags.emplace_back(FT_SOURCEUPORT, static_cast<uint32>(p.internKadPort));
    tags.emplace_back(FT_ENCRYPTION, static_cast<uint32>(p.cryptOptions & ~0x08));
    return tags;
}

UInt128 Search::pointerKey(const UInt128& sourceID)
{
    // Bytewise NOT commutes with any byte order, so every UInt128 layout agrees
    UInt128 key(true);
    key.xorWith(sourceID);
    return key;
}

std::optional<Search::PointerHit> Search::acceptPointerRecord(
    const UInt128& answer, const TagList& info, const UInt128& expectedSource,
    uint32 expectedSourceIP)
{
    if (answer != expectedSource || expectedSourceIP == 0)
        return std::nullopt;
    uint8 type = 0;
    uint32 sourceIP = 0;
    PointerHit hit;
    bool hasHash = false;
    for (const auto& tag : info) {
        if (tag.isInt()) {
            switch (tag.nameId()) {
            case FT_SOURCETYPE: type = static_cast<uint8>(tag.intValue()); break;
            case FT_SOURCEIP:   sourceIP = tag.intValue(); break;
            case FT_SERVERIP:   hit.buddyIP = tag.intValue(); break;
            case FT_SERVERPORT: hit.buddyPort = static_cast<uint16>(tag.intValue()); break;
            default: break;
            }
        } else if (tag.isStr() && tag.nameId() == FT_BUDDYHASH) {
            hasHash = buddyHashFromTagString(tag.strValue(), hit.buddyHash.data());
        }
    }
    // Stamped FT_SOURCEIP binds the pointer to the file record's publisher (§5.6.2)
    if (type != 3 || sourceIP != expectedSourceIP || hit.buddyIP == 0 || hit.buddyPort == 0)
        return std::nullopt;
    // All-zero buddy ID = no buddy (§5.2)
    if (!hasHash || std::all_of(hit.buddyHash.begin(), hit.buddyHash.end(), [](uint8 b) { return b == 0; }))
        return std::nullopt;
    return hit;
}

QString Search::buddyHashToTagString(const UInt128& buddyID)
{
    uint8 raw[16];
    for (int i = 0; i < 4; ++i)
        qToLittleEndian<uint32>(buddyID.get32BitChunk(i), raw + i * 4);
    return md4str(raw);
}

bool Search::buddyHashFromTagString(const QString& str, uint8* outBuddyID)
{
    uint8 raw[16];
    if (!strmd4(str, raw))
        return false;
    // MFC copies the text into CUInt128 memory, then ToByteArray() (DownloadQueue.cpp:1578)
    for (int i = 0; i < 4; ++i)
        qToBigEndian<uint32>(qFromLittleEndian<uint32>(raw + i * 4), outBuddyID + i * 4);
    return true;
}

void Search::appendHttpCacheChunkTags(std::vector<Tag>& tags,
                                      const std::vector<eMule::HttpCacheOffer>& chunks)
{
    // Chunk descriptors travel as extra tags on our real source record. A stock storing
    // node keeps tags it does not recognise verbatim and serves them back
    // (srchybrid/kademlia/net/KademliaUDPListener.cpp:1370-1374,
    // srchybrid/kademlia/kademlia/Entry.cpp:162-186), and a stock *searcher* ignores
    // them — so this is additive in both directions.
    //
    // A word on FT_FILESIZE, which the caller does add. A stock storing node records it
    // and then serves the entry only when the searcher asked for that exact size
    // (srchybrid/kademlia/kademlia/Indexed.cpp:728). That is harmless *here* precisely
    // because these tags ride our real source record: the size published is the file's
    // own, and a searcher looking for that file asks with the same number. It would
    // only bite a record fabricated with a size that did not match the file — which is
    // one more reason this is an annotation on a genuine source rather than a synthetic
    // entry of its own. (This port's storer has no FT_FILESIZE case at all, so it keeps
    // m_size at 0 and serves regardless.)
    uint32 index = 0;
    for (const auto& chunk : chunks) {
        if (index >= KADHC_MAX_CHUNKS)
            break;

        // Only whole parts are ever published (docs/protocol/http-cache-spec.md §3.1),
        // which is what lets the lengths be derived on the far side instead of sent.
        // Anything else here is a bug on this side; skip it rather than publish a
        // record a conforming reader will reject.
        if (chunk.plainLength != eMule::kHttpCachePublishPartSize)
            continue;
        if (chunk.url.isEmpty() || chunk.url.size() > KADHC_MAX_URL_LEN)
            continue;
        if (chunk.key.size() + chunk.iv.size() != 48 || chunk.cipherSha256.size() != 32)
            continue;
        if (chunk.expiresAt == 0)
            continue;

        const QByteArray suffix = QByteArray::number(index);
        tags.emplace_back(QByteArrayLiteral(TAG_HC_PART) + suffix, chunk.partIndex);
        tags.emplace_back(QByteArrayLiteral(TAG_HC_URL) + suffix, chunk.url);
        tags.push_back(Tag::makeBsob(QByteArrayLiteral(TAG_HC_KEYIV) + suffix,
                                     chunk.key + chunk.iv));
        tags.push_back(Tag::makeBsob(QByteArrayLiteral(TAG_HC_SHA) + suffix,
                                     chunk.cipherSha256));
        tags.emplace_back(QByteArrayLiteral(TAG_HC_EXPIRES) + suffix, chunk.expiresAt);
        ++index;
    }
}

void Search::updateNodeLoad(uint8 load)
{
    m_totalLoad += load;
    ++m_totalLoadResponses;
}

bool Search::sentActionTo(uint32 ip, uint16 udpPort) const
{
    for (const auto& [dist, sent] : m_storeSent) {
        const auto it = m_tried.find(dist);
        if (it == m_tried.end() || !it->second)
            continue;
        if (it->second->address().toUint32() == ip && it->second->getUDPPort() == udpPort)
            return true;
    }
    return false;
}

uint32 Search::getAnswers() const
{
    if (m_fileIDs.empty())
        return m_answers;
    // MFC Search.cpp:1441-1447: every packet is answered, so average per node.
    if (m_keyStorePackets > 0)
        return static_cast<uint32>(uint64{m_answers} * m_keyStoreContacts / m_keyStorePackets);
    return m_answers / static_cast<uint32>((m_fileIDs.size() + 49) / 50);
}

uint32 Search::getNodeLoad() const
{
    if (m_totalLoadResponses == 0)
        return 0;
    return m_totalLoad / m_totalLoadResponses;
}

// ---------------------------------------------------------------------------
// Private methods
// ---------------------------------------------------------------------------

void Search::go(uint32 maxToSend)
{
    // Called when the search is started (maxToSend = kAlphaQuery = 3) or
    // jumpstarted (maxToSend = kJumpstartMaxSend = 1).
    // MFC's Go() sends ALPHA_QUERY on initial start; JumpStart() sends 1.
    if (m_stopping)
        return;

    // MFC Go() lines 169-177: if possible map is empty, repopulate from
    // routing table with maxType=3 (includes type-3 nodes.dat contacts that
    // haven't responded to HELLO yet).  If still empty, just return without
    // stopping — JumpStart will retry later.
    if (m_possible.empty()) {
        uint32 rtContacts = 0;
        if (auto* rz = Kademlia::getInstanceRoutingZone())
            rtContacts = rz->getNumContacts();
        logKad(QStringLiteral("Kad search %1: go() — possible map empty, routing table has %2 contacts")
                   .arg(argStr(m_searchID), argStr(rtContacts)));
        UInt128 distance(RoutingZone::localKadId());
        distance.xorWith(m_target);
        if (auto* rz = Kademlia::getInstanceRoutingZone()) {
            // setInUse=true (MFC Go(), Search.cpp:172): without pinning, the
            // routing zone can free a contact that is still sitting untried in
            // m_possible, leaving us with a dangling pointer.
            rz->getClosestTo(3, m_target, distance, 50, m_possible, true, true);
            pinFetchedContacts(m_possible);
        }
        // Remove contacts already in m_tried to avoid resending
        for (auto it = m_possible.begin(); it != m_possible.end(); ) {
            if (m_tried.count(it->first) > 0)
                it = m_possible.erase(it);
            else
                ++it;
        }
        if (m_possible.empty())
            return;  // Still empty — just return, don't stop (MFC behavior)
    }

    // Convergence: K contacts have responded and no untried one is closer than the
    // K-th of them. Comparing with the single closest stopped the walk while most of
    // the K closest nodes were still unasked, so they never got the action packet.
    // A buddy search walks on until it has enough nodes to ask.
    // Below kSearchMinContacts the walk goes on through contacts that are not closer:
    // the K that answered may all come from one cluster handing out its own members.
    const uint32 needed = m_type == SearchType::FindBuddy ? kSearchFindBuddyRequests : kK;
    if (!m_possible.empty() && m_responded.size() >= needed
        && m_tried.size() >= kSearchMinContacts) {
        const UInt128 kthResponded = std::next(m_responded.begin(), needed - 1)->first;
        const UInt128 closestPossible = m_possible.begin()->first;
        if (!(closestPossible < kthResponded)) {
            m_endReason = "converged";
            prepareToStop();
            return;
        }
    }

    // A bucket refresh asks one node (MFC Search.cpp:186).
    if (m_type == SearchType::Node)
        maxToSend = 1;

    // Send FindValue to the closest untried contacts
    uint32 sent = 0;
    auto it = m_possible.begin();
    while (it != m_possible.end() && sent < maxToSend) {
        Contact* contact = it->second;
        auto curIt = it++;

        if (!sendFindValue(contact))
            continue;                       // IP out of budget: next candidate
        m_tried[curIt->first] = contact;
        m_possible.erase(curIt);
        ++sent;
    }
}

void Search::processResponse(uint32 fromIP, uint16 fromPort, const ContactArray& results,
                             const KadUDPKey& senderKey)
{
    // Take ownership of every contact the UDP listener allocated for us, before
    // any early return can drop them. They are freed in the destructor.
    // MFC Search.cpp:322-323.
    m_deleteList.insert(m_deleteList.end(), results.begin(), results.end());

    m_lastResponse = time(nullptr);

    // Find the responding contact in m_tried. MFC resolves the sender *before*
    // the size check (Search.cpp:326-341) because the check needs its identity.
    // m_tried contains all contacted nodes; m_responded tracks who replied.
    UInt128 uFromDistance;
    Contact* pFromContact = nullptr;
    for (auto it = m_tried.begin(); it != m_tried.end(); ++it) {
        Contact* c = it->second;
        if (c->address().toUint32() == fromIP && c->getUDPPort() == fromPort) {
            uFromDistance = it->first;
            pFromContact = c;
            break;
        }
    }

    // Validate response size (MFC Search.cpp:341-344).
    // Reject nodes sending more contacts than requested (protocol violation / malicious).
    {
        uint8 expected = getRequestContactCount();
        // The raised KADEMLIA_FIND_VALUE_MORE budget applies only to the one
        // contact we actually asked for more nodes — MFC compares pointer
        // identity. Testing merely that *a* more-nodes request is outstanding
        // let any other peer over-answer at the same time.
        if (results.size() > expected
            && !(m_requestedMoreNodesContact != nullptr
                 && m_requestedMoreNodesContact == pFromContact
                 && results.size() <= KADEMLIA_FIND_VALUE_MORE)) {
            logKad(QStringLiteral("Kad search %1: node %2:%3 sent %4 contacts (expected <= %5), ignoring")
                       .arg(argStr(m_searchID), argStr(ipToString(fromIP)), argStr(fromPort),
                            argStr(results.size()), argStr(expected)));
            return;
        }
    }

    // Keep the responder's key for us. RES-learned contacts start with key 0,
    // so without this our publishes reach them unverified (audit 9c). Only fills
    // a missing key, and only on contacts this search owns: a keyed routing-table
    // contact refuses updates without that key, so a spoofed RES could lock out
    // the real node. A forged key just reads as invalid, same as key 0. Not in MFC.
    if (pFromContact && !senderKey.isEmpty()
        && pFromContact->getUDPKey().getKeyValue(senderKey.ip()) == 0
        && std::ranges::find(m_deleteList, pFromContact) != m_deleteList.end())
        pFromContact->setUDPKey(senderKey);

    // SafeKad: validate responding contact and record response time
    if (pFromContact) {
        // Record response time for FastKad adaptive timeout
        auto sentIt = m_requestSentTimes.find(pFromContact->getClientID());
        if (sentIt != m_requestSentTimes.end()) {
            auto elapsed = std::chrono::steady_clock::now() - sentIt->second;
            double ms = std::chrono::duration<double, std::milli>(elapsed).count();
            if (auto* fk = Kademlia::getInstanceFastKad())
                fk->addResponseTime(fromIP, ms);
            m_requestSentTimes.erase(sentIt);
        }
        // Check if this node is bad (may have changed identity since we sent the request)
        if (auto* sk = Kademlia::getInstanceSafeKad()) {
            if (sk->isBadNode(fromIP, fromPort, pFromContact->getClientID(),
                              pFromContact->getVersion(), true, false)) {
                logKad(QStringLiteral("Kad search %1: SafeKad rejected response from %2:%3")
                           .arg(argStr(m_searchID), argStr(ipToString(fromIP)), argStr(fromPort)));
                return;
            }
        }
        // It answered a request we addressed to this ID: seen, with a real address.
        if (theApp.kadNodeCensus)
            theApp.kadNodeCensus->noteContacted(pFromContact->getClientID(), pFromContact->address());
    }

    // One summary line at the end (~Search), not one per answer
    ++m_logResponses;
    m_logContacts += static_cast<uint32>(results.size());
    if (!pFromContact)
        ++m_logStrangers;

    // Firewall-check responses are handed to the UDP firewall tester by the
    // listener (process_KADEMLIA2_RES). The search itself must NOT query these
    // contacts — contacting them opens the NAT mapping and invalidates the
    // firewall verdict ("this will of course cripple the search but that's not
    // the point"). Count the answer and stop here. The contacts are already
    // owned by m_deleteList above, so returning frees them. MFC Search.cpp:346-373.
    if (m_type == SearchType::NodeFwCheckUDP) {
        ++m_answers;
        // Show on the graph that the contact answered (MFC Search.cpp:367)
        if (m_lookupHistory)
            m_lookupHistory->contactReceived(nullptr, pFromContact, UInt128(), true);
        return;
    }

    // A bucket refresh only wants the answer's contacts in the routing table, which
    // the listener has done. Emptying the candidates lets the next jump-start stop
    // the search. MFC Search.cpp:346-363.
    if (m_type == SearchType::Node) {
        ++m_answers;
        // Results go to the graph only (MFC Search.cpp:356-358)
        if (m_lookupHistory) {
            for (auto* contact : results) {
                const UInt128 dist = contact->getDistance();
                m_lookupHistory->contactReceived(contact, pFromContact, dist, dist < uFromDistance, true);
            }
        }
        m_possible.clear();
        return;
    }

    // Everything below ingests the sender's contact list into this search, so it
    // runs only for a sender we actually queried. MFC wraps the whole block in
    // `if (pFromContact != NULL)` (Search.cpp:375). Without this an unsolicited
    // response — needing only to slip past the out-track list — could seed
    // m_possible with contacts the search would then go and query.
    if (pFromContact == nullptr) {
        ++m_totalRequestAnswers;
        return;
    }

    static const UInt128 zero(uint32{0});
    // NodeSpecial: if the responding contact itself is the exact target node ID,
    // notify the requester immediately and stop without querying further.
    if (m_type == SearchType::NodeSpecial && m_nodeSpecialSearchRequester && uFromDistance == zero) {
        m_responded[uFromDistance] = false;
        ++m_totalRequestAnswers;
        ++m_answers;
        const uint32 ip = pFromContact->address().toUint32();
        const uint16 tcpPort = pFromContact->getTCPPort();
        auto* req = std::exchange(m_nodeSpecialSearchRequester, nullptr);
        prepareToStop();
        req->kadSearchIPByNodeIDResult(KadClientSearchResult::Succeeded, ip, tcpPort);
        return;
    }

    // Anti-spam: reject duplicate IPs and limit to 2 per /24 subnet (MFC Search.cpp:379-423).
    std::map<uint32, uint32> receivedIPs;
    std::map<uint32, uint32> receivedSubnets;
    receivedIPs[fromIP] = 1;             // node must not answer with itself
    receivedSubnets[fromIP & ~0xFFu] = 1;

    bool providedCloserContacts = false;
    bool historyCloser = false;   // MFC sets it before the filters below
    Contact* nodeSpecialFreshMatch = nullptr;

    for (auto* contact : results) {
        // Every listed contact goes to the graph, filtered or not (MFC Search.cpp:391-395)
        if (m_lookupHistory) {
            if (contact->getDistance() < uFromDistance)
                historyCloser = true;
            m_lookupHistory->contactReceived(contact, pFromContact, contact->getDistance(), historyCloser);
        }

        // Dedup by distance key (MFC Search.cpp:399-400).
        // m_tried contains ALL contacted nodes (responded or not), so checking
        // m_tried + m_possible covers everything. m_best entries are always also
        // in m_tried, so no separate m_best check needed.
        // Rejected contacts are NOT deleted here — m_deleteList owns them all.
        UInt128 dist = contact->getDistance();
        const bool isFreshNodeSpecialMatch =
            m_type == SearchType::NodeSpecial
            && m_nodeSpecialSearchRequester != nullptr
            && dist == zero
            && m_responded.count(zero) == 0
            && [&] {
                   auto tit = m_tried.find(zero);
                   if (tit == m_tried.end())
                       return false;
                   return tit->second->address() != contact->address()
                          || tit->second->getTCPPort() != contact->getTCPPort();
               }();
        if (!isFreshNodeSpecialMatch && (m_tried.count(dist) > 0 || m_possible.count(dist) > 0))
            continue;

        // Reject duplicate IPs (MFC Search.cpp:403-407)
        if (receivedIPs.count(contact->address().toUint32()) > 0)
            continue;
        receivedIPs[contact->address().toUint32()] = 1;

        // Limit to 2 IPs per /24 subnet (MFC Search.cpp:412-423)
        uint32 subnetIP = contact->address().toUint32() & ~0xFFu;
        if (!contact->address().isLan()) {
            auto sit = receivedSubnets.find(subnetIP);
            if (sit != receivedSubnets.end()) {
                if (sit->second >= 2)
                    continue;
                ++sit->second;
            } else {
                receivedSubnets[subnetIP] = 1;
            }
        }

        if (dist < uFromDistance)
            providedCloserContacts = true;

        if (isFreshNodeSpecialMatch) {
            if (!nodeSpecialFreshMatch)
                nodeSpecialFreshMatch = contact;
            continue;
        }

        // Add to possible contacts
        m_possible[contact->getDistance()] = contact;
    }

    // Record response in m_responded (keyed by distance, matching MFC m_mapResponded).
    m_responded[uFromDistance] = providedCloserContacts;

    ++m_totalRequestAnswers;

    // Count each answering node for complete-node and special searches so the
    // early-finish gate (SearchManager) can fire once enough have replied. It was
    // never incremented, so a bootstrap NODECOMPLETE always burned the full 45 s
    // node lifetime before setPublish(true) instead of finishing ~10 s after 10
    // answers. MFC Search.cpp:460.
    if (m_type == SearchType::NodeComplete || m_type == SearchType::NodeSpecial)
        ++m_answers;

    // NodeSpecial: check if exact match (distance 0) was found BEFORE auto-querying
    // closer contacts (toAutoQuery would otherwise erase dist==0 from m_possible
    // and keep sending unnecessary queries). Matches MFC Search.cpp:878-885.
    if (m_type == SearchType::NodeSpecial && m_nodeSpecialSearchRequester) {
        Contact* match = nodeSpecialFreshMatch;
        if (!match) {
            if (auto itZero = m_possible.find(zero); itZero != m_possible.end())
                match = itZero->second;
        }
        if (match != nullptr) {
            const uint32 ip = match->address().toUint32();
            const uint16 tcpPort = match->getTCPPort();
            auto* req = std::exchange(m_nodeSpecialSearchRequester, nullptr);
            prepareToStop();
            req->kadSearchIPByNodeIDResult(KadClientSearchResult::Succeeded, ip, tcpPort);
            return;
        }
    }

    // Auto-query closer contacts using persistent m_best (MFC Search.cpp:429-452).
    // m_best tracks the top ALPHA_QUERY closest contacts discovered so far.
    // When a new contact closer than the responder makes it into the top set,
    // it's immediately queried — dramatically speeding up convergence.
    if (pFromContact != nullptr && !m_stopping) {
        // Collect contacts to auto-query first, then erase from m_possible
        // (avoid iterator invalidation during range-for).
        ContactMap toAutoQuery;
        for (auto& [dist, contact] : m_possible) {
            if (!(dist < uFromDistance))
                break;  // m_possible sorted by distance; stop once past responder
            if (m_tried.count(dist) > 0)
                continue;  // already tried

            // Check if this contact fits in the top ALPHA_QUERY (MFC m_mapBest)
            bool isTop = (m_best.size() < kAlphaQuery);
            if (!isTop) {
                auto itLast = std::prev(m_best.end());
                if (dist < itLast->first) {
                    m_best.erase(itLast);
                    isTop = true;
                }
            }
            if (isTop) {
                m_best[dist] = contact;
                toAutoQuery[dist] = contact;
            }
        }
        for (auto& [dist, contact] : toAutoQuery) {
            if (!sendFindValue(contact))
                continue;                   // stays in m_possible for a later round
            m_tried[dist] = contact;
            m_possible.erase(dist);
        }
    }
}

void Search::processResult(const UInt128& answer, TagList& info, uint32 fromIP, uint16 fromPort)
{
    // A keyword search that hit its total keeps getting answers until it is
    // deleted; drop them so a flood can't push past the cap. Not MFC.
    if (m_type == SearchType::Keyword && m_stopping && m_answers >= kSearchKeywordTotal)
        return;

    const uint32 answersBefore = m_answers;
    switch (m_type) {
    case SearchType::File:
        processResultFile(answer, info);
        break;
    case SearchType::Keyword:
        processResultKeyword(answer, info, fromIP, fromPort);
        break;
    case SearchType::Notes:
        processResultNotes(answer, info);
        break;
    default:
        // Store, node and buddy searches ask for no results. MFC has no such arm.
        break;
    }
    // MFC Search.cpp:903-905
    if (m_lookupHistory && m_answers > answersBefore)
        m_lookupHistory->contactRespondedKeyword(fromIP, fromPort, m_answers - answersBefore);
}

void Search::processResultFile(const UInt128& answer, TagList& info)
{
    if (isSizeProbe()) {
        processSizeProbeResult(answer, info);
        return;
    }
    if (isSourceCount()) {
        processSourceCountResult(answer, info);
        return;
    }
    if (isPointerLookup()) {
        processPointerResult(answer, info);
        return;
    }

    // Extract source information from tags (MFC Search.cpp:915-948)
    uint32 sourceIP = 0;
    uint16 sourcePort = 0;
    uint16 udpPort = 0;
    uint8 sourceType = 0;
    uint32 buddyIP = 0;
    uint16 buddyPort = 0;
    uint8 cryptOptions = 0;

    // Kad tags use numeric IDs (single-byte names → nameId), not string names.
    for (const auto& tag : info) {
        if (!tag.isInt())
            continue;
        switch (tag.nameId()) {
        case FT_SOURCEIP:    sourceIP      = tag.intValue();                      break;
        case FT_SOURCEPORT:  sourcePort    = static_cast<uint16>(tag.intValue()); break;
        case FT_SOURCEUPORT: udpPort       = static_cast<uint16>(tag.intValue()); break;
        case FT_SOURCETYPE:  sourceType    = static_cast<uint8>(tag.intValue());  break;
        case FT_SERVERIP:    buddyIP       = tag.intValue();                      break;
        case FT_SERVERPORT:  buddyPort     = static_cast<uint16>(tag.intValue()); break;
        case FT_ENCRYPTION:  cryptOptions  = static_cast<uint8>(tag.intValue());  break;
        default: break;
        }
    }

    // FT_BUDDYHASH is a string tag (hex MD4), not int — parse separately (MFC Search.cpp:941-946)
    uint8 parsedBuddyHash[16]{};
    bool hasBuddyHash = false;
    for (const auto& tag : info) {
        if (tag.isStr() && tag.nameId() == FT_BUDDYHASH) {
            if (buddyHashFromTagString(tag.strValue(), parsedBuddyHash))
                hasBuddyHash = true;
            break;
        }
    }

    // Handle source types — MFC Search.cpp:952-962, DownloadQueue.cpp:1529-1601
    uint8 buddyHash[16]{};
    switch (sourceType) {
    case 4:
    case 1:
        // Non-firewalled users (MFC DownloadQueue.cpp:1530-1548)
        break;
    case 5:
    case 3:
        // Firewalled with buddy callback (MFC DownloadQueue.cpp:1553-1582)
        if (hasBuddyHash)
            std::memcpy(buddyHash, parsedBuddyHash, 16);
        break;
    case 6:
        // Direct UDP callback (MFC DownloadQueue.cpp:1584-1601)
        break;
    case 7:
        // Not MFC: routes in tags (ipv6-spec §5.6). Buddy tags ignored, never looked up.
        buddyIP = 0;
        buddyPort = 0;
        break;
    case 2:
        // MFC DownloadQueue.cpp:1550: "Don't use this type... Some clients will process it wrong."
        return;
    default:
        logKad(QStringLiteral("Kad search %1: skipping unknown source type %2 from %3")
                   .arg(argStr(m_searchID), argStr(sourceType), argStr(answer.toHexString())));
        return;
    }

    ++m_answers; // Only count accepted types (MFC Search.cpp:958)

    // IPv6 source tags — string-named hex, decoded like FT_BUDDYHASH via strmd4.
    // Present when the source is reachable over IPv6 (any accepted type).
    uint8 sourceIPv6[16]{};
    uint8 buddyIPv6Bytes[16]{};
    bool hasSourceIPv6 = false;
    bool hasBuddyIPv6 = false;
    uint8 natt = 0;
    uint8 pointerVersion = 0;
    for (const auto& tag : info) {
        if (tag.nameId() != 0)
            continue;
        if (tag.isInt() && tag.name() == QByteArrayLiteral(TAG_NATT)) {
            if (sourceType == 3 || sourceType == 5 || sourceType == 6)
                natt = static_cast<uint8>(tag.intValue());
            continue;
        }
        if (tag.isInt() && tag.name() == QByteArrayLiteral(TAG_BUDDYPOINTER)) {
            if (sourceType == 3 || sourceType == 5 || sourceType == 7)
                pointerVersion = static_cast<uint8>(tag.intValue());
            continue;
        }
        if (!tag.isStr())
            continue;
        if (tag.name() == QByteArrayLiteral(TAG_IPV6))
            hasSourceIPv6 = strmd4(tag.strValue(), sourceIPv6);
        else if (tag.name() == QByteArrayLiteral(TAG_SERVINGBUDDYIPV6) && sourceType != 7)
            hasBuddyIPv6 = strmd4(tag.strValue(), buddyIPv6Bytes);
    }

    // Report via callback to DownloadQueue
    const auto& cb = Kademlia::kadSourceResultCallback();
    if (cb) {
        // Pass the search target (= file hash) and the answer (= source client hash).
        // MFC publishes GetClientHash() (the ED2K user hash) as the source ID in
        // PUBLISH_SOURCE, NOT GetKadID().  So the answer IS the correct user hash
        // and toByteArray() recovers the original bytes for encryption key derivation.
        uint8 fileHash[16];
        m_target.toByteArray(fileHash);
        uint8 sourceClientHash[16];
        answer.toByteArray(sourceClientHash);

        Kademlia::KadSourceResult result;
        result.searchID   = m_searchID;
        result.fileHash   = fileHash;
        result.ip         = sourceIP;
        result.tcpPort    = sourcePort;
        result.udpPort    = udpPort;
        result.buddyIP    = buddyIP;
        result.buddyPort  = buddyPort;
        result.buddyCrypt = cryptOptions;
        result.sourceType = sourceType;
        result.buddyHash  = buddyHash;
        result.clientHash = sourceClientHash;
        result.sourceIPv6 = hasSourceIPv6 ? sourceIPv6 : nullptr;
        result.buddyIPv6  = hasBuddyIPv6 ? buddyIPv6Bytes : nullptr;
        result.natt       = natt;
        result.pointerVersion = pointerVersion;
        result.httpCacheChunks = parseHttpCacheChunkTags(info, fileHash);

        cb(result);
    }
    // counted in m_answers; the search's end line has the total
}

std::vector<eMule::HttpCacheOffer>
Search::parseHttpCacheChunkTags(const TagList& info, const uint8* fileHash)
{
    std::vector<eMule::HttpCacheOffer> chunks;

    // The chunk tags are string-named, so they are invisible to the integer switch
    // above: Tag::nameId() is 0 for every one of them, and the IPv6 loop only looks at
    // tags where isStr() holds, which the blob and integer members here do not.
    // They need their own pass keyed on the name.
    for (uint32 index = 0; index < KADHC_MAX_CHUNKS; ++index) {
        const QByteArray suffix = QByteArray::number(index);
        const QByteArray namePart    = QByteArrayLiteral(TAG_HC_PART) + suffix;
        const QByteArray nameUrl     = QByteArrayLiteral(TAG_HC_URL) + suffix;
        const QByteArray nameKeyIv   = QByteArrayLiteral(TAG_HC_KEYIV) + suffix;
        const QByteArray nameSha     = QByteArrayLiteral(TAG_HC_SHA) + suffix;
        const QByteArray nameExpires = QByteArrayLiteral(TAG_HC_EXPIRES) + suffix;

        eMule::HttpCacheOffer offer;
        QByteArray keyIv;
        bool sawPart = false;
        bool sawExpires = false;

        for (const auto& tag : info) {
            if (tag.nameId() != 0)
                continue;
            const QByteArray& name = tag.name();

            if (name == namePart && tag.isInt()) {
                offer.partIndex = static_cast<uint32>(tag.intValue());
                sawPart = true;
            } else if (name == nameUrl && tag.isStr()) {
                offer.url = tag.strValue();
            } else if (name == nameKeyIv && (tag.isBsob() || tag.isBlob())) {
                keyIv = tag.blobValue();
            } else if (name == nameSha && (tag.isBsob() || tag.isBlob())) {
                offer.cipherSha256 = tag.blobValue();
            } else if (name == nameExpires && tag.isInt()) {
                offer.expiresAt = static_cast<uint32>(tag.intValue());
                sawExpires = true;
            }
        }

        // A gap ends the run: the publisher writes indices 0..n-1 with no holes, so an
        // absent index means there are no more, not that one is missing.
        if (!sawPart)
            break;

        if (!sawExpires || offer.url.isEmpty() || offer.url.size() > KADHC_MAX_URL_LEN)
            continue;
        if (keyIv.size() != 48 || offer.cipherSha256.size() != 32)
            continue;

        offer.key = keyIv.left(32);
        offer.iv  = keyIv.mid(32);

        // Only whole parts are ever published, which is why the lengths are derived
        // here rather than trusted from the record — there is nothing for a publisher
        // to lie about. docs/protocol/http-cache-spec.md §3.1.
        offer.plainLength  = eMule::kHttpCachePublishPartSize;
        offer.cipherLength = eMule::kHttpCacheCipherMax;

        if (fileHash)
            std::memcpy(offer.fileHash.data(), fileHash, offer.fileHash.size());

        if (!offer.isWellFormed())
            continue;

        chunks.push_back(std::move(offer));
    }

    return chunks;
}

void Search::processResultKeyword(const UInt128& answer, TagList& info, uint32 fromIP, uint16 fromPort)
{
    // Extract file metadata from tags
    QString fileName;
    uint64 fileSize = 0;
    QString fileType;
    uint32 sources = 0;
    uint32 completeSources = 0;
    bool hasFileName = false;
    bool hasFileSize = false;

    for (const auto& tag : info) {
        switch (tag.nameId()) {
        case FT_FILENAME:
            if (tag.isStr()) {
                fileName = tag.strValue();
                hasFileName = true;
            }
            break;
        case FT_FILESIZE:
            // int, uint64 or BSOB(8); MFC bFileSize = (uSize > 0)
            if (const uint64 v = io::fileSizeTagValue(tag); v > 0) {
                fileSize = v;
                hasFileSize = true;
            }
            break;
        case FT_FILESIZE_HI:
            if (tag.isInt())
                fileSize |= static_cast<uint64>(tag.intValue()) << 32;
            break;
        case FT_FILETYPE:
            if (tag.isStr())
                fileType = tag.strValue();
            break;
        case FT_SOURCES:
            if (tag.isInt())
                sources = tag.intValue();
            break;
        case FT_COMPLETE_SOURCES:
            if (tag.isInt())
                completeSources = tag.intValue();
            break;
        default:
            break;
        }
    }

    // Filter the result against what we actually asked for. Remote nodes are
    // supposed to do this, but nothing forces them to — a sloppy or hostile node
    // can return anything indexed under the keyword hash.
    // MFC Search.cpp:1151-1176.

    // 1. Without a name or size there is nothing usable here.
    if (!hasFileName || !hasFileSize || fileName.isEmpty()) {
        logKad(QStringLiteral("Kad search %1: dropping keyword result from %2:%3 — missing name or size")
                   .arg(argStr(m_searchID), argStr(ipToString(fromIP)), argStr(fromPort)));
        return;
    }

    // 2. Every word we searched for must appear in the returned name.
    if (!m_words.empty()) {
        std::vector<QString> nameWords;
        getWords(fileName, nameWords);
        for (const auto& want : m_words) {
            bool found = false;
            for (const auto& have : nameWords) {
                if (have.compare(want, Qt::CaseInsensitive) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                logKad(QStringLiteral("Kad search %1: dropping \"%2\" from %3:%4 — missing keyword \"%5\"")
                           .arg(argStr(m_searchID), argStr(fileName), argStr(ipToString(fromIP)), argStr(fromPort), argStr(want)));
                return;
            }
        }
    }

    // 3. Re-verify the full boolean expression we published in the request.
    //    Built lazily from the same blob we sent (MFC Search.cpp:1171-1175).
    if (!m_searchTerm && !m_searchTermsData.isEmpty()) {
        SafeMemFile termFile(reinterpret_cast<const uint8*>(m_searchTermsData.constData()),
                             static_cast<uint32>(m_searchTermsData.size()));
        m_searchTerm = KademliaUDPListener::createSearchExpressionTree(termFile, 0);
    }
    if (m_searchTerm) {
        // Reuse the same matcher the serving side uses, so what we accept and
        // what we serve can't drift apart.
        KeyEntry candidate;
        candidate.setFileName(fileName);
        candidate.m_size = fileSize;
        for (const auto& tag : info)
            candidate.addTag(tag);
        if (!candidate.startSearchTermsMatch(*m_searchTerm)) {
            logKad(QStringLiteral("Kad search %1: dropping \"%2\" from %3:%4 — fails search expression")
                       .arg(argStr(m_searchID), argStr(fileName), argStr(ipToString(fromIP)), argStr(fromPort)));
            return;
        }
    }

    // Availability is nonsense above this bound — treat as unknown. MFC Search.cpp:1108.
    if (sources > 65500)
        sources = 0;

    // Resolve the responder's protocol version to gate version-specific tags.
    uint8 senderVersion = 0;
    for (const auto& [dist, c] : m_tried) {
        if (c && c->address().toUint32() == fromIP && c->getUDPPort() == fromPort) {
            senderVersion = c->getVersion();
            break;
        }
    }

    // Import media/format metadata (and version-gated publish-info / AICH-result)
    // so the result carries bitrate/length/codec/artist/album like an ED2K hit.
    // MFC Search.cpp:1091-1147,1184-1194 (with the version gates at :1110,1127).
    TagList metaTags;
    for (const auto& tag : info) {
        switch (tag.nameId()) {
        case FT_MEDIA_ARTIST:
        case FT_MEDIA_ALBUM:
        case FT_MEDIA_TITLE:
        case FT_MEDIA_LENGTH:
        case FT_MEDIA_BITRATE:
        case FT_MEDIA_CODEC:
            metaTags.push_back(tag);
            continue;
        default:
            break;
        }
        const QByteArray key = Entry::tagLookupKey(tag);
        if (key == QByteArrayLiteral(TAG_FILEFORMAT)) {
            metaTags.push_back(tag);
        } else if (key == QByteArrayLiteral(TAG_PUBLISHINFO)) {
            if (senderVersion >= KADEMLIA_VERSION6_49aBETA)   // MFC Search.cpp:1110-1111
                metaTags.push_back(tag);
        } else if (key == QByteArrayLiteral(TAG_KADAICHHASHRESULT)) {
            if (senderVersion >= KADEMLIA_VERSION9_50a)        // MFC Search.cpp:1127-1128
                metaTags.push_back(tag);
        }
    }

    ++m_answers;   // the search's end line has the total

    // Report via callback to SearchList
    const auto& cb = Kademlia::kadKeywordResultCallback();
    if (cb) {
        uint8 fileHash[16];
        answer.toByteArray(fileHash);
        cb(m_searchID, fileHash, fileName, fileSize, fileType, sources, completeSources, metaTags,
           fromIP);
    }

}

void Search::processResultNotes(const UInt128& answer, TagList& info)
{
    ++m_answers;

    // Extract notes information from tags
    QString fileName;
    uint8 rating = 0;
    QString comment;

    // Comments are published under TAG_DESCRIPTION (0x0B), which arrives as a
    // one-byte tag name — NOT FT_FILECOMMENT (0xF6). Reading FT_FILECOMMENT meant
    // received comments were silently dropped. MFC Search.cpp:980.
    constexpr uint8 kTagDescription = 0x0B; // TAG_DESCRIPTION
    for (const auto& tag : info) {
        switch (tag.nameId()) {
        case FT_FILENAME:
            if (tag.isStr())
                fileName = tag.strValue();
            break;
        case FT_FILERATING:
            // Read the rating raw. The old `& 0xFF) >> 1` halved it while the
            // publish side sent it unshifted, so a rating of 1–5 was received as
            // 0–2. MFC applies no shift on either side (Search.cpp:781,1005).
            if (tag.isInt())
                rating = static_cast<uint8>(tag.intValue() & 0xFF);
            break;
        case kTagDescription:
            if (tag.isStr()) {
                comment = tag.strValue();
                // Cap runaway comments. MFC Search.cpp:999-1003.
                if (comment.size() > MAXFILECOMMENTLEN)
                    comment.truncate(MAXFILECOMMENTLEN);
            }
            break;
        default:
            break;
        }
    }

    // Drop the whole result if the filename or comment matches the abuse filter
    // ('|'-separated, already lower-case). MFC Search.cpp:981-994.
    const QString filter = thePrefs.commentFilter();
    if (!filter.isEmpty()) {
        const auto matches = [&](const QString& text) {
            if (text.isEmpty())
                return false;
            const QString lower = text.toLower();
            const auto tokens = filter.split(QLatin1Char('|'), Qt::SkipEmptyParts);
            for (const QString& tok : tokens)
                if (lower.contains(tok.toLower()))
                    return true;
            return false;
        };
        if (matches(fileName) || matches(comment))
            return;
    }

    // Report via callback. For a notes search the search target IS the file hash;
    // `answer` is the note publisher's source ID (used downstream to dedup results).
    const auto& cb = Kademlia::kadNotesResultCallback();
    if (cb) {
        uint8 fileHash[16];
        m_target.toByteArray(fileHash);
        uint8 publisherId[16];
        answer.toByteArray(publisherId);
        cb(m_searchID, fileHash, publisherId, fileName, rating, comment);
    }

    logKad(QStringLiteral("Kad search %1: got notes result %2, rating=%3")
               .arg(argStr(m_searchID), argStr(answer.toHexString()), argStr(rating)));
}

void Search::jumpStart()
{
    if (m_stopping) {
        // Store packets held for budget go out as it refills, until the search is deleted
        if (m_storeDeferred)
            storePacket(true);
        return;
    }

    time_t now = time(nullptr);

    // Check if search has expired
    time_t lifetime = static_cast<time_t>(getLifetime());
    if ((now - m_created) > lifetime) {
        m_endReason = "lifetime over";
        prepareToStop();
        return;
    }

    // Adaptive cooldown: use FastKad estimate for find operations, fixed 3s for store.
    time_t cooldown = kSearchJumpstartCooldown;
    if (m_type != SearchType::StoreFile && m_type != SearchType::StoreKeyword
        && m_type != SearchType::StoreNotes)
    {
        if (auto* fk = Kademlia::getInstanceFastKad()) {
            double estMs = fk->getEstMaxResponseTimeMs();
            time_t estSec = static_cast<time_t>(estMs / 1000.0) + 1;
            if (estSec > 0 && estSec < 10)
                cooldown = estSec;
        }
    }
    if ((now - m_lastResponse) < cooldown)
        return;

    // If we ran out of contacts, stop search (MFC Search.cpp:268-270).
    if (m_possible.empty()) {
        prepareToStop();
        return;
    }

    // Dead-node detection (MFC Search.cpp:277-293):
    // For FIND_VALUE searches (return 2 contacts), if the closest tried contacts
    // are all dead, ask a responding contact for MORE nodes (11 instead of 2/4).
    // m_tried contains ALL contacted nodes; m_responded tracks which ones replied.
    if (m_requestedMoreNodesContact == nullptr
        && getRequestContactCount() == KADEMLIA_FIND_VALUE
        && m_tried.size() >= 3u * KADEMLIA_FIND_VALUE) {
        auto itTried = m_tried.begin();
        bool closestAreDead = true;
        for (int i = 0; i < KADEMLIA_FIND_VALUE && itTried != m_tried.end(); ++i, ++itTried) {
            if (m_responded.count(itTried->first) > 0) {
                closestAreDead = false;
                break;
            }
        }
        if (closestAreDead) {
            // Find first responded contact further out to re-ask for more
            for (; itTried != m_tried.end(); ++itTried) {
                if (m_responded.count(itTried->first) > 0) {
                    logKad(QStringLiteral("Kad search %1: closest FIND_VALUE nodes dead, re-asking for more")
                               .arg(m_searchID));
                    sendFindValue(itTried->second, true);
                    return;
                }
            }
        }
    }

    // Send a single packet to unstick a stalled search (MFC sends 1 per jumpstart).
    go(kJumpstartMaxSend);

    // Stream a single action/publish packet to the next-closest responded contact
    // this cycle, so keyword/source/notes results and store packets flow during
    // the search instead of bursting at stop (MFC JumpStart→StorePacket, one
    // contact per ~3 s stall cycle). Any not streamed by convergence are flushed
    // in prepareToStop(). No-op for pure node searches. go() may have called
    // prepareToStop() → storePacket(true) already; m_storeSent then makes this a
    // no-op.
    storePacket(false);
}

void Search::pinFetchedContacts(const ContactMap& fetched)
{
    // getClosestTo(setInUse=true) already called incUse() on every entry it
    // returned. Record them so the destructor can release exactly one reference
    // each (MFC Go(), Search.cpp:178-183). go() may re-seed m_possible from the
    // routing table more than once, so a contact can come back already pinned —
    // drop the surplus reference rather than leaking it.
    for (const auto& [dist, contact] : fetched) {
        if (!contact)
            continue;
        auto [it, inserted] = m_inUse.try_emplace(dist, contact);
        if (!inserted)
            contact->decUse();
        // Routing-table seeds for the lookup graph (MFC Go(), Search.cpp:174-175)
        if (m_lookupHistory)
            m_lookupHistory->contactReceived(contact, nullptr, dist, false);
    }
}

bool Search::sendFindValue(Contact* contact, bool reAskMore)
{
    if (!contact || m_stopping)
        return false;

    auto* udpListener = Kademlia::getInstanceUDPListener();
    if (!udpListener)
        return false;

    // Not MFC: hold back what the contact's IP would drop (KadOutboundGuard.h)
    if (!udpListener->outboundAllowed(contact->address().toUint32(), KADEMLIA2_REQ, guardPriority())) {
        if (m_heldLookups.insert(contact->getClientID()).second) {
            countKad(&KadCounters::requestsHeld);
            logKad(QStringLiteral("Kad search %1: KADEMLIA2_REQ → %2 held, over its flood budget")
                       .arg(argStr(m_searchID), argStr(contact->address().toString())));
        }
        return false;
    }

    // No incUse() here: pinning happens once, where contacts enter the search
    // (pinFetchedContacts). Doing it per send double-counted the reAskMore
    // re-send against the single decUse() in the destructor, pinning the
    // contact forever.
    ++m_kadPacketSent;
    m_requestSentTimes[contact->getClientID()] = std::chrono::steady_clock::now();

    if (m_lookupHistory)
        m_lookupHistory->contactAskedKad(contact);

    // Find phase: always send KADEMLIA2_REQ to discover closest contacts.
    // The type-specific opcodes (SEARCH_KEY_REQ, SEARCH_SOURCE_REQ, etc.)
    // are sent in the action phase from storePacket(), matching MFC's
    // two-phase design: SendFindValue → KADEMLIA2_REQ, StorePacket → opcode.
    {
        SafeMemFile packet;
        // Type byte determines how many contacts the receiver returns
        // Must match MFC GetRequestContactCount() mapping
        uint8 searchType = KADEMLIA_FIND_NODE;
        if (m_type == SearchType::File || m_type == SearchType::Keyword ||
            m_type == SearchType::FindSource || m_type == SearchType::Notes)
            searchType = KADEMLIA_FIND_VALUE;
        else if (m_type == SearchType::StoreFile || m_type == SearchType::StoreKeyword ||
                 m_type == SearchType::StoreNotes || m_type == SearchType::FindBuddy)
            searchType = KADEMLIA_STORE;

        // Dead-node recovery: ask for more contacts (MFC Search.cpp:291).
        if (reAskMore && m_requestedMoreNodesContact == nullptr) {
            m_requestedMoreNodesContact = contact;
            searchType = KADEMLIA_FIND_VALUE_MORE;
        }

        packet.writeUInt8(searchType);
        io::writeUInt128(packet, m_target);
        // Third field: the contact's Kad ID — the receiver checks this
        // against its own ID for sanity (MFC: "for sanity checks on the
        // other end").  Sending our own ID here causes silent drops.
        io::writeUInt128(packet, contact->getClientID());
        UInt128 reqClientID = contact->getClientID();
        udpListener->sendPacket(packet, KADEMLIA2_REQ,
                                contact->address().toUint32(), contact->getUDPPort(),
                                contact->getUDPKey(), &reqClientID);
    }
    return true;
}

void Search::prepareToStop()
{
    if (m_stopping)
        return;

    m_stopping = true;
    m_storePhaseStarted = time(nullptr);

    // SafeKad: mark non-responding contacts as problematic
    if (auto* sk = Kademlia::getInstanceSafeKad()) {
        for (const auto& [dist, contact] : m_tried) {
            if (m_responded.find(dist) == m_responded.end())
                sk->trackProblematicNode(contact->address().toUint32(), contact->getUDPPort());
        }
    }

    // Adjust m_created so the search expires within ~15 seconds.
    // MFC: m_tCreated = time(NULL) - uBaseTime + SEC(15);
    // This lets SearchManager::jumpStart() delete it on the next cycle.
    m_created = time(nullptr) - static_cast<time_t>(getLifetime()) + 15;

    if (m_lookupHistory)
        m_lookupHistory->setSearchStopped();

    // Action phase: flush any action/publish packets not already streamed during
    // the search to every remaining responded contact. Streaming (storePacket
    // with flushRemaining=false, from jumpStart) sends these incrementally as
    // nodes respond; this guarantees completeness at stop. Non-action node
    // searches send nothing (their switch cases are no-ops).
    storePacket(true);
}

void Search::setSizeProbe(uint64 low, uint64 high, SizeProbeDone done)
{
    m_sizeProbeLow = low;
    m_sizeProbeHigh = high;
    m_sizeProbeDone = std::move(done);
}

void Search::retryUnstoredSource() const
{
    // Not MFC, which counts the attempt as published for KADEMLIAREPUBLISHTIMES.
    if (m_type != SearchType::StoreFile || m_pointerPublish || m_answers > 0 || !theApp.sharedFileList)
        return;
    uint8 hash[16];
    m_target.toByteArray(hash);
    if (KnownFile* file = theApp.sharedFileList->getFileByID(hash)) {
        logKad(QStringLiteral("Kad search %1: source stored nowhere — %2 is due again")
                   .arg(argStr(m_searchID), argStr(file->fileName())));
        file->setLastPublishTimeKadSrc(0, 0);
    }
}

uint32 Search::storeLimit() const
{
    switch (m_type) {
    case SearchType::FindBuddy:  return kSearchFindBuddyRequests;
    case SearchType::FindSource: return kSearchFindSourceTotal;
    default:                     return kSearchStoreKeywordTotal;
    }
}

OutboundGuard::Priority Search::guardPriority() const
{
    switch (m_type) {
    case SearchType::StoreFile:
    case SearchType::StoreKeyword:
    case SearchType::StoreNotes:
    case SearchType::Node:
    case SearchType::NodeComplete:
    case SearchType::FindBuddy:
        return OutboundGuard::Priority::Background;
    default:
        return OutboundGuard::Priority::Foreground;
    }
}

std::pair<uint8, uint32> Search::actionRequest() const
{
    switch (m_type) {
    case SearchType::Keyword:   return {KADEMLIA2_SEARCH_KEY_REQ, 1};
    case SearchType::File:      return {KADEMLIA2_SEARCH_SOURCE_REQ, 1};
    case SearchType::Notes:     return {KADEMLIA2_SEARCH_NOTES_REQ, 1};
    case SearchType::StoreFile: return {KADEMLIA2_PUBLISH_SOURCE_REQ, 1};
    case SearchType::StoreNotes: return {KADEMLIA2_PUBLISH_NOTES_REQ, 1};
    case SearchType::FindBuddy: return {KADEMLIA_FINDBUDDY_REQ, 1};
    case SearchType::StoreKeyword: {
        // The fewest packets storePacket() may use; it takes more only if the budget has them
        const size_t files = std::min(m_fileIDs.size(), kMaxFilesPerKeyStore);
        return {KADEMLIA2_PUBLISH_KEY_REQ,
                static_cast<uint32>(std::max<size_t>(1, (files + kMaxFilesPerKeyPacket - 1)
                                                            / kMaxFilesPerKeyPacket))};
    }
    // CALLBACK_REQ has the relay budget (ClientList::allowRelayRequest)
    default:                    return {0, 0};
    }
}

void Search::storePacket(bool flushRemaining)
{
    auto* udpListener = Kademlia::getInstanceUDPListener();
    if (!udpListener)
        return;

    if (m_responded.empty())
        return;

    const uint32 maxStore = storeLimit();
    const auto [actionOpcode, actionPackets] = actionRequest();
    m_storeDeferred = false;

    // Walk the responded contacts closest-first (m_tried is distance-sorted).
    // m_storeSent dedups across cycles so streaming (one per jump-start) and the
    // stop-time flush never send to the same contact twice. MFC's JumpStart drives
    // this one contact at a time via StorePacket (Search.cpp:311-313).
    for (auto& [dist, contact] : m_tried) {
        // No cap while the search runs (MFC has none). The stop-time flush is
        // port-only, so it keeps one: it must not burst to every responder.
        // A buddy search is capped throughout (MFC Search.cpp:814).
        if ((flushRemaining || m_type == SearchType::FindBuddy) && m_storeSent.size() >= maxStore)
            break;
        if (!contact)
            continue;
        if (m_storeSent.count(dist) > 0)
            continue;                       // already served this contact
        if (m_responded.count(dist) == 0)
            continue;                       // only store to nodes that answered

        // Distance tolerance: skip contacts too far from target (MFC Search.cpp:479-482).
        if (dist.get32BitChunk(0) > kSearchTolerance && !contact->address().isLan())
            continue;

        // Not MFC: what the contact's IP would drop waits; the next contact goes first
        if (actionOpcode
            && !udpListener->outboundAllowed(contact->address().toUint32(), actionOpcode,
                                             guardPriority(), actionPackets)) {
            m_storeDeferred = true;
            if (m_heldStores.insert(dist).second) {
                countKad(&KadCounters::storesHeld);
                logKad(QStringLiteral("Kad search %1: opcode 0x%2 → %3 held, over its flood budget")
                           .arg(argStr(m_searchID), argFmt(actionOpcode, 2, 16, QChar(u'0')),
                                argStr(contact->address().toString())));
            }
            continue;
        }

        if (m_lookupHistory)
            m_lookupHistory->contactAskedKeyword(contact);   // MFC Search.cpp:484

        bool sent = false;
        switch (m_type) {
        case SearchType::Keyword: {
            // Action phase: send KADEMLIA2_SEARCH_KEY_REQ to closest responded contacts
            ++m_logActions;
            SafeMemFile packet;
            io::writeUInt128(packet, m_target);
            // Position marker with 0x8000 flag indicating search terms follow
            if (!m_searchTermsData.isEmpty()) {
                packet.writeUInt16(0x8000);
                packet.write(m_searchTermsData.constData(), m_searchTermsData.size());
            } else {
                packet.writeUInt16(0);
            }
            {
                UInt128 keyClientID = contact->getClientID();
                udpListener->sendPacket(packet, KADEMLIA2_SEARCH_KEY_REQ,
                                        contact->address().toUint32(), contact->getUDPPort(),
                                        contact->getUDPKey(), &keyClientID);
            }
            sent = true;
            break;
        }
        case SearchType::File: {
            // Action phase: send KADEMLIA2_SEARCH_SOURCE_REQ to closest responded contacts
            SafeMemFile packet;
            io::writeUInt128(packet, m_target);
            uint8 hash[16];
            m_target.toByteArray(hash);
            auto* partFile = theApp.downloadQueue
                ? theApp.downloadQueue->fileByID(hash) : nullptr;
            if (!partFile && !isSizeProbe() && !isPointerLookup() && !isSourceCount())
                break;
            packet.writeUInt16(0); // start position
            // Size 0: storing nodes serve every record, whatever size it was published with
            if (isSourceCount())
                packet.writeUInt64(m_sourceCountSize);
            else
                packet.writeUInt64(partFile && !isSizeProbe() ? static_cast<uint64>(partFile->fileSize())
                                                              : uint64{0});
            {
                UInt128 clientID = contact->getClientID();
                udpListener->sendPacket(packet, KADEMLIA2_SEARCH_SOURCE_REQ,
                                        contact->address().toUint32(), contact->getUDPPort(),
                                        contact->getUDPKey(), &clientID);
            }
            sent = true;
            break;
        }
        case SearchType::Notes: {
            // Action phase: send KADEMLIA2_SEARCH_NOTES_REQ to closest responded contacts
            SafeMemFile packet;
            io::writeUInt128(packet, m_target);
            uint8 noteHash[16];
            m_target.toByteArray(noteHash);
            auto* noteSearchFile = theApp.sharedFileList
                ? theApp.sharedFileList->getFileByID(noteHash) : nullptr;
            packet.writeUInt64(noteSearchFile
                ? static_cast<uint64>(noteSearchFile->fileSize()) : 0);
            {
                UInt128 noteClientID = contact->getClientID();
                udpListener->sendPacket(packet, KADEMLIA2_SEARCH_NOTES_REQ,
                                        contact->address().toUint32(), contact->getUDPPort(),
                                        contact->getUDPKey(), &noteClientID);
            }
            sent = true;
            break;
        }
        case SearchType::StoreKeyword: {
            // Files that are still shared
            std::vector<QByteArray> entries;
            for (const auto& fileID : m_fileIDs) {
                if (entries.size() >= kMaxFilesPerKeyStore)
                    break;
                uint8 hash[16];
                fileID.toByteArray(hash);
                auto* file = theApp.sharedFileList
                    ? theApp.sharedFileList->getFileByID(hash) : nullptr;
                if (!file)
                    continue;
                SafeMemFile entry;
                io::writeUInt128(entry, fileID);
                preparePacketForTags(entry, file, KADEMLIA_VERSION);
                entries.push_back(entry.buffer());
            }

            // More packets than the fewest only if the contact's flood budget has room
            size_t maxPackets = kMaxKeyPackets;
            while (maxPackets > actionPackets
                   && !udpListener->outboundAllowed(contact->address().toUint32(), actionOpcode,
                                                    guardPriority(), static_cast<uint32>(maxPackets)))
                --maxPackets;

            const UInt128 pubKeyClientID = contact->getClientID();
            size_t first = 0;
            for (const size_t count : splitKeywordEntries(m_target, entries, maxPackets)) {
                SafeMemFile packet;
                const QByteArray body = keywordPublishBody(m_target, entries, first, count);
                packet.write(body.constData(), body.size());
                first += count;

                ++m_logActions;
                ++m_keyStorePackets;
                udpListener->sendPacket(packet, KADEMLIA2_PUBLISH_KEY_REQ,
                                        contact->address().toUint32(), contact->getUDPPort(),
                                        contact->getUDPKey(), &pubKeyClientID);
            }
            if (first > 0)
                ++m_keyStoreContacts;
            sent = true;
            break;
        }
        case SearchType::StoreFile: {
            // Build source publish packet: targetID + sourceID + tagList
            SafeMemFile packet;
            io::writeUInt128(packet, m_target);
            auto* prefs = Kademlia::getInstancePrefs();
            // Type 7, bpv and pointer records only go to a storer whose receiver key we
            // hold: it proves we receive at the IPv4 it stamps (ipv6-spec §5.6.2)
            const bool keyed = contact->getUDPKey().getKeyValue(theApp.publicIP()) != 0;
            if (m_pointerPublish) {
                if (!keyed) {
                    logKad(QStringLiteral("Kad search %1: pointer not sent to %2:%3 — no receiver key")
                               .arg(argStr(m_searchID), argStr(contact->address().toString()), argStr(contact->getUDPPort())));
                    break;
                }
                // Pointer record at ~clientHash (ipv6-spec §5.6.1)
                SourcePublishParams sp;
                sp.tcpPort          = theApp.advertisedTcpPort();
                sp.internKadPort    = prefs ? prefs->internKadPort() : 0;
                sp.useExternKadPort = !prefs || prefs->useExternKadPort();
                sp.cryptOptions     = prefs ? prefs->myConnectOptions(true, false) : uint8{0};
                fillSourceReachability(sp);
                const std::vector<Tag> tags = buildPointerPublishTags(sp);
                if (tags.empty() || !prefs) {
                    logKad(QStringLiteral("Kad search %1: pointer not published — no buddy").arg(m_searchID));
                    prepareToStop();
                    break;
                }
                io::writeUInt128(packet, prefs->clientHash());
                io::writeKadTagList(packet, tags);
                ++m_logActions;
                UInt128 pubPtrClientID = contact->getClientID();
                udpListener->sendPacket(packet, KADEMLIA2_PUBLISH_SOURCE_REQ,
                                        contact->address().toUint32(), contact->getUDPPort(),
                                        contact->getUDPKey(), &pubPtrClientID);
                sent = true;
                break;
            }
            // MFC uses GetClientHash() (ED2K user hash) for source publishing
            io::writeUInt128(packet, prefs ? prefs->clientHash() : RoutingZone::localKadId());

            // Build source tags matching MFC StorePacket format
            // Source types: 1=HighID, 3=FW+buddy(<=4GB), 4=HighID(>4GB),
            //               5=FW+buddy(>4GB), 6=FW+directUDP
            uint8 targetHash[16];
            m_target.toByteArray(targetHash);
            auto* pubFile = theApp.sharedFileList
                ? theApp.sharedFileList->getFileByID(targetHash) : nullptr;

            SourcePublishParams sp;
            sp.largeFile        = pubFile && pubFile->isLargeFile();
            sp.hasFileSize      = pubFile != nullptr;
            sp.fileSize         = pubFile ? static_cast<uint64>(pubFile->fileSize()) : 0;
            sp.tcpPort          = theApp.advertisedTcpPort();
            sp.internKadPort    = prefs ? prefs->internKadPort() : 0;
            sp.useExternKadPort = !prefs || prefs->useExternKadPort();

            // Publish our public IPv6 so v6-capable peers can reach this source — but only
            // through the single advertise gate shared with the hello and the server login,
            // so a server's failed dial-back suppresses every advertisement, not just some.
            if (theApp.shouldAdvertisePublicIPv6()) {
                const Address ourIPv6 = theApp.publicIPv6();
                sp.ipv6Hex = QString::fromLatin1(
                    QByteArray(reinterpret_cast<const char*>(ourIPv6.ipv6Bytes().data()), 16).toHex());
            }

            fillSourceReachability(sp);

            // HTTP Cache chunks we currently hold for this file, so a downloader can
            // fetch a whole part over HTTP straight from the lookup, without finding,
            // dialling and queueing at us first. Gated on httpCache.publishToKad, which
            // is on by default — see docs/protocol/http-cache-spec.md.
            if (theApp.httpCache) {
                std::array<uint8, 16> hcHash{};
                std::memcpy(hcHash.data(), targetHash, hcHash.size());
                sp.httpCacheChunks = theApp.httpCache->kadChunksForFile(hcHash);
            }

            // FT_ENCRYPTION: connect options (MFC: CKadTagUInt8). Source publishing is
            // the one place in eMule that asks for the byte with callback=true — MFC
            // Search.cpp:691 — so it is the only path on which bit 3 can be set at all.
            // The three crypt bits were open-coded here and the callback bit simply
            // omitted, which left every type-6 record we published unusable.
            //
            // myConnectOptions() gates bit 3 on theApp.isFirewalled(), as the type-6
            // branch now does; buildSourcePublishTags() sets the bit for that type anyway.
            sp.cryptOptions = prefs ? prefs->myConnectOptions(true, true) : uint8{0};
            sp.pointerRoute = keyed;

            bool canPublish = false;
            std::vector<Tag> tags = buildSourcePublishTags(sp, canPublish);
            if (canPublish && !keyed && !tags.empty() && tags[0].intValue() == 7) {
                logKad(QStringLiteral("Kad search %1: type 7 not sent to %2:%3 — no receiver key")
                           .arg(argStr(m_searchID), argStr(contact->address().toString()), argStr(contact->getUDPPort())));
                break;
            }
            if (!canPublish) {
                // Firewalled, no direct callback, no buddy, no IPv6 — nothing to publish
                logKad(QStringLiteral("Kad search %1: source not published — firewalled, no buddy, no direct callback, no public IPv6")
                           .arg(m_searchID));
                // Not MFC: the route went while the lookup ran. Due again at once
                // instead of counting as published for KADEMLIAREPUBLISHTIMES.
                if (pubFile)
                    pubFile->setLastPublishTimeKadSrc(0, 0);
                prepareToStop();
                break;
            }

            io::writeKadTagList(packet, tags);
            ++m_logActions;
            {
                UInt128 pubSrcClientID = contact->getClientID();
                udpListener->sendPacket(packet, KADEMLIA2_PUBLISH_SOURCE_REQ,
                                        contact->address().toUint32(), contact->getUDPPort(),
                                        contact->getUDPKey(), &pubSrcClientID);
            }
            sent = true;
            break;
        }
        case SearchType::StoreNotes: {
            // Build notes publish packet: targetID + sourceID + tagList
            SafeMemFile packet;
            io::writeUInt128(packet, m_target);
            auto* prefs = Kademlia::getInstancePrefs();
            io::writeUInt128(packet, prefs ? prefs->kadId() : RoutingZone::localKadId());

            // Build notes tags from the file data
            std::vector<Tag> tags;
            // Look up the file via the first fileID (notes are per-file)
            KnownFile* noteFile = nullptr;
            if (!m_fileIDs.empty()) {
                uint8 hash[16];
                m_fileIDs[0].toByteArray(hash);
                noteFile = theApp.sharedFileList
                    ? theApp.sharedFileList->getFileByID(hash) : nullptr;
            }
            if (noteFile) {
                // MFC STORENOTES: TAG_FILENAME, TAG_FILERATING, TAG_DESCRIPTION, TAG_FILESIZE
                if (!noteFile->fileName().isEmpty())
                    tags.emplace_back(FT_FILENAME, noteFile->fileName());
                uint32 rating = noteFile->getFileRating();
                if (rating > 0)
                    tags.emplace_back(FT_FILERATING, rating);
                QString comment = noteFile->getFileComment();
                if (!comment.isEmpty())
                    tags.emplace_back(QByteArrayLiteral(TAG_DESCRIPTION), comment); // 0x0B, not FT_FILECOMMENT
                // Single uint64 filesize tag (MFC: CKadTagUInt(TAG_FILESIZE, pFile->GetFileSize()))
                tags.emplace_back(FT_FILESIZE, static_cast<uint64>(noteFile->fileSize()));
            }

            io::writeKadTagList(packet, tags);
            ++m_logActions;
            {
                UInt128 pubNotesClientID = contact->getClientID();
                udpListener->sendPacket(packet, KADEMLIA2_PUBLISH_NOTES_REQ,
                                        contact->address().toUint32(), contact->getUDPPort(),
                                        contact->getUDPKey(), &pubNotesClientID);
            }
            sent = true;
            break;
        }
        case SearchType::FindBuddy: {
            // Send KADEMLIA_FINDBUDDY_REQ to closest responded contacts.
            // Matches MFC Search.cpp:810-837. The BuddyID is ~kadID; MFC writes m_uTarget
            // (always ~kadID there), ours may be a random walk target.
            if (!Kademlia::getInstancePrefs())
                break;

            // Crypt target as MFC: without it the packet goes out in clear
            // unless the contact already gave us a UDP key.
            UInt128 clientID = contact->getClientID();
            ++m_logActions;
            udpListener->sendFindBuddyReq(contact->address().toUint32(), contact->getUDPPort(),
                                          contact->getUDPKey(), &clientID);
            // Offers come later by TCP, so each request counts as an answer (MFC Search.cpp:838)
            ++m_answers;
            sent = true;
            break;
        }
        case SearchType::FindSource: {
            // Send KADEMLIA_CALLBACK_REQ through the buddy's contact.
            // Matches MFC Search.cpp:844-876.
            // Not MFC: nothing is sent over the relay's limits, it would be dropped unanswered.
            uint8 buddyID[16];
            m_target.toByteArray(buddyID);
            if (auto* clientList = Kademlia::getClientList();
                clientList && !clientList->allowRelayRequest(contact->address(), buddyID,
                                                             RelayRequest::KadCallback))
            {
                logKad(QStringLiteral("Kad search %1: CALLBACK_REQ → %2 not sent, relay limit")
                           .arg(argStr(m_searchID), argStr(contact->address().toString())));
                break;
            }
            SafeMemFile packet;
            // Write the target ID (the buddy's ID)
            io::writeUInt128(packet, m_target);
            // Write the file ID (stored in m_fileIDs[0])
            if (!m_fileIDs.empty())
                io::writeUInt128(packet, m_fileIDs[0]);
            else
                io::writeUInt128(packet, UInt128());
            // Write our ED2K TCP port so the callback works (MFC: thePrefs.GetPort())
            packet.writeUInt16(theApp.advertisedTcpPort());

            // Crypt target as MFC: without it the packet goes out in clear
            // unless the contact already gave us a UDP key.
            UInt128 clientID = contact->getClientID();
            udpListener->sendPacket(packet, KADEMLIA_CALLBACK_REQ,
                                    contact->address().toUint32(), contact->getUDPPort(),
                                    contact->getUDPKey(), &clientID);
            ++m_answers;   // MFC Search.cpp:873
            sent = true;
            break;
        }
        case SearchType::NodeSpecial: {
            // Check if exact match (distance 0) was found among best contacts.
            // Matches MFC Search.cpp:878-885.
            static const UInt128 zero(uint32{0});
            if (dist == zero && m_nodeSpecialSearchRequester) {
                const uint32 ip = contact->address().toUint32();
                const uint16 tcpPort = contact->getTCPPort();
                m_storeSent[dist] = true;
                auto* req = std::exchange(m_nodeSpecialSearchRequester, nullptr);
                prepareToStop();
                req->kadSearchIPByNodeIDResult(KadClientSearchResult::Succeeded, ip, tcpPort);
                return;
            }
            break;
        }
        default:
            break;
        }

        if (sent) {
            m_storeSent[dist] = true;
            if (!flushRemaining)
                return;   // stream exactly one action packet per jump-start cycle
        }
    }
}

uint8 Search::getRequestContactCount() const
{
    // Must match MFC GetRequestContactCount() (Search.cpp:1510-1534).
    switch (m_type) {
    case SearchType::Node:
    case SearchType::NodeComplete:
    case SearchType::NodeSpecial:
    case SearchType::NodeFwCheckUDP:
        return KADEMLIA_FIND_NODE;  // 11
    case SearchType::StoreFile:
    case SearchType::StoreKeyword:
    case SearchType::StoreNotes:
    case SearchType::FindBuddy:
        return KADEMLIA_STORE;      // 4
    default:
        return KADEMLIA_FIND_VALUE; // 2
    }
}

uint32 Search::getLifetime() const
{
    switch (m_type) {
    case SearchType::Node:           return kSearchNodeLifetime;
    // NodeComplete's base/stop lifetime is the full node lifetime (45s), NOT the
    // 10s kSearchNodeCompLifetime — that shorter value is only the "publish after
    // >=10 answers" fast-path threshold used in SearchManager::jumpStart(). MFC
    // PrepareToStop() uses SEARCHNODE_LIFETIME for all node types incl. NODECOMPLETE
    // (Search.cpp:214-218). Returning 10 here made prepareToStop() future-date
    // m_created (now-10+15 = now+5), so SearchManager's `now >= m_created+45`
    // deletion (which calls setPublish(true)) could not fire for ~50s when the
    // self-lookup got fewer than 10 answers — stalling all Kad publishing.
    case SearchType::NodeComplete:   return kSearchNodeLifetime;
    case SearchType::File:           return kSearchFileLifetime;
    case SearchType::Keyword:        return kSearchKeywordLifetime;
    case SearchType::Notes:          return kSearchNotesLifetime;
    case SearchType::StoreFile:      return kSearchStoreFileLifetime;
    case SearchType::StoreKeyword:   return kSearchStoreKeywordLifetime;
    case SearchType::StoreNotes:     return kSearchStoreNotesLifetime;
    case SearchType::FindBuddy:      return kSearchFindBuddyLifetime;
    case SearchType::FindSource:     return kSearchFindSourceLifetime;
    case SearchType::NodeSpecial:    return kSearchNodeLifetime;
    case SearchType::NodeFwCheckUDP: return kSearchNodeLifetime;
    }
    return kSearchLifetime;
}

void Search::processSizeProbeResult(const UInt128& answer, const TagList& info)
{
    if (!m_sizeProbeDone)
        return;   // already decided, the lookup is winding down
    uint64 size = 0;
    for (const auto& tag : info) {
        if (tag.nameId() == FT_FILESIZE) {
            size = io::fileSizeTagValue(tag);
        } else if (tag.nameId() == FT_FILESIZE_HI && tag.isInt()) {
            size |= static_cast<uint64>(tag.intValue()) << 32;
        }
    }
    ++m_answers;
    // One vote per source, however many nodes store its record
    if (size <= m_sizeProbeLow || size >= m_sizeProbeHigh || !m_sizeVoters.insert(answer).second)
        return;
    const uint32 votes = ++m_sizeVotes[size];
    logKad(QStringLiteral("Kad search %1: size probe — source %2 reports %3 (%4 votes)")
               .arg(argStr(m_searchID), argStr(answer.toHexString()), argStr(size), argStr(votes)));
    if (votes >= 2) {
        finishSizeProbe(size);
        prepareToStop();
    }
}

void Search::setSourceCount(uint64 fileSize, SourceCountDone done)
{
    m_sourceCountSize = fileSize;
    m_sourceCountDone = std::move(done);
    m_sourceCount = true;
}

void Search::processSourceCountResult(const UInt128& answer, const TagList& info)
{
    // Source types processResultFile() takes as a source; anything else is no holder
    uint32 type = 0;
    for (const auto& tag : info) {
        if (tag.nameId() == FT_SOURCETYPE && tag.isInt())
            type = tag.intValue();
    }
    if (type == 0 || type == 2 || type > 7)
        return;
    // Once per source, however many nodes store its record
    if (m_countedSources.insert(answer).second)
        ++m_answers;
}

void Search::setPointerLookup(const UInt128& sourceID, uint32 sourceIP, PointerDone done)
{
    m_pointerSource = sourceID;
    m_pointerSourceIP = sourceIP;
    m_pointerDone = std::move(done);
    m_pointerLookup = true;
}

void Search::processPointerResult(const UInt128& answer, const TagList& info)
{
    if (!m_pointerDone)
        return;   // decided, winding down
    ++m_answers;
    auto hit = acceptPointerRecord(answer, info, m_pointerSource, m_pointerSourceIP);
    if (!hit) {
        logKad(QStringLiteral("Kad search %1: pointer record from %2 refused").arg(argStr(m_searchID), argStr(answer.toHexString())));
        return;
    }
    // Several storers return the same pointer; only distinct ones count (§5.6.1)
    const auto same = [&](const PointerHit& h) {
        return h.buddyIP == hit->buddyIP && h.buddyPort == hit->buddyPort && h.buddyHash == hit->buddyHash;
    };
    if (std::ranges::any_of(m_pointerHits, same))
        return;
    m_pointerHits.push_back(*hit);
    logKad(QStringLiteral("Kad search %1: pointer for %2 → buddy %3:%4 (candidate %5)")
               .arg(argStr(m_searchID), argStr(answer.toHexString()), argStr(ipstr(hit->buddyIP)), argStr(hit->buddyPort),
                    argStr(m_pointerHits.size())));
    PointerDone done = m_pointerDone;   // copy: the receiver may start more searches
    done(hit);
    if (m_pointerHits.size() >= kMaxPointerCandidates) {
        finishPointerLookup(std::nullopt);
        prepareToStop();
    }
}

void Search::finishPointerLookup(std::optional<PointerHit> hit)
{
    // Moved out first: the callback may add sources and start searches
    PointerDone done = std::move(m_pointerDone);
    m_pointerDone = nullptr;
    if (done)
        done(hit);
}

void Search::finishSizeProbe(uint64 size)
{
    // Moved out first: the callback may stop this search
    SizeProbeDone done = std::move(m_sizeProbeDone);
    m_sizeProbeDone = nullptr;
    if (done)
        done(size);
}

void Search::logEnd() const
{
    // One line per search: per-answer and per-packet lines folded in here
    logKad([&]() {
        QString line = QStringLiteral("Kad search %1 (%2 %3) ended after %4 s%5: %6 asked, %7 answered (+%8 contacts)")
                           .arg(argStr(m_searchID), getTypeName(m_type), m_target.toHexString().left(8),
                                argStr(m_created ? time(nullptr) - m_created : 0),
                                m_endReason ? QStringLiteral(", ") + QLatin1StringView(m_endReason) : QString(),
                                argStr(m_tried.size()), argStr(m_logResponses), argStr(m_logContacts));
        if (m_logStrangers)
            line += QStringLiteral(", %1 from unknown senders").arg(m_logStrangers);
        if (m_logActions)
            line += QStringLiteral(", %1 %2 sent").arg(m_logActions)
                        .arg(m_type == SearchType::StoreFile || m_type == SearchType::StoreKeyword
                                     || m_type == SearchType::StoreNotes
                                 ? QStringLiteral("publish requests") : QStringLiteral("requests"));
        if (m_answers)
            line += QStringLiteral(", %1 results").arg(m_answers);
        if (m_totalLoadResponses)
            line += QStringLiteral(", %1 publish replies (load %2 %)").arg(m_totalLoadResponses).arg(m_totalLoad / m_totalLoadResponses);
        return line;
    }());
}

} // namespace eMule::kad
