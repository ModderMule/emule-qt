#include "pch.h"
/// @file PublishKeywordList.cpp
/// @brief Kad keyword publishing list — port of MFC CPublishKeyword/CPublishKeywordList.

#include "files/PublishKeywordList.h"
#include "files/KnownFile.h"
#include "kademlia/KadMiscUtils.h"
#include "utils/HeapEstimate.h"


namespace eMule {

// ===========================================================================
// PublishKeyword
// ===========================================================================

PublishKeyword::PublishKeyword(const QString& keyword)
    : PublishKeyword(keyword, kad::kadTagStrToLower(keyword))
{
}

PublishKeyword::PublishKeyword(const QString& keyword, const QString& lower)
    : m_keyword(keyword == lower ? lower : keyword)   // one string with the list's index
{
    kad::getKeywordHash(lower, m_kadID);
}

bool PublishKeyword::addRef(KnownFile* file)
{
    if (!file || std::ranges::find(m_files, file) != m_files.end())
        return false;
    m_files.push_back(file);
    return true;
}

void PublishKeyword::removeRef(KnownFile* file)
{
    auto it = std::ranges::find(m_files, file);
    if (it != m_files.end())
        m_files.erase(it);
}

void PublishKeyword::rotateReferences(int count)
{
    if (count <= 0 || m_files.size() <= 1)
        return;
    int n = std::min(count, static_cast<int>(m_files.size()));
    std::rotate(m_files.begin(), m_files.begin() + n, m_files.end());
}

// ===========================================================================
// PublishKeywordList
// ===========================================================================

void PublishKeywordList::addKeywords(KnownFile* file)
{
    if (!file)
        return;

    bool wasEmpty = m_keywords.empty();

    // Of the name and, for a collection with an author key, that key first — which is what
    // makes "Search Author's Collections" findable (srchybrid/SharedFileList.cpp:709).
    const std::vector<QString> words = file->kadKeywords();

    std::vector<KeywordIter>& registered = m_wordsOf[file];
    registered.reserve(registered.size() + words.size());
    for (const auto& word : words) {
        const QString lower = kad::kadTagStrToLower(word);

        // Find existing keyword or create new one
        auto it = m_index.constFind(lower);
        if (it == m_index.constEnd()) {
            m_keywords.emplace_back(word, lower);
            it = m_index.insert(lower, std::prev(m_keywords.end()));
            m_nextPublishTime = 0;
        }
        // A published keyword that gains a file is due again on the next lap. MIN2S(30)
        // is MFC's absolute "long ago", not a delay (SharedFileList.cpp:220-227).
        // find, not ranges::contains: GCC 12 (Ubuntu 22.04 build) lacks it
        const KeywordIter entry = *it;
        if (std::ranges::find(registered, entry) != registered.end())
            continue;
        registered.push_back(entry);
        PublishKeyword& kw = *entry;
        const int unitsBefore = PublishKeyword::publishUnits(kw.refCount());
        kw.addNewRef(file);
        m_publishUnits += PublishKeyword::publishUnits(kw.refCount()) - unitsBefore;
        if (kw.nextPublishTime() > MIN2S(30))
            kw.setNextPublishTime(MIN2S(30));
    }

    // Initialize the round-robin iterator when first keywords are added.
    // Without this, m_nextKeywordIter is singular.
    if (wasEmpty && !m_keywords.empty())
        m_nextKeywordIter = m_keywords.begin();
}

void PublishKeywordList::removeKeywords(KnownFile* file)
{
    if (!file)
        return;

    const auto wordsIt = m_wordsOf.find(file);
    if (wordsIt == m_wordsOf.end())
        return;

    for (const KeywordIter kw : wordsIt->second) {
        const int unitsBefore = PublishKeyword::publishUnits(kw->refCount());
        kw->removeRef(file);
        m_publishUnits += PublishKeyword::publishUnits(kw->refCount()) - unitsBefore;
        if (kw->refCount() == 0)
            eraseKeyword(kw);
    }
    m_wordsOf.erase(wordsIt);
}

PublishKeyword* PublishKeywordList::getNextKeyword()
{
    if (m_keywords.empty())
        return nullptr;

    if (m_nextKeywordIter == m_keywords.end())
        return nullptr;

    auto* kw = &(*m_nextKeywordIter);
    ++m_nextKeywordIter;
    return kw;
}

void PublishKeywordList::resetNextKeyword()
{
    m_nextKeywordIter = m_keywords.begin();
}

PublishKeyword* PublishKeywordList::nextDueKeyword(int maxLook,
                                                  const std::function<bool(PublishKeyword&)>& due)
{
    const int looks = std::min(maxLook, keywordCount());
    for (int i = 0; i < looks; ++i) {
        if (m_nextKeywordIter == m_keywords.end())
            m_nextKeywordIter = m_keywords.begin();
        PublishKeyword& kw = *m_nextKeywordIter++;
        if (due(kw))
            return &kw;
    }
    return nullptr;
}

void PublishKeywordList::removeAllKeywordReferences()
{
    for (auto& kw : m_keywords)
        kw.removeAllReferences();
    m_wordsOf.clear();
    m_publishUnits = 0;
}

void PublishKeywordList::purgeUnreferencedKeywords()
{
    for (auto it = m_keywords.begin(); it != m_keywords.end(); ) {
        if (it->refCount() == 0)
            it = eraseKeyword(it);
        else
            ++it;
    }
}

void PublishKeywordList::removeAllKeywords()
{
    m_keywords.clear();
    m_index.clear();
    m_wordsOf.clear();
    m_publishUnits = 0;
    m_nextKeywordIter = m_keywords.end();
}

PublishKeywordList::KeywordIter PublishKeywordList::eraseKeyword(KeywordIter it)
{
    if (m_nextKeywordIter == it)
        ++m_nextKeywordIter;
    m_index.remove(kad::kadTagStrToLower(it->keyword()));
    m_publishUnits -= PublishKeyword::publishUnits(it->refCount());
    m_nextPublishTime = 0;
    return m_keywords.erase(it);
}

std::size_t PublishKeywordList::memoryBytes() const
{
    using namespace HeapEstimate;
    std::size_t n = table(m_index) + m_wordsOf.size() * (kHeapNode + sizeof(*m_wordsOf.begin()));
    for (const PublishKeyword& k : m_keywords)
        n += kHeapNode + sizeof(k) + of(k.m_keyword) + k.m_files.capacity() * sizeof(KnownFile*);
    for (const auto& [file, words] : m_wordsOf)
        n += words.capacity() * sizeof(KeywordIter);
    return n;
}

} // namespace eMule
