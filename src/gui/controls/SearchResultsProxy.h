#pragma once

/// @file SearchResultsProxy.h
/// @brief Sort proxy of a search result list that can hide rows by network.
///
/// A server mixes what it found on other networks into its eD2K answer. The
/// protocol has no per-search switch for that, so the rows are hidden here.
/// It also applies the filter box, and keeps a file's name rows and spam where
/// MFC's sort puts them.

#include "controls/SortableItems.h"

#include <QStringList>

#include <vector>

namespace eMule {

struct SearchResultRow;

class SearchResultsProxy : public SortValueProxy {
    Q_OBJECT

public:
    /// Which of the server's foreign rows are shown. Its own eD2K files always are.
    struct NetworkFilter {
        bool usenet = true;
        bool kad = true;      ///< found on Kad by the server; never our own Kad results
        bool torrent = true;
        bool web = true;      ///< web link sets and link containers
        bool ed3kHidden = false;   ///< ed3k rows a filter list hides (filter-list §3: shown on request)
        /// a release's file rows only when the name holds every search keyword; the release row stays
        bool hideRelatedContent = false;
        /// hide what nobody is known to have whole (SearchResultRow::knownIncomplete)
        bool completeOnly = false;

        bool operator==(const NetworkFilter&) const = default;
    };

    explicit SearchResultsProxy(QObject* parent = nullptr);

    void setNetworkFilter(const NetworkFilter& filter);
    [[nodiscard]] const NetworkFilter& networkFilter() const { return m_filter; }

    /// The filter box: FilterEdit tokens matched against one column's text. Files
    /// only — a file that stays keeps all its name rows (MFC IsFilteredOut).
    void setTextFilter(const QStringList& tokens, int column);

    /// Keywords of the tab's search, for NetworkFilter::hideRelatedContent.
    void setKeywords(const QStringList& keywords);

    /// The plain keywords of a search expression, folded (see foldForMatch()). Empty
    /// when it has OR or brackets: no single list of words then.
    [[nodiscard]] static QStringList keywordsOf(const QString& expression);
    /// Lower case, every run of non letters/digits one space: "VMware.Fusion" → "vmware fusion".
    [[nodiscard]] static QString foldForMatch(const QString& text);

    /// Source rows the filter keeps out of the list.
    [[nodiscard]] int hiddenCount() const;

    /// hideRelatedContent would leave the list empty, so related rows show anyway
    [[nodiscard]] bool relatedFallback() const { return m_relatedFallback; }

    void setSourceModel(QAbstractItemModel* model) override;

signals:
    void relatedFallbackChanged(bool on);

protected:
    [[nodiscard]] bool filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const override;
    [[nodiscard]] bool lessThan(const QModelIndex& left, const QModelIndex& right) const override;

private:
    [[nodiscard]] bool accepts(int sourceRow, bool hideRelated) const;
    /// "Hide related folder content" is in effect
    [[nodiscard]] bool hidesRelated() const { return m_filter.hideRelatedContent && !m_relatedFallback; }
    /// A release's file without the search's keywords in its name
    [[nodiscard]] bool isRelatedContent(const SearchResultRow& row) const;
    /// The "show" box of the network of @p row
    [[nodiscard]] bool networkShown(const SearchResultRow& row) const;
    /// the filter box, also on the rows merged into this one
    [[nodiscard]] bool matchesTokens(int sourceRow) const;
    /// re-decides m_relatedFallback after rows or filters changed
    void updateRelatedFallback();

    NetworkFilter m_filter;
    bool m_relatedFallback = false;
    std::vector<QMetaObject::Connection> m_sourceConnections;
    QStringList m_tokens;
    QStringList m_keywords;   ///< folded
    int m_tokenColumn = 0;
};

} // namespace eMule
