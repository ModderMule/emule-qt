#pragma once

/// @file PartBarPainter.h
/// @brief The part-bar drawing every progress delegate shares.
///
/// eD2K's download and shared lists and the Usenet queue all draw the same MFC
/// bar: slices coloured by a status byte, a thin percent strip on top, and
/// optionally the percentage as text (Display > showDwlPercentage). All of it
/// goes through BarShader, so the Display page's flat/round slider applies.

#include "app/SkinColors.h"
#include "controls/BarShader.h"
#include "prefs/Preferences.h"
#include "utils/ColorUtils.h"
#include "utils/Opcodes.h"
#include "utils/StringUtils.h"

#include <QByteArray>
#include <QColor>
#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QRect>
#include <QString>

#include <algorithm>

namespace eMule {

/// Height of MFC's completion strip along the top of a file bar (PROGRESS_HEIGHT).
inline constexpr int kProgressStripHeight = 3;

/// Display > download progress bar (Preferences::downloadBarMode()).
enum class DownloadBarMode : int {
    Chunks = 0,     ///< MFC DrawStatusBar
    PartDetail = 1, ///< + MorphXT unfinished part data and boundary dots
    Simple = 2,     ///< linear bar only, no chunks
};

[[nodiscard]] inline DownloadBarMode downloadBarMode()
{
    return static_cast<DownloadBarMode>(thePrefs.downloadBarMode());
}

[[nodiscard]] inline bool useSimpleDownloadBar()
{
    return downloadBarMode() == DownloadBarMode::Simple;
}

/// Fill of the simple bar: skin [Colors] SimpleBar / SimpleBarPaused, else green.
/// Paused without its own key: the skin's SimpleBar at half saturation.
[[nodiscard]] inline QColor simpleBarFill(bool paused)
{
    const SkinColors& skin = SkinColors::instance();
    const auto own = skin.color(QStringLiteral("SimpleBar"));
    if (paused) {
        if (const auto c = skin.color(QStringLiteral("SimpleBarPaused")))
            return *c;
        if (own)
            return QColor::fromHsv(own->hsvHue(), own->hsvSaturation() / 2, own->value());
    } else if (own) {
        return *own;
    }
    const bool flat = useFlatBar();
    return paused ? (flat ? QColor(64, 120, 64) : QColor(116, 176, 116))
                  : (flat ? QColor(0, 150, 0) : QColor(0, 224, 0));
}

/// Empty part of the simple bar: skin [Colors] SimpleBarBk, else light grey.
[[nodiscard]] inline QColor simpleBarTrack()
{
    return SkinColors::instance().color(QStringLiteral("SimpleBarBk")).value_or(QColor(224, 224, 224));
}

/// Simple bar's filled pixels of @p width.
[[nodiscard]] inline int simpleBarFilled(int width, double percent)
{
    return std::clamp(int(width * percent / 100.0 + 0.5), 0, std::max(width, 0));
}

inline void paintSimpleBar(QPainter& painter, const QRect& rect, double percent, const QColor& fill,
                           const QColor& track)
{
    const bool flat = useFlatBar();
    const int filled = simpleBarFilled(rect.width(), percent);
    BarShader::fillBarRect(painter, rect, track, flat, barDepth3D());
    if (filled > 0)
        BarShader::fillBarRect(painter, QRect(rect.left(), rect.top(), filled, rect.height()),
                               fill, flat, barDepth3D());
}

/// Simple mode: MFC's completion line at full bar height. Flat draws the grey
/// track behind it, round shades the empty part like the bar background.
inline void paintSimpleBar(QPainter& painter, const QRect& rect, double percent, bool paused)
{
    paintSimpleBar(painter, rect, percent, simpleBarFill(paused), simpleBarTrack());
}

/// A storage move: yellow up to @p percent on grey, all yellow when @p percent < 0 (unknown).
inline void paintMoveBar(QPainter& painter, const QRect& rect, double percent)
{
    const bool flat = useFlatBar();
    const QColor moved = flat ? QColor(220, 170, 0) : QColor(255, 210, 0);
    if (percent < 0) {
        BarShader::fillBarRect(painter, rect, moved, flat, barDepth3D());
        return;
    }
    const int filled = std::clamp(int(rect.width() * percent / 100.0 + 0.5), 0, rect.width());
    BarShader::fillBarRect(painter, rect, QColor(224, 224, 224), flat, barDepth3D());
    if (filled > 0)
        BarShader::fillBarRect(painter, QRect(rect.left(), rect.top(), filled, rect.height()), moved,
                               flat, barDepth3D());
}

/// Fill @p rect with one slice per byte of @p parts, each coloured by
/// @p colorOf(byte), or colorOf(byte, index). With @p fileSize a slice is one @p partSize of the file (the
/// last one shorter), as MFC draws; without, the slices are equal.
template <class ColorOf>
void paintPartBar(QPainter& painter, const QRect& rect, const QByteArray& parts, ColorOf colorOf,
                  uint64_t fileSize = 0, uint64_t partSize = PARTSIZE)
{
    const qsizetype count = parts.size();
    if (count <= 0 || rect.width() <= 0 || rect.height() <= 0)
        return;

    const bool bySize = fileSize > 0;
    BarShader shader(bySize ? fileSize : uint64_t(count));
    for (qsizetype i = 0; i < count; ++i) {
        // was: uint64_t(i) * PARTSIZE, start + PARTSIZE
        const uint64_t start = bySize ? uint64_t(i) * partSize : uint64_t(i);
        const uint64_t end = bySize ? start + partSize : start + 1;
        if constexpr (std::is_invocable_v<ColorOf&, quint8, qsizetype>)
            shader.fillRange(start, end, colorOf(quint8(parts.at(i)), i));
        else
            shader.fillRange(start, end, colorOf(quint8(parts.at(i))));
    }
    shader.draw(painter, rect);
}

/// Colour of one part in a source's bar (MFC DownloadClient.cpp:51-122).
/// 0 peer lacks it, 1 both have it, 2 peer has it and we need it, 3 pending, 4 receiving.
[[nodiscard]] inline QColor sourcePartColor(uint8_t status, bool flat)
{
    switch (status) {
    case 1:  return flat ? QColor(0, 0, 0) : QColor(104, 104, 104);
    case 2:  return {0, 100, 255};
    case 3:  return {255, 208, 0};
    case 4:  return {0, 150, 0};
    default: return flat ? QColor(224, 224, 224) : QColor(240, 240, 240);
    }
}

/// MFC's 3 px completion strip along the top of a file bar. Flat: green on a
/// light grey track. Round: shaded green only, no track (PartFile.cpp DrawStatusBar).
/// Skipped when the bar is too short to hold it. @p track: a grey track in round mode too,
/// for a strip over an all-green bar (final hash/copy), where green alone would not show.
inline void paintProgressStrip(QPainter& painter, const QRect& rect, double percent, bool track = false)
{
    if (rect.height() <= kProgressStripHeight)
        return;

    const bool flat = useFlatBar();
    const int filled = std::clamp(int(rect.width() * percent / 100.0 + 0.5), 0, rect.width());
    const QRect strip(rect.left(), rect.top(), rect.width(), kProgressStripHeight);
    if (flat) {
        painter.fillRect(strip, QColor(224, 224, 224));
        painter.fillRect(QRect(strip.left(), strip.top(), filled, strip.height()),
                         QColor(0, 150, 0));
    } else {
        if (track)
            BarShader::fillBarRect(painter, strip, QColor(224, 224, 224), false, barDepth3D());
        BarShader::fillBarRect(painter, QRect(strip.left(), strip.top(), filled, strip.height()),
                               QColor(0, 224, 0), false, barDepth3D());
    }
}

/// MorphXT chunkDots: a 1 px mark on the strip at every part boundary.
inline void paintChunkDots(QPainter& painter, const QRect& rect, uint64_t fileSize, uint64_t partSize = PARTSIZE)
{
    // was: fileSize <= PARTSIZE
    if (rect.height() <= kProgressStripHeight || partSize == 0 || fileSize <= partSize)
        return;

    const bool flat = useFlatBar();
    const QColor dot = flat ? QColor(128, 128, 128) : QColor(255, 255, 255);
    const double w = rect.width();
    int lastX = rect.left() - 1;
    for (uint64_t i = partSize; i < fileSize; i += partSize) {
        const int x = rect.left() + int(double(i) * w / double(fileSize));
        if (x == lastX)
            continue;   // a big file has many parts per pixel
        lastX = x;
        BarShader::fillBarRect(painter, QRect(x, rect.top(), 1, kProgressStripHeight), dot, flat,
                               barDepth3D());
    }
}

/// MFC's "show percentage" overlay: the cell text in white, centred on the bar.
inline void paintPercentText(QPainter& painter, const QRect& rect, const QFont& font,
                             const QString& text, const QColor& color = Qt::white)
{
    if (text.isEmpty() || rect.width() <= 0)
        return;

    painter.setFont(font);
    painter.setPen(color);
    const QString shown = painter.fontMetrics().elidedText(text, Qt::ElideRight, rect.width());
    painter.drawText(rect, Qt::AlignCenter | Qt::TextSingleLine, shown);
}

/// Percentage on a simple bar: skin [Colors] SimpleBarText, else white on the fill and
/// dark on the light track, split where the fill ends.
inline void paintSimpleBarText(QPainter& painter, const QRect& rect, const QFont& font, const QString& text,
                               double percent, const QColor& fill, const QColor& track)
{
    const SkinColors& skin = SkinColors::instance();
    if (const auto own = skin.color(QStringLiteral("SimpleBarText"))) {
        paintPercentText(painter, rect, font, text, *own);
        return;
    }
    // built-in greens keep MFC's white, a skin's fill may be too light for it
    const bool skinned = skin.color(QStringLiteral("SimpleBar")) || skin.color(QStringLiteral("SimpleBarPaused"));
    const QColor onFill = skinned ? readableTextOn(fill, Qt::white) : QColor(Qt::white);
    const int filled = simpleBarFilled(rect.width(), percent);

    painter.save();
    painter.setClipRect(QRect(rect.left(), rect.top(), filled, rect.height()), Qt::IntersectClip);
    paintPercentText(painter, rect, font, text, onFill);
    painter.restore();
    painter.save();
    painter.setClipRect(rect.adjusted(filled, 0, 0, 0), Qt::IntersectClip);
    paintPercentText(painter, rect, font, text, readableTextOn(track, Qt::black));
    painter.restore();
}

inline void paintSimpleBarText(QPainter& painter, const QRect& rect, const QFont& font, const QString& text,
                               double percent, bool paused)
{
    paintSimpleBarText(painter, rect, font, text, percent, simpleBarFill(paused), simpleBarTrack());
}

/// A moving file's cell: the yellow bar and its share in black, shown whatever the percentage pref
inline void paintMoveCell(QPainter& painter, const QRect& rect, const QFont& font, double percent)
{
    paintMoveBar(painter, rect, percent);
    paintPercentText(painter, rect, font, percent >= 0 ? QStringLiteral("%1%").arg(formatPercent(percent)) : QString(),
                     Qt::black);
}

} // namespace eMule
