#pragma once

/// @file TorrentFilterProxy.h
/// @brief Sort proxy of the Torrents list with Transmission's state filter.

#include "controls/FilterEdit.h"
#include "controls/SortableItems.h"
#include "prefs/CategoryView.h"
#include "prefs/DownloadCategory.h"

#include <QList>

#include <functional>

namespace eMule {

class TorrentListModel;
struct TorrentRow;

class TorrentFilterProxy : public SortValueProxy {
    Q_OBJECT

public:
    /// Persisted in UiState: append only.
    enum Filter : int {
        All = 0,
        Downloading,
        Seeding,
        Paused,
        Active,
        Error,
        FilterCount
    };

    explicit TorrentFilterProxy(QObject* parent = nullptr);

    void setSourceModel(QAbstractItemModel* model) override;

    [[nodiscard]] Filter filter() const { return m_filter; }
    void setFilter(Filter filter);

    /// The filter box (#282): FilterEdit tokens against one column. Torrents only, not their files.
    void setTextFilter(const QStringList& tokens, int column);

    /// The selected category tab; 0 = "All" (its view filter still applies).
    void setCategoryFilter(int category);
    [[nodiscard]] int categoryFilter() const { return m_category; }
    /// The category list, for each tab's view filter (shared with Transfers and Usenet).
    void setCategories(const QList<DownloadCategory>& categories);
    /// Torrents the tab of @p category shows, whatever tab is selected; @p also narrows it.
    [[nodiscard]] int rowsShownIn(int category, const std::function<bool(const CategoryRowFacts&)>& also = {}) const;
    /// Whether the selected category tab shows @p row (the state filter left out).
    [[nodiscard]] bool inCategory(const TorrentRow& row) const;
    /// What a category's view filter reads off a torrent.
    [[nodiscard]] static CategoryRowFacts factsOf(const TorrentRow& row);

    /// Whether @p row belongs to @p filter. Shared with the filter bar's counts.
    [[nodiscard]] static bool matches(const TorrentRow& row, Filter filter);

    /// Localized button text, without the count.
    [[nodiscard]] static QString filterName(Filter filter);

protected:
    [[nodiscard]] bool filterAcceptsRow(int sourceRow, const QModelIndex& sourceParent) const override;

private:
    TorrentListModel* m_torrents = nullptr;
    Filter m_filter = All;
    TextFilter m_text;
    int m_category = 0;
    QList<DownloadCategory> m_categories;
};

} // namespace eMule
