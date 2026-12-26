#pragma once

/// @file ArrSearchBridge.h
/// @brief eD2K/Kad searches for Sonarr/Radarr: on demand (Torznab t=search) and in
///        the background from the Arr Wanted lists (the synthetic RSS feed).
///
/// eD2K has no feed, so an Arr RSS sync would find nothing between manual searches.
/// ArrWanted polls each instance's Wanted > Missing; this searches those titles one
/// at a time, spaced out, and keeps the hits for the no-query feed (mularr's idea).
/// Lives in the daemon across web server restarts.

#include "webserver/ArrCompat.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QTimer>

#include <functional>
#include <optional>

namespace eMule {

class SearchList;

class ArrSearchBridge : public QObject {
    Q_OBJECT

public:
    explicit ArrSearchBridge(QObject* parent = nullptr);
    ~ArrSearchBridge() override;

    /// Unset: theApp.searchList.
    void setSearchList(SearchList* list) { m_list = list; }

    struct Request {
        QString query;
        QList<int> categories;   ///< newznab ids, may be empty
        int limit = 100;
        std::optional<arr::WantedTerm> term{};   ///< what the hits are for, when known
        bool matchTerm = false;                  ///< drop names that are not @a term
    };
    using Done = std::function<void(const QList<arr::TorznabItem>&)>;

    /// Searches eD2K/Kad and answers after @p waitSeconds, or sooner when the search
    /// finishes. Same query within 15 min: answered from the cache.
    void search(const Request& request, int waitSeconds, Done done);

    /// The synthetic feed: background hits of the last 24 h, newest first, in
    /// @p categories (groups match; empty = all). All of it, the caller pages.
    [[nodiscard]] QList<arr::TorznabItem> feed(const QList<int>& categories) const;

    /// From ArrWanted: the whole Wanted list. Queued again from the start: never searched
    /// first, then the longest ago, so a long list is walked over several polls.
    void setWanted(const QList<arr::WantedTerm>& terms);
    /// @p terms in that order; @p searchedAt: ms since epoch, 0 = never. Instances take turns.
    [[nodiscard]] static QList<arr::WantedTerm> searchOrder(
        const QList<arr::WantedTerm>& terms, const std::function<qint64(const arr::WantedTerm&)>& searchedAt);
    /// Background searches on or off (arrApiEnabled and a poll interval).
    void setBackgroundEnabled(bool on);

    [[nodiscard]] int feedSize() const { return int(m_feed.size()); }

    /// One Wanted title for the status list.
    struct WantedStatus {
        arr::WantedTerm term;
        qint64 searchedAt = 0;   ///< ms since epoch, 0 = not yet
        int hits = 0;            ///< of the last search
        bool searching = false;
    };
    [[nodiscard]] QList<WantedStatus> wantedStatus() const;

private:
    struct Searched {
        qint64 at = 0;
        int hits = 0;
        QList<arr::Episode> episodes;   ///< asked for then: a new one makes the title due
    };
    struct Running {
        quint32 searchId = 0;
        QElapsedTimer age;
        int waitMs = 0;
        Request request;
        QString cacheKey;
        QList<Done> waiters;
        bool background = false;
        bool kadOnly = false;
    };
    struct Cached {
        qint64 at = 0;
        QList<arr::TorznabItem> items;
    };
    struct FeedEntry {
        arr::TorznabItem item;
        qint64 at = 0;
    };

    void tick();
    void startNextBackground();
    void finish(Running& run);
    [[nodiscard]] QList<arr::TorznabItem> harvest(const Running& run) const;
    [[nodiscard]] SearchList* list() const;
    [[nodiscard]] bool start(Running& run);
    void pruneFeed();
    [[nodiscard]] qint64 searchedAt(const arr::WantedTerm& term) const;

    SearchList* m_list = nullptr;
    QList<Running> m_running;
    QHash<QString, Cached> m_cache;
    QHash<QString, FeedEntry> m_feed;          ///< by guid
    QList<arr::WantedTerm> m_allWanted;        ///< the last Wanted lists
    QList<arr::WantedTerm> m_wanted;           ///< still to search this round
    QHash<QString, Searched> m_searched;       ///< by WantedTerm::key()
    QTimer m_tick;
    QElapsedTimer m_sinceBackground;
    bool m_backgroundOn = false;
};

} // namespace eMule
