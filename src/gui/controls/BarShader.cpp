#include "pch.h"
/// @file BarShader.cpp
/// @brief Port of MFC CBarShader.

#include "controls/BarShader.h"

#include "prefs/Preferences.h"

#include <QHash>
#include <QImage>
#include <QPainter>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <numbers>

namespace eMule {

namespace {

/// MFC Round(): one row's share of @p color
QRgb shadedRgb(QRgb color, float m)
{
    return qRgb(int(float(qRed(color)) * m + .5f), int(float(qGreen(color)) * m + .5f),
                int(float(qBlue(color)) * m + .5f));
}

std::vector<float> buildModifiers(int height, int level)
{
    // MFC: depth 2 is the deepest; m_Modifiers[count-1] is always 1
    const int count = std::max(1, (height + 1) / 2);
    if (count < 2)
        return std::vector<float>(static_cast<size_t>(count), 1.0f);

    const int depth = 7 - std::clamp(level, 1, 5);
    const double piOverDepth = std::numbers::pi / depth;
    const double base = piOverDepth * (depth / 2.0 - 1);
    const double increment = piOverDepth / (count - 1);

    std::vector<float> mods(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
        mods[static_cast<size_t>(i)] = static_cast<float>(std::sin(base + i * increment));
    return mods;
}

} // anonymous namespace

bool useFlatBar()
{
    return thePrefs.depth3D() <= 0;
}

int barDepth3D()
{
    return std::clamp(thePrefs.depth3D(), 0, 5);
}

BarShader::BarShader(uint64_t fileSize)
{
    setFileSize(fileSize);
}

void BarShader::setFileSize(uint64_t fileSize)
{
    m_fileSize = std::max<uint64_t>(fileSize, 1);
    fill(Qt::black);
}

void BarShader::fill(const QColor& color)
{
    m_spans.assign({{0, color.rgb()}, {m_fileSize, qRgb(0, 0, 0)}});
}

void BarShader::fillRange(uint64_t start, uint64_t end, const QColor& color)
{
    end = std::min(end, m_fileSize);
    if (start >= end)
        return;

    const auto first = std::ranges::lower_bound(m_spans, start, {}, &Span::start);
    const auto last = std::ranges::upper_bound(first, m_spans.end(), end, {}, &Span::start);
    // colour of the byte at 'end' carries on after the new span
    const Span added[2] = {{start, color.rgb()}, {end, std::prev(last)->color}};

    const auto replaced = std::min<std::ptrdiff_t>(last - first, 2);
    const auto rest = std::copy_n(added, replaced, first);
    if (replaced < 2)
        m_spans.insert(rest, added + replaced, added + 2);
    else
        m_spans.erase(rest, last);
}

const std::vector<float>& BarShader::shadeModifiers(int height, int level)
{
    // was: built for each colour run of each bar. A few row heights and one level in use.
    static QHash<std::pair<int, int>, std::vector<float>> cache;
    const std::pair key(height, std::clamp(level, 1, 5));
    if (const auto it = cache.constFind(key); it != cache.constEnd())
        return *it;
    if (cache.size() >= 64)
        cache.clear();
    return *cache.insert(key, buildModifiers(height, level));
}

void BarShader::fillBarRect(QPainter& painter, const QRect& rect, const QColor& color,
                            bool flat, int level)
{
    if (rect.isEmpty())
        return;
    if (flat || color.rgb() == qRgb(0, 0, 0)) {
        painter.fillRect(rect, color);
        return;
    }

    // Rows darken symmetrically towards the top and bottom edge
    const std::vector<float>& mods = shadeModifiers(rect.height(), level);
    const int top = rect.top();
    const int bottom = rect.top() + rect.height();
    for (size_t i = 0; i < mods.size(); ++i) {
        const float m = mods[i];
        const QColor shaded(shadedRgb(color.rgb(), m));
        const int row = static_cast<int>(i);
        painter.fillRect(rect.left(), top + row, rect.width(), 1, shaded);
        if (bottom - row - 1 != top + row)
            painter.fillRect(rect.left(), bottom - row - 1, rect.width(), 1, shaded);
    }
}

void BarShader::draw(QPainter& painter, const QRect& rect) const
{
    draw(painter, rect, useFlatBar(), barDepth3D());
}

void BarShader::draw(QPainter& painter, const QRect& rect, bool flat, int level) const
{
    const int width = rect.width();
    if (width <= 0 || rect.height() <= 0)
        return;

    if (m_spans.size() < 2)
        return;

    // Per pixel column: the covering colour, or the weighted average of every span
    // inside it (MFC Draw()'s sub-pixel branch). Equal neighbours merge into one run.
    const size_t count = m_spans.size() - 1;
    const auto spanStart = [this](size_t i) { return double(m_spans[i].start); };
    const auto spanEnd = [this](size_t i) { return double(m_spans[i + 1].start); };
    const double bytesPerPixel = double(m_fileSize) / width;
    std::vector<std::pair<int, QRgb>> runs;   // end column, colour
    size_t first = 0;

    for (int px = 0; px < width; ++px) {
        const double b0 = px * bytesPerPixel;
        const double b1 = (px + 1) * bytesPerPixel;
        while (first + 1 < count && spanEnd(first) <= b0)
            ++first;

        QRgb rgb;
        if (spanEnd(first) >= b1 || first + 1 == count) {
            rgb = m_spans[first].color;
        } else {
            double r = 0, g = 0, b = 0;
            for (size_t k = first; k < count && spanStart(k) < b1; ++k) {
                const double w = (std::min(spanEnd(k), b1) - std::max(spanStart(k), b0))
                                 / bytesPerPixel;
                r += qRed(m_spans[k].color) * w;
                g += qGreen(m_spans[k].color) * w;
                b += qBlue(m_spans[k].color) * w;
            }
            rgb = qRgb(std::clamp(int(r + .5), 0, 255), std::clamp(int(g + .5), 0, 255),
                       std::clamp(int(b + .5), 0, 255));
        }

        if (!runs.empty() && runs.back().second == rgb)
            runs.back().first = px + 1;
        else
            runs.emplace_back(px + 1, rgb);
    }

    // A few runs: plain rects. A fragmented bar: one image, not runs × rows fillRect()s.
    constexpr size_t kMaxRects = 4;
    if (runs.size() <= kMaxRects) {
        int left = 0;
        for (const auto& [right, rgb] : runs) {
            fillBarRect(painter, QRect(rect.left() + left, rect.top(), right - left, rect.height()),
                        QColor(rgb), flat, level);
            left = right;
        }
        return;
    }

    const int height = rect.height();
    QImage image(width, height, QImage::Format_RGB32);
    const std::vector<float>* mods = flat ? nullptr : &shadeModifiers(height, level);
    const int rows = flat ? 1 : static_cast<int>(mods->size());
    for (int row = 0; row < rows; ++row) {
        auto* line = reinterpret_cast<QRgb*>(image.scanLine(row));
        int left = 0;
        for (const auto& [right, rgb] : runs) {
            // Black is 0 at any brightness, so it needs no case of its own
            std::fill(line + left, line + right, flat ? rgb : shadedRgb(rgb, (*mods)[size_t(row)]));
            left = right;
        }
    }
    const auto rowBytes = static_cast<size_t>(width) * sizeof(QRgb);
    for (int row = rows; row < height; ++row)
        std::memcpy(image.scanLine(row), image.constScanLine(flat ? 0 : height - 1 - row), rowBytes);
    painter.drawImage(rect, image);
}

} // namespace eMule
