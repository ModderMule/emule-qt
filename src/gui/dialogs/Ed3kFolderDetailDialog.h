#pragma once

/// @file Ed3kFolderDetailDialog.h
/// @brief Details of an ed3k folder in Transfers: General, and Files (its tree).

#include "dialogs/RememberedSizeDialog.h"

#include <QCborMap>
#include <QPointer>

class QFormLayout;
class QLabel;

namespace eMule {

class Ed3kFolderFiles;
class IpcClient;

class Ed3kFolderDetailDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    /// Asks the core for the set @p id and shows it on its Files tab, refreshed while open.
    static void open(QWidget* parent, IpcClient* ipc, qint64 id);

    Ed3kFolderDetailDialog(IpcClient* ipc, const QCborMap& set, QWidget* parent = nullptr);

private:
    void fill(const QCborMap& set);
    void refresh();
    [[nodiscard]] QLabel* addRow(QFormLayout* form, const QString& label);

    QPointer<IpcClient> m_ipc;
    qint64 m_id = 0;
    bool m_asking = false;
    Ed3kFolderFiles* m_files = nullptr;
    QLabel* m_name = nullptr;
    QLabel* m_count = nullptr;
    QLabel* m_done = nullptr;
    QLabel* m_folder = nullptr;
    QLabel* m_updates = nullptr;
    QLabel* m_author = nullptr;
    QLabel* m_link = nullptr;
    QLabel* m_error = nullptr;
};

} // namespace eMule
