#pragma once

/// @file Mp4Index.h
/// @brief Just enough ISO BMFF (mp4/m4v/mov) reading to find a video's
///        keyframes in the file: where moov is, and each sync sample's time,
///        offset and size. Lets a preview fetch a few articles spread over the
///        whole runtime instead of the head only. Pure, for tests.

#include "media/Mp4Moov.h"

#include <QByteArray>
#include <QList>

namespace eMule::usenet {

struct Mp4Keyframe {
    qint64 timeMs = 0;   ///< decode time
    qint64 offset = 0;   ///< in the file
    qint64 size = 0;
};

using eMule::findMp4Moov;
using eMule::Mp4MoovSpot;

/// Sync samples of the first video track in @p moov (the whole box, header
/// included), in time order. Empty when it cannot be read.
[[nodiscard]] QList<Mp4Keyframe> mp4VideoKeyframes(const QByteArray& moov);

/// @p count keyframes spread evenly over the runtime, clear of the very start
/// and end; fewer when there are not that many.
[[nodiscard]] QList<Mp4Keyframe> spreadKeyframes(const QList<Mp4Keyframe>& all, int count);

} // namespace eMule::usenet
