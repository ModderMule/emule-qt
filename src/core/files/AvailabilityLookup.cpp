#include "pch.h"
/// @file AvailabilityLookup.cpp
/// @brief Source lookup by hash on server, Kad and ed3k — implementation.

#include "files/AvailabilityLookup.h"

#include "app/AppContext.h"
#include "kademlia/KadPrefs.h"
#include "kademlia/KadSearch.h"
#include "kademlia/KadSearchManager.h"
#include "kademlia/Kademlia.h"
#include "prefs/Preferences.h"
#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "search/ServerHashSearch.h"
#include "server/ServerConnect.h"

#include <QPointer>

#include <memory>
#include <set>
#include <utility>

namespace eMule {

AvailabilityLookup::AvailabilityLookup(QObject* parent)
    : AvailabilityLookup(realBackend(), parent)
{
}

AvailabilityLookup::AvailabilityLookup(Backend backend, QObject* parent)
    : QObject(parent), m_backend(std::move(backend))
{
}

AvailabilityLookup::~AvailabilityLookup()
{
    cancelAll();
}

AvailabilityLookup::Asked AvailabilityLookup::start(const QByteArray& hash, uint64 size,
                                                    Asked want, uint64 nowMs)
{
    Asked asked;
    if (isBusy())
        return asked;
    const uint32 gen = ++m_generation;
    m_deadline = nowMs + kTimeoutMs;
    QPointer self(this);
    // Answers always arrive from the event loop: Kad answers from a search's destructor
    const auto deliver = [self, gen](auto handler) {
        if (!self)
            return;
        QMetaObject::invokeMethod(self, [self, gen, handler = std::move(handler)] {
            if (self && self->m_generation == gen)
                handler(*self);
        }, Qt::QueuedConnection);
    };
    if (want.server && serverReady()) {
        m_cancelServer = m_backend.askServer(hash, size, [deliver, hash](std::optional<ServerCount> n) {
            deliver([hash, n](AvailabilityLookup& l) {
                l.m_cancelServer = nullptr;
                emit l.serverAnswered(hash, n);
            });
        });
        asked.server = bool(m_cancelServer);
    }
    if (want.kad && kadReady()) {
        m_cancelKad = m_backend.askKad(hash, size, [deliver, hash](std::optional<KadCount> n) {
            deliver([hash, n](AvailabilityLookup& l) {
                l.m_cancelKad = nullptr;
                emit l.kadAnswered(hash, n);
            });
        });
        asked.kad = bool(m_cancelKad);
    }
    if (want.ed3k && ed3kReady(hash)) {
        m_cancelEd3k = m_backend.askEd3k(hash, size, [deliver, hash](std::optional<Ed3kCount> n) {
            deliver([hash, n](AvailabilityLookup& l) {
                l.m_cancelEd3k = nullptr;
                emit l.ed3kAnswered(hash, n);
            });
        });
        asked.ed3k = bool(m_cancelEd3k);
    }
    return asked;
}

void AvailabilityLookup::setEd3k(std::function<bool(const QByteArray&)> ready, Start<Ed3kDone> ask)
{
    if (auto cancel = std::exchange(m_cancelEd3k, nullptr))
        cancel();   // of the old one
    m_backend.ed3kReady = std::move(ready);
    m_backend.askEd3k = std::move(ask);
}

void AvailabilityLookup::expire(uint64 nowMs)
{
    if (isBusy() && nowMs >= m_deadline)
        cancelAll();
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

AvailabilityLookup::Backend AvailabilityLookup::realBackend()
{
    Backend b;
    b.serverReady = [] {
        return thePrefs.networkED2K() && theApp.searchList && theApp.serverConnect
            && theApp.serverConnect->isConnected();
    };
    b.kadReady = [] {
        const auto* kad = kad::Kademlia::instance();
        return thePrefs.kadEnabled() && kad && kad->isConnected();
    };
    b.askServer = [](const QByteArray& hash, uint64 size, ServerDone done) {
        return startServerHashSearch(*theApp.searchList, hash, size,
                                     [done](const SearchFile* found, bool over) {
            if (!found) {
                // A server without ed2k:: searches answers this too
                if (over)
                    done(std::nullopt);
                return false;
            }
            done(ServerCount{found->sourceCount(), found->completeSourceCount()});
            return true;
        });
    };
    b.askKad = [](const QByteArray& hash, uint64 size, KadDone done) -> std::function<void()> {
        const kad::UInt128 target(reinterpret_cast<const uint8*>(hash.constData()));
        auto* search = kad::SearchManager::prepareLookup(kad::SearchType::File, false, target);
        if (!search)
            return nullptr;   // a lookup on this hash is running already
        auto live = std::make_shared<bool>(false);   // set once it really runs
        search->setSourceCount(size, [done, live](const std::set<kad::UInt128>& ids) {
            if (!*live)
                return;
            KadCount n;
            const auto* prefs = kad::Kademlia::getInstancePrefs();
            n.self = prefs && ids.contains(prefs->clientHash());
            n.others = static_cast<uint32>(ids.size()) - (n.self ? 1u : 0u);
            done(ids.empty() ? std::nullopt : std::optional(n));
        });
        const uint32 searchID = search->getSearchID();
        if (!kad::SearchManager::startSearch(search)) {
            delete search;
            return nullptr;
        }
        *live = true;
        return [searchID] { kad::SearchManager::stopSearch(searchID, false); };
    };
    return b;
}

void AvailabilityLookup::cancelAll()
{
    ++m_generation;
    // Moved out first: a cancel may call back
    for (auto* half : {&m_cancelServer, &m_cancelKad, &m_cancelEd3k}) {
        if (auto cancel = std::move(*half)) {
            *half = nullptr;
            cancel();
        }
    }
}

} // namespace eMule
