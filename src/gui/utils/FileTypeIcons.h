#pragma once

/// @file FileTypeIcons.h
/// @brief The file-type icon every list column 0 draws beside a name.

#include <QIcon>
#include <QString>

namespace eMule {

/// Icon for an ED2K file-type *string* — the form `getFileTypeByName()` returns
/// ("Audio", "Video", "Doc", "Arc", …), not the enum. Anything unrecognised
/// falls back to the generic icon, so a caller need not filter first. Cached.
/// Always our own art; for a file use one of the two below.
[[nodiscard]] QIcon fileTypeIcon(const QString& type);

/// Draw files with the desktop's icon for their extension, as MFC does
/// (GetFileTypeSystemImageIdx). Off until set: main() and the Options dialog do.
void setSystemFileIcons(bool on);

/// An icon and a name for it that differs between any two icons, for composite caches.
struct FileIcon {
    QIcon icon;
    QString key;
};

/// Icon for a file: the desktop's, else ours for @p type. Ours too when the option is off,
/// the skin has its own icon for the type, or nothing is registered for the extension.
[[nodiscard]] FileIcon fileIcon(const QString& type, const QString& fileName);

/// fileIcon() for a filename, resolving its type first. The convenient form when the
/// caller holds a name rather than a type — an archive's inner file, say.
[[nodiscard]] QIcon fileTypeIconForName(const QString& fileName);

} // namespace eMule
