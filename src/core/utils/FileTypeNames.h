#pragma once

/// @file FileTypeNames.h
/// @brief ED2K file types by name: extension tables and type strings ("Video", "Pro", ...).
/// Qt Core only: the phone app (libs/qDonkey) compiles it too.

#include <QString>
#include <QStringList>

#include <cstdint>

namespace eMule {

enum class ED2KFileType : std::uint8_t {
    Any = 0,
    Audio = 1,
    Video = 2,
    Image = 3,
    Program = 4,
    Document = 5,
    Archive = 6,
    CDImage = 7,
    EmuleCollection = 8
};

/// Determine the ED2K file type from a file name/extension.
[[nodiscard]] ED2KFileType getED2KFileTypeID(const QString& fileName);

/// The extensions of a type string ("Video", "Pro", ...) without the dot; "Pro" also holds
/// archives and CD images as on servers. Empty for an unknown type.
[[nodiscard]] QStringList ed2kFileTypeExtensions(const QString& typeName);

/// A video or audio file by name: a player can stream it as it downloads (hoster preview).
[[nodiscard]] bool isPlayableMedia(const QString& fileName);

/// A movie, an archive or an .iso by name (MFC IsPreviewableFileType).
[[nodiscard]] bool isPreviewableName(const QString& fileName);

/// An archive or disc image by name whose contents can be listed: no .par2, .sub, .pak, ...
[[nodiscard]] bool isListableArchive(const QString& fileName);

/// Its extension is also a plain word ("Libro.it", "My.Movie"): no proof of a file type.
[[nodiscard]] bool hasWordExtension(const QString& fileName);

/// The type string a file is published and searched under: archives and CD images
/// go as "Pro". Empty for Any. MFC GetED2KFileTypeSearchTerm.
[[nodiscard]] QString ed2kFileTypeSearchTerm(ED2KFileType type);

/// Same mapping for a type string ("Arc" / "Iso" -> "Pro"), others unchanged.
[[nodiscard]] QString ed2kFileTypeSearchTerm(const QString& typeName);

/// The integer type for servers that take one; Any when there is none
/// (collections). MFC GetED2KFileTypeSearchID.
[[nodiscard]] ED2KFileType ed2kFileTypeSearchID(ED2KFileType type);

/// Return the ED2K file type string constant for a filename (e.g. "Audio", "Video").
[[nodiscard]] QString getFileTypeByName(const QString& fileName);

/// The `filetype_*` sprite suffix for a name — MFC _GetWebImageNameForFileType
/// (srchybrid/WebServer.cpp:4157-4188). Note IMAGE maps to "picture", not
/// "image": that is what the shipped sprite is called.
[[nodiscard]] QString webFileTypeToken(const QString& fileName);

/// A file against a type filter ("Video", "Arc", ...; empty: all). @p type: its known type,
/// where "Pro" also stands for archives and CD images: then the name tells.
[[nodiscard]] bool fileTypeMatches(const QString& filter, const QString& fileName, const QString& type);

} // namespace eMule
