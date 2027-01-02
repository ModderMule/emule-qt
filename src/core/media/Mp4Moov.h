#pragma once

/// @file Mp4Moov.h
/// @brief Where an mp4 keeps its index (moov), from the top-level box headers
///        alone: an unfinished download knows which bytes a player needs. Pure, for tests.

#include <QByteArray>

#include <functional>

namespace eMule {

/// Where the top-level moov box sits.
struct Mp4MoovSpot {
    enum class State { Found, NeedBytes, Unusable };
    State state = State::Unusable;
    qint64 offset = -1;   ///< Found: moov's offset; NeedBytes: read 16 bytes here first
    qint64 size = 0;
};

/// Walk the top-level boxes. @p read(offset, length) gives the bytes at
/// @p offset, or empty when they did not arrive. Fragmented files (moof) and
/// anything not ftyp-led are Unusable.
[[nodiscard]] Mp4MoovSpot findMp4Moov(const std::function<QByteArray(qint64, qint64)>& read,
                                      qint64 fileSize);

} // namespace eMule
