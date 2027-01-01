#pragma once

/// @file MediaFilter.h
/// @brief Video quality read from release names, and the media wishes of a search (#360).

#include <QString>
#include <QStringList>

namespace eMule {

/// What a release name says: resolutions ("2160p", highest first), then "DV", "HDR".
/// Empty: nothing said, or the name is of no video (picture, document, subtitles, ...).
[[nodiscard]] QStringList videoQualityOfName(const QString& fileName);

/// Resolution of a `resolution` attribute: "1920x800 2.40:1", "1080p" -> "1080p"; empty: none.
[[nodiscard]] QString videoResolutionOf(const QString& stated);

/// videoQualityOfName, with @p resolution (videoResolutionOf) in place of the name's if stated.
[[nodiscard]] QStringList videoQualityOf(const QString& fileName, const QString& resolution);

/// Sort key: by resolution, then Dolby Vision, then HDR; 0 = unknown.
[[nodiscard]] int videoQualityRank(const QStringList& quality);

/// Filter value for everything up to 576p.
inline constexpr QLatin1StringView kQualitySD{"SD"};

/// What a search asks of a file's tracks. A file that doesn't state it is left out.
struct MediaFilter {
    QStringList audioLanguages;      ///< short tags (languagesMatch); empty = any
    bool allAudioLanguages = false;  ///< every one of audioLanguages, not just one
    QStringList subtitleLanguages;   ///< any of them; stated by ed3k publishers and indexers
    /// Any of the resolutions ("2160p", kQualitySD) and any of "HDR", "DV"; empty = any
    QStringList videoQuality;

    [[nodiscard]] bool isEmpty() const
    {
        return audioLanguages.isEmpty() && subtitleLanguages.isEmpty() && videoQuality.isEmpty();
    }
    [[nodiscard]] bool matches(const QStringList& audio, const QStringList& subtitles, const QStringList& quality) const;
    /// Languages as short tags, only known quality values.
    void normalize();
    /// The same wishes give the same key.
    [[nodiscard]] QString key() const;
};

} // namespace eMule
