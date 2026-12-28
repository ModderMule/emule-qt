#pragma once

/// @file HosterUploadsPanel.h
/// @brief The Uploads tab of the Hoster tab: hoster upload jobs (docs/hoster-upload.local.md §6.8).
///
/// The jobs are the core's (Ed3kHosterUpload, IPC 1260-1263, push 1171); this panel shows them
/// and sends the actions. A job row holds its volumes; a volume row lists its copies' hosts.
/// Builds without EMULE_HAVE_HOSTER_UPLOAD have no such tab.

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include "controls/AbstractListView.h"

#include <QCborMap>
#include <QMap>
#include <QPointer>
#include <QSet>
#include <QWidget>

class QAction;
class QLabel;
class QTreeWidgetItem;

namespace eMule {

class ActionSidebar;
class HosterHostsDelegate;
class IpcClient;
class PanelPoller;

class HosterUploadsPanel : public QWidget {
    Q_OBJECT

public:
    explicit HosterUploadsPanel(QWidget* parent = nullptr);
    ~HosterUploadsPanel() override;

    void setIpcClient(IpcClient* ipc);
    /// GetHosterUploads again: no pushes come while the Hoster window is off screen.
    void refresh();
    [[nodiscard]] int jobCount() const { return int(m_jobs.size()); }

signals:
    /// Jobs or running uploads changed (the tab's label).
    void countChanged(int jobs, int running);

private:
    /// GetHosterUploads / PushHosterUploads data: the whole list.
    void apply(const QCborMap& data);
    void fillJob(QTreeWidgetItem* row, const QCborMap& job);
    void fillVolumes(QTreeWidgetItem* row, const QCborMap& job);
    void createSidebar();
    /// The actions of the sidebar and the context menu follow the selected jobs.
    void updateActions();
    void showContextMenu(const QPoint& pos);
    /// HosterUploadAction @p action for the selected jobs; deleteRemote and remove ask first.
    void act(const QString& action);
    void setKeep(bool keep);
    void copyLinks();
    void openLinks();
    [[nodiscard]] QStringList selectedLinks() const;
    [[nodiscard]] QStringList selectedJobIds() const;
    /// Every job (a volume row: its job) of the selection.
    [[nodiscard]] QList<QCborMap> selectedJobs() const;

    QPointer<IpcClient> m_ipc;
    ListTreeWidget* m_tree = nullptr;
    HosterHostsDelegate* m_hostsDelegate = nullptr;   ///< the Hosters column: favicons
    ActionSidebar* m_sidebar = nullptr;
    QAction* m_pauseAction = nullptr;
    QAction* m_resumeAction = nullptr;
    QAction* m_retryAction = nullptr;
    QAction* m_cancelAction = nullptr;
    QAction* m_copyAction = nullptr;
    QAction* m_openAction = nullptr;
    QAction* m_removeAction = nullptr;
    QAction* m_deleteAction = nullptr;
    QLabel* m_statusLabel = nullptr;
    PanelPoller* m_poller = nullptr;
    QMap<QString, QTreeWidgetItem*> m_rows;   ///< job id -> its row
    QMap<QString, QCborMap> m_jobs;
    QMap<QString, double> m_lastUploaded;     ///< job id -> uploaded bytes at the last refresh
    qint64 m_lastAt = 0;                      ///< ms of the last refresh with data
    QSet<QString> m_keep;                     ///< md4 hex: "Keep on hosters"
};

} // namespace eMule

#endif // EMULE_HAVE_HOSTER_UPLOAD
