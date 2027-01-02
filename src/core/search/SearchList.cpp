#include "pch.h"
/// @file SearchList.cpp
/// @brief Search result manager — port of MFC CSearchList.

#include "search/SearchList.h"
#include "search/SearchStarter.h"
#include "app/AppContext.h"
#include "files/SharedFileList.h"
#include "media/MediaInfo.h"
#include "transfer/DownloadQueue.h"
#include "kademlia/KadSearch.h"
#include "prefs/Preferences.h"
#include "search/FakeFileDetector.h"
#include "search/SeenFileIndex.h"
#include "client/UpDownClient.h"
#include "crypto/AICHData.h"
#include "protocol/Tag.h"
#include "utils/SafeFile.h"
#include "utils/StringUtils.h"
#include "utils/Log.h"
#include "utils/OtherFunctions.h"
#include "utils/TimeUtils.h"
#include "utils/ArgStr.h"

#include <algorithm>
#include <QRegularExpression>


namespace eMule {

// ---------------------------------------------------------------------------
// Construction / Destruction
// ---------------------------------------------------------------------------

SearchList::SearchList(QObject* parent)
    : QObject(parent)
    , m_queue(new SearchQueue(defaultSearchQueueBackend(*this), this))
{
    connect(m_queue, &SearchQueue::stateChanged, this, &SearchList::searchStateChanged);
}

SearchList::~SearchList() = default;

// ---------------------------------------------------------------------------
// Session management
// ---------------------------------------------------------------------------

uint32 SearchList::newSearch(const QString& resultFileType, const SearchParams& params,
                             uint32 forcedID, bool takeEd2kRouting)
{
    const bool ed2k = params.type == SearchType::Ed2kServer || params.type == SearchType::Ed2kGlobal;
    if (!ed2k || takeEd2kRouting)
        m_resultFileType = resultFileType;
    m_currentSearchID = takeSearchID(forcedID);

    // Only an ED2K search takes over the server-answer routing. A Kad search started
    // while a global sweep is still walking the server list must not steal the UDP
    // answers still arriving for it, nor wipe the set of servers we asked — without
    // that set those answers are dropped as unsolicited.
    // MFC: CSearchList::NewSearch — srchybrid/SearchList.cpp:152-156.
    if (ed2k && takeEd2kRouting) {
        m_currentEd2kSearchID = m_currentSearchID;
        resetUdpRequestTracking();
    }

    SearchListEntry entry;
    entry.searchID = m_currentSearchID;
    entry.keywords = searchKeywordTokens(params.expression);
    entry.minSources = params.availability;
    entry.minCompleteSources = params.completeSources;
    entry.media = params;
    m_fileLists.push_back(std::move(entry));

    m_foundFilesCount[m_currentSearchID] = 0;
    m_foundSourcesCount[m_currentSearchID] = 0;

    return m_currentSearchID;
}

void SearchList::noteSeen(SearchFile& file, const SearchListEntry& entry, bool newToSearch)
{
    SeenFileIndex* index = theApp.seenFileIndex;
    // A meta row (torrent / Usenet) has no eD2K hash to remember it by.
    if (!index || !index->isActive() || file.isMetaResult())
        return;

    if (newToSearch) {
        // Before this sighting is added, so a file met for the first time is not
        // already "seen"; and relative to the search, so another result of the same
        // search cannot make it so either.
        const SeenFileIndex::Info known = index->lookup(file.fileHash());
        file.setSeen(known.seenBefore(entry.startedAt), known.names, known.firstSeen);
        file.setSeenNameList(known.nameList);
    }
    index->note(file.fileHash(), file.fileName(), static_cast<uint64>(file.fileSize()),
                QDateTime::currentSecsSinceEpoch());
}

uint32 SearchList::takeSearchID(uint32 forcedID)
{
    // One counter for every search of the client (see kad::Search::reserveSearchID):
    // with a counter of its own this list handed out ids a Kad lookup already had,
    // and stopping the one stopped the other.
    if (forcedID == 0)
        return kad::Search::reserveSearchID();
    kad::Search::noteSearchIDUsed(forcedID);
    return forcedID;
}

uint32 SearchList::reserveSearch(uint32 forcedID)
{
    const uint32 searchID = takeSearchID(forcedID);

    SearchListEntry entry;
    entry.searchID = searchID;
    m_fileLists.push_back(std::move(entry));
    m_foundFilesCount[searchID] = 0;
    m_foundSourcesCount[searchID] = 0;
    return searchID;
}

void SearchList::beginSearch(uint32 searchID, const QString& resultFileType, bool ed2k,
                             const QString& expression)
{
    m_resultFileType = resultFileType;
    m_currentSearchID = searchID;
    if (ed2k) {
        // As in newSearch(): a new ED2K search owns the server answers from here on.
        m_currentEd2kSearchID = searchID;
        resetUdpRequestTracking();
    }
    if (!expression.isEmpty()) {
        if (SearchListEntry* entry = findEntry(searchID))
            entry->keywords = searchKeywordTokens(expression);
    }
}

void SearchList::setSearchExpression(uint32 searchID, const QString& expression)
{
    if (SearchListEntry* entry = findEntry(searchID))
        entry->keywords = searchKeywordTokens(expression);
}

void SearchList::setSourceLimits(uint32 searchID, const SearchParams& params)
{
    if (SearchListEntry* entry = findEntry(searchID)) {
        entry->minSources = params.availability;
        entry->minCompleteSources = params.completeSources;
        entry->media = params;
    }
}

bool SearchList::meetsSourceLimits(const SearchFile& file, uint32 minSources, uint32 minCompleteSources)
{
    if (minSources == 0 && minCompleteSources == 0)
        return true;
    if (file.isMetaResult()) {
        // a Usenet release or web link set has no sources
        return !file.meta().isTorrent() || file.meta().seeders >= std::max(minSources, minCompleteSources);
    }
    if (file.isWebOrigin())
        return true;   // a page states no counts
    if (file.isKadResult() || file.isKadOrigin())
        return file.sourceCount() >= std::max(minSources, minCompleteSources);
    return file.sourceCount() >= minSources && file.completeSourceCount() >= minCompleteSources;
}

void SearchList::releaseEd2kRouting(uint32 searchID)
{
    if (searchID != 0 && m_currentEd2kSearchID == searchID)
        m_currentEd2kSearchID = 0;
}

void SearchList::clear()
{
    for (auto& entry : m_fileLists) {
        for (auto& file : entry.files)
            emit resultAboutToBeRemoved(file.get());
    }
    m_fileLists.clear();
    m_restoredFiles.clear();
    m_foundFilesCount.clear();
    m_foundSourcesCount.clear();
    m_requestedUdpAnswers.clear();
    m_receivedUdpAnswers.clear();
    resetUdpRequestTracking();
}

void SearchList::removeResults(uint32 searchID)
{
    auto it = std::find_if(m_fileLists.begin(), m_fileLists.end(),
                           [searchID](const SearchListEntry& e) { return e.searchID == searchID; });
    if (it == m_fileLists.end())
        return;

    for (auto& file : it->files)
        emit resultAboutToBeRemoved(file.get());

    m_fileLists.erase(it);
    m_internalSearches.remove(searchID);
    m_foundFilesCount.erase(searchID);
    m_foundSourcesCount.erase(searchID);
}

void SearchList::removeResult(SearchFile* file)
{
    if (!file)
        return;

    const uint32 searchID = file->searchID();
    auto* entry = findEntry(searchID);
    if (!entry)
        return;

    // If this is a parent, remove all children first
    if (file->listChildCount() > 0) {
        for (auto* child : file->listChildren()) {
            emit resultAboutToBeRemoved(child);
            // Children are owned in the same list
            auto childIt = std::find_if(entry->files.begin(), entry->files.end(),
                                         [child](const auto& ptr) { return ptr.get() == child; });
            if (childIt != entry->files.end())
                entry->files.erase(childIt);
        }
    }

    // If this is a child, remove from parent's child list
    if (file->listParent()) {
        auto& siblings = const_cast<std::list<SearchFile*>&>(file->listParent()->listChildren());
        siblings.remove(file);
    }

    emit resultAboutToBeRemoved(file);
    if (!file->listParent())
        entry->rowByHash.erase(MD4Key(file->fileHash()));
    auto fileIt = std::find_if(entry->files.begin(), entry->files.end(),
                                [file](const auto& ptr) { return ptr.get() == file; });
    if (fileIt != entry->files.end())
        entry->files.erase(fileIt);
}

// ---------------------------------------------------------------------------
// Kad result processing
// ---------------------------------------------------------------------------

void SearchList::addKadKeywordResult(uint32 searchID, const uint8* fileHash,
                                      const QString& name, uint64 size,
                                      const QString& type, uint32 sources,
                                      uint32 completeSources,
                                      const std::vector<Tag>& metaTags,
                                      uint32 fromIP)
{
    auto* entry = findEntry(searchID);
    if (!entry) {
        // Create an entry if none exists for this search ID
        SearchListEntry newEntry;
        newEntry.searchID = searchID;
        m_fileLists.push_back(std::move(newEntry));
        entry = &m_fileLists.back();
        m_foundFilesCount[searchID] = 0;
        m_foundSourcesCount[searchID] = 0;
    }
    entry->kad = true;

    // Build a SearchFile from the Kad result data
    auto* file = new SearchFile();
    // Before the counts: Kad takes the max of them, eD2K the sum
    file->setKadResult(true);
    file->addOrigins(SearchFile::OriginKad);
    file->setFileHash(fileHash);
    if (!name.isEmpty()) {
        const QString cleanName = repairUtf8Mojibake(name);
        file->setFileName(cleanName, true);
    }
    file->setFileSize(size);
    if (!type.isEmpty())
        file->setFileType(type);
    file->addSources(sources);
    file->addCompleteSources(completeSources);
    file->setSearchID(searchID);
    // Attach the imported Kad media/format metadata so the result carries the
    // same bitrate/length/codec/artist/album tags as an ED2K hit — the IPC
    // serializer already reads these from the file's tag list.
    // Publish info and the AICH votes are properties of the result, never tags: a tag
    // would travel into the download and get published (MFC Search.cpp:1112-1114).
    QByteArray aichVotes;
    for (const auto& tag : metaTags) {
        // A Kad tag names itself by one-byte string or by id, depending on the reader
        const QByteArray key = tag.name().isEmpty() && tag.nameId() != 0
            ? QByteArray(1, static_cast<char>(tag.nameId())) : tag.name();
        if (key == QByteArrayLiteral(TAG_PUBLISHINFO)) {
            if (tag.isInt())
                file->setKadPublishInfo(tag.intValue());
        } else if (key == QByteArrayLiteral(TAG_KADAICHHASHRESULT)) {
            if (tag.isBsob())
                aichVotes = tag.blobValue();
        } else {
            file->addTagUnique(tag);
        }
    }
    if (AICHHash aichHash; acceptedKadAICHHash(aichVotes, file->kadPublishInfo(), aichHash)) {
        file->fileIdentifier().setAICHHash(aichHash);
        // The popularity in the blob is the node's own figure; the node is the voter.
        if (fromIP != 0)
            file->addAICHVoter(Address::fromHostOrder(fromIP));
    }

    addToList(file, false, 0);
    emit tabHeaderUpdated(searchID);
}

// ---------------------------------------------------------------------------
// Result processing — TCP
// ---------------------------------------------------------------------------

SearchList::TcpSearchAnswer SearchList::processSearchAnswer(const uint8* packet, uint32 size,
                                                            bool optUTF8, const Endpoint& server)
{
    // SearchFile keeps the ed2k (IPv4) form; an IPv6 server records 0 there.
    const uint32 serverIP = server.address().toNetworkUint32();
    const uint16 serverPort = server.port();
    SafeMemFile data(packet, size);

    // A broken record ends the answer, not the server session: what was read so far
    // stays (MFC ServerSocket.cpp:586-600 keeps the connection for OP_SEARCHRESULT).
    std::vector<std::unique_ptr<SearchFile>> files;
    uint32 resultCount = 0;
    bool moreResults = false;
    try {
        resultCount = data.readUInt32();
        while (files.size() < resultCount)
            files.push_back(std::make_unique<SearchFile>(data, optUTF8, serverIP, serverPort));

        // Trailing "more results" flag: the server capped the result set. The caller
        // hands it to the queue, which offers the next page (#19). MFC routes the
        // same flag to the search window's More button (ServerSocket.cpp:360-363).
        if (data.position() < data.length())
            moreResults = data.readUInt8() != 0;
    } catch (const FileException& ex) {
        logDebug(QStringLiteral("Malformed search answer from %1 — kept %2 of %3 result(s): %4")
                       .arg(argStr(server.toString()), argStr(files.size()), argStr(resultCount),
                            QString::fromUtf8(ex.what())));
    }

    // An answer to a search stopped or timed out before it came: the server answers
    // in order, so this is not the newer search's (report: old results in a new tab).
    if (!takeOwedTcpAnswer(files)) {
        logServerVerbose([&]() -> QString { return QStringLiteral("TCP search answer from %1 dropped — owed to "
                                        "a search that is over").arg(server.toString()); });
        TcpSearchAnswer stale;
        stale.stale = true;
        return stale;
    }

    // The search this answers is over (or was closed): the results are nobody's.
    if (m_currentEd2kSearchID == 0) {
        logServerVerbose([&]() -> QString { return QStringLiteral("TCP search answer from %1 dropped — no server "
                                        "search is waiting for one").arg(server.toString()); });
        return {};
    }

    const uint32 parsed = static_cast<uint32>(files.size());
    const uint32 filesBefore = foundFiles(m_currentEd2kSearchID);
    for (auto& file : files) {
        file->setSearchID(m_currentEd2kSearchID);
        file->addOrigins(SearchFile::OriginServer);
        noteCatalogueSender(m_currentEd2kSearchID, *file, server.address());
        addToList(file.release(), false, 0);
    }
    if (moreResults) {
        logDebug(QStringLiteral("Server returned only part of the matches — more results "
                               "are available."));
    }

    logServerVerbose([&]() -> QString { return QStringLiteral("TCP search answer from %1 — parsed %2 result(s), moreResults=%3")
                         .arg(argStr(server.toString()), argStr(parsed), argStr(moreResults)); });

    emit tabHeaderUpdated(m_currentEd2kSearchID);
    return {moreResults, parsed, foundFiles(m_currentEd2kSearchID) - filesBefore};
}

// ---------------------------------------------------------------------------
// Result processing — a peer's shared file list
// ---------------------------------------------------------------------------

uint32 SearchList::openClientList(uint32 current, const QString& title)
{
    if (current != 0 && findEntry(current))
        return current;
    const uint32 searchID = takeSearchID(0);
    SearchListEntry newEntry;
    newEntry.searchID = searchID;
    newEntry.title = title;
    newEntry.clientSharedFiles = true;
    m_fileLists.push_back(std::move(newEntry));
    m_foundFilesCount[searchID] = 0;
    m_foundSourcesCount[searchID] = 0;
    return searchID;
}

uint32 SearchList::processClientSharedFiles(UpDownClient& sender, const uint8* packet,
                                            uint32 size, const QString& directory)
{
    // MFC SearchList.cpp:182-220. One tab per peer, reused across answers; a closed
    // tab (entry removed) gets a fresh ID so the GUI opens a new one.
    const uint32 searchID = openClientList(sender.searchID(), sender.userName());
    sender.setSearchID(searchID);

    const uint32 senderIP = sender.userAddress().toNetworkUint32();
    const uint32 serverIP = sender.serverAddress().toNetworkUint32();

    SafeMemFile data(packet, size);
    try {
        for (uint32 results = size >= 4 ? data.readUInt32() : 0; results > 0; --results) {
            auto* file = new SearchFile(data, true, serverIP,
                                        sender.serverPort(), directory);
            if (file->isLargeFile() && !sender.supportsLargeFiles()) {
                logDebug([&]() -> QString { return QStringLiteral("Client offers large file (%1) but did not announce support for it - ignoring file")
                             .arg(file->fileName()); });
                delete file;
                continue;
            }
            // The peer itself is the source, whatever ID it wrote into the record.
            if (senderIP != 0 && sender.userPort() != 0)
                file->addClient({senderIP, sender.userPort(), serverIP, sender.serverPort()});
            // MFC SearchList.cpp:218 offers this for videos; this client also answers
            // for images.
            const ED2KFileType type = getED2KFileTypeID(file->fileName());
            file->setPreviewPossible(sender.supportsPreview()
                                     && (type == ED2KFileType::Video || type == ED2KFileType::Image));
            file->addOrigins(SearchFile::OriginClient);
            file->setSearchID(searchID);
            addToList(file, true);
        }
    } catch (const FileException& ex) {
        // The files read so far stay listed; the peer keeps its connection.
        logDebug(QStringLiteral("Malformed shared file list from %1: %2")
                       .arg(sender.userName(), QString::fromUtf8(ex.what())));
    }

    emit tabHeaderUpdated(searchID);
    return searchID;
}

// ---------------------------------------------------------------------------
// Result processing — UDP (single result per packet)
// ---------------------------------------------------------------------------

void SearchList::processUDPSearchAnswer(const uint8* packet, uint32 size,
                                        bool optUTF8, const Endpoint& server)
{
    if (m_currentEd2kSearchID == 0)
        return;   // the sweep this answers is over

    // Validate server was in our request list
    if (!m_curED2KSentRequestsIPs.contains(server.address())) {
        logServerVerbose([&]() -> QString { return QStringLiteral("UDP search answer from %1 DROPPED — sender not in our sent-request set")
                             .arg(server.toString()); });
        return;
    }

    // SearchFile and the spam records keep the ed2k (IPv4) form; 0 for an IPv6 server.
    const uint32 serverIP = server.address().toNetworkUint32();
    const uint16 serverPort = server.port();

    // MFC SearchList.cpp:303-319: one count per server that answers
    if (m_curED2KAnsweredIPs.insert(server.address()).second)
        ++m_receivedUdpAnswers[m_currentEd2kSearchID];

    SafeMemFile data(packet, size);
    uint32 parsedResults = 0;

    // A single UDP datagram can contain multiple concatenated search results,
    // each separated by an OP_EDONKEYPROT + OP_GLOBSEARCHRES header.
    // (Matches MFC eMule: srchybrid/UDPSocket.cpp do-while loop)
    do {
        auto* file = new SearchFile(data, optUTF8, serverIP, serverPort);
        file->setSearchID(m_currentEd2kSearchID);
        // Nobody set this: the UDP-server spam criteria never saw a UDP answer
        file->markServersUdpAnswer();
        file->addOrigins(SearchFile::OriginGlobal);
        noteCatalogueSender(m_currentEd2kSearchID, *file, server.address());

        auto& record = m_udpServerRecords[serverIP];
        record.totalResults++;
        ++parsedResults;

        addToList(file, false, serverIP);

        // Check for another concatenated result (proto + opcode header)
        qint64 remaining = data.length() - data.position();
        if (remaining >= 2) {
            uint8 proto = data.readUInt8();
            if (proto != OP_EDONKEYPROT) {
                data.seek(-1, SEEK_CUR);
                break;
            }
            uint8 opcode = data.readUInt8();
            if (opcode != OP_GLOBSEARCHRES) {
                data.seek(-2, SEEK_CUR);
                break;
            }
        }
    } while (data.position() < data.length());

    logServerVerbose([&]() -> QString { return QStringLiteral("UDP search answer from %1 — parsed %2 result(s)")
                         .arg(argStr(server.toString()), argStr(parsedResults)); });

    emit tabHeaderUpdated(m_currentEd2kSearchID);
}

void SearchList::addMetaSearchResult(uint32 searchID, SearchFile* file)
{
    if (!findEntry(searchID)) {
        delete file;   // the tab was closed while the answer was on its way
        return;
    }
    file->setSearchID(searchID);
    if (!file->isEd3kResult())
        file->addOrigins(SearchFile::OriginServer);
    const QString filter = std::exchange(m_resultFileType, {});
    addToList(file, false, 0);
    m_resultFileType = filter;
}

// ---------------------------------------------------------------------------
// Core: addToList — deduplication, parent/child grouping
// ---------------------------------------------------------------------------

void SearchList::addToList(SearchFile* rawFile, bool clientResponse,
                           uint32 fromUDPServerIP)
{
    std::unique_ptr<SearchFile> fileOwner(rawFile);

    // eNode meta row whose tags contradict its hash (plan §8.1)
    if (fileOwner->isInvalidMetaResult())
        return;

    // Apply file type filter; a peer's list is shown whole (MFC SearchList.cpp:406)
    if (!clientResponse && !m_resultFileType.isEmpty() && !fileOwner->fileType().isEmpty()) {
        if (fileOwner->fileType() != m_resultFileType)
            return; // filtered out, unique_ptr will delete
    }

    // A peer's own list entry has at least that peer as source (MFC SearchList.cpp:457)
    if (clientResponse && fileOwner->sourceCount() == 0)
        fileOwner->setSourceCount(1);

    // Repair UTF-8 mojibake before dedup/grouping and keyword stripping
    if (const QString repaired = repairUtf8Mojibake(fileOwner->fileName());
        repaired != fileOwner->fileName()) {
        fileOwner->setFileName(repaired, true);
    }

    // Compute name-without-keywords for spam detection
    if (fileOwner->nameWithoutKeywords().isEmpty()) {
        fileOwner->setNameWithoutKeywords(
            computeNameWithoutKeywords(fileOwner->fileName(), fileOwner->fileType()));
    }

    const uint32 searchID = fileOwner->searchID();
    auto* entry = findEntry(searchID);
    if (!entry) {
        // No entry for this search ID — shouldn't happen, but create one
        SearchListEntry newEntry;
        newEntry.searchID = searchID;
        m_fileLists.push_back(std::move(newEntry));
        entry = &m_fileLists.back();
    }

    // Look for existing parent with same hash
    const MD4Key hashKey(fileOwner->fileHash());
    const auto known = entry->rowByHash.find(hashKey);
    SearchFile* parent = known != entry->rowByHash.end() ? known->second : nullptr;

    // A listed file keeps every answer's sources; a new one must reach the limits
    if (!parent && !clientResponse
        && !meetsSourceLimits(*fileOwner, entry->minSources, entry->minCompleteSources))
        return;

    // servers and Kad know neither languages nor quality; ed3k nodes only "any of" the audio languages
    if (!parent && !clientResponse && !entry->media.isEmpty()
        && !entry->media.matches(fileOwner->audioLanguages(), fileOwner->subtitleLanguages(), fileOwner->videoQuality()))
        return;

    // Per-search cap on distinct files: flood guard, known files still merge.
    // A peer's list is shown whole (MFC has no cap)
    const uint32 cap = m_maxResultsPerSearch ? m_maxResultsPerSearch : kMaxResultsPerSearch;
    if (!parent && !clientResponse && entry->rowByHash.size() >= cap) {
        if (!entry->capLogged) {
            entry->capLogged = true;
            logDebug([&]() -> QString { return QStringLiteral("Search #%1 reached %2 distinct files — further new files ignored")
                         .arg(argStr(searchID), argStr(cap)); });
        }
        return;
    }

    if (parent) {
        // --- Found existing parent with same hash ---

        parent->addOrigins(fileOwner->origins());

        // Kad badge once any answer says the server found it on Kad (or a web page),
        // in either arrival order: legacy clients re-share Kad finds to their servers
        adoptKadOrigin(parent, *fileOwner);
        adoptKadOrigin(fileOwner.get(), *parent);
        for (auto* child : parent->listChildren())
            adoptKadOrigin(child, *parent);

        // If parent has no children yet, create first child as copy of parent
        if (parent->listChildCount() == 0) {
            auto firstChild = std::make_unique<SearchFile>(parent);
            firstChild->setSearchID(searchID);
            firstChild->setListParent(parent);
            parent->addListChild(firstChild.get());
            entry->files.push_back(std::move(firstChild));
        }

        // Check if there's an existing child with the same filename
        SearchFile* matchingChild = nullptr;
        for (auto* child : parent->listChildren()) {
            if (child->fileName().compare(fileOwner->fileName(), Qt::CaseInsensitive) == 0) {
                matchingChild = child;
                break;
            }
        }

        // Servers relaying one swarm or one Kad count all report the same sources
        const bool networkWide = parent->hasNetworkWideSources();
        const uint32 sourcesBefore = parent->sourceCount();
        uint32 addedSources = fileOwner->sourceCount();

        // Kad publish trust: the best any answer reported, not the first one's
        const auto trust = [](const SearchFile* f) { return f->kadPublishInfo() & 0xFFFF; };
        if (trust(fileOwner.get()) > trust(parent))
            parent->setKadPublishInfo(fileOwner->kadPublishInfo());
        if (matchingChild && trust(fileOwner.get()) > trust(matchingChild))
            matchingChild->setKadPublishInfo(fileOwner->kadPublishInfo());

        // The parent knows every server that has the file (MFC SearchList.cpp:529-538)
        for (const auto& server : fileOwner->servers())
            parent->addServer(server);
        parent->addAudioLanguages(fileOwner->audioLanguages());
        parent->addSubtitleLanguages(fileOwner->subtitleLanguages());
        if (parent->statedResolution().isEmpty())
            parent->setStatedResolution(fileOwner->statedResolution());
        // found by a server and an indexer: either can give the file
        if (parent->meta().indexerResult.isEmpty() && !fileOwner->meta().indexerResult.isEmpty())
            parent->setIndexerResult(fileOwner->meta().indexerResult);

        // ed3k: one publisher's record may lack the eD2K hash another's has (§14.4 join);
        // a wrong one is caught by the join's pair check
        if (fileOwner->isEd3kResult() && fileOwner->ed3kEd2k().size() == 16) {
            if (parent->ed3kEd2k().size() != 16)
                parent->setEd3k(parent->ed3kRoot(), fileOwner->ed3kEd2k());
            if (matchingChild && matchingChild->ed3kEd2k().size() != 16)
                matchingChild->setEd3k(matchingChild->ed3kRoot(), fileOwner->ed3kEd2k());
        }

        if (matchingChild) {
            // Two answers for one name disagreeing on the AICH root: trust neither, and
            // remember it so a third cannot bring one back (MFC SearchList.cpp:489-503).
            if (fileOwner->fileIdentifier().hasAICHHash()) {
                FileIdentifier& childId = matchingChild->fileIdentifier();
                if (childId.hasAICHHash()) {
                    if (childId.getAICHHash() != fileOwner->fileIdentifier().getAICHHash()) {
                        matchingChild->setFoundMultipleAICH();
                        childId.clearAICHHash();
                        matchingChild->clearAICHVoters();
                    }
                } else if (!matchingChild->hasFoundMultipleAICH()) {
                    childId.setAICHHash(fileOwner->fileIdentifier().getAICHHash());
                }
                // Who stands behind the root the child now has.
                if (childId.hasAICHHash()) {
                    for (const Address& voter : fileOwner->aichVoters())
                        matchingChild->addAICHVoter(voter);
                    if (!fileOwner->isKadResult() || fileOwner->isAICHVouchedDirectly())
                        matchingChild->setAICHVouchedDirectly();
                }
            }

            // Merge sources into existing child
            matchingChild->addSources(fileOwner->sourceCount());
            matchingChild->addCompleteSources(fileOwner->completeSourceCount());

            // Merge client/server lists
            for (const auto& client : fileOwner->clients())
                matchingChild->addClient(client);
            for (const auto& server : fileOwner->servers())
                matchingChild->addServer(server);
        } else {
            // New child with different filename
            noteSeen(*fileOwner, *entry, /*newToSearch*/ false);
            fileOwner->setListParent(parent);
            parent->addListChild(fileOwner.get());
            entry->files.push_back(std::move(fileOwner));
        }

        // Recompute the parent from its children: eD2K sums them, Kad and eNode meta
        // rows take the max.
        // Set, never add — the children already hold every answer so far. Name, size
        // and type follow the most available child (MFC SearchList.cpp:541-592).
        uint32 allSources = 0;
        uint32 allComplete = 0;
        const auto& children = parent->listChildren();
        std::vector<FileNameCandidate> candidates;
        std::vector<const SearchFile*> childPtrs;
        candidates.reserve(children.size());
        childPtrs.reserve(children.size());
        for (const auto* child : children) {
            if (networkWide) {
                allSources = std::max(allSources, child->sourceCount());
                allComplete = std::max(allComplete, child->completeSourceCount());
            } else {
                allSources += child->sourceCount();
                allComplete += child->completeSourceCount();
            }
            candidates.push_back({child->fileName(), child->sourceCount()});
            childPtrs.push_back(child);
        }
        const SearchFile* bestChild = childPtrs.empty()
            ? nullptr
            : childPtrs[selectBestFileNameCandidate(candidates)];
        if (bestChild) {
            parent->setFileSize(bestChild->fileSize());
            if (parent->fileName() != bestChild->fileName()) {
                parent->setFileName(bestChild->fileName());
                parent->setNameWithoutKeywords(bestChild->nameWithoutKeywords());
            }
            parent->setFileType(bestChild->fileType());
            parent->setSourceCount(allSources);
            parent->setCompleteSourceCount(allComplete);
        }

        // The parent carries a root only when every child that has one agrees on it
        // (MFC SearchList.cpp:548-600). It is seeded as Verified by a download.
        const AICHHash* agreed = nullptr;
        bool conflict = false;
        for (const auto* child : parent->listChildren()) {
            const FileIdentifier& childId = child->fileIdentifier();
            if (childId.hasAICHHash()) {
                if (!agreed)
                    agreed = &childId.getAICHHash();
                else if (*agreed != childId.getAICHHash())
                    conflict = true;
            } else if (child->hasFoundMultipleAICH()) {
                conflict = true;
            }
        }
        if (agreed && !conflict)
            parent->fileIdentifier().setAICHHash(*agreed);
        else
            parent->fileIdentifier().clearAICHHash();

        // Update spam rating
        if (!clientResponse) {
            doSpamRating(parent, true, true,
                         fromUDPServerIP != 0, fromUDPServerIP);
        }

        // A relayed count adds only what it raised the row by
        if (networkWide && !parent->isKadResult())
            addedSources = parent->sourceCount() > sourcesBefore ? parent->sourceCount() - sourcesBefore : 0;
        addResultCount(searchID, parent->fileHash(), addedSources, parent->isConsideredSpam());

        assess(parent);
        stamp(parent);
        emit resultUpdated(parent);

    } else {
        // --- No parent found — new top-level entry ---

        SearchFile* newFile = fileOwner.get();
        noteSeen(*newFile, *entry, /*newToSearch*/ true);
        entry->files.push_back(std::move(fileOwner));
        entry->rowByHash.emplace(hashKey, newFile);

        // Update counters
        m_foundFilesCount[searchID]++;

        // Calculate spam rating
        if (!clientResponse) {
            doSpamRating(newFile, true, false,
                         fromUDPServerIP != 0, fromUDPServerIP);
        }
        addResultCount(searchID, newFile->fileHash(), newFile->sourceCount(),
                       newFile->isConsideredSpam());

        assess(newFile);
        stamp(newFile);
        emit resultAdded(newFile);
    }
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

SearchFile* SearchList::searchFileByHash(const uint8* hash, uint32 searchID) const
{
    const auto* entry = findEntry(searchID);
    if (!entry)
        return nullptr;

    const auto it = entry->rowByHash.find(MD4Key(hash));
    return it != entry->rowByHash.end() ? it->second : nullptr;
}

SearchList::ResultPage SearchList::resultsSince(uint32 searchID, uint64 since, size_t maxRows) const
{
    ResultPage page;
    page.stamp = m_changeSeq;
    forEachResult(searchID, [&page, since](const SearchFile* file) {
        ++page.total;
        if (since == 0 || file->changeSeq() > since)
            page.rows.push_back(file);
    });
    if (maxRows == 0 || page.rows.size() <= maxRows)
        return page;

    // Stamps are unique, so the last one sent is where the next page starts
    std::ranges::sort(page.rows, {}, [](const SearchFile* file) { return file->changeSeq(); });
    page.rows.resize(maxRows);
    page.stamp = page.rows.back()->changeSeq();
    page.more = true;
    return page;
}

SearchFile* SearchList::restoredFile(const uint8* hash) const
{
    for (const auto& file : m_restoredFiles) {
        if (md4equ(file->fileHash(), hash))
            return file.get();
    }
    return nullptr;
}

QByteArray SearchList::ed3kRootOf(const uint8* hash) const
{
    for (const auto& entry : m_fileLists)
        for (const auto& file : entry.files)
            if (file->isEd3kResult() && md4equ(file->fileHash(), hash))
                return file->ed3kRoot();
    const SearchFile* restored = restoredFile(hash);
    return restored && restored->isEd3kResult() ? restored->ed3kRoot() : QByteArray();
}

QByteArray SearchList::ed3kEd2kOf(const uint8* hash) const
{
    for (const auto& entry : m_fileLists)
        for (const auto& file : entry.files)
            if (file->isEd3kResult() && md4equ(file->fileHash(), hash) && file->ed3kEd2k().size() == 16)
                return file->ed3kEd2k();
    const SearchFile* restored = restoredFile(hash);
    return restored && restored->isEd3kResult() ? restored->ed3kEd2k() : QByteArray();
}

SearchFile* SearchList::adoptRestoredFile(std::unique_ptr<SearchFile> file)
{
    if (!file)
        return nullptr;
    if (SearchFile* held = restoredFile(file->fileHash()))
        return held;

    // Only rows the user opened end up here; the cap is against a runaway sender
    static constexpr size_t kMaxRestoredFiles = 1000;
    if (m_restoredFiles.size() >= kMaxRestoredFiles)
        m_restoredFiles.pop_front();

    file->setSearchID(0);
    file->setNameWithoutKeywords(computeNameWithoutKeywords(file->fileName(), file->fileType()));
    m_restoredFiles.push_back(std::move(file));
    assess(m_restoredFiles.back().get());
    return m_restoredFiles.back().get();
}

// ---------------------------------------------------------------------------
// Kad notes
// ---------------------------------------------------------------------------

bool SearchList::addNotes(const uint8* fileHash, const QByteArray& publisherId,
                          uint8 rating, const QString& comment, const QString& name)
{
    if (!fileHash)
        return false;

    // Every list, not just the active tab: the user may have several searches
    // open and the same file can appear in more than one of them.
    bool added = false;
    for (const auto& entry : m_fileLists) {
        for (const auto& file : entry.files) {
            if (!md4equ(file->fileHash(), fileHash))
                continue;
            file->addKadNote(publisherId, rating, comment, name);
            added = true;
            if (!file->listParent())
                assess(file.get());
            stamp(file.get());
            emit resultUpdated(file.get());
        }
    }
    // No resultUpdated: a restored row is in no list, its dialog re-fetches by itself
    if (SearchFile* restored = restoredFile(fileHash)) {
        restored->addKadNote(publisherId, rating, comment, name);
        assess(restored);
        added = true;
    }
    return added;
}

void SearchList::setNotesSearchStatus(const uint8* fileHash, bool running)
{
    if (!fileHash)
        return;

    for (const auto& entry : m_fileLists) {
        for (const auto& file : entry.files) {
            if (!md4equ(file->fileHash(), fileHash))
                continue;
            file->setKadCommentSearchRunning(running);
            stamp(file.get());
            emit resultUpdated(file.get());
        }
    }
    if (SearchFile* restored = restoredFile(fileHash))
        restored->setKadCommentSearchRunning(running);
}

void SearchList::updateResults(const std::function<bool(SearchFile*)>& change)
{
    for (const auto& entry : m_fileLists) {
        for (const auto& file : entry.files) {
            if (file->listParent() != nullptr || !change(file.get()))
                continue;
            stamp(file.get());
            emit resultUpdated(file.get());
        }
    }
}

std::vector<uint32> SearchList::searchIDs() const
{
    std::vector<uint32> ids;
    for (const SearchListEntry& entry : m_fileLists) {
        if (!entry.clientSharedFiles)
            ids.push_back(entry.searchID);
    }
    return ids;
}

std::vector<std::pair<uint32, QString>> SearchList::clientLists() const
{
    std::vector<std::pair<uint32, QString>> out;
    for (const SearchListEntry& entry : m_fileLists) {
        if (entry.clientSharedFiles)
            out.emplace_back(entry.searchID, entry.title);
    }
    return out;
}

uint32 SearchList::resultCount(uint32 searchID) const
{
    const auto* entry = findEntry(searchID);
    if (!entry)
        return 0;

    uint32 count = 0;
    for (const auto& file : entry->files) {
        if (file->listParent() == nullptr)
            ++count;
    }
    return count;
}

uint32 SearchList::foundFiles(uint32 searchID) const
{
    auto it = m_foundFilesCount.find(searchID);
    return (it != m_foundFilesCount.end()) ? it->second : 0;
}

uint32 SearchList::catalogueServerCount(uint32 searchID) const
{
    const auto* entry = findEntry(searchID);
    return entry ? static_cast<uint32>(entry->catalogueServers.size()) : 0;
}

uint32 SearchList::foundSources(uint32 searchID) const
{
    auto it = m_foundSourcesCount.find(searchID);
    return (it != m_foundSourcesCount.end()) ? it->second : 0;
}

// ---------------------------------------------------------------------------
// Spam detection
// ---------------------------------------------------------------------------

void SearchList::doSpamRating(SearchFile* file,
                              bool countAsHit,
                              bool /*updateParent*/,
                              bool fromUDP,
                              uint32 fromUDPServerIP)
{
    if (!file)
        return;

    // Filter off: nothing is rated (MFC SearchList.cpp:869); a rating from before goes
    if (!thePrefs.enableSearchResultFilter()) {
        file->setSpamRating(0);
        return;
    }

    uint32 rating = 0;

    // --- Criterion 1: Hash hit (100 pts) ---
    MD4Key hashKey(file->fileHash());
    if (m_knownSpamHashes.contains(hashKey)) {
        if (m_knownSpamHashes[hashKey]) // true = spam
            rating += 100;
    }

    // --- Criterion 2: Filename match (80/50 pts) ---
    const QString& name = file->fileName();
    const QString& nameNoKw = file->nameWithoutKeywords();

    // Exact name match
    for (const auto& spamName : m_knownSpamNames) {
        if (name.compare(spamName, Qt::CaseInsensitive) == 0) {
            rating += 80;
            break;
        }
    }

    // Similar name match (Levenshtein distance)
    if (!nameNoKw.isEmpty()) {
        for (const auto& similarName : m_knownSimilarSpamNames) {
            uint32 dist = levenshteinDistance(nameNoKw, similarName);
            uint32 maxLen = std::max(static_cast<uint32>(nameNoKw.length()),
                                     static_cast<uint32>(similarName.length()));
            if (maxLen > 0) {
                double similarity = 1.0 - (static_cast<double>(dist) / maxLen);
                if (similarity >= 0.9) {
                    rating += 60;
                    break;
                } else if (similarity >= 0.8) {
                    rating += 50;
                    break;
                } else if (similarity >= 0.7) {
                    rating += 40;
                    break;
                }
            }
        }
    }

    // --- Criterion 3: Size similarity (10 pts) ---
    uint64 fSize = static_cast<uint64>(file->fileSize());
    for (uint64 spamSize : m_knownSpamSizes) {
        // Within 5% or 5MB
        uint64 threshold = std::max(spamSize / 20, uint64{5 * 1024 * 1024});
        uint64 diff = (fSize > spamSize) ? (fSize - spamSize) : (spamSize - fSize);
        if (diff <= threshold) {
            rating += 10;
            break;
        }
    }

    // --- Criterion 4: answered over UDP by a server marked for spam (21/15/10 pts) ---
    // MFC srchybrid/SearchList.cpp:939-961.
    for (const auto& server : file->servers()) {
        if (server.ip == 0 || !server.udpAnswer || !m_knownSpamServerIPs.contains(server.ip))
            continue;
        if (file->servers().size() != 1)
            rating += 10;   // other servers know the file too
        else if (m_knownSpamServerIPs.size() <= 10)
            rating += 21;
        else
            rating += 15;   // a long list: the marks were handed out freely
        break;
    }

    // --- Criterion 5: only UDP servers known for spam have it (30 pts) ---
    // MFC srchybrid/SearchList.cpp:964-994. A "normal" server is a TCP answer, or a
    // UDP server with under half its results marked.
    bool normalServerWithoutCurrent = file->servers().empty();
    bool normalServer = normalServerWithoutCurrent;
    for (const auto& server : file->servers()) {
        if (!server.udpAnswer) {
            normalServerWithoutCurrent = true;
            normalServer = true;
            break;
        }
        const auto udpIt = m_udpServerRecords.find(server.ip);
        if (udpIt == m_udpServerRecords.end())
            continue;
        const UDPServerRecord& rec = udpIt->second;
        if (rec.totalResults > 0 && rec.totalResults >= rec.spamResults
            && rec.spamResults * 100 / rec.totalResults < 50) {
            normalServerWithoutCurrent = normalServerWithoutCurrent || fromUDPServerIP != server.ip;
            normalServer = true;
        }
    }
    if (!normalServer)
        rating += 30;

    // --- Criterion 7: Heuristic on UDP results (60/39 pts) ---
    // MFC srchybrid/SearchList.cpp:998-1040: a file with many sources that no normal
    // server but the answering one knows, once enough servers were heard.
    {
        const auto count = [searchID = file->searchID()](const std::unordered_map<uint32, uint32>& map) {
            const auto it = map.find(searchID);
            return it != map.end() ? it->second : 0u;
        };
        if (!normalServerWithoutCurrent
            && (count(m_receivedUdpAnswers) >= 3 || count(m_requestedUdpAnswers) >= 5)
            && file->sourceCount() > 100) {
            // A source in a UDP server's own /24: the server advertises its own files
            bool sourceServer = false;
            for (const auto& server : file->servers()) {
                if (server.ip == 0)
                    continue;
                sourceServer = std::any_of(file->clients().cbegin(), file->clients().cend(),
                    [&server](const SearchFile::SClient& client) {
                        return (client.ip & 0x00FFFFFFu) == (server.ip & 0x00FFFFFFu);
                    });
                if (sourceServer)
                    break;
            }
            const ED2KFileType type = getED2KFileTypeID(file->fileName());
            const bool smallProgram = (type == ED2KFileType::Program || type == ED2KFileType::Archive)
                && fSize > 102'400 && fSize < 10'485'760;
            rating += (smallProgram || sourceServer) ? 60 : 39;
        }
    }

    // --- Criterion 6: Source IP hit (39 pts) ---
    for (const auto& client : file->clients()) {
        if (m_knownSpamSourcesIPs.contains(client.ip)) {
            rating += 39;
            break;
        }
    }

    file->setSpamRating(rating);

    // Update UDP server spam tracking
    if (countAsHit && fromUDP && fromUDPServerIP != 0) {
        auto& rec = m_udpServerRecords[fromUDPServerIP];
        if (file->isConsideredSpam())
            rec.spamResults++;
    }
}

void SearchList::markFileAsSpam(SearchFile* file, bool addToFilter)
{
    if (!file)
        return;

    file->setSpamRating(SEARCH_SPAM_THRESHOLD); // ensure it's marked

    if (addToFilter) {
        // Add hash
        MD4Key hashKey(file->fileHash());
        m_knownSpamHashes[hashKey] = true;

        // Add filename
        if (!file->fileName().isEmpty()) {
            if (!m_knownSpamNames.contains(file->fileName(), Qt::CaseInsensitive))
                m_knownSpamNames.append(file->fileName());
        }

        // Add name-without-keywords for similarity matching
        if (!file->nameWithoutKeywords().isEmpty()) {
            if (!m_knownSimilarSpamNames.contains(file->nameWithoutKeywords(), Qt::CaseInsensitive))
                m_knownSimilarSpamNames.append(file->nameWithoutKeywords());
        }

        // Add file size
        uint64 fSize = static_cast<uint64>(file->fileSize());
        if (fSize > 0) {
            if (std::find(m_knownSpamSizes.begin(), m_knownSpamSizes.end(), fSize) ==
                m_knownSpamSizes.end())
            {
                m_knownSpamSizes.push_back(fSize);
            }
        }

        // Add source IPs
        for (const auto& client : file->clients())
            m_knownSpamSourcesIPs[client.ip] = true;

        // ...and the servers that pushed it at us over UDP — MFC :1211-1213.
        for (const auto& server : file->servers()) {
            if (server.ip != 0 && server.udpAnswer)
                m_knownSpamServerIPs.insert(server.ip);
        }
    }

    assess(file->listParent() ? file->listParent() : file);
    stamp(file);
    emit spamStatusChanged(file);

    // ed3k: the publisher's other files lose confidence in every tab
    if (addToFilter && file->ed3kPublisher().size() == 16 && !m_knownSpamPublishers.contains(file->ed3kPublisher())) {
        m_knownSpamPublishers.insert(file->ed3kPublisher());
        reassessPublisher(file->ed3kPublisher());
    }
}

void SearchList::markFileAsNotSpam(SearchFile* file, bool removeFromFilter)
{
    if (!file)
        return;

    file->setSpamRating(0);

    if (removeFromFilter) {
        // Remove hash from spam list (mark as not-spam)
        MD4Key hashKey(file->fileHash());
        m_knownSpamHashes[hashKey] = false;

        // Remove filename from spam lists
        m_knownSpamNames.removeAll(file->fileName());
        m_knownSimilarSpamNames.removeAll(file->nameWithoutKeywords());

        // Remove file size
        uint64 fSize = static_cast<uint64>(file->fileSize());
        std::erase(m_knownSpamSizes, fSize);

        // Remove source IPs
        for (const auto& client : file->clients())
            m_knownSpamSourcesIPs.erase(client.ip);

        for (const auto& server : file->servers())
            m_knownSpamServerIPs.erase(server.ip);
    }

    assess(file->listParent() ? file->listParent() : file);
    stamp(file);
    emit spamStatusChanged(file);

    if (removeFromFilter && m_knownSpamPublishers.remove(file->ed3kPublisher()))
        reassessPublisher(file->ed3kPublisher());
}

void SearchList::recalculateSpamRatings(uint32 searchID)
{
    auto* entry = findEntry(searchID);
    if (!entry)
        return;

    for (auto& file : entry->files) {
        if (file->listParent() == nullptr) {
            const bool wasSpam = file->isConsideredSpam();
            doSpamRating(file.get(), false, false, false, 0);
            assess(file.get());
            stamp(file.get());   // the verdict may have moved without the spam flag
            if (wasSpam != file->isConsideredSpam())
                emit spamStatusChanged(file.get());
        }
    }
}

// ---------------------------------------------------------------------------
// Persistence — spam filter
// ---------------------------------------------------------------------------

/// MFC SPAMFILTER_FILENAME — srchybrid/SearchList.cpp:60. Same layout, so the file can
/// be carried over in either direction.
static constexpr QLatin1String kSpamFilterFilename{"SearchSpam.met"};

void SearchList::saveSpamFilter(const QString& configDir) const
{
    // Never loaded: nothing here that the file does not hold already — MFC :1356.
    if (!m_spamFilterLoaded)
        return;

    const QString filePath = QDir(configDir).filePath(kSpamFilterFilename);
    SafeFile file;
    if (!file.open(filePath, QIODevice::WriteOnly)) {
        logDebug(QStringLiteral("Failed to save %1").arg(filePath));
        return;
    }

    try {
        // Record order as MFC CSearchList::SaveSpamFilter — srchybrid/SearchList.cpp:1354.
        file.writeUInt8(MET_HEADER_I64TAGS);
        file.writeUInt32(static_cast<uint32>(
            static_cast<std::size_t>(m_knownSpamNames.size())
            + static_cast<std::size_t>(m_knownSimilarSpamNames.size())
            + m_knownSpamSizes.size()
            + m_knownSpamHashes.size()
            + m_knownSpamServerIPs.size()
            + m_knownSpamSourcesIPs.size()
            + m_udpServerRecords.size()
            + static_cast<std::size_t>(m_knownSpamPublishers.size())));

        for (const auto& name : m_knownSpamNames)
            Tag(static_cast<uint8>(SP_FILEFULLNAME), name).writeNewEd2kTag(file, UTF8Mode::OptBOM);
        for (const auto& name : m_knownSimilarSpamNames)
            Tag(static_cast<uint8>(SP_FILESIMILARNAME), name).writeNewEd2kTag(file, UTF8Mode::OptBOM);
        for (const uint64 size : m_knownSpamSizes)
            Tag(static_cast<uint8>(SP_FILESIZE), size).writeNewEd2kTag(file);
        for (const auto& [key, isSpam] : m_knownSpamHashes) {
            Tag(static_cast<uint8>(isSpam ? SP_FILEHASHSPAM : SP_FILEHASHNOSPAM),
                key.data.data()).writeNewEd2kTag(file);
        }
        for (const uint32 ip : m_knownSpamServerIPs)
            Tag(static_cast<uint8>(SP_FILESERVERIP), ip).writeNewEd2kTag(file);
        for (const auto& [ip, _] : m_knownSpamSourcesIPs)
            Tag(static_cast<uint8>(SP_FILESOURCEIP), ip).writeNewEd2kTag(file);
        for (const auto& [ip, record] : m_udpServerRecords) {
            QByteArray blob(12, Qt::Uninitialized);
            auto* buf = reinterpret_cast<uint8*>(blob.data());
            pokeUInt32(buf, ip);
            pokeUInt32(buf + 4, record.totalResults);
            pokeUInt32(buf + 8, record.spamResults);
            Tag(static_cast<uint8>(SP_UDPSERVERSPAMRATIO), blob).writeNewEd2kTag(file);
        }
        // own tag id: MFC/eMuleAI skip it on load
        for (const QByteArray& id : m_knownSpamPublishers)
            Tag(static_cast<uint8>(SP_ED3KPUBLISHER), reinterpret_cast<const uint8*>(id.constData())).writeNewEd2kTag(file);
    } catch (const FileException& ex) {
        logDebug(QStringLiteral("Failed to save %1: %2")
                       .arg(filePath, QString::fromStdString(ex.what())));
    }
}

void SearchList::loadSpamFilter(const QString& configDir)
{
    m_knownSpamNames.clear();
    m_knownSimilarSpamNames.clear();
    m_knownSpamServerIPs.clear();
    m_knownSpamSourcesIPs.clear();
    m_knownSpamHashes.clear();
    m_knownSpamSizes.clear();
    m_knownSpamPublishers.clear();
    m_spamFilterLoaded = true;

    const QString filePath = QDir(configDir).filePath(kSpamFilterFilename);
    SafeFile file;
    if (!file.open(filePath, QIODevice::ReadOnly))
        return;

    try {
        if (file.readUInt8() != MET_HEADER_I64TAGS) {
            logDebug(QStringLiteral("Failed to load %1, invalid first byte").arg(filePath));
            return;
        }

        for (uint32 i = file.readUInt32(); i > 0; --i) {
            Tag tag(file, false);

            switch (tag.nameId()) {
            case SP_FILEHASHSPAM:
                if (tag.isHash())
                    m_knownSpamHashes[MD4Key(tag.hashValue())] = true;
                break;
            case SP_FILEHASHNOSPAM:
                if (tag.isHash())
                    m_knownSpamHashes[MD4Key(tag.hashValue())] = false;
                break;
            case SP_FILEFULLNAME:
                if (tag.isStr())
                    m_knownSpamNames.append(tag.strValue());
                break;
            case SP_FILESIMILARNAME:
                if (tag.isStr())
                    m_knownSimilarSpamNames.append(tag.strValue());
                break;
            case SP_FILESOURCEIP:
                if (tag.isInt())
                    m_knownSpamSourcesIPs[tag.intValue()] = true;
                break;
            case SP_FILESERVERIP:
                if (tag.isInt())
                    m_knownSpamServerIPs.insert(tag.intValue());
                break;
            case SP_FILESIZE:
                if (tag.isInt())
                    m_knownSpamSizes.push_back(tag.intValue());
                else if (tag.isInt64(false))
                    m_knownSpamSizes.push_back(tag.int64Value());
                break;
            case SP_UDPSERVERSPAMRATIO:
                if (tag.isBlob() && tag.blobValue().size() == 12) {
                    const auto* buf = reinterpret_cast<const uint8*>(tag.blobValue().constData());
                    UDPServerRecord& record = m_udpServerRecords[peekUInt32(buf)];
                    record.totalResults = peekUInt32(buf + 4);
                    record.spamResults = peekUInt32(buf + 8);
                }
                break;
            case SP_ED3KPUBLISHER:
                if (tag.isHash())
                    m_knownSpamPublishers.insert(QByteArray(reinterpret_cast<const char*>(tag.hashValue()), 16));
                break;
            default:
                break;
            }
        }
    } catch (const FileException& ex) {
        logDebug(QStringLiteral("Failed to load %1: %2")
                       .arg(filePath, QString::fromStdString(ex.what())));
    }
}

// ---------------------------------------------------------------------------
// Private helpers
// ---------------------------------------------------------------------------

SearchListEntry* SearchList::findEntry(uint32 searchID)
{
    for (auto& entry : m_fileLists) {
        if (entry.searchID == searchID)
            return &entry;
    }
    return nullptr;
}

const SearchListEntry* SearchList::findEntry(uint32 searchID) const
{
    for (const auto& entry : m_fileLists) {
        if (entry.searchID == searchID)
            return &entry;
    }
    return nullptr;
}

void SearchList::stamp(SearchFile* file)
{
    if (!file)
        return;
    SearchFile* top = file->listParent() ? file->listParent() : file;
    top->setChangeSeq(++m_changeSeq);
}

void SearchList::resetUdpRequestTracking()
{
    m_curED2KSentRequestsIPs.clear();
    m_curED2KAnsweredIPs.clear();
}

void SearchList::noteTcpSearchSent(uint32 searchID)
{
    OwedTcpAnswer owed;
    owed.searchID = searchID;
    if (const SearchListEntry* entry = findEntry(searchID))
        owed.keywords = entry->keywords;
    m_owedTcpAnswers.push_back(std::move(owed));
    if (m_owedTcpAnswers.size() > kMaxOwedTcpAnswers)
        m_owedTcpAnswers.pop_front();
}

bool SearchList::takeOwedTcpAnswer(const std::vector<std::unique_ptr<SearchFile>>& files)
{
    if (m_owedTcpAnswers.empty())
        return true;   // nothing recorded: the current search's, as before

    const auto score = [&files](const OwedTcpAnswer& owed) {
        int hits = 0;
        for (const auto& file : files) {
            hits += keywordHits(file->fileName(), owed.keywords);
            const auto hash = QByteArray::fromRawData(
                reinterpret_cast<const char*>(file->fileHash()), 16).toHex();
            if (owed.keywords.contains(QString::fromLatin1(hash)))
                ++hits;   // ed2k::<hash> search
        }
        return hits;
    };
    size_t owner = 0;
    int best = score(m_owedTcpAnswers.front());
    for (size_t i = 1; i < m_owedTcpAnswers.size(); ++i) {
        if (const int hits = score(m_owedTcpAnswers[i]); hits > best) {
            best = hits;
            owner = i;
        }
    }
    const uint32 searchID = m_owedTcpAnswers[owner].searchID;
    m_owedTcpAnswers.erase(m_owedTcpAnswers.begin(),
                           m_owedTcpAnswers.begin() + static_cast<std::ptrdiff_t>(owner) + 1);
    return searchID != 0 && searchID == m_currentEd2kSearchID;
}

bool SearchList::assess(SearchFile* file)
{
    if (!file || file->listParent())
        return false;

    FakeFileInput in;
    in.name = file->fileName();
    in.size = static_cast<uint64>(file->fileSize());
    in.claimedType = file->fileType();
    in.observedNames = file->seenNameList();
    in.spamRating = file->spamRating();
    in.consideredSpam = file->isConsideredSpam();
    in.userRating = file->userRating();
    in.mediaLengthSec = file->getIntTagValue(FT_MEDIA_LENGTH);
    in.mediaBitrateKbps = file->getIntTagValue(FT_MEDIA_BITRATE);
    in.artist = file->getStrTagValue(FT_MEDIA_ARTIST);
    in.album = file->getStrTagValue(FT_MEDIA_ALBUM);
    in.title = file->getStrTagValue(FT_MEDIA_TITLE);
    in.kadTrust = kadTrustFromPublishInfo(file->kadPublishInfo());
    if (const SearchListEntry* entry = findEntry(file->searchID()))
        in.ignoredNameWords = entry->keywords;
    // A torrent / Usenet row: judged on its names, the spam filter and what the catalogue says
    in.passwordProtected = file->isMetaResult()
        && (file->meta().flags & META_FLAG_PASSWORD_PROTECTED) != 0;
    // ed3k: the publishers of the row and its children against the marked ones
    if (file->isEd3kResult() && !m_knownSpamPublishers.isEmpty()) {
        const auto note = [&in, this](const SearchFile* f) {
            if (f->ed3kPublisher().isEmpty())
                return;
            if (m_knownSpamPublishers.contains(f->ed3kPublisher()))
                in.spamPublisher = true;
            else
                in.cleanPublisher = true;
        };
        note(file);
        for (const SearchFile* child : file->listChildren())
            note(child);
    }

    for (const auto& [publisher, note] : file->kadNotesCache()) {
        in.kadNoteRatedFake = in.kadNoteRatedFake || note.rating == 1;
        if (!note.comment.isEmpty())
            in.comments.push_back(note.comment);
    }

    // The names of this search, and whether its answers disagree on the AICH root
    in.multipleAICH = file->hasFoundMultipleAICH();
    const AICHHash* root = nullptr;
    for (const SearchFile* child : file->listChildren()) {
        in.observedNames.push_back(child->fileName());
        const FileIdentifier& id = child->fileIdentifier();
        if (child->hasFoundMultipleAICH())
            in.multipleAICH = true;
        else if (id.hasAICHHash()) {
            if (root && *root != id.getAICHHash())
                in.multipleAICH = true;
            root = &id.getAICHHash();
        }
    }

    const FakeFileVerdict verdict = assessFile(in, activeFakeFileRules());
    const bool changed = !file->hasFakeVerdict() || file->fakeVerdict() != verdict;
    file->setFakeVerdict(verdict);
    return changed;
}

QString SearchList::computeNameWithoutKeywords(const QString& name, const QString& /*fileType*/)
{
    // Strip file extension
    QString result = name;
    auto dotPos = result.lastIndexOf(u'.');
    if (dotPos > 0)
        result = result.left(dotPos);

    // Strip common bracket content: [xxx], (xxx), {xxx}
    static const QRegularExpression bracketRe(QStringLiteral(R"([\[\(\{][^\]\)\}]*[\]\)\}])"));
    result.remove(bracketRe);

    // Replace common separators with spaces
    result.replace(u'_', u' ');
    result.replace(u'-', u' ');
    result.replace(u'.', u' ');

    // Normalize whitespace
    result = result.simplified().toLower();

    return result;
}

// ---------------------------------------------------------------------------
// adoptKadOrigin — private; carry the stronger server-found origin over
// ---------------------------------------------------------------------------

void SearchList::adoptKadOrigin(SearchFile* file, const SearchFile& from)
{
    const auto rank = [](const SearchFile& f) { return f.isKadOrigin() ? (f.isWebOrigin() ? 1 : 2) : 0; };
    if (rank(from) <= rank(*file))
        return;
    file->setKadOrigin(true);
    file->setWebOrigin(from.isWebOrigin());
    // The tag too, so a stored search restores the flag
    file->deleteTag(FT_META_NETWORK);
    file->addTagUnique(Tag(FT_META_NETWORK, static_cast<uint32>(from.isWebOrigin() ? FT_META_NETWORK_WEB : FT_META_NETWORK_KAD)));
}

// ---------------------------------------------------------------------------
// acceptedKadAICHHash — private; the one AICH hash a Kad result may carry
// ---------------------------------------------------------------------------

bool SearchList::acceptedKadAICHHash(const QByteArray& votes, uint32 publishInfo, AICHHash& out)
{
    // TAG_KADAICHHASHRESULT: count, then (popularity, hash[20]) each — MFC Search.cpp:1129-1143.
    // A short blob is a corrupt one: nothing from it is used.
    if (votes.isEmpty())
        return false;
    const auto* p = reinterpret_cast<const uint8*>(votes.constData());
    const qsizetype entrySize = 1 + static_cast<qsizetype>(kAICHHashSize);
    const uint8 count = p[0];
    if (votes.size() < 1 + count * entrySize)
        return false;

    uint32 found = 0;
    uint8 popularity = 0;
    for (uint8 i = 0; i < count; ++i) {
        const uint8* e = p + 1 + i * entrySize;
        if (e[0] == 0)
            continue;
        ++found;
        popularity = e[0];
        out = AICHHash(e + 1);
    }

    // Exactly one hash, reported by more than a third of the publishers, is as good as
    // a link's. Several, or a rare one, are ignored: a wrong AICH hash breaks recovery,
    // and MD4 alone still downloads the file (MFC SearchList.cpp:784-803).
    const uint8 publishers = static_cast<uint8>((publishInfo >> 16) & 0xFF);
    return found == 1 && publishers > 0 && publishers / popularity <= 3;
}

// MFC CSearchList::AddResultCount — the availability total the result limit runs on
void SearchList::addResultCount(uint32 searchID, const uint8* hash, uint32 count, bool spam)
{
    // files we already have or are downloading don't count towards the limit
    if ((theApp.sharedFileList && theApp.sharedFileList->getFileByID(hash))
        || (theApp.downloadQueue && theApp.downloadQueue->userFileByID(hash)))
        return;

    // a spam file counts as at most 5
    const bool capped = spam && thePrefs.enableSearchResultFilter();
    m_foundSourcesCount[searchID] += capped ? std::min(count, uint32{5}) : count;
}

// Before addToList: counts the servers that sent catalogue or Kad-origin rows themselves.
void SearchList::noteCatalogueSender(uint32 searchID, const SearchFile& file, const Address& server)
{
    if (!file.isMetaResult() && !file.isKadOrigin())
        return;
    if (auto* entry = findEntry(searchID))
        entry->catalogueServers.insert(server);
}

void SearchList::reassessPublisher(const QByteArray& publisher)
{
    const auto hasPublisher = [&publisher](const SearchFile* f) {
        if (!f->isEd3kResult())
            return false;
        if (f->ed3kPublisher() == publisher)
            return true;
        const auto& kids = f->listChildren();
        return std::any_of(kids.cbegin(), kids.cend(), [&publisher](const SearchFile* c) { return c->ed3kPublisher() == publisher; });
    };
    updateResults([&](SearchFile* f) { return hasPublisher(f) && assess(f); });
    // restored rows are in no list (no signal): their dialog re-fetches
    for (const auto& f : m_restoredFiles) {
        if (hasPublisher(f.get()))
            assess(f.get());
    }
}

HeapEstimate::Parts SearchList::memoryParts() const
{
    using namespace HeapEstimate;
    const auto fileBytes = [](const SearchFile& f) {
        std::size_t n = sizeof(SearchFile) + kHeapBlock + of(f.fileName()) + std::size_t(f.tags().capacity()) * sizeof(Tag);
        for (const Tag& tag : f.tags())
            n += tag.heapBytes();
        return n;
    };
    std::size_t files = 0;
    std::size_t bytes = 0;
    for (const SearchListEntry& list : m_fileLists)
        for (const auto& f : list.files) {
            ++files;
            bytes += kHeapNode + fileBytes(*f);
        }
    std::size_t restored = 0;
    for (const auto& f : m_restoredFiles)
        restored += kHeapNode + fileBytes(*f);
    const std::size_t hashes = m_knownSpamHashes.size() + m_knownSpamSourcesIPs.size() + m_knownSpamServerIPs.size();
    return {{"results", files, bytes},
            {"restored results", m_restoredFiles.size(), restored},
            {"spam lists", hashes + std::size_t(m_knownSpamNames.size() + m_knownSimilarSpamNames.size()),
             hashes * (kHeapNode + sizeof(MD4Key)) + of(m_knownSpamNames) + of(m_knownSimilarSpamNames)}};
}

} // namespace eMule
