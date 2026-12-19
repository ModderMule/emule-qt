#pragma once

/// @file CollectionViewDialog.h
/// @brief Dialog for viewing .emulecollection files and downloading their contents.
///
/// Port of MFC CCollectionViewDialog (srchybrid/CollectionViewDialog.cpp).

#include "dialogs/RememberedSizeDialog.h"

#include <memory>

class QCheckBox;
class QLineEdit;
class QTreeWidget;

namespace eMule {

class Collection;
class IpcClient;

class CollectionViewDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    /// Construct and populate from a loaded Collection.
    /// @param collection  The collection to display (ownership NOT transferred).
    /// @param ipc         IPC client for sending download requests.
    /// @param parent      Parent widget.
    explicit CollectionViewDialog(const Collection& collection,
                                  IpcClient* ipc = nullptr,
                                  QWidget* parent = nullptr);

    /// Fetch the collection the daemon parsed for shared file @p hash and show
    /// it in a non-modal viewer. Silently does nothing if it isn't a collection.
    static void showForFile(IpcClient* ipc, const QString& hash, QWidget* parent);

    /// Parse the local .emulecollection at @p path and show it in a non-modal viewer;
    /// a warning when it is none.
    static void showForPath(IpcClient* ipc, const QString& path, QWidget* parent);

private:
    /// Show @p collection in a non-modal viewer that keeps it until closed.
    /// @p sourceFile: the file it came from, named in the log; empty: the collection name
    static void showOwned(std::unique_ptr<Collection> collection, IpcClient* ipc, QWidget* parent,
                          const QString& sourceFile = {});
    void downloadSelected();

    const Collection& m_collection;
    IpcClient* m_ipc = nullptr;
    QString m_sourceFile;   // file name for the log, empty: shared file
    QTreeWidget* m_tree = nullptr;
    QLineEdit* m_authorNameEdit = nullptr;
    QLineEdit* m_authorKeyHashEdit = nullptr;
    QCheckBox* m_addCategoryCheck = nullptr;
};

} // namespace eMule
