#pragma once

/// @file ArchivePreviewFile.h
/// @brief "Create preview file" of the Archive Preview: the core builds a readable archive from
///        what has arrived. Beside a local core it is opened where it lies; a remote core's
///        comes over the IPC link into this computer's temp folder first.
///        "Extract": the core unpacks the chosen entries, into the folder picked here beside a
///        local core, else into its temp folder, from where they come over the link.

#include <QString>
#include <QStringList>

#include <functional>

class QWidget;

namespace eMule {

class IpcClient;

namespace ArchivePreviewFile {

/// @p kind, @p id, @p index: as GetArchiveListing. @p remoteDisk: the core's files are not on
/// this computer. Failures are told in a box on @p parent.
void createAndOpen(IpcClient* ipc, const QString& kind, const QString& id, int index, bool remoteDisk,
                   QWidget* parent);

struct ExtractRequest {
    QString kind;
    QString id;
    int index = 0;
    QString archiveName;   ///< names the folder the files go in
    QStringList entries;   ///< files whose data is all here
    int leftOut = 0;       ///< chosen files not here whole
};

/// Asks for a folder, then has the core unpack @p request's entries into a new one in it.
void extract(IpcClient* ipc, const ExtractRequest& request, bool remoteDisk, QWidget* parent);

/// The folder an archive is extracted in: its name without the volume and type endings.
[[nodiscard]] QString folderName(const QString& archiveName);

/// A name an archive program takes the copy by, safe here; empty: not an archive.
[[nodiscard]] QString localName(const QString& coreName);

/// What opens the file, the system's default. Replaced by the tests.
/// Tells whether a program opened it.
[[nodiscard]] std::function<void(const QString& path, std::function<void(bool opened)> done)>& opener();
/// What shows the extracted files' folder. Replaced by the tests.
[[nodiscard]] std::function<void(const QString& folder)>& folderOpener();
/// Where to extract to, from @p start; empty: cancelled. Replaced by the tests.
[[nodiscard]] std::function<QString(QWidget* parent, const QString& start)>& folderPicker();

} // namespace ArchivePreviewFile
} // namespace eMule
