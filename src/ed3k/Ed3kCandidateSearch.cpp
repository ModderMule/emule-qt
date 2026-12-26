/// @file Ed3kCandidateSearch.cpp
/// @brief Searches for candidates — implementation.

#include "Ed3kCandidateSearch.h"

#include "app/AppContext.h"
#include "enodemeta/MetaHash.h"
#include "kademlia/Kademlia.h"
#include "prefs/Preferences.h"
#include "search/GlobalSearchScheduler.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "search/SearchParams.h"
#include "search/SearchQueue.h"
#include "search/SearchStarter.h"
#include "server/ServerConnect.h"

#include <QFileInfo>
#include <QPointer>
#include <QRandomGenerator>
#include <QTimer>

#include <algorithm>

namespace eMule::ed3k {

namespace {

/// Waits for one internal search, hands its rows over and removes it.
class CandidateSearch : public QObject {
public:
    CandidateSearch(SearchList& list, uint32 searchID, int timeoutMs, std::function<void(SearchList&, uint32)> done)
        : m_list(&list), m_searchID(searchID), m_done(std::move(done))
    {
        connect(&list, &SearchList::searchStateChanged, this, [this](const SearchStatus& s) {
            if (s.searchID == m_searchID && (s.state == SearchRunState::Finished || s.state == SearchRunState::Failed))
                finish();
        });
        connect(&list, &QObject::destroyed, this, &QObject::deleteLater);
        // a search nobody ends (a server that went away)
        QTimer::singleShot(timeoutMs, this, [this] { finish(); });
    }

private:
    void finish()
    {
        if (!m_done)
            return;
        auto done = std::move(m_done);
        m_done = nullptr;
        // deferred: this runs inside the list's own signal
        QTimer::singleShot(0, this, [this, done = std::move(done)] {
            if (m_list) {
                done(*m_list, m_searchID);
                removeSearch(*m_list, m_searchID);
            }
            deleteLater();
        });
    }

    QPointer<SearchList> m_list;
    uint32 m_searchID;
    std::function<void(SearchList&, uint32)> m_done;
};

} // namespace

Ed3kCandidates::Hits candidateHits(const SearchList& list, uint32 searchID, const Ed3kCandidates::Query& q,
                                   const CandidateTorrentFetch& torrent)
{
    Ed3kCandidates::Hits out;
    list.forEachResult(searchID, [&](const SearchFile* f) {
        if (std::uint64_t(f->fileSize()) != q.size || f->isInvalidMetaResult())
            return;
        CandidateHit hit;
        hit.size = q.size;
        hit.name = f->fileName();
        hit.sources = int(f->sourceCount());
        if (f->isEd3kResult()) {
            hit.kind = CandidateHit::Kind::Ed3k;
            hit.id = f->ed3kRoot();
            hit.md4 = f->ed3kEd2k();
        } else if (f->isMetaResult()) {
            // an indexer's own row: may be a private tracker's, never joined unasked
            if (!f->meta().isTorrent() || !torrent || f->isIndexerOnly())
                return;
            // the job's own torrent: its Meta fetch would end as a duplicate
            if (std::ranges::any_of(q.ownTorrent, [f](const QByteArray& ih) { return enodemeta::verifyIdentity(f->fileHash(), ih); }))
                return;
            hit.kind = CandidateHit::Kind::Torrent;
            hit.id = QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16);
            if (!f->meta().filePath.isEmpty())
                hit.name = f->meta().filePath.section(u'/', -1);
            hit.sources = int(std::max(f->meta().seeders, f->sourceCount()));
            hit.magnet = f->meta().magnet;
            hit.fetch = torrent(*f);
            if (!hit.fetch)
                return;
        } else {
            hit.kind = CandidateHit::Kind::Ed2k;
            hit.id = QByteArray(reinterpret_cast<const char*>(f->fileHash()), 16);
        }
        out.push_back(std::move(hit));
    });
    return out;
}

Ed3kCandidates::Search candidateSearch(SearchList& list, CandidateTorrentFetch torrent)
{
    return [list = QPointer(&list), torrent = std::move(torrent)](Ed3kCandidates::Step step, const Ed3kCandidates::Query& q,
                                                                  Ed3kCandidates::Found found) -> bool {
        using Step = Ed3kCandidates::Step;
        if (!list)
            return false;
        if (step == Step::Memory) {
            Ed3kCandidates::Hits hits;
            for (const uint32 id : list->searchIDs())
                if (!list->isInternal(id))
                    std::ranges::move(candidateHits(*list, id, q, torrent), std::back_inserter(hits));
            found(std::move(hits));
            return true;
        }
        // the user's searches use the one server lane: only when nothing is there (a user's
        // search sent later takes it back from ours, SearchQueue::pump)
        const auto laneFree = [list] {
            return list->queue().serverSearchInFlight() == 0 && list->queue().queuedCount() == 0;
        };
        const auto* kad = kad::Kademlia::instance();
        const bool kadUp = kad && kad->isRunning() && kad->isConnected();
        const bool serverUp = theApp.serverConnect && theApp.serverConnect->isConnected();
        SearchParams params;
        switch (step) {
        case Step::Ed3kKad:
            params.type = SearchType::Ed3k;
            break;
        case Step::Ed2kKad:
            if (!kadUp)
                return false;
            params.type = SearchType::Kademlia;
            break;
        case Step::Torrents:
            // always with BitTorrent on: a torrent may be the best source. No server with the
            // catalogue known: the dispatch refuses or waits for a login's server info
            if (!torrent || !theApp.metaSearch || !thePrefs.btEnabled())
                return false;
            params.type = SearchType::MetaTorrent;
            break;
        case Step::Global:
            // UDP over the server list; without a server of ours it still goes with Kad up
            // (SearchStarter's wait rule). An answer ends a pending "more results" page
            if (!theApp.globalSearch || theApp.globalSearch->isRunning() || (!serverUp && !kadUp) || !laneFree())
                return false;
            params.type = SearchType::Ed2kGlobal;
            break;
        case Step::Server:
            // an answer of it ends a pending "more results" page
            if (!serverUp || !laneFree())
                return false;
            params.type = SearchType::Ed2kServer;
            break;
        case Step::Memory:
        case Step::Done:
            return false;
        }
        params.expression = q.words.join(u' ');
        params.searchTitle = params.expression;
        params.internal = true;
        // the Meta API bounds a release's total size: a file inside a folder torrent would not
        // be found. Its rows' own sizes are checked here
        if (step != Step::Torrents)
            params.minSize = params.maxSize = q.size;
        // a sweep: one server per 750 ms after our server's answer (50 s at most)
        const int timeoutMs = step == Step::Global ? int(SearchQueue::kSweepTimeoutMs) + 60 * 1000 : 4 * 60 * 1000;
        const auto start = [list, params, timeoutMs, q, torrent, found] {
            const SearchStartResult started = startSearch(*list, params);
            if (!started.ok)
                return false;
            new CandidateSearch(*list, started.searchID, timeoutMs, [q, torrent, found](SearchList& l, uint32 id) {
                found(candidateHits(l, id, q, torrent));
            });
            return true;
        };
        if (step != Step::Global)
            return start();
        // sweeps of files one after another: a random 0-10 s pause before each
        QTimer::singleShot(int(QRandomGenerator::global()->bounded(10001u)), list.data(), [list, laneFree, start, found] {
            const bool ok = list && theApp.globalSearch && !theApp.globalSearch->isRunning() && laneFree() && start();
            if (!ok)
                found({});
        });
        return true;
    };
}

} // namespace eMule::ed3k
