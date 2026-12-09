#pragma once

/// @file Ed3kHosterUploadDialog.h
/// @brief Shared Files › Upload to Hosters: the submenu (default hosters, manual choice) and the
/// hoster pick dialog (docs/hoster-upload.local.md §6.7). Only with EMULE_HAVE_HOSTER_UPLOAD.

#ifdef EMULE_HAVE_HOSTER_UPLOAD

#include "dialogs/FitDialog.h"

#include <QCborArray>
#include <QStringList>

class QComboBox;
class QLabel;
class QMenu;

namespace eMule {

class IpcClient;

class Ed3kHosterUploadDialog : public FitDialog {
    Q_OBJECT

public:
    /// Adds "Upload to Hosters" to @p menu for the files @p md4s (eD2K hash hex, complete files).
    /// The entries fill in once the core named its hosters.
    static void addMenu(QMenu* menu, IpcClient* ipc, QWidget* parent, const QStringList& md4s);

    /// @p hosts: GetHosterUploadHosts' list; only hosters with an account or without login.
    Ed3kHosterUploadDialog(const QCborArray& hosts, int fileCount, QWidget* parent);

    [[nodiscard]] QString host() const;
    /// -1 the options' format, 0 plain archive, 1 sealed volumes
    [[nodiscard]] int mode() const;

private:
    static void start(IpcClient* ipc, QWidget* parent, const QStringList& md4s, const QStringList& hosts, int mode);
    static void choose(IpcClient* ipc, QWidget* parent, const QStringList& md4s);
    /// SetHosterUploadKeep: "Keep on hosters" mark of the files (automatic uploads)
    static void setKeep(IpcClient* ipc, QWidget* parent, const QStringList& md4s, bool keep);
    static void updateHostInfo(QLabel* info, const QCborMap& h);

    QComboBox* m_hostCombo = nullptr;
    QComboBox* m_modeCombo = nullptr;
};

} // namespace eMule

#endif // EMULE_HAVE_HOSTER_UPLOAD
