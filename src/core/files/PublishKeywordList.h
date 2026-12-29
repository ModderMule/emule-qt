#pragma once

/// @file PublishKeywordList.h
/// @brief Kad keyword publishing list — port of MFC CPublishKeyword/CPublishKeywordList.
///
/// Manages per-keyword file references for Kademlia keyword publishing.
/// Each keyword maps to a Kad ID (MD4 of lowercase UTF-8) and a set of files.

#include "kademlia/KadUInt128.h"
#include "utils/Types.h"

#include <QHash>
#include <QString>

#include <algorithm>
#include <ctime>
#include <functional>
#include <list>
#include <unordered_map>
#include <vector>

namespace eMule {

class KnownFile;

// ---------------------------------------------------------------------------
// PublishKeyword — a single keyword with its Kad ID and file references
// ---------------------------------------------------------------------------

class PublishKeyword {
public:
    /// Files one keyword publish carries (MFC); more go out in later batches.
    static constexpr int kMaxFilesPerPublish = 150;

    explicit PublishKeyword(const QString& keyword);
    /// @p lower: @p keyword in lower case, known already.
    PublishKeyword(const QString& keyword, const QString& lower);

    [[nodiscard]] const QString& keyword() const { return m_keyword; }
    [[nodiscard]] const kad::UInt128& kadID() const { return m_kadID; }
    [[nodiscard]] const std::vector<KnownFile*>& fileRefs() const { return m_files; }
    [[nodiscard]] int refCount() const { return static_cast<int>(m_files.size()); }
    /// Publishes of up to 150 files a @p refs-file keyword needs per 24 h.
    [[nodiscard]] static int publishUnits(int refs)
    {
        return (std::max(refs, 0) + kMaxFilesPerPublish - 1) / kMaxFilesPerPublish;
    }
    /// Publishes this keyword needs per 24 h, at least one.
    [[nodiscard]] int batches() const { return std::max(publishUnits(refCount()), 1); }

    /// Returns true if @p file was not referenced yet. Looks through all references.
    bool addRef(KnownFile* file);
    /// The same for a file known to be new here.
    void addNewRef(KnownFile* file) { m_files.push_back(file); }
    void removeRef(KnownFile* file);
    void removeAllReferences() { m_files.clear(); }

    /// Rotate the first @p count entries to the back (round-robin publishing).
    void rotateReferences(int count);

    [[nodiscard]] time_t nextPublishTime() const { return m_nextPublishTime; }
    void setNextPublishTime(time_t t) { m_nextPublishTime = t; }

    [[nodiscard]] uint32 publishedCount() const { return m_publishedCount; }
    void incPublishedCount() { ++m_publishedCount; }
    void resetPublishedCount() { m_publishedCount = 0; }

private:
    QString m_keyword;
    kad::UInt128 m_kadID;
    friend class PublishKeywordList;
    std::vector<KnownFile*> m_files;        // publish order (rotated)
    time_t m_nextPublishTime = 0;
    uint32 m_publishedCount = 0;
};

// ---------------------------------------------------------------------------
// PublishKeywordList — manages all keywords for keyword publishing
// ---------------------------------------------------------------------------

class PublishKeywordList {
public:
    PublishKeywordList() = default;

    /// Extract words from file name and add file references.
    void addKeywords(KnownFile* file);

    /// Remove the file from the keywords it was added under — those, not the ones its
    /// name gives now, so a rename in between leaves nothing behind.
    void removeKeywords(KnownFile* file);

    /// Get the next keyword for round-robin publishing.
    /// Returns nullptr when the list is exhausted (call resetNextKeyword).
    PublishKeyword* getNextKeyword();

    /// Reset the round-robin iterator to the beginning.
    void resetNextKeyword();

    /// First keyword from the cursor (wrapping) that @p due says yes to, looking at
    /// no more than @p maxLook; the cursor moves past it. nullptr if none of them is.
    PublishKeyword* nextDueKeyword(int maxLook, const std::function<bool(PublishKeyword&)>& due);

    /// Drop every file reference but keep the keywords and their publish times
    /// (MFC RemoveAllKeywordReferences). Follow with purgeUnreferencedKeywords().
    void removeAllKeywordReferences();

    /// Remove keywords with zero file references.
    void purgeUnreferencedKeywords();

    /// Clear all keywords.
    void removeAllKeywords();

    [[nodiscard]] time_t nextPublishTime() const { return m_nextPublishTime; }
    void setNextPublishTime(time_t t) { m_nextPublishTime = t; }

    [[nodiscard]] int keywordCount() const { return static_cast<int>(m_keywords.size()); }
    /// Sum of PublishKeyword::publishUnits() over all keywords: the 24 h publish work.
    [[nodiscard]] int publishUnits() const { return m_publishUnits; }
    /// Estimate; walks everything.
    [[nodiscard]] std::size_t memoryBytes() const;

private:
    using KeywordIter = std::list<PublishKeyword>::iterator;

    /// Erase one keyword, keeping the cursor and the index in step.
    KeywordIter eraseKeyword(KeywordIter it);

    std::list<PublishKeyword> m_keywords;
    KeywordIter m_nextKeywordIter = m_keywords.end();
    /// Lowercased keyword -> its list entry (std::list iterators stay valid).
    QHash<QString, KeywordIter> m_index;
    /// The keywords each file is referenced under, each once. A keyword goes only when no
    /// file is left under it, so none of these dangles.
    std::unordered_map<KnownFile*, std::vector<KeywordIter>> m_wordsOf;
    time_t m_nextPublishTime = 0;
    int m_publishUnits = 0;
};

} // namespace eMule
