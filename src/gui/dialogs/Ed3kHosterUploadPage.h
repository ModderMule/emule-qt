#pragma once

/// @file Ed3kHosterUploadPage.h
/// @brief Options > ed3k > Hoster Upload: uploads of shared files to file hosters
/// (docs/hoster-upload.local.md §6.7). Only in builds with EMULE_HAVE_HOSTER_UPLOAD.

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include <QCborArray>
#include <QCborMap>
#include <QPointer>
#include <QStringList>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QGroupBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QSpinBox;

namespace eMule {

class IpcClient;

namespace Ipc {
class IpcMessage;
} // namespace Ipc

class Ed3kHosterUploadPage : public QWidget {
    Q_OBJECT

public:
    Ed3kHosterUploadPage(IpcClient* ipc, QWidget* parent);

    /// From the GetPreferences map (ed3kHosterUpload*, ed3kHosterAccounts), then lockerup's hosts
    /// from the core (GetHosterUploadHosts). Signals stay quiet.
    void load(const QCborMap& prefs);
    /// Appends the ed3kHosterUpload* key/value pairs to a SetPreferences request.
    void appendTo(Ipc::IpcMessage& req) const;

signals:
    void changed();

private:
    /// Greys what the switches turn off.
    void updateEnabled();
    /// Hosts to upload to: the chosen ones checked, in their order, then the accounts (Options › ed3k › Hoster)
    /// and hosts without login; hosts that need an account we lack are greyed.
    void fillHosts(const QStringList& chosen);
    [[nodiscard]] QStringList chosenHosts() const;
    void moveHost(int delta);

    QPointer<IpcClient> m_ipc;
    bool m_hostsEdited = false;   ///< checked or moved by the user since load()
    QStringList m_accounts;   ///< account domains (Options › ed3k › Hoster)
    QCborArray m_catalogue;   ///< GetHosterUploadHosts' hosts; empty until the core answers
    QLabel* m_missingLabel = nullptr;   ///< shown when the core has no lockerup
    QCheckBox* m_enabledCheck = nullptr;
    QListWidget* m_hostsList = nullptr;
    QSpinBox* m_copiesSpin = nullptr;
    QSpinBox* m_partSpin = nullptr;
    QComboBox* m_modeCombo = nullptr;
    QLineEdit* m_passwordEdit = nullptr;
    QComboBox* m_archiverCombo = nullptr;
    QLineEdit* m_commandEdit = nullptr;
    QSpinBox* m_parallelSpin = nullptr;
    QSpinBox* m_shareSpin = nullptr;
    QSpinBox* m_dayCapSpin = nullptr;
    QCheckBox* m_keepCheck = nullptr;
    QCheckBox* m_reuploadCheck = nullptr;
    QCheckBox* m_withdrawCheck = nullptr;
    QCheckBox* m_directCheck = nullptr;   ///< ed3kHosterUploadDirect
    // QCheckBox* m_plainHttpCheck = nullptr;   ///< ed3kHosterUploadPlainHttp: YAML only for now
    QGroupBox* m_autoGroup = nullptr;
    QCheckBox* m_autoChosenCheck = nullptr;
    QLineEdit* m_autoCategoriesEdit = nullptr;
    QCheckBox* m_autoPopularCheck = nullptr;
    QSpinBox* m_minRequestsSpin = nullptr;
    QSpinBox* m_daysSpin = nullptr;
    QSpinBox* m_maxSourcesSpin = nullptr;
    QSpinBox* m_minSizeSpin = nullptr;
    QSpinBox* m_maxSizeSpin = nullptr;
    QSpinBox* m_minAgeSpin = nullptr;
    QLineEdit* m_excludeEdit = nullptr;
    QSpinBox* m_maxJobsSpin = nullptr;
    QWidget* m_settings = nullptr;
};

} // namespace eMule

#endif // EMULE_HAVE_HOSTER_UPLOAD
