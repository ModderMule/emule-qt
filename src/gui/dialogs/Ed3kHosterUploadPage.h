#pragma once

/// @file Ed3kHosterUploadPage.h
/// @brief Options > ed3k > Hoster Upload: uploads of shared files to file hosters
/// (docs/hoster-upload.local.md §6.7). Only in builds with EMULE_HAVE_HOSTER_UPLOAD.

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include <QCborMap>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QGroupBox;
class QLineEdit;
class QListWidget;
class QSpinBox;

namespace eMule {

namespace Ipc {
class IpcMessage;
} // namespace Ipc

class Ed3kHosterUploadPage : public QWidget {
    Q_OBJECT

public:
    explicit Ed3kHosterUploadPage(QWidget* parent);

    /// From the GetPreferences map (ed3kHosterUpload*, ed3kHosterAccounts). Signals stay quiet.
    void load(const QCborMap& prefs);
    /// Appends the ed3kHosterUpload* key/value pairs to a SetPreferences request.
    void appendTo(Ipc::IpcMessage& req) const;

signals:
    void changed();

private:
    /// Greys what the switches turn off.
    void updateEnabled();
    /// Hosts of the accounts (Options › ed3k › Hoster), the chosen ones checked, in their order.
    void fillHosts(const QStringList& accounts, const QStringList& chosen);
    [[nodiscard]] QStringList chosenHosts() const;
    void moveHost(int delta);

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
