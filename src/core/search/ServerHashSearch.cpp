#include "pch.h"
/// @file ServerHashSearch.cpp
/// @brief One `ed2k::<hash>` search on the connected server — implementation.

#include "search/ServerHashSearch.h"

#include "search/SearchFile.h"
#include "search/SearchList.h"
#include "search/SearchParams.h"
#include "search/SearchQueue.h"
#include "search/SearchStarter.h"
#include "utils/OtherFunctions.h"

#include <QObject>
#include <QPointer>
#include <QTimer>

namespace eMule {

namespace {

// The GUI never sees this search.
class ServerHashSearch : public QObject {
public:
    ServerHashSearch(SearchList& list, uint32 searchID, QByteArray hash, ServerHashVerdict verdict)
        : m_list(&list), m_searchID(searchID), m_hash(std::move(hash)), m_verdict(std::move(verdict))
    {
        connect(&list, &SearchList::tabHeaderUpdated, this, [this](uint32 id) {
            if (id == m_searchID)
                evaluate(false);
        });
        connect(&list, &SearchList::searchStateChanged, this, [this](const SearchStatus& s) {
            if (s.searchID == m_searchID
                && (s.state == SearchRunState::Finished || s.state == SearchRunState::Failed))
                evaluate(true);
        });
    }

    void cancel()
    {
        m_verdict = nullptr;
        close();
    }

private:
    void evaluate(bool over)
    {
        if (!m_verdict || !m_list)
            return;
        const auto* hash = reinterpret_cast<const uint8*>(m_hash.constData());
        // Moved out: the verdict may cancel us
        auto verdict = std::move(m_verdict);
        m_verdict = nullptr;
        if (!verdict(m_list->searchFileByHash(hash, m_searchID), over) && !over) {
            m_verdict = std::move(verdict);
            return;   // more answers may come
        }
        close();
    }

    void close()
    {
        if (m_closed)
            return;
        m_closed = true;
        // Deferred: this runs inside the list's own signal
        QTimer::singleShot(0, this, [this] {
            if (m_list)
                removeSearch(*m_list, m_searchID);
            deleteLater();
        });
    }

    QPointer<SearchList> m_list;
    uint32 m_searchID;
    QByteArray m_hash;
    ServerHashVerdict m_verdict;
    bool m_closed = false;
};

} // namespace

std::function<void()> startServerHashSearch(SearchList& list, const QByteArray& hash, uint64 size,
                                            ServerHashVerdict verdict, QString* error)
{
    // A link, not a bare "ed2k::<hex>": the parser turns it into that keyword
    const QString hex = md4str(reinterpret_cast<const uint8*>(hash.constData()));
    SearchParams params;
    params.type = SearchType::Ed2kServer;
    params.expression = QStringLiteral("ed2k://|file|%1|%2|%1|/").arg(hex).arg(size);
    params.searchTitle = hex;
    params.internal = true;
    const SearchStartResult started = startSearch(list, params);
    if (!started.ok) {
        if (error)
            *error = started.error;
        return nullptr;
    }
    QPointer search = new ServerHashSearch(list, started.searchID, hash, std::move(verdict));
    return [search] {
        if (search)
            search->cancel();
    };
}

} // namespace eMule
