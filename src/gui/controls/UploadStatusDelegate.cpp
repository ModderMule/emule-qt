#include "pch.h"
/// @file UploadStatusDelegate.cpp
/// @brief The Obtained Parts bar, MFC CUpDownClient::DrawUpStatusBar.

#include "controls/UploadStatusDelegate.h"
#include "controls/BarShader.h"
#include "controls/ClientListModel.h"
#include "controls/PartBarPainter.h"

#include "prefs/Preferences.h"
#include "utils/ColorUtils.h"
#include "utils/Opcodes.h"
#include "utils/StringUtils.h"

#include <QPainter>

#include <algorithm>

namespace eMule {

void paintUpStatusBar(QPainter& painter, const QRect& rect, const UpStatusBar& bar)
{
    const int64_t size = bar.fileSize;
    if (size <= 0 || rect.width() <= 0 || rect.height() <= 0)
        return;

    // MFC UploadClient.cpp:57-70; greyed for a slot past the active upload count
    const bool flat = useFlatBar();
    const QColor neither     = bar.greyed ? QColor(248, 248, 248) : QColor(224, 224, 224);
    const QColor nextSending = bar.greyed ? QColor(255, 244, 191) : QColor(255, 208, 0);
    const QColor both        = bar.greyed ? QColor(191, 191, 191)
                                          : (flat ? QColor(0, 0, 0) : QColor(104, 104, 104));
    const QColor sending     = bar.greyed ? QColor(191, 229, 191) : QColor(0, 150, 0);

    BarShader shader(static_cast<uint64_t>(size));
    const auto fill = [&](int64_t start, int64_t end, const QColor& color) {
        start = std::clamp<int64_t>(start, 0, size);
        end = std::clamp<int64_t>(end, 0, size);
        if (end > start)
            shader.fillRange(static_cast<uint64_t>(start), static_cast<uint64_t>(end), color);
    };
    const int64_t part = bar.partSize > 0 ? bar.partSize : static_cast<int64_t>(PARTSIZE);

    fill(0, size, neither);
    for (qsizetype i = 0; i < bar.parts.size(); ++i) {
        if (bar.parts[i])
            fill(i * part, (i + 1) * part, both);
    }
    for (const int next : bar.nextParts)
        fill(next * part, (next + 1) * part, nextSending);
    for (const auto& [start, end] : bar.sentRanges)
        fill(start, end + 1, sending);
    shader.draw(painter, rect, flat, barDepth3D());
}

double upStatusPercent(const UpStatusBar& bar)
{
    const int64_t size = bar.fileSize;
    if (size <= 0)
        return 0.0;
    const int64_t part = bar.partSize > 0 ? bar.partSize : static_cast<int64_t>(PARTSIZE);
    const auto hasPart = [&](qsizetype i) { return i < bar.parts.size() && bar.parts[i] != 0; };

    int64_t have = 0;
    for (int64_t i = 0; i < bar.parts.size() && i * part < size; ++i) {
        if (hasPart(i))
            have += std::min(part, size - i * part);   // the last one is shorter
    }
    // Sent ranges are merged, so never overlap; skip what lies in a part counted above
    for (const auto& [first, last] : bar.sentRanges) {
        const int64_t end = std::min(last + 1, size);
        for (int64_t pos = std::max<int64_t>(first, 0); pos < end;) {
            const int64_t i = pos / part;
            const int64_t stop = std::min(end, (i + 1) * part);
            if (!hasPart(i))
                have += stop - pos;
            pos = stop;
        }
    }
    return 100.0 * static_cast<double>(have) / static_cast<double>(size);
}

void paintSimpleUpStatusBar(QPainter& painter, const QRect& rect, const QFont& font, const UpStatusBar& bar)
{
    if (bar.fileSize <= 0 || rect.width() <= 0 || rect.height() <= 0)
        return;

    // a slot past the active count: pale, as the chunk bar
    const QColor fill = bar.greyed ? blend(simpleBarFill(false), simpleBarTrack(), 0.6) : simpleBarFill(false);
    const QColor track = simpleBarTrack();
    const double percent = upStatusPercent(bar);
    paintSimpleBar(painter, rect, percent, fill, track);
    paintSimpleBarText(painter, rect, font, QStringLiteral("%1%").arg(formatPercent(percent)), percent, fill, track);
}

UploadStatusDelegate::UploadStatusDelegate(bool onlyWithParts, QObject* parent)
    : QStyledItemDelegate(parent)
    , m_onlyWithParts(onlyWithParts)
{
}

void UploadStatusDelegate::paint(QPainter* painter, const QStyleOptionViewItem& option,
                                 const QModelIndex& index) const
{
    // Row background and selection as for any cell; the cell itself has no text
    QStyledItemDelegate::paint(painter, option, index);

    const auto bar = index.data(ClientListModel::UpStatusRole).value<UpStatusBar>();
    if (m_onlyWithParts && bar.parts.isEmpty())
        return;

    painter->save();
    const QRect rect = option.rect.adjusted(1, 1, -1, -1);
    if (thePrefs.simpleUploadBar())
        paintSimpleUpStatusBar(*painter, rect, option.font, bar);
    else
        paintUpStatusBar(*painter, rect, bar);
    painter->restore();
}

} // namespace eMule
