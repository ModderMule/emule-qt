#pragma once

/// @file SystemFileIcon.h
/// @brief The desktop's own icon for a file extension (MFC GetFileTypeSystemImageIdx).

#include <QIcon>
#include <QString>

namespace eMule {

/// Icon the desktop shows for files with extension @p ext ("nsv", no dot): the one of the app
/// registered for it. Null if nothing is registered. Never touches a file. Not cached.
[[nodiscard]] QIcon systemIconForExtension(const QString& ext);

} // namespace eMule
