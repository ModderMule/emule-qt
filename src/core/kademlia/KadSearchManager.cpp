#include "pch.h"
/// @file KadSearchManager.cpp
/// @brief Kademlia search lifecycle management implementation.

#include "kademlia/KadSearchManager.h"
#include "kademlia/Kademlia.h"
#include "kademlia/KadIndexed.h"
#include "kademlia/KadContact.h"
#include "kademlia/KadLog.h"
#include "kademlia/KadMiscUtils.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadRoutingZone.h"
#include "kademlia/KadSearch.h"
#include "kademlia/KadStats.h"
#include "utils/ArgStr.h"

#include <algorithm>
#include <vector>


namespace eMule::kad {

// ---------------------------------------------------------------------------
// Static data
// ---------------------------------------------------------------------------

uint32 SearchManager::s_totalResponsesReceived = 0;
SearchMap SearchManager::s_searches;

// ---------------------------------------------------------------------------
// Public methods
// ---------------------------------------------------------------------------

bool SearchManager::isSearching(uint32 searchID)
{
    for (const auto& [target, search] : s_searches) {
        if (search->getSearchID() == searchID)
            return true;
    }
    return false;
}

void SearchManager::stopSearch(uint32 searchID, bool /*delayDelete*/)
{
    for (auto it = s_searches.begin(); it != s_searches.end(); ++it) {
        if (it->second->getSearchID() == searchID) {
            Search* search = it->second;
            s_searches.erase(it);
            search->prepareToStop();
            delete search;
            notifySearchesChanged();
            return;
        }
    }
}

void SearchManager::stopAllSearches()
{
    SearchMap searches = std::move(s_searches);
    s_searches.clear();
    for (auto& [target, search] : searches) {
        search->prepareToStop();
        delete search;
    }
    notifySearchesChanged();
}

Search* SearchManager::prepareLookup(SearchType type, bool start, const UInt128& id, const QString& guiName)
{
    // Check if already searching for this target
    if (alreadySearchingFor(id))
        return nullptr;

    // Overloaded keyword: no store until the mark runs out. MFC SearchManager.cpp:181-187.
    if (type == SearchType::StoreKeyword) {
        if (auto* indexed = Kademlia::getInstanceIndexed(); indexed && !indexed->sendStoreRequest(id))
            return nullptr;
    }

    auto* search = new Search();
    search->setTargetID(id);
    search->setSearchType(type);
    // Set the display name before starting so the first GUI push carries it.
    if (!guiName.isEmpty())
        search->setGUIName(guiName);

    if (start) {
        if (!startSearch(search)) {
            delete search;
            return nullptr;
        }
    }

    return search;
}

KeywordSelection SearchManager::selectKeyword(const QString& expression,
                                              const QString& preferredKeyword)
{
    KeywordSelection sel;

    std::vector<QString> words;
    getWords(kadTagStrToLower(expression), words);
    if (words.empty())
        return sel;   // status stays TooShort

    // Longest word first (rarest target, least loaded node; ed3k rule too), ties
    // in expression order. MFC takes the first word.
    std::ranges::stable_sort(words, std::ranges::greater{},
                             [](const QString& w) { return w.toUtf8().size(); });

    // Explicit target keyword (e.g. from an incoming Store Keyword row): try it first
    // so Kad queries the same DHT target nodes that received the store.
    if (!preferredKeyword.isEmpty()) {
        std::vector<QString> prefWords;
        getWords(kadTagStrToLower(preferredKeyword), prefWords);
        if (!prefWords.empty()) {
            const QString& pref = prefWords.front();
            std::erase(words, pref);
            words.insert(words.begin(), pref);
        }
    }

    sel.primaryKeyword = words.front();

    // The Kad DHT indexes every keyword of a file individually, so any word of
    // the expression is a valid target. Take the preferred/longest one not already
    // being searched for — otherwise "ubuntu desktop" would block "ubuntu desktops".
    for (const auto& word : words) {
        UInt128 target;
        getKeywordHash(word, target);
        if (alreadySearchingFor(target))
            continue;
        sel.status = KeywordStatus::Ok;
        sel.keyword = word;
        sel.isFallback = (word != sel.primaryKeyword);
        return sel;
    }

    sel.status = KeywordStatus::AllActive;
    return sel;
}

Search* SearchManager::prepareFindKeywords(const QString& expression,
                                            uint32 searchTermsSize,
                                            const uint8* searchTermsData,
                                            const QString& targetKeyword,
                                            uint32 searchID)
{
    // Split keywords first, then hash only a single word (MFC behavior).
    // The Kad DHT indexes keywords individually, so the target for "test file"
    // is MD4("test"), not MD4("test file").
    QString lowerExpression = kadTagStrToLower(expression);
    std::vector<QString> words;
    getWords(lowerExpression, words);
    if (words.empty())
        return nullptr;

    // Callers that already built a search-terms blob pass the keyword it was
    // built against, so target hash and blob can never disagree. Everyone else
    // gets the same selection here.
    QString keyword = targetKeyword;
    if (keyword.isEmpty()) {
        const KeywordSelection sel = selectKeyword(expression);
        if (sel.status != KeywordStatus::Ok)
            return nullptr;
        keyword = sel.keyword;
    }

    UInt128 target;
    getKeywordHash(keyword, target);

    // Check for duplicate
    if (alreadySearchingFor(target))
        return nullptr;

    auto* search = new Search();
    if (searchID != 0)
        search->m_searchID = searchID;
    search->setTargetID(target);
    search->setSearchType(SearchType::Keyword);
    search->setGUIName(expression);

    // Copy split words for search term matching
    search->m_words = std::move(words);

    // Store search terms data
    if (searchTermsSize > 0 && searchTermsData)
        search->setSearchTermData(searchTermsSize, searchTermsData);

    return search;
}

bool SearchManager::startSearch(Search* search)
{
    if (!search)
        return false;

    // Check for duplicate
    if (s_searches.count(search->getTarget()) > 0) {
        logKad(QStringLiteral("Kad: Search for %1 already active")
                   .arg(search->getTarget().toHexString()));
        return false;
    }

    // Populate initial contacts from routing table.
    // While still connecting (no verified contact yet), include type-3
    // nodes.dat contacts so bootstrap lookups have candidates.
    UInt128 distance(RoutingZone::localKadId());
    distance.xorWith(search->getTarget());

    //uint32 maxType = (kadInst && !kadInst->isConnected()) ? 3 : KADEMLIA_FIND_VALUE; // MFC always 3
    uint32 maxType = 3;

    if (auto* rz = Kademlia::getInstanceRoutingZone()) {
        ContactMap contacts;
        // setInUse=true (MFC Go(), Search.cpp:172): pin these so the routing
        // zone cannot free them while they sit untried in m_possible.
        rz->getClosestTo(maxType, search->getTarget(),
                         distance, 50, contacts, true, true);
        search->pinFetchedContacts(contacts);
        for (auto& [dist, contact] : contacts)
            search->m_possible[dist] = contact;
    }

    s_searches[search->getTarget()] = search;
    search->go();

    switch (search->getSearchType()) {
    case SearchType::Keyword:      countKad(&KadCounters::searchesKeyword); break;
    case SearchType::File:
    case SearchType::FindSource:   countKad(&KadCounters::searchesSource); break;
    case SearchType::Notes:        countKad(&KadCounters::searchesNotes); break;
    case SearchType::StoreFile:
    case SearchType::StoreKeyword:
    case SearchType::StoreNotes:   countKad(&KadCounters::publishes); break;
    default:                       countKad(&KadCounters::searchesNode); break;
    }

    logKad(QStringLiteral("Kad: Started %1 search %2 for %3")
               .arg(argStr(Search::getTypeName(search->getSearchType())),
                    argStr(search->getSearchID()),
                    argStr(search->getTarget().toHexString())));

    notifySearchesChanged();
    return true;
}

void SearchManager::processResponse(const UInt128& target, uint32 fromIP, uint16 fromPort,
                                     ContactArray& results, const KadUDPKey& senderKey)
{
    auto it = s_searches.find(target);
    if (it == s_searches.end()) {
        // No matching search — delete contacts
        for (auto* c : results)
            delete c;
        results.clear();
        return;
    }

    it->second->processResponse(fromIP, fromPort, results, senderKey);
    ++s_totalResponsesReceived;
}

uint8 SearchManager::getExpectedResponseContactCount(const UInt128& target)
{
    auto it = s_searches.find(target);
    if (it != s_searches.end())
        return it->second->getRequestContactCount();
    return 0;
}

void SearchManager::processResult(const UInt128& target, const UInt128& answer,
                                   TagList& info, uint32 fromIP, uint16 fromPort)
{
    auto it = s_searches.find(target);
    if (it != s_searches.end()) {
        it->second->processResult(answer, info, fromIP, fromPort);
    } else {
        logKad(QStringLiteral("Kad: SEARCH_RES result for %1 — search not found (already removed)")
                   .arg(target.toHexString()));
    }
}

bool SearchManager::expectsResultsFrom(const UInt128& target, uint32 fromIP, uint16 fromPort)
{
    const auto it = s_searches.find(target);
    return it != s_searches.end() && it->second->sentActionTo(fromIP, fromPort);
}

void SearchManager::processPublishResult(const UInt128& target, uint8 load, bool loadResponse)
{
    auto it = s_searches.find(target);
    if (it != s_searches.end()) {
        it->second->m_answers++;
        if (loadResponse)
            it->second->updateNodeLoad(load);

        // Immediately complete store searches that reached the answer threshold.
        uint32 maxAnswers = 0;
        switch (it->second->getSearchType()) {
        case SearchType::StoreFile:    maxAnswers = kSearchStoreFileTotal; break;
        case SearchType::StoreKeyword: maxAnswers = kSearchStoreKeywordTotal; break;
        case SearchType::StoreNotes:   maxAnswers = kSearchStoreNotesTotal; break;
        default: break;
        }
        if (maxAnswers > 0 && it->second->getAnswers() >= maxAnswers) {
            Search* search = it->second;
            s_searches.erase(it);
            search->prepareToStop();
            delete search;
            notifySearchesChanged();
        }
    }
}

void SearchManager::updateStats()
{
    // Count active searches by type so Kademlia knows whether it can start
    // new publish/search operations.  Matches MFC CSearchManager::UpdateStats().
    // Deletion is handled by jumpStart() which runs every ~1s.
    auto* prefs = Kademlia::getInstancePrefs();
    if (!prefs)
        return;

    uint8 totalFile = 0;
    uint8 totalStoreSrc = 0;
    uint8 totalStoreKey = 0;
    uint8 totalSource = 0;
    uint8 totalNotes = 0;
    uint8 totalStoreNotes = 0;

    for (const auto& [target, search] : s_searches) {
        switch (search->getSearchType()) {
        case SearchType::File:         ++totalFile;      break;
        case SearchType::StoreFile:    ++totalStoreSrc;  break;
        case SearchType::StoreKeyword: ++totalStoreKey;  break;
        case SearchType::FindSource:   ++totalSource;    break;
        case SearchType::Notes:        ++totalNotes;     break;
        case SearchType::StoreNotes:   ++totalStoreNotes; break;
        default: break;
        }
    }

    prefs->setTotalFile(totalFile);
    prefs->setTotalStoreSrc(totalStoreSrc);
    prefs->setTotalStoreKey(totalStoreKey);
    prefs->setTotalSource(totalSource);
    prefs->setTotalNotes(totalNotes);
    prefs->setTotalStoreNotes(totalStoreNotes);
}

bool SearchManager::alreadySearchingFor(const UInt128& target)
{
    return s_searches.count(target) > 0;
}

void SearchManager::cancelNodeFWCheckUDPSearch()
{
    // Cancel *every* match, not just the first. MFC SearchManager.cpp:487-493.
    std::vector<Search*> toDelete;
    for (auto it = s_searches.begin(); it != s_searches.end();) {
        if (it->second->getSearchType() == SearchType::NodeFwCheckUDP) {
            toDelete.push_back(it->second);
            it = s_searches.erase(it);
        } else {
            ++it;
        }
    }
    for (Search* search : toDelete) {
        search->prepareToStop();
        delete search;
    }
    if (!toDelete.empty())
        notifySearchesChanged();
}

bool SearchManager::findNodeFWCheckUDP()
{
    // The target is random, so alreadySearchingFor() can never dedupe this
    // search type — cancel any previous lookup explicitly instead, otherwise
    // repeated firewall rechecks stack up. MFC SearchManager.cpp:464.
    cancelNodeFWCheckUDPSearch();

    UInt128 target;
    target.setValueRandom();
    auto* search = prepareLookup(SearchType::NodeFwCheckUDP, true, target);
    return search != nullptr;
}

bool SearchManager::isFWCheckUDPSearch(const UInt128& target)
{
    auto it = s_searches.find(target);
    if (it != s_searches.end())
        return it->second->getSearchType() == SearchType::NodeFwCheckUDP;
    return false;
}

bool SearchManager::isNodeFWCheckUDPSearchActive()
{
    return std::ranges::any_of(s_searches, [](const auto& entry) {
        return entry.second->getSearchType() == SearchType::NodeFwCheckUDP;
    });
}

// ---------------------------------------------------------------------------
// Private methods
// ---------------------------------------------------------------------------

void SearchManager::findNode(const UInt128& id, bool complete)
{
    prepareLookup(complete ? SearchType::NodeComplete : SearchType::Node, true, id);
}

bool SearchManager::findNodeSpecial(const UInt128& id, KadClientSearcher* requester)
{
    auto* search = prepareLookup(SearchType::NodeSpecial, false, id);
    if (!search)
        return false;
    search->setNodeSpecialSearchRequester(requester);
    if (!startSearch(search)) {
        search->setNodeSpecialSearchRequester(nullptr);
        delete search;
        return false;
    }
    return true;
}

void SearchManager::cancelNodeSpecial(const KadClientSearcher* requester)
{
    std::vector<Search*> toDelete;
    for (auto it = s_searches.begin(); it != s_searches.end();) {
        if (it->second->getSearchType() == SearchType::NodeSpecial
            && it->second->getNodeSpecialSearchRequester() == requester) {
            toDelete.push_back(it->second);
            it = s_searches.erase(it);
        } else {
            ++it;
        }
    }
    for (Search* search : toDelete) {
        search->setNodeSpecialSearchRequester(nullptr);
        search->prepareToStop();
        delete search;
    }
    if (!toDelete.empty())
        notifySearchesChanged();
}

void SearchManager::jumpStart()
{
    // Find stalled searches and jump-start them; also prune expired ones.
    // Matches MFC CSearchManager::JumpStart() which is the main deletion path.
    time_t now = time(nullptr);
    std::vector<Search*> toDelete;
    struct PendingStep {
        UInt128 target;
        Search* search;
        bool stop;
    };
    std::vector<PendingStep> toStep;

    for (auto it = s_searches.begin(); it != s_searches.end();) {
        Search* search = it->second;
        bool del = false;
        bool stop = false;

        switch (search->getSearchType()) {
        case SearchType::File:
            if (now >= search->m_created + kSearchFileLifetime)
                del = true;
            else if (search->getAnswers() >= kSearchFileTotal
                     || now >= search->m_created + kSearchFileLifetime - 20)
                stop = true;
            break;
        case SearchType::Keyword:
            if (now >= search->m_created + kSearchKeywordLifetime)
                del = true;
            else if (search->getAnswers() >= kSearchKeywordTotal
                     || now >= search->m_created + kSearchKeywordLifetime - 20)
                stop = true;
            break;
        case SearchType::Notes:
            if (now >= search->m_created + kSearchNotesLifetime)
                del = true;
            else if (search->getAnswers() >= kSearchNotesTotal
                     || now >= search->m_created + kSearchNotesLifetime - 20)
                stop = true;
            break;
        case SearchType::FindBuddy:
            if (now >= search->m_created + kSearchFindBuddyLifetime)
                del = true;
            // answers = requests sent; MFC stops at kSearchFindBuddyTotal (10)
            else if (search->getAnswers() >= kSearchFindBuddyRequests
                     || now >= search->m_created + kSearchFindBuddyLifetime - 20)
                stop = true;
            break;
        case SearchType::FindSource:
            if (now >= search->m_created + kSearchFindSourceLifetime)
                del = true;
            else if (search->getAnswers() >= kSearchFindSourceTotal
                     || now >= search->m_created + kSearchFindSourceLifetime - 20)
                stop = true;
            break;
        case SearchType::Node:
        case SearchType::NodeFwCheckUDP:
            if (now >= search->m_created + kSearchNodeLifetime)
                del = true;
            break;
        case SearchType::NodeSpecial:
            if (now >= search->m_created + kSearchNodeLifetime
                || search->stopping()
                || search->getNodeSpecialSearchRequester() == nullptr)
                del = true;
            break;
        case SearchType::NodeComplete:
        {
            // In LAN mode, allow publishing after just 1 response since the
            // network is small and we don't need 10 answers to populate the table.
            const uint32_t minAnswers =
                (Kademlia::instance() && Kademlia::instance()->isRunningInLANMode())
                    ? 1 : kSearchNodeCompTotal;
            if (now >= search->m_created + kSearchNodeLifetime
                || (now >= search->m_created + kSearchNodeCompLifetime
                    && search->getAnswers() >= minAnswers))
            {
                del = true;
                // Tell Kad that it can start publishing.
                // Matches MFC SearchManager.cpp:315
                if (auto* prefs = Kademlia::getInstancePrefs())
                    prefs->setPublish(true);
            }
            break;
        }
        case SearchType::StoreFile:
            if (now >= search->m_created + kSearchStoreFileLifetime)
                del = true;
            else if (search->getAnswers() >= kSearchStoreFileTotal
                     || now >= search->m_created + kSearchStoreFileLifetime - 20)
                stop = true;
            break;
        case SearchType::StoreKeyword:
            if (now >= search->m_created + kSearchStoreKeywordLifetime)
                del = true;
            else if (search->getAnswers() >= kSearchStoreKeywordTotal
                     || now >= search->m_created + kSearchStoreKeywordLifetime - 20)
                stop = true;
            break;
        case SearchType::StoreNotes:
            if (now >= search->m_created + kSearchStoreNotesLifetime)
                del = true;
            else if (search->getAnswers() >= kSearchStoreNotesTotal
                     || now >= search->m_created + kSearchStoreNotesLifetime - 20)
                stop = true;
            break;
        default:
            if (now >= search->m_created + kSearchLifetime)
                del = true;
        }

        if (del) {
            toDelete.push_back(search);
            it = s_searches.erase(it);
        } else {
            toStep.push_back({it->first, search, stop});
            ++it;
        }
    }

    // Step surviving searches outside the s_searches iteration so callbacks that
    // mutate s_searches (e.g. starting/cancelling searches) cannot invalidate iterators.
    for (const PendingStep& step : toStep) {
        auto it = s_searches.find(step.target);
        if (it == s_searches.end() || it->second != step.search)
            continue;
        if (step.stop)
            step.search->prepareToStop();
        else
            step.search->jumpStart();
    }

    for (Search* search : toDelete) {
        search->retryUnstoredSource();
        delete search;
    }

    if (!toDelete.empty())
        notifySearchesChanged();
}

void SearchManager::notifySearchesChanged()
{
    if (auto* kad = Kademlia::instance())
        emit kad->searchesChanged();
}

} // namespace eMule::kad
