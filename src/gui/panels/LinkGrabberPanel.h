#pragma once

/// @file LinkGrabberPanel.h
/// @brief The Link Grabber tab of the Hoster tab (hoster.md "Link Grabber"), as in
/// JDownloader: crawled links in packages, checked online, edited before they download.
///
/// The list is the core's (Ed3kLinkGrabber, IPC 1210-1218, push 1190); this panel shows it
/// and sends the edits. A package row holds its links; a link's check box enables it.

#include "controls/AbstractListView.h"
#include "utils/SortHold.h"

#include <QCborMap>
#include <QHash>
#include <QMap>
#include <QPointer>
#include <QWidget>

class QAction;
class QCheckBox;
class QLabel;
class QMenu;
class QTreeWidgetItem;

namespace eMule {

class ActionSidebar;
class HosterHostsDelegate;
class IpcClient;

namespace Ipc {
class IpcMessage;
}

class LinkGrabberPanel : public QWidget {
    Q_OBJECT

public:
    explicit LinkGrabberPanel(QWidget* parent = nullptr);
    ~LinkGrabberPanel() override;

    void setIpcClient(IpcClient* ipc);
    /// The resolver crawls pages: the Add Links dialog offers "Deep crawl".
    void setDeepCrawl(bool on) { m_deep = on; }
    /// The core's "Find links on ed3k" switch.
    void setFindOnEd3k(bool on);
    /// Asks for links (text, package, passwords, deep crawl, folder, paused); they are crawled into the list.
    void promptAddLinks(const QStringList& prefill = {});
    /// Crawls the http(s) links of @p text into the list. @p clipboard: only links a plugin takes.
    /// @p paused: their downloads start paused. @p destDir: they download there (empty: the core's
    /// remembered Add Links folder, else incoming). @p remember: @p destDir is the dialog's, kept as that.
    void grab(const QString& text, const QString& source, bool deep = false, const QString& package = {},
              const QStringList& passwords = {}, bool clipboard = false, bool paused = false,
              const QString& destDir = {}, bool remember = false);
    /// Root rows: the tab label counts packages, as the Downloads tab
    [[nodiscard]] int packageCount() const { return int(m_packages.size()); }

signals:
    /// The number of packages or the crawling count changed (the tab's label).
    void countChanged(int packages, int crawling);
    /// The user switched "Find links on ed3k" (the Hoster tab sends it).
    void findOnEd3kClicked(bool on);

private:
    /// The GrabLinks request of grab().
    [[nodiscard]] static Ipc::IpcMessage grabRequest(const QString& text, const QString& source, bool deep,
                                                     const QString& package, const QStringList& passwords,
                                                     bool clipboard, bool paused, const QString& destDir,
                                                     bool remember);
    void refresh();
    void apply(const QCborMap& m, bool all);
    void upsertPackage(const QCborMap& p);
    void upsertLink(const QCborMap& k);
    void removeLink(qint64 id);
    void removePackage(qint64 id);
    void updatePackage(qint64 id);
    void fillLink(QTreeWidgetItem* row, const QCborMap& k);
    /// The Priority cell of link @p k: its own, else (sorted, tooltip) its package's.
    void setLinkPriority(QTreeWidgetItem* row, const QCborMap& k) const;
    void setCrawling(int n);
    void createSidebar();
    /// The sidebar's buttons follow the list and the selection.
    void updateActions();
    /// Asks, then removes every link and stops the crawling.
    void clearAll();
    void recheckSelection();
    void showContextMenu(const QPoint& pos);
    void onItemChanged(QTreeWidgetItem* row, int column);
    /// Links of the selection: selected links and every link of a selected package.
    [[nodiscard]] QList<qint64> selectedLinkIds() const;
    /// Packages of the selection: selected package rows only.
    [[nodiscard]] QList<qint64> selectedPackageIds() const;
    /// Packages a selected row belongs to.
    [[nodiscard]] QList<qint64> touchedPackageIds() const;
    void confirm(const QList<qint64>& packageIds, const QList<qint64>& linkIds);
    void renamePackage();
    void setPasswords();
    /// Asks for the folder the selection downloads to.
    void setDownloadDir();
    void mergeSelection();
    void removeSelection();
    void cleanup(const QString& mode);
    void copyLinks();
    void openInBrowser();
    /// Sends @p req; a refusal is shown.
    void send(Ipc::IpcMessage req);
    /// The qualities of media link @p linkId into @p menu; a pick switches it and the selected links.
    void addQualityMenu(QMenu* menu, qint64 linkId);

    QPointer<IpcClient> m_ipc;
    ListTreeWidget* m_tree = nullptr;
    HosterHostsDelegate* m_hostsDelegate = nullptr;   ///< the Hoster column: favicons
    SortHold m_sortHold;   ///< a burst of pushes sorts once
    QLabel* m_statusLabel = nullptr;
    QCheckBox* m_findCheck = nullptr;
    ActionSidebar* m_sidebar = nullptr;
    QAction* m_startAction = nullptr;
    QAction* m_stopAction = nullptr;
    QAction* m_removeAction = nullptr;
    QAction* m_clearAction = nullptr;
    QAction* m_folderAction = nullptr;
    QAction* m_recheckAction = nullptr;
    QAction* m_copyAction = nullptr;
    QAction* m_browserAction = nullptr;
    bool m_deep = false;
    bool m_filling = false;   ///< rows being set: their check boxes are no edit
    int m_crawling = 0;
    QMap<qint64, QCborMap> m_packages;
    QMap<qint64, QCborMap> m_links;
    QMap<qint64, QTreeWidgetItem*> m_packageRows;
    QMap<qint64, QTreeWidgetItem*> m_linkRows;
    /// packages the user expanded (true) or collapsed (false); the rest follow their link count
    QHash<qint64, bool> m_userExpanded;
};

} // namespace eMule
