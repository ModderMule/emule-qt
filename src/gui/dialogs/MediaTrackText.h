#pragma once

/// @file MediaTrackText.h
/// @brief Audio and subtitle tracks as text, for the Content tab and the File Details dialog.

#include "media/MediaInfo.h"

#include <QCoreApplication>
#include <QStringList>

#include <vector>

namespace eMule {

/// `Spanish "Castellano" (ac3, 6 channels, 48000 Hz, 448 Kbit/s, default)`
[[nodiscard]] inline QString mediaTrackText(const MediaTrack& track)
{
    QString text = track.language.isEmpty() ? QCoreApplication::translate("MediaTracks", "Unknown language") : mediaLanguageName(track.language);
    if (!track.name.isEmpty())
        text += QStringLiteral(" \"%1\"").arg(track.name);
    QStringList parts;
    if (!track.codec.isEmpty())
        parts << track.codec;
    if (track.channels == 1)
        parts << QCoreApplication::translate("MediaTracks", "Mono");
    else if (track.channels == 2)
        parts << QCoreApplication::translate("MediaTracks", "Stereo");
    else if (track.channels > 0)
        parts << QCoreApplication::translate("MediaTracks", "%n channels", nullptr, track.channels);
    if (track.sampleRate > 0)
        parts << QStringLiteral("%1 Hz").arg(track.sampleRate);
    if (track.bitRate > 0)
        parts << QStringLiteral("%1 Kbit/s").arg((track.bitRate + 500) / 1000);
    if (track.isDefault)
        parts << QCoreApplication::translate("MediaTracks", "default");
    if (track.forced)
        parts << QCoreApplication::translate("MediaTracks", "forced");
    if (track.hearingImpaired)
        parts << QCoreApplication::translate("MediaTracks", "for the hearing impaired");
    if (track.commentary)
        parts << QCoreApplication::translate("MediaTracks", "commentary");
    if (!parts.isEmpty())
        text += QStringLiteral(" (%1)").arg(parts.join(QStringLiteral(", ")));
    return text;
}

/// All tracks of @p kind, joined by @p separator; empty without one.
[[nodiscard]] inline QString mediaTracksText(const std::vector<MediaTrack>& tracks, MediaTrack::Kind kind,
                                             const QString& separator)
{
    QStringList lines;
    for (const MediaTrack& track : tracks)
        if (track.kind == kind)
            lines << mediaTrackText(track);
    return lines.join(separator);
}

} // namespace eMule
