#include "pch.h"
/// @file MediaFilter.cpp
/// @brief Video quality from names, media wishes of a search — implementation.

#include "media/MediaFilter.h"

#include "media/MediaInfo.h"
#include "utils/FileTypeNames.h"

#include <QRegularExpression>

#include <algorithm>
#include <array>
#include <functional>

namespace eMule {

namespace {

constexpr std::array kHeights{4320, 2160, 1440, 1080, 720, 576, 540, 480, 360};
constexpr QLatin1StringView kHdr{"HDR"};
constexpr QLatin1StringView kDolbyVision{"DV"};

QString heightTag(int height)
{
    return QString::number(height) + u'p';
}

int heightOf(QStringView tag)
{
    return tag.endsWith(u'p') ? tag.chopped(1).toInt() : 0;
}

/// A frame's class: wide films are cut in height, 4:3 ones in width.
int heightClass(int width, int height)
{
    struct Class { int width, height; };
    // lower bounds, so 1280x716 and 1916x796 still count
    static constexpr std::array<Class, 9> kLeast{{
        {7000, 4000}, {3400, 1900}, {2300, 1300}, {1700, 950}, {1150, 680}, {1000, 560}, {900, 520}, {680, 440}, {480, 300}}};
    for (size_t i = 0; i < kLeast.size(); ++i)
        if (width >= kLeast[i].width || height >= kLeast[i].height)
            return kHeights[i];
    return 0;
}

/// Types whose names may carry a video's tags: movies, their archives, bare release names.
bool mayHoldVideo(const QString& name)
{
    switch (getED2KFileTypeID(name)) {
    case ED2KFileType::Video:
    case ED2KFileType::Archive:
    case ED2KFileType::CDImage:
        break;
    case ED2KFileType::Any:
        break;
    default:
        return false;
    }
    // beside a film, not the film
    static const QRegularExpression sidecar(QStringLiteral(R"(\.(?:srt|sub|idx|ass|ssa|sup|vtt|nfo|sfv|par2|txt|jpe?g|png)$)"),
                                            QRegularExpression::CaseInsensitiveOption);
    return !sidecar.match(name).hasMatch();
}

/// Resolutions named in @p text, highest first.
QStringList resolutionsIn(const QString& text)
{
    // "1080p", "1080i", "1080p60"; "1920x1080"
    static const QRegularExpression lines(QStringLiteral(R"((?<![a-z0-9])(4320|2160|1440|1080|720|576|540|480|360)[pi](?:\d{2,3})?(?![a-z0-9]))"),
                                          QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression frame(QStringLiteral(R"((?<![a-z0-9])(\d{3,4})\s?[x×]\s?(\d{3,4})(?![a-z0-9]))"),
                                          QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
    std::array<bool, kHeights.size()> found{};
    const auto note = [&found](int height) {
        if (const auto it = std::ranges::find(kHeights, height); it != kHeights.end())
            found[static_cast<size_t>(it - kHeights.begin())] = true;
    };
    for (auto it = lines.globalMatch(text); it.hasNext();)
        note(it.next().capturedView(1).toInt());
    if (std::ranges::none_of(found, std::identity{})) {
        if (const auto m = frame.match(text); m.hasMatch())
            note(heightClass(m.capturedView(1).toInt(), m.capturedView(2).toInt()));
    }
    QStringList out;
    for (size_t i = 0; i < kHeights.size(); ++i)
        if (found[i])
            out.append(heightTag(kHeights[i]));
    return out;
}

} // namespace

QStringList videoQualityOfName(const QString& fileName)
{
    return videoQualityOf(fileName, {});
}

QString videoResolutionOf(const QString& stated)
{
    return resolutionsIn(stated).value(0);
}

QStringList videoQualityOf(const QString& fileName, const QString& resolution)
{
    QStringList out;
    if (!resolution.isEmpty())
        out.append(resolution);
    if (!mayHoldVideo(fileName))
        return out;

    if (out.isEmpty())
        out = resolutionsIn(fileName);
    // "UHD.BluRay.1080p" is a 1080p: only without a resolution
    static const QRegularExpression ultra(QStringLiteral(R"((?<![a-z0-9])(?:4k|uhd)(?![a-z0-9]))"),
                                          QRegularExpression::CaseInsensitiveOption);
    if (out.isEmpty() && ultra.match(fileName).hasMatch())
        out.append(heightTag(2160));

    // not "HDRip", "HDTV"
    static const QRegularExpression hdr(QStringLiteral(R"((?<![a-z0-9])(?:hdr(?:10)?(?:\+|p|plus)?|hlg)(?![a-z0-9]))"),
                                        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression vision(QStringLiteral(R"((?<![a-z0-9])(?:dovi|dolby[\s._-]?vision)(?![a-z0-9]))"),
                                           QRegularExpression::CaseInsensitiveOption);
    // "DV" alone is also a camcorder format
    static const QRegularExpression shortVision(QStringLiteral(R"((?<![A-Za-z0-9])DV(?![A-Za-z0-9]))"));
    const bool isHdr = hdr.match(fileName).hasMatch();
    const bool sharp = !out.isEmpty() && heightOf(out.constFirst()) >= 1080;
    if (vision.match(fileName).hasMatch() || ((isHdr || sharp) && shortVision.match(fileName).hasMatch()))
        out.append(kDolbyVision);
    if (isHdr)
        out.append(kHdr);
    return out;
}

int videoQualityRank(const QStringList& quality)
{
    int height = 0;
    for (const QString& tag : quality)
        height = std::max(height, heightOf(tag));
    return height * 4 + (quality.contains(kDolbyVision) ? 2 : 0) + (quality.contains(kHdr) ? 1 : 0);
}

bool MediaFilter::matches(const QStringList& audio, const QStringList& subtitles, const QStringList& quality) const
{
    if (allAudioLanguages) {
        if (!std::ranges::all_of(audioLanguages, [&audio](const QString& w) { return languagesMatch(audio, {w}); }))
            return false;
    } else if (!languagesMatch(audio, audioLanguages)) {
        return false;
    }
    if (!languagesMatch(subtitles, subtitleLanguages))
        return false;

    bool wantsResolution = false, hasResolution = false, wantsRange = false, hasRange = false;
    for (const QString& w : videoQuality) {
        if (w == kHdr || w == kDolbyVision) {
            wantsRange = true;
            hasRange = hasRange || quality.contains(w);
            continue;
        }
        wantsResolution = true;
        hasResolution = hasResolution
            || (w == kQualitySD ? std::ranges::any_of(quality, [](const QString& q) { const int h = heightOf(q); return h > 0 && h <= 576; })
                                : quality.contains(w));
    }
    return (!wantsResolution || hasResolution) && (!wantsRange || hasRange);
}

void MediaFilter::normalize()
{
    audioLanguages = normalizedLanguages(audioLanguages);
    subtitleLanguages = normalizedLanguages(subtitleLanguages);
    videoQuality.removeIf([](const QString& w) {
        return w != kQualitySD && w != kHdr && w != kDolbyVision && std::ranges::find(kHeights, heightOf(w)) == kHeights.end();
    });
}

QString MediaFilter::key() const
{
    const QChar sep(u'\x1E');
    return audioLanguages.join(u',').toLower() + (allAudioLanguages && audioLanguages.size() > 1 ? QStringLiteral("&") : QString())
         + sep + subtitleLanguages.join(u',').toLower() + sep + videoQuality.join(u',');
}

} // namespace eMule
