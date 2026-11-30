#pragma once

/// @file ArchivePreviewFile.h
/// @brief "Create preview file" of the Archive Preview: the core builds a readable archive from
///        what has arrived. Beside a local core it is opened where it lies; a remote core's
///        comes over the IPC link into this computer's temp folder first.

#include <QString>

#include <functional>

class QWidget;

namespace eMule {

class IpcClient;

namespace ArchivePreviewFile {

/// @p kind, @p id, @p index: as GetArchiveListing. @p remoteDisk: the core's files are not on
/// this computer. Failures are told in a box on @p parent.
void createAndOpen(IpcClient* ipc, const QString& kind, const QString& id, int index, bool remoteDisk,
                   QWidget* parent);

/// A name an archive program takes the copy by, safe here; empty: not an archive.
[[nodiscard]] QString localName(const QString& coreName);

/// What opens the file, the system's default. Replaced by the tests.
[[nodiscard]] std::function<bool(const QString& path)>& opener();

} // namespace ArchivePreviewFile
} // namespace eMule
