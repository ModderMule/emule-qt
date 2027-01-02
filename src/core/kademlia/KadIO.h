#pragma once

/// @file KadIO.h
/// @brief Kad-specific I/O free functions operating on FileDataIO.
///
/// Kad tag wire format differs from ED2K: always uses string name (no 0x80
/// numeric ID shortcut), TAGTYPE_UINT auto-sizes on write.  These functions
/// extend the existing FileDataIO with Kad serialization.

#include "kademlia/KadUInt128.h"
#include "protocol/Tag.h"
#include "utils/SafeFile.h"

#include <QByteArray>
#include <QString>

#include <vector>

namespace eMule::kad::io {

// -- UInt128 ------------------------------------------------------------------
UInt128 readUInt128(FileDataIO& f);
void writeUInt128(FileDataIO& f, const UInt128& val);

// -- BSOB (binary small object) ----------------------------------------------
QByteArray readBsob(FileDataIO& f);
void writeBsob(FileDataIO& f, const QByteArray& data);

// -- Float --------------------------------------------------------------------
float readFloat(FileDataIO& f);
void writeFloat(FileDataIO& f, float val);

// -- UTF-8 strings ------------------------------------------------------------
/// @p optACP: invalid UTF-8 reads as Windows-1252, not U+FFFD. For search results only:
/// what we index and serve stays as it was published.
QString readStringUTF8(FileDataIO& f, bool optACP = false);
void writeStringUTF8(FileDataIO& f, const QString& str);

// -- Kad tags -----------------------------------------------------------------
Tag readKadTag(FileDataIO& f, bool optACP = false);
void writeKadTag(FileDataIO& f, const Tag& tag);
void writeKadTagBsob(FileDataIO& f, const QByteArray& tagName, const QByteArray& bsobData);
std::vector<Tag> readKadTagList(FileDataIO& f, bool optACP = false);
void writeKadTagList(FileDataIO& f, const std::vector<Tag>& tags);

/// FT_FILESIZE value: int, uint64, or BSOB(8) little-endian (0.50a publishes
/// > 4 GiB sizes that way). 0 for anything else. MFC Search.cpp:1082.
[[nodiscard]] uint64 fileSizeTagValue(const Tag& tag);

} // namespace eMule::kad::io
