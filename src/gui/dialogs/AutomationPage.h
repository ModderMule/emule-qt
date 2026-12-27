#pragma once

/// @file AutomationPage.h
/// @brief Options > Advanced > Automation: run a program when a download completes, one
///        command for the networks ticked. No MFC original; modelled on qBittorrent's.

#include <QCborMap>
#include <QWidget>

#include <vector>

class QCheckBox;
class QGroupBox;
class QLineEdit;
class QPushButton;

namespace eMule {

namespace Ipc {
class IpcMessage;
}

class AutomationPage : public QWidget {
    Q_OBJECT

public:
    /// @p localCore: files chosen here are the core's too (Browse).
    AutomationPage(bool localCore, QWidget* parent);

    /// From the GetPreferences map (completionCommand*). Signals stay quiet.
    void load(const QCborMap& prefs);
    /// Appends the completionCommand* key/value pairs to a SetPreferences request.
    void appendTo(Ipc::IpcMessage& req) const;

signals:
    void changed();

private:
    void browse();

    QGroupBox* m_group = nullptr;
    QLineEdit* m_commandEdit = nullptr;
    QPushButton* m_browseButton = nullptr;
    std::vector<std::pair<QCheckBox*, int>> m_networks;   ///< box, CompletedDownload::Network
};

} // namespace eMule
