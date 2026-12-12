#pragma once

/// @file Ed3kProxyCacheView.h
/// @brief "Proxy cache" in the Shared Files window (proxy.md §10.1, IPC 1242-1243, push 1167):
/// the blobs the hoster proxy fetched for ed3k downloaders, in place of the file list while the tree
/// node is selected. Columns Name, Size, Host, Have, Last use, Pinned, Seeded. Row menu: Remove,
/// Seeding on/off, Export Copy... (a decrypted copy into a folder the user picks). No preview,
/// open or thumbnail: the store is never opened in place.

#include <QCborArray>
#include <QWidget>

#include <functional>

class QMenu;
class QTreeWidget;

namespace eMule {

namespace Ipc {
class IpcMessage;
}
class IpcClient;

class Ed3kProxyCacheView : public QWidget {
    Q_OBJECT

public:
    explicit Ed3kProxyCacheView(QWidget* parent = nullptr);
    ~Ed3kProxyCacheView() override;

    void setIpcClient(IpcClient* ipc);
    /// GetProxyCache again.
    void refresh();
    /// The rows shown (GetProxyCache rows).
    [[nodiscard]] const QCborArray& rows() const { return m_rows; }
    /// Shows @p rows (GetProxyCache / PushProxyCache rows).
    void showRows(const QCborArray& rows);
    /// The row menu of the blob "@p link-@p size" into @p menu.
    void addRowActions(QMenu* menu, const QString& link, qint64 size);
    /// Tests: the folder Export Copy... writes to instead of asking.
    void setFolderPicker(std::function<QString()> picker) { m_pickFolder = std::move(picker); }
    /// Tests: requests go here instead of to the core.
    void setSendHook(std::function<void(const Ipc::IpcMessage&)> hook) { m_sendHook = std::move(hook); }
    /// ProxyCacheAction (1 remove, 2 seed on, 3 seed off, 4 export into @p folder).
    void act(int action, const QString& link, qint64 size, const QString& folder = {});
    [[nodiscard]] QTreeWidget* list() const { return m_list; }
    /// Ed3kProxy::fetchError() worded ("captcha not solved", ...); empty for none.
    [[nodiscard]] static QString fetchErrorText(const QString& error);

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    void onContextMenu(const QPoint& pos);
    [[nodiscard]] QCborMap rowOf(const QString& link, qint64 size) const;
    void exportCopy(const QString& link, qint64 size);
    void remove(const QString& link, qint64 size);

    IpcClient* m_ipc = nullptr;
    std::function<void(bool)> m_hold;   ///< the core pushes the list only while it is shown
    bool m_held = false;
    void holdPushes(bool on);
    QTreeWidget* m_list = nullptr;
    QCborArray m_rows;
    std::function<QString()> m_pickFolder;
    std::function<void(const Ipc::IpcMessage&)> m_sendHook;
};

} // namespace eMule
