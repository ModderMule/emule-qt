#pragma once

/// @file TextFileEditDialog.h
/// @brief Plain text editor for config lists (ipfilter.dat): no OS file association,
///        which may hand a .dat to a media player. With a core: its file, over IPC.

#include "dialogs/RememberedSizeDialog.h"

#include <QPointer>
#include <QString>

#include <functional>

class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;

namespace eMule {

class IpcClient;

class TextFileEditDialog : public RememberedSizeDialog {
    Q_OBJECT

public:
    /// Opens @p path; a missing file starts empty and is created on save.
    TextFileEditDialog(const QString& path, const QString& title, QWidget* parent = nullptr);

    /// Edit @p path modally; true = saved at least once
    static bool edit(const QString& path, const QString& title, QWidget* parent);

    /// Called after the dialog closed, with the text last saved
    using SavedFn = std::function<void(const QString& text)>;
    /// Edits the core's config file @p name (Ipc::ConfigFileName) via ReadConfigFile and
    /// WriteConfigFile, so a remote core works too. No connected core: @p localPath
    /// (empty: says so). Returns at once; @p onSaved runs when something was saved.
    static void editConfig(IpcClient* ipc, const char* name, const QString& localPath,
                           const QString& title, QWidget* parent, SavedFn onSaved = {});
    /// webservices.dat (Options, Tools › Links); the menus take the saved text at once
    static void editWebServices(IpcClient* ipc, QWidget* parent);

    /// File read (or missing = empty); false = unreadable, dialog useless
    [[nodiscard]] bool isLoaded() const { return m_loaded; }
    /// Saved at least once while open
    [[nodiscard]] bool wasSaved() const { return m_saved; }

    void done(int result) override;

private:
    /// Core file @p name at @p path, holding @p text
    TextFileEditDialog(IpcClient* ipc, const QString& name, const QString& path, const QString& text,
                       const QString& title, QWidget* parent);

    void build(const QString& title, const QString& shownPath);
    bool load();
    /// Local: written when true. Core: false, done when the reply comes (finishCoreSave)
    bool save();
    void finishCoreSave(bool ok, const QString& error);
    bool saveLocal(QString text);
    void findNext(bool backward);
    void updateStatus();

    QString m_path;
    QPointer<IpcClient> m_ipc;   ///< set: a core file
    QString m_name;              ///< Ipc::ConfigFileName
    bool m_loaded = false;
    bool m_saved = false;
    QString m_savedText;         ///< as last saved; the editor may hold discarded edits
    bool m_saving = false;       ///< WriteConfigFile out
    bool m_closeAfterSave = false;
    int m_closeResult = 0;

    QPlainTextEdit* m_edit = nullptr;
    QLineEdit* m_findEdit = nullptr;
    QLabel* m_status = nullptr;
    QPushButton* m_saveBtn = nullptr;
};

} // namespace eMule
