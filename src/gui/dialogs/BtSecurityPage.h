#pragma once

/// @file BtSecurityPage.h
/// @brief Options > BitTorrent > Security (issue #336).
///
/// Who gets no torrent uploads: peers whose progress does not add up, known leecher
/// clients, and a torrents-only IP list (its own file, URL and schedule, like the IP filter
/// on the Security page). Private tracker torrents (ALT) are left out by default. The core
/// does it all. No MFC original.

#include <QCborMap>
#include <QWidget>

class QCheckBox;
class QLineEdit;
class QPushButton;
class QSpinBox;

namespace eMule {

class IpcClient;

namespace Ipc {
class IpcMessage;
}

class BtSecurityPage : public QWidget {
    Q_OBJECT

public:
    BtSecurityPage(IpcClient* ipc, QWidget* parent);

    /// From the GetPreferences map (bt*). Signals stay quiet meanwhile.
    void load(const QCborMap& prefs);
    /// Appends its key/value pairs to a SetPreferences request.
    void appendTo(Ipc::IpcMessage& req) const;

signals:
    void changed();

private:
    void updateEnabled();
    void downloadList();
    void reloadList();
    void editList();
    [[nodiscard]] QString url() const;

    IpcClient* m_ipc = nullptr;
    QCheckBox* m_skipPrivateCheck = nullptr;
    QCheckBox* m_antiLeechCheck = nullptr;
    QCheckBox* m_clientsCheck = nullptr;
    QCheckBox* m_listCheck = nullptr;
    QLineEdit* m_urlEdit = nullptr;
    QPushButton* m_loadBtn = nullptr;
    bool m_loading = false;   ///< the core downloads the list
    QPushButton* m_reloadBtn = nullptr;
    QPushButton* m_editBtn = nullptr;
    QCheckBox* m_autoCheck = nullptr;
    QSpinBox* m_daysSpin = nullptr;
};

} // namespace eMule
