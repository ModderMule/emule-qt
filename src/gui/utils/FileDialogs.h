#pragma once

/// @file FileDialogs.h
/// @brief The system's file dialogs, each reopening in the folder it was last used in (#368).
/// The key names the dialog; folders are kept in UiState. Folders on the core's disk:
/// FolderPickerDialog::getExistingDirectory().

#include "app/UiState.h"

#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QStandardPaths>
#include <QString>
#include <QStringList>

namespace eMule::FileDialogs {

/// Where dialog @p key opens: @p current (a path field's text) when absolute, else its
/// last folder if still there, else @p fallback
[[nodiscard]] inline QString startDir(const QString& key, const QString& current = {}, const QString& fallback = {})
{
    if (QDir::isAbsolutePath(current))
        return current;
    if (const QString last = theUiState.dialogFolder(key); !last.isEmpty() && QDir(last).exists())
        return last;
    return fallback.isEmpty() ? current : fallback;
}

inline void rememberFile(const QString& key, const QString& path)
{
    if (!path.isEmpty())
        theUiState.setDialogFolder(key, QFileInfo(path).absolutePath());
}

[[nodiscard]] inline QString openFile(QWidget* parent, const QString& key, const QString& title, const QString& filter = {},
                                      const QString& current = {}, const QString& fallback = {})
{
    const QString path = QFileDialog::getOpenFileName(parent, title, startDir(key, current, fallback), filter);
    rememberFile(key, path);
    return path;
}

[[nodiscard]] inline QStringList openFiles(QWidget* parent, const QString& key, const QString& title, const QString& filter = {})
{
    const QStringList paths = QFileDialog::getOpenFileNames(parent, title, startDir(key), filter);
    rememberFile(key, paths.value(0));
    return paths;
}

/// @p fallback empty: Downloads
[[nodiscard]] inline QString saveFile(QWidget* parent, const QString& key, const QString& title, const QString& fileName,
                                      const QString& filter = {}, const QString& fallback = {})
{
    const QString dir = startDir(
        key, {}, fallback.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::DownloadLocation) : fallback);
    const QString path = QFileDialog::getSaveFileName(parent, title, QDir(dir).filePath(fileName), filter);
    rememberFile(key, path);
    return path;
}

[[nodiscard]] inline QString folder(QWidget* parent, const QString& key, const QString& title, const QString& current = {},
                                    const QString& fallback = {})
{
    const QString dir = QFileDialog::getExistingDirectory(parent, title, startDir(key, current, fallback));
    if (!dir.isEmpty())
        theUiState.setDialogFolder(key, dir);
    return dir;
}

} // namespace eMule::FileDialogs
