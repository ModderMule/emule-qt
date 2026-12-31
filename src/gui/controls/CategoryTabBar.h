#pragma once

/// @file CategoryTabBar.h
/// @brief The category tab strip, shared by the Transfers and Usenet tabs.
///
/// Owns the whole of the category *list* -- fetching it, mirroring it, editing
/// it and sending it back -- because that part is identical for both networks:
/// a category is one numbered row in `Preferences::categories()`, and its index
/// is the on-disk format for anything that points at one.
///
/// What is not identical is the bulk action a tab offers. ED2K has five
/// (`Ipc::CategoryAction`); Usenet has three, because `Stop` keeps a file and
/// drops its sources and `ResumeNext` ranks by the a4af priority, neither of
/// which Usenet has. So the widget builds the shared *tail* of the menu and
/// emits menuRequested() first, letting each panel put its own entries on top.
///
/// Many categories: past thePrefs.categoryTabLimit() the bar shows the first ones and the
/// selected one, and listButton() drops down all of them with their counts (qBittorrent's
/// category list), grouped by name if thePrefs.categoryListGroups(). Not a mode of its own: dragging, dropping and the tab menu stay.
/// Rows dropped on the button ask for the category; Left/Right walk through the hidden tabs too.
///
/// Ported behaviour, MFC references intact, from TransferPanel where all of this
/// lived until the Usenet queue became the second consumer.

#include "prefs/DownloadCategory.h"

#include <QList>
#include <QPointer>
#include <QStringList>
#include <QTabBar>
#include <QToolButton>

#include <functional>
#include <optional>

class QMenu;
class QMimeData;

namespace eMule {

class IpcClient;

class CategoryTabBar : public QTabBar {
    Q_OBJECT

public:
    explicit CategoryTabBar(QWidget* parent = nullptr);

    /// Mime type of a download drag: hashes, one per line (MFC drag onto m_dlTab)
    static constexpr auto kDownloadsMime = "application/x-emuleqt-downloads";
    /// The drag payload for rows of any network, by the ids downloadsDropped() hands back; no ids = no drag
    [[nodiscard]] static QMimeData* rowsMime(const QStringList& ids);

    /// The IPC client to fetch and store the list through. Without one the bar
    /// still shows "All" and edits do nothing, which is what a disconnected GUI
    /// should look like.
    void setIpcClient(IpcClient* ipc) { m_ipc = ipc; }

    /// Needed only by "Open Incoming Folder" against a remote core.
    void setStreamToken(const QString& token) { m_streamToken = token; }

    /// Ask the daemon for the list and rebuild. Safe to call when disconnected.
    void requestCategories();

    /// The category the selected tab names, 0 for "All".
    [[nodiscard]] int currentCategory() const;

    /// Display name for a category index, for the tab bar and a Category column.
    [[nodiscard]] QString categoryTitle(int index) const;

    /// Every title, index-ordered — what a list model needs for its Category
    /// column.
    [[nodiscard]] QStringList categoryNames() const;

    [[nodiscard]] const QList<DownloadCategory>& categories() const { return m_categories; }

    /// The global incoming dir, as the daemon resolved index 0. The starting
    /// point for the category dialog's browse button.
    [[nodiscard]] QString defaultIncomingDir() const { return m_defaultIncomingDir; }

    /// Store an edited copy of the list, keeping every entry's old index.
    ///
    /// For an in-place change only — a colour, a priority. Adding, removing or
    /// reordering has to go through the widget's own entries, which maintain the
    /// old-index list that tells the daemon what moved where.
    void applyCategories(const QList<DownloadCategory>& categories);

    /// Open the context menu for @p tabIndex (-1 means empty tab-bar space,
    /// which still opens it — that is how "Add Category..." is reached before
    /// any category exists).
    void showCategoryMenu(int tabIndex, const QPoint& globalPos);

    /// Ask for a new category; @p onCreated gets its index once the daemon has it
    /// (the download menu's "New..." assigns the selection to it).
    void addCategory(std::function<void(int index)> onCreated);

    /// addCategory() for an add dialog's "New..." entry: calls back with the index
    /// and the new name list. Safe to call after this bar is gone (does nothing).
    [[nodiscard]] std::function<void(std::function<void(int index, const QStringList& names)>)>
    newCategoryFn();

    /// MFC's "Select View Filter" submenu for the tab of category @p index
    /// (srchybrid/TransferWnd.cpp:706-748), for a panel to put in its menu.
    void addViewFilterMenu(QMenu* menu, int index);

    /// The drop-down list of all categories, for the panel to put right of the bar. Shows
    /// and hides itself.
    [[nodiscard]] QToolButton* listButton() const { return m_listButton; }
    /// Rows a category's tab shows, asked when the list drops down.
    void setRowCounter(std::function<int(int category)> counter) { m_rowCounter = std::move(counter); }

    /// "Assign To Category" for @p menu: (Unassign), the categories, "New..." (files the rows
    /// in the new one). @p assign gets the index, 0 = none. @p anyFiled: a row has a category.
    QMenu* addAssignMenu(QMenu* menu, const std::function<void(int category)>& assign, bool anyFiled = true);
    /// The entries alone, for a menu of its own.
    void fillAssignMenu(QMenu* menu, const std::function<void(int category)>& assign, bool anyFiled = true);
    /// The same as a menu at the cursor (ActionSidebar's button).
    void popupAssignMenu(const std::function<void(int category)>& assign);
    [[nodiscard]] static QString assignMenuText();

    /// Off: the list is not one of downloads, view filters do not apply and stay off the tabs.
    void setViewFiltersShown(bool on) { m_viewFilters = on; }

    /// A per-tab suffix — MFC's "transferring/total" with "Show download info on
    /// category tabs". One entry per category; an empty list removes them.
    void setTabInfo(const QStringList& info);

    /// The name a view filter mode goes by in the menu and on the tab.
    [[nodiscard]] static QString viewFilterTitle(int filter);

    /// After "Show active downloads in bold" (the active tab is bold while it is on: measured
    /// again) or the tab limit changed.
    void applyDisplayOptions();

signals:
    /// The selected tab changed. Carries the *category* index, not the tab's.
    void currentCategoryChanged(int category);

    /// A fresh list arrived and the bar has been rebuilt.
    void categoriesReloaded();

    /// Emitted while the context menu is being built, before the shared tail.
    /// @p index is the category the menu belongs to; 0 is "All".
    void menuRequested(QMenu* menu, int index);

    /// Downloads dropped on the tab of @p category (0 = unassign), MFC CTransferWnd::OnLButtonUp
    void downloadsDropped(int category, const QStringList& hashes);

protected:
    bool event(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dragLeaveEvent(QDragLeaveEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    /// Tabs are measured once; a bold tab moving needs them measured again.
    void relayoutTabs();
    /// Hides the tabs past the limit, but not the selected one, and shows the list button for them.
    void applyTabLimit();
    void fillListMenu();
    /// @p selectCategory: the tab to select, -1 = keep the current category
    void rebuildTabs(int selectCategory = -1);
    /// Send a finished tab drag as one reorder (QTabBar emits tabMoved per step)
    void commitReorder();
    /// Tab under @p pos a download drop may land on, else -1
    [[nodiscard]] int dropTabAt(const QPoint& pos) const;
    /// Title, view filter and info of one tab, as MFC labels it (EditCatTabLabel).
    [[nodiscard]] QString tabLabel(int index) const;
    void setViewFilter(int index, int filter);
    void sendCategories(const QList<DownloadCategory>& categories, const QList<int>& oldIndex);
    void addCategoryInteractive();
    void editCategory(int index);
    void removeCategory(int index);

    IpcClient* m_ipc = nullptr;
    QString m_streamToken;

    /// The daemon's list, index-ordered — index 0 is "All". Mirrored here
    /// because it drives the tabs, the Category column and the assign menu at
    /// once, and refetching per use would be pure traffic. Refreshed on
    /// PushCategoriesChanged.
    QList<DownloadCategory> m_categories;

    /// Where each entry sat in the list the daemon last sent, so a reorder or a
    /// removal moves the downloads with their category instead of leaving them
    /// pointing at whatever now occupies the slot. -1 for a new entry.
    QList<int> m_categoryOldIndex;

    QString m_defaultIncomingDir;
    QStringList m_tabInfo;
    QPointer<QToolButton> m_listButton;   ///< in the panel's layout
    QMenu* m_listMenu = nullptr;
    std::function<int(int)> m_rowCounter;
    bool m_viewFilters = true;

    /// A tab drag in progress: the list as moved so far, sent on release
    struct Reorder {
        QList<DownloadCategory> categories;
        QList<int> oldIndex;
    };
    std::optional<Reorder> m_reorder;
    /// Left button down on the bar: a reload waits, it would kill the drag
    bool m_mouseDown = false;
    bool m_rebuildPending = false;
    /// Tab highlighted under a download drag
    int m_dropTab = -1;
};

} // namespace eMule
