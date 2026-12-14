#pragma once

/// @file Ed3kFolderFile.h
/// @brief What names an ed3k folder (a set): a .ed3kset file, a drop of them, a link.

#include <QString>
#include <QStringList>

class QMimeData;

namespace eMule::gui {

/// A .ed3kset file is a set's manifest: a few KB; the core takes up to this
inline constexpr qint64 kMaxEd3kFolderFile = 4 * 1024 * 1024;

/// Whether @p path ends in .ed3kset.
[[nodiscard]] bool isEd3kFolderPath(const QString& path);

/// The local .ed3kset files of a drop that exist; empty: the drop is not ours.
[[nodiscard]] QStringList ed3kFolderDropFiles(const QMimeData* mime);

/// File dialog filter: "ed3k folders (*.ed3kset)".
[[nodiscard]] QString ed3kFolderFileFilter();

/// An ed3k:set link, or an ed3k:file link of a .ed3kset file.
[[nodiscard]] bool isEd3kFolderLink(const QString& link);

} // namespace eMule::gui
