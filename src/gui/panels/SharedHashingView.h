#pragma once

/// @file SharedHashingView.h
/// @brief "Hashing" in the Shared Files window: the files the core is hashing or has
/// queued for it (IPC GetHashingFiles 166), in place of the file list while the tree
/// node is selected, ed3k's own queue included. Columns File Name, Folder, Size, Progress,
/// Status, Networks (eD2K/ed3k icons as the upload list). Polled once a
/// second while on screen; rows are updated in place so scroll and selection stay.
/// Context menu: Open File/Folder (local core only), Copy File Name/Path, Unshare.

#include <QCborArray>
#include <QHash>
#include <QWidget>

class QPoint;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;

namespace eMule {

class IpcClient;

class SharedHashingView : public QWidget {
    Q_OBJECT

public:
    static constexpr int kNetworksColumn = 5;   ///< icons only, no text to filter

    explicit SharedHashingView(QWidget* parent = nullptr);

    void setIpcClient(IpcClient* ipc);
    /// GetHashingFiles again.
    void refresh();
    /// Shows @p rows (GetHashingFiles rows); @p total: files in the queue, rows may be fewer.
    void showRows(const QCborArray& rows, qint64 total);
    [[nodiscard]] QTreeWidget* list() const { return m_list; }

signals:
    /// Files in the queue, after each reply.
    void totalChanged(qint64 total);

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    [[nodiscard]] QStringList selectedPaths() const;
    void onContextMenu(const QPoint& pos);
    void openFile(const QString& path) const;
    void unshare(const QStringList& paths);

    IpcClient* m_ipc = nullptr;
    QTreeWidget* m_list = nullptr;
    QTimer* m_timer = nullptr;
    QHash<QString, QTreeWidgetItem*> m_items;   ///< by path
    bool m_busy = false;                        ///< a request is out
};

} // namespace eMule
