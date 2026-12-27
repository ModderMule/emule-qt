#pragma once

/// @file MediaInfoDialog.h
/// @brief Media Info of a hoster link: those have no details dialog to hold a tab.

#include "dialogs/RememberedSizeDialog.h"

#include <QString>

namespace eMule {

class IpcClient;
class MediaInfoPage;

class MediaInfoDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    /// @p kind and @p id as GetMediaInfo takes them.
    MediaInfoDialog(IpcClient* ipc, const QString& kind, const QString& id, const QString& name,
                    QWidget* parent = nullptr);

    [[nodiscard]] MediaInfoPage* page() const { return m_page; }

private:
    MediaInfoPage* m_page = nullptr;
};

} // namespace eMule
