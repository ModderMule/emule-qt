#pragma once

/// @file AddEd3kFolderDialog.h
/// @brief Add an ed3k folder (a set, file-set.md) as a torrent is added: its file tree with
///        check boxes, the folder, the category, then Download.
///
/// From a link (ed3k:set, or ed3k:file of a manifest), a .ed3kset file or a search row. The
/// core opens it as a draft (OpenEd3kFolder) and fetches the list; nothing downloads before
/// AcceptEd3kFolder, and Cancel drops the draft again.

#include "dialogs/PasteTextDialog.h"

#include <QCborMap>
#include <QPointer>
#include <QStringList>

#include <functional>

class QLabel;
class QTreeWidget;

namespace eMule {

namespace Ipc {
class IpcMessage;
}

class IpcClient;

class AddEd3kFolderDialog : public PasteTextDialog {
    Q_OBJECT

public:
    /// What the caller gives along.
    struct Context {
        QWidget* parent = nullptr;
        IpcClient* ipc = nullptr;
        QStringList categories;                 ///< of Transfers, index 0 first
        int category = 0;
        NewCategoryFn newCategory;              ///< "New..." in the category box; null: none
        bool offerWebsite = false;              ///< "Open as Website" (name.md §6.1)
        std::function<void()> taken;            ///< the user took it: it downloads now
    };
    static void openLink(const Context& ctx, const QString& link);
    static void openFile(const Context& ctx, const QString& path);
    /// A search row of a manifest: its root (64 hex digits) and size.
    static void openFound(const Context& ctx, const QString& root, qint64 size, const QString& name);

    /// @p set: the set's map; @p existed: followed already, no draft. @p link: as opened.
    AddEd3kFolderDialog(const Context& ctx, const QCborMap& set, bool existed, const QString& link = {});

    /// GetEd3kSet's map (the list may come later).
    void setSet(const QCborMap& set);

    void done(int result) override;

protected:
    void onAccepted() override;

private:
    /// A reply of OpenEd3kFolder: the dialog, or why not.
    static void showOpened(const Context& ctx, const QString& link, const Ipc::IpcMessage& reply);
    void poll();
    void updateTotal();
    /// Paths whose box is not ticked.
    [[nodiscard]] QStringList skippedPaths() const;

    QPointer<IpcClient> m_ipc;
    std::function<void()> m_taken;
    qint64 m_id = 0;
    bool m_existed = false;
    bool m_asking = false;
    QString m_link;
    QStringList m_paths;            ///< of the files in the tree, by index
    QList<qint64> m_sizes;
    QTreeWidget* m_tree = nullptr;
    QLabel* m_total = nullptr;
    QTimer* m_pollTimer = nullptr;
    QTimer* m_totalTimer = nullptr;
};

} // namespace eMule
