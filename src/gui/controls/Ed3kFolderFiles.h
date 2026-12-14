#pragma once

/// @file Ed3kFolderFiles.h
/// @brief The files of an ed3k folder as a tree: the Files tab of a search row's and of a
///        Transfers folder's Details.

#include <QWidget>

class QCborArray;
class QLabel;
class QTreeWidget;

namespace eMule {

class IpcClient;

class Ed3kFolderFiles : public QWidget {
    Q_OBJECT

public:
    /// @p progress: the columns of a folder that downloads (Completed, Status).
    explicit Ed3kFolderFiles(bool progress, QWidget* parent = nullptr);

    /// [{index, path, size}], with progress also done and state (a member's). Keeps what is
    /// open and the scroll position when the same files come again.
    void setFiles(const QCborArray& files);
    /// A line in place of the list.
    void showNote(const QString& text);

    /// Asks the core for the files in the manifest of a search row, once; may take minutes.
    void fetch(IpcClient* ipc, const QString& root, qint64 size);

    /// The `members` of a set (GetEd3kSet) as setFiles() takes them.
    [[nodiscard]] static QCborArray filesOf(const QCborArray& members);

private:
    bool m_progress;
    bool m_asked = false;
    QLabel* m_info = nullptr;
    QTreeWidget* m_tree = nullptr;
    QStringList m_shown;   ///< paths in the tree
};

} // namespace eMule
