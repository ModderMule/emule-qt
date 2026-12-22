#include "pch.h"
/// @file TorrentFilterProxy.cpp
/// @brief Sort proxy of the Torrents list with a state filter — implementation.

#include "controls/TorrentFilterProxy.h"

#include "controls/TorrentListModel.h"

namespace eMule {

TorrentFilterProxy::TorrentFilterProxy(QObject* parent)
    : SortValueProxy(parent)
{
}

void TorrentFilterProxy::setSourceModel(QAbstractItemModel* model)
{
    m_torrents = qobject_cast<TorrentListModel*>(model);
    SortValueProxy::setSourceModel(model);
}

void TorrentFilterProxy::setFilter(Filter filter)
{
    if (filter == m_filter)
        return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    m_filter = filter;
    endFilterChange();
#else
    m_filter = filter;
    invalidateFilter();
#endif
}

void TorrentFilterProxy::setTextFilter(const QStringList& tokens, int column)
{
    if (m_text.tokens == tokens && m_text.column == column)
        return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    m_text = {tokens, column};
    endFilterChange();
#else
    m_text = {tokens, column};
    invalidateFilter();
#endif
}

void TorrentFilterProxy::setCategoryFilter(int category)
{
    if (category == m_category)
        return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    m_category = category;
    endFilterChange();
#else
    m_category = category;
    invalidateFilter();
#endif
}

void TorrentFilterProxy::setCategories(const QList<DownloadCategory>& categories)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    beginFilterChange();
    m_categories = categories;
    endFilterChange();
#else
    m_categories = categories;
    invalidateFilter();
#endif
}

int TorrentFilterProxy::rowsShownIn(int category, const std::function<bool(const CategoryRowFacts&)>& also) const
{
    if (!m_torrents)
        return 0;
    int n = 0;
    for (int i = 0; i < m_torrents->count(); ++i) {
        const TorrentRow* row = m_torrents->rowAt(i);
        if (!row)
            continue;
        const CategoryRowFacts facts = factsOf(*row);
        if (categoryShowsRow(m_categories, category, facts) && (!also || also(facts)))
            ++n;
    }
    return n;
}

bool TorrentFilterProxy::inCategory(const TorrentRow& row) const
{
    return categoryShowsRow(m_categories, m_category, factsOf(row));
}

CategoryRowFacts TorrentFilterProxy::factsOf(const TorrentRow& row)
{
    CategoryRowFacts facts;
    facts.category = row.category;
    facts.fileName = row.name;
    facts.unfinished = !row.isComplete();
    // every piece seen in the swarm
    facts.seenComplete = row.availability >= 1.0 || row.seeds > 0;
    if (row.state == TorrentState::Error || !row.error.isEmpty())
        facts.state = CategoryRowFacts::Erroneous;
    else if (row.paused)
        facts.state = CategoryRowFacts::Paused;
    else if (facts.unfinished)
        facts.state = row.rateDown > 0 ? CategoryRowFacts::Transferring : CategoryRowFacts::Waiting;
    return facts;
}

bool TorrentFilterProxy::matches(const TorrentRow& row, Filter filter)
{
    switch (filter) {
    case All:
        return true;
    case Downloading:
        switch (row.state) {
        case TorrentState::Downloading:
        case TorrentState::DownloadingMetadata:
        case TorrentState::CheckingFiles:
        case TorrentState::CheckingResume:
            return true;
        case TorrentState::Queued:
            return !row.isComplete() && (row.size == 0 || row.done < row.size);
        default:
            return false;
        }
    case Seeding:
        return row.isComplete() && !row.paused;
    case Paused:
        return row.paused;
    case Active:
        return row.rateDown > 0 || row.rateUp > 0;
    case Error:
        return row.state == TorrentState::Error || !row.error.isEmpty();
    case FilterCount:
        break;
    }
    return false;
}

QString TorrentFilterProxy::filterName(Filter filter)
{
    switch (filter) {
    case All:         return tr("All");
    case Downloading: return tr("Downloading");
    case Seeding:     return tr("Seeding");
    case Paused:      return tr("Paused");
    case Active:      return tr("Active");
    case Error:       return tr("Error");
    case FilterCount: break;
    }
    return {};
}

bool TorrentFilterProxy::filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const
{
    if (!m_torrents || sourceParent.isValid())
        return true;
    if (!m_text.accepts(*m_torrents, sourceRow, sourceParent))
        return false;
    const TorrentRow* row = m_torrents->rowAt(sourceRow);
    if (!row || !inCategory(*row))
        return false;
    return m_filter == All || matches(*row, m_filter);
}

} // namespace eMule
