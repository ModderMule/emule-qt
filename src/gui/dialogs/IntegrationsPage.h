#pragma once

/// @file IntegrationsPage.h
/// @brief Options > Advanced > Integrations: the Sonarr/Radarr bridge (qBittorrent
///        API, Torznab, synthetic feed from the Wanted lists) and Gluetun port sync.
///        No MFC original.

#include "prefs/ArrInstance.h"

#include <QCborMap>
#include <QList>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QGroupBox;
class QTimer;
class QTreeWidget;

namespace eMule {

class IpcClient;

namespace Ipc {
class IpcMessage;
}

class IntegrationsPage : public QWidget {
    Q_OBJECT

public:
    IntegrationsPage(IpcClient* ipc, QWidget* parent);

    /// From the GetPreferences map (arr*, gluetun*, webServerPort). Signals stay quiet.
    void load(const QCborMap& prefs);
    /// Appends the arr* / gluetun* key/value pairs to a SetPreferences request.
    void appendTo(Ipc::IpcMessage& req) const;

signals:
    void changed();

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    void requestStatus();
    void showStatus(const QCborMap& status);
    void pollNow();
    void fillTable();
    void editInstance(int row);
    void updateEnabled();
    void updateHint();

    IpcClient* m_ipc;
    QTimer* m_statusTimer = nullptr;       ///< runs while the page shows
    QGroupBox* m_statusGroup = nullptr;    ///< only with indexerEnhanceFeed
    QLabel* m_statusLabel = nullptr;
    QTreeWidget* m_statusList = nullptr;
    QPushButton* m_pollBtn = nullptr;
    QCheckBox* m_arrCheck = nullptr;
    QLabel* m_arrHint = nullptr;
    QSpinBox* m_waitSpin = nullptr;
    QSpinBox* m_pollSpin = nullptr;
    QTreeWidget* m_table = nullptr;
    QPushButton* m_addBtn = nullptr;
    QPushButton* m_editBtn = nullptr;
    QPushButton* m_removeBtn = nullptr;
    QList<ArrInstance> m_instances;
    int m_webPort = 4711;

    // ToDo: Gluetun widgets unused while the UI is hidden (see .cpp); prefs stay in yaml
    QCheckBox* m_gluetunCheck = nullptr;
    QLineEdit* m_gluetunUrlEdit = nullptr;
    QLineEdit* m_gluetunKeyEdit = nullptr;
    QComboBox* m_gluetunTargetCombo = nullptr;
};

} // namespace eMule
