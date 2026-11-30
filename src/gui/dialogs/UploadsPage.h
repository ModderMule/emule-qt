#pragma once

/// @file UploadsPage.h
/// @brief Options > Advanced > Uploads: PowerShare. No MFC original (MorphXT's
///        PPgMorphShare has the feature).

#include <QCborMap>
#include <QWidget>

class QComboBox;
class QLineEdit;
class QSpinBox;

namespace eMule {

namespace Ipc {
class IpcMessage;
}

class UploadsPage : public QWidget {
    Q_OBJECT

public:
    explicit UploadsPage(QWidget* parent);

    /// From the GetPreferences map (powerShare*). Signals stay quiet.
    void load(const QCborMap& prefs);
    /// Appends the powerShare* key/value pairs to a SetPreferences request.
    void appendTo(Ipc::IpcMessage& req) const;

signals:
    void changed();

private:
    /// "Off at" stays above "on at".
    void syncLimits();

    QComboBox* m_modeCombo = nullptr;
    QSpinBox* m_onSpin = nullptr;
    QSpinBox* m_offSpin = nullptr;
    QSpinBox* m_copiesSpin = nullptr;
    QSpinBox* m_slotsSpin = nullptr;
    QLineEdit* m_keywordsEdit = nullptr;
};

} // namespace eMule
