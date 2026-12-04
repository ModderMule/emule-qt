#pragma once

/// @file Ed3kJoinFilesDialog.h
/// @brief PushEd3kJoinFiles: an ed3k download was found in a torrent, Usenet post or hoster
/// set with other files (pref ed3kJoinAskFiles). The user picks which of them to download
/// too; each becomes an ed3k download of its own, with its own helpers. Non-modal.

#include "dialogs/RememberedSizeDialog.h"

class QTreeWidget;

namespace eMule {

namespace Ipc {
class IpcMessage;
}

class IpcClient;

class Ed3kJoinFilesDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    /// @p msg: [root, download name, set, title, networks, files [{path, size, root, ed2k}]]
    Ed3kJoinFilesDialog(IpcClient* ipc, const Ipc::IpcMessage& msg, QWidget* parent = nullptr);

private:
    void download();

    enum Column { ColFile = 0, ColSize, ColCount };

    IpcClient* m_ipc = nullptr;
    QTreeWidget* m_list = nullptr;
};

} // namespace eMule
