#pragma once

/// @file SevenZipScan.h
/// @brief List a 7z archive from its own header, knowing which bytes of the file are there.
///
/// The header is mostly LZMA packed. It is unpacked in here: libarchive can only do that when
/// built with liblzma (the Linux build is not), and it does not tell where an entry's data is.

#include "archive/ArchiveScan.h"

#include <QByteArray>

#include <functional>
#include <optional>

namespace eMule {

struct SevenZipInput {
    qint64 size = 0;
    /// The bytes, or nothing when any is missing (noted as wanted).
    std::function<std::optional<QByteArray>(qint64 offset, qint64 length)> read;
    std::function<bool(qint64 offset, qint64 length)> present;
};

[[nodiscard]] bool isSevenZip(const QByteArray& head);

/// Fills @p result. Its type is Unknown when the header is here but not of a kind known in here.
void scanSevenZip(const SevenZipInput& input, ArchiveScanResult& result);

/// Raw LZMA with its 5 property bytes to @p size bytes; nothing when damaged.
[[nodiscard]] std::optional<QByteArray> unpackLzma(const QByteArray& packed, const QByteArray& properties, qint64 size);

} // namespace eMule
