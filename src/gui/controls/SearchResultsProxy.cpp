#include "pch.h"
/// @file SearchResultsProxy.cpp
/// @brief Sort proxy of a search result list that can hide rows by network.

#include "controls/SearchResultsProxy.h"
#include "controls/FilterEdit.h"
#include "controls/IndexerResultsModel.h"
#include "controls/SearchResultsModel.h"

namespace eMule {

SearchResultsProxy::SearchResultsProxy(QObject* parent)
    : SortValueProxy(parent)
{
}

void SearchResultsProxy::setSourceModel(QAbstractItemModel* model)
{
    for (const auto& c : std::exchange(m_sourceConnections, {}))
        disconnect(c);
    SortValueProxy::setSourceModel(model);
    if (model) {
        // after the base's own handlers: the proxy rows are current then
        const auto recheck = &SearchResultsProxy::updateRelatedFallback;
        m_sourceConnections = {connect(model, &QAbstractItemModel::rowsInserted, this, recheck),
                               connect(model, &QAbstractItemModel::rowsRemoved, this, recheck),
                               connect(model, &QAbstractItemModel::modelReset, this, recheck)};
        // #300: a torrent row shown in its eD2K row leaves the list; so does a
        // PAR2 row shown under its release's main row
        if (const auto* results = qobject_cast<const SearchResultsModel*>(model)) {
            const auto refilter = [this] {
                beginFilterChange();
                endFilterChange(Direction::Rows);
                updateRelatedFallback();
            };
            m_sourceConnections.push_back(connect(results, &SearchResultsModel::linksChanged, this, refilter));
        }
    }
    updateRelatedFallback();
}

void SearchResultsProxy::setNetworkFilter(const NetworkFilter& filter)
{
    if (filter == m_filter)
        return;
    beginFilterChange();
    m_filter = filter;
    endFilterChange(Direction::Rows);
    updateRelatedFallback();
}

void SearchResultsProxy::setTextFilter(const QStringList& tokens, int column)
{
    if (tokens == m_tokens && column == m_tokenColumn)
        return;
    beginFilterChange();
    m_tokens = tokens;
    m_tokenColumn = column;
    endFilterChange(Direction::Rows);
    updateRelatedFallback();
}

void SearchResultsProxy::setKeywords(const QStringList& keywords)
{
    if (keywords == m_keywords)
        return;
    beginFilterChange();
    m_keywords = keywords;
    endFilterChange(Direction::Rows);
    updateRelatedFallback();
}

QStringList SearchResultsProxy::keywordsOf(const QString& expression)
{
    // words; a quoted run is one
    QStringList words;
    QString cur;
    bool quoted = false;
    const auto flush = [&] {
        if (!cur.isEmpty())
            words.append(std::exchange(cur, {}));
    };
    for (const QChar ch : expression) {
        if (ch == u'"') {
            quoted = !quoted;
            flush();
        } else if (quoted) {
            cur.append(ch);
        } else if (ch.isSpace()) {
            flush();
        } else if (ch == u'(' || ch == u')') {
            return {};
        } else {
            cur.append(ch);
        }
    }
    flush();

    QStringList keywords;
    bool skipNext = false;
    for (const QString& word : std::as_const(words)) {
        if (word == u"OR")
            return {};
        if (word == u"AND")
            continue;
        if (word == u"NOT") {
            skipNext = true;
            continue;
        }
        if (std::exchange(skipNext, false) || (word.size() > 1 && word.startsWith(u'-')))
            continue;
        if (const QString folded = foldForMatch(word); !folded.isEmpty())
            keywords.append(folded);
    }
    return keywords;
}

QString SearchResultsProxy::foldForMatch(const QString& text)
{
    QString out;
    out.reserve(text.size());
    bool gap = false;
    for (const QChar ch : text) {
        if (ch.isLetterOrNumber()) {
            if (gap && !out.isEmpty())
                out.append(u' ');
            gap = false;
            out.append(ch.toLower());
        } else {
            gap = true;
        }
    }
    return out;
}

int SearchResultsProxy::hiddenCount() const
{
    if (!sourceModel())
        return 0;
    // torrent rows shown in their eD2K row, PAR2 and torrent file rows under their main row: not hidden
    const auto* results = qobject_cast<const SearchResultsModel*>(sourceModel());
    int hidden = sourceModel()->rowCount() - rowCount();
    if (!results)
        return hidden;
    hidden -= results->mergedTwinCount() + results->groupedRowCount();
    // but a torrent's file left out under its torrent is
    if (hidesRelated())
        for (int r = 0, n = results->resultCount(); r < n; ++r)
            if (results->isGroupedTorrentFile(r) && isRelatedContent(*results->resultAt(r)))
                ++hidden;
    return hidden;
}

bool SearchResultsProxy::filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const
{
    // A name row goes wherever its file goes, a merged row also follows its network's box
    if (sourceParent.isValid()) {
        const auto* results = qobject_cast<const SearchResultsModel*>(sourceModel());
        const int linked = results ? results->linkedChildSourceRow(results->index(sourceRow, 0, sourceParent)) : -1;
        const SearchResultRow* row = linked >= 0 ? results->resultAt(linked) : nullptr;
        if (!row)
            return true;
        if (results->isGroupedTorrentFile(linked) && hidesRelated() && isRelatedContent(*row))
            return false;
        return networkShown(*row);
    }
    return accepts(sourceRow, hidesRelated());
}

bool SearchResultsProxy::lessThan(const QModelIndex& left, const QModelIndex& right) const
{
    if (!qobject_cast<const SearchResultsModel*>(sourceModel()))
        return SortValueProxy::lessThan(left, right);

    // PAR2 and torrent file rows under their main row, merged rows under theirs: by name, the index file first
    const bool leftName = left.data(SearchResultsModel::ChildRole).toBool();
    const bool rightName = right.data(SearchResultsModel::ChildRole).toBool();
    if (left.parent().isValid() && leftName != rightName)   // name rows before them, either direction
        return leftName == (sortOrder() == Qt::AscendingOrder);
    if (left.parent().isValid() && !leftName) {
        const QString l = left.siblingAtColumn(SearchResultsModel::ColFileName).data(Qt::UserRole).toString();
        const QString r = right.siblingAtColumn(SearchResultsModel::ColFileName).data(Qt::UserRole).toString();
        const int cmp = QString::compare(l, r, Qt::CaseInsensitive);
        return sortOrder() == Qt::AscendingOrder ? cmp < 0 : cmp > 0;
    }
    // Name rows: by name or AICH when that is the sort column, otherwise the most
    // available first (MFC CompareChild, SearchListCtrl.cpp:604-618).
    if (left.parent().isValid()) {
        const int column = left.column();
        if (column == SearchResultsModel::ColFileName || column == SearchResultsModel::ColAichHash)
            return SortValueProxy::lessThan(left, right);
        const auto sources = [](const QModelIndex& idx) {
            return idx.siblingAtColumn(SearchResultsModel::ColAvailability)
                .data(Qt::UserRole).toLongLong();
        };
        return sources(left) > sources(right);
    }

    // Spam stays at the bottom in either direction (SearchListCtrl.cpp:622-629)
    const bool leftSpam = left.data(SearchResultsModel::SpamRole).toBool();
    const bool rightSpam = right.data(SearchResultsModel::SpamRole).toBool();
    if (leftSpam != rightSpam)
        return (sortOrder() == Qt::AscendingOrder) ? rightSpam : leftSpam;

    return SortValueProxy::lessThan(left, right);
}

bool SearchResultsProxy::accepts(int sourceRow, bool hideRelated) const
{
    if (!m_tokens.isEmpty() && !matchesTokens(sourceRow))
        return false;

    // an indexer list has rows of one network only; seeders -1 = not stated
    if (const auto* indexer = qobject_cast<const IndexerResultsModel*>(sourceModel())) {
        const IndexerResultRow* r = indexer->resultAt(sourceRow);
        return !m_filter.completeOnly || !r || r->seeders != 0;
    }
    const auto* model = qobject_cast<const SearchResultsModel*>(sourceModel());
    const SearchResultRow* row = model ? model->resultAt(sourceRow) : nullptr;
    if (!row)
        return true;
    if (model->isMergedTwin(sourceRow) || model->isGroupedRow(sourceRow))
        return false;

    // a merged torrent's seeders count: its own row is not listed
    if (m_filter.completeOnly && model->knownIncomplete(*row))
        return false;

    // a release's file without the keywords: listed only for its release's name.
    // Release rows always stay, even when only one keyword matched (catalogue ORs);
    // the user opens Details on one to browse its files and see the match.
    if (hideRelated && isRelatedContent(*row))
        return false;

    return networkShown(*row);
}

bool SearchResultsProxy::isRelatedContent(const SearchResultRow& row) const
{
    if (m_keywords.isEmpty() || !row.isMetaFileRow())
        return false;
    const QString name = foldForMatch(row.fileName);
    return !std::ranges::all_of(m_keywords, [&name](const QString& kw) { return name.contains(kw); });
}

bool SearchResultsProxy::networkShown(const SearchResultRow& row) const
{
    if (row.isEd3k() && row.ed3kHidden)
        return m_filter.ed3kHidden;
    if (row.isUsenet())
        return m_filter.usenet;
    if (row.isTorrent())
        return m_filter.torrent;
    if (row.isWeb() || row.isContainer() || row.webOrigin)
        return m_filter.web;
    if (row.kadOrigin)
        return m_filter.kad;
    return true;
}

bool SearchResultsProxy::matchesTokens(int sourceRow) const
{
    const auto* results = qobject_cast<const SearchResultsModel*>(sourceModel());
    const auto matches = [&](int row) {
        const QModelIndex cell = sourceModel()->index(row, m_tokenColumn);
        return FilterEdit::matches(m_tokens, cell.data(results ? int(SearchResultsModel::FilterRole) : int(Qt::DisplayRole)).toString());
    };
    if (matches(sourceRow))
        return true;
    // a row merged into it, or a torrent's file, is listed nowhere else
    return results && !results->isMergedTwin(sourceRow) && std::ranges::any_of(results->linkedRows(sourceRow), [&](int row) {
        return (results->isMergedTwin(row) || results->isGroupedTorrentFile(row)) && matches(row);
    });
}

void SearchResultsProxy::updateRelatedFallback()
{
    bool fallback = false;
    if (m_filter.hideRelatedContent && !m_keywords.isEmpty() && sourceModel()) {
        // the list is empty with the related rows hidden, but not without
        const int rows = sourceModel()->rowCount();
        bool anyStrict = false;
        bool anyLoose = false;
        for (int r = 0; r < rows && !anyStrict; ++r) {
            if (accepts(r, true))
                anyStrict = true;
            else if (!anyLoose && accepts(r, false))
                anyLoose = true;
        }
        fallback = !anyStrict && anyLoose;
    }
    if (fallback == m_relatedFallback)
        return;
    beginFilterChange();
    m_relatedFallback = fallback;
    endFilterChange(Direction::Rows);
    emit relatedFallbackChanged(fallback);
}

} // namespace eMule
