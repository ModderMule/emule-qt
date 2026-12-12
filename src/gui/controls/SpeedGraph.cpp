#include "pch.h"
/// @file SpeedGraph.cpp
/// @brief Compact dual-pane speed graph — implementation.

#include "controls/SpeedGraph.h"
#include "app/SkinColors.h"
#include "app/UiState.h"
#include "utils/Appearance.h"

#include <QFontMetrics>
#include <QPainter>
#include <QPaintEvent>

#include <algorithm>
#include <cmath>

namespace eMule {

static constexpr int kGridSpacing = 10; // pixels between grid lines

namespace {

// Colours of one background choice
struct GraphPalette {
    QColor background;
    QColor border;
    QColor grid;
    QColor text;
    QColor upload;
    QColor download;
};

const GraphPalette& basePalette()
{
    static const GraphPalette dark{QColor(0, 0, 64), QColor(80, 80, 128), QColor(75, 75, 75),
                                   QColor(160, 160, 200), QColor(210, 0, 0), QColor(0, 210, 0)};
    static const GraphPalette light{QColor(250, 250, 255), QColor(160, 160, 190),
                                    QColor(220, 220, 228), QColor(60, 60, 100),
                                    QColor(200, 0, 0), QColor(0, 150, 0)};
    switch (theUiState.speedGraphBackground()) {
    case 1:  return light;
    case 2:  return isDarkScheme() ? dark : light;
    default: return dark;
    }
}

// Background choice with skin [Colors] SpeedGraph* keys on top (eMule Qt only)
GraphPalette graphPalette()
{
    GraphPalette pal = basePalette();
    const SkinColors& skin = SkinColors::instance();
    const auto take = [&](QColor& target, const char* key) {
        if (auto c = skin.color(QLatin1StringView(key)))
            target = *c;
    };
    take(pal.background, "SpeedGraphBk");
    take(pal.border, "SpeedGraphBorder");
    take(pal.grid, "SpeedGraphGrid");
    take(pal.text, "SpeedGraphFg");
    take(pal.upload, "SpeedGraphUp");
    take(pal.download, "SpeedGraphDown");
    return pal;
}

} // namespace

SpeedGraph::SpeedGraph(QWidget* parent)
    : QWidget(parent)
{
    setFixedHeight(50);
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);

    // Scrolling grid timer — 200ms matches original eMule
    m_gridTimer.setInterval(200);
    connect(&m_gridTimer, &QTimer::timeout, this, [this] {
        if (!isVisible() || window()->isMinimized())
            return;
        m_gridXOffset = (m_gridXOffset + 1) % kGridSpacing;
        update();
    });
    m_gridTimer.start();

    connect(&SkinColors::instance(), &SkinColors::changed, this, qOverload<>(&QWidget::update));
}

void SpeedGraph::appendSample(double downKBs, double upKBs)
{
    m_downData.push_back(downKBs);
    if (static_cast<int>(m_downData.size()) > m_maxPoints)
        m_downData.pop_front();

    m_upData.push_back(upKBs);
    if (static_cast<int>(m_upData.size()) > m_maxPoints)
        m_upData.pop_front();

    dataChanged();
}

void SpeedGraph::clear()
{
    m_downData.clear();
    m_upData.clear();
    dataChanged();
}

void SpeedGraph::setTimeRangeMinutes(int minutes)
{
    m_maxPoints = std::max(1, minutes) * 60;

    while (static_cast<int>(m_downData.size()) > m_maxPoints)
        m_downData.pop_front();
    while (static_cast<int>(m_upData.size()) > m_maxPoints)
        m_upData.pop_front();

    dataChanged();
}

double SpeedGraph::niceYMax(double raw)
{
    if (raw <= 0.0)
        return 10.0;

    const double magnitude = std::pow(10.0, std::floor(std::log10(raw)));
    const double normalized = raw / magnitude;

    double nice;
    if (normalized <= 1.0)
        nice = 1.0;
    else if (normalized <= 2.0)
        nice = 2.0;
    else if (normalized <= 5.0)
        nice = 5.0;
    else
        nice = 10.0;

    return nice * magnitude;
}

void SpeedGraph::drawGrid(QPainter& p, const QRect& area, const QColor& color)
{
    p.setPen(QPen(color, 1, Qt::SolidLine));

    // Vertical lines — scroll left via m_gridXOffset
    for (int x = area.left() + (kGridSpacing - m_gridXOffset) % kGridSpacing;
         x <= area.right(); x += kGridSpacing)
        p.drawLine(x, area.top(), x, area.bottom());

    // Horizontal lines — static
    for (int y = area.top() + kGridSpacing; y <= area.bottom(); y += kGridSpacing)
        p.drawLine(area.left(), y, area.right(), y);
}

void SpeedGraph::dataChanged()
{
    m_curves = {};
    update();
}

void SpeedGraph::drawLabel(QPainter& p, const QRect& area, const QColor& color, const QColor& textColor,
                           bool isUpload, const QString& rateText)
{
    if (area.width() < 4 || area.height() < 4)
        return;

    // Arrow + rate label at top-left
    QFont labelFont;
    labelFont.setPointSize(scaledPointSize(7));
    p.setFont(labelFont);
    const QFontMetrics fm(labelFont);

    const int arrowSize = 6;
    const int labelX = area.left() + 2;
    const int labelY = area.top() + 2;

    // Draw filled triangle arrow
    p.setPen(Qt::NoPen);
    p.setBrush(color);
    if (isUpload) {
        // ▲ pointing up
        const QPointF tri[3] = {
            QPointF(labelX + arrowSize / 2.0, labelY),
            QPointF(labelX, labelY + arrowSize),
            QPointF(labelX + arrowSize, labelY + arrowSize),
        };
        p.drawPolygon(tri, 3);
    } else {
        // ▼ pointing down
        const QPointF tri[3] = {
            QPointF(labelX, labelY),
            QPointF(labelX + arrowSize, labelY),
            QPointF(labelX + arrowSize / 2.0, labelY + arrowSize),
        };
        p.drawPolygon(tri, 3);
    }

    // Rate text after arrow
    p.setPen(textColor);
    p.drawText(labelX + arrowSize + 3, labelY, area.width(), fm.height(),
               Qt::AlignLeft | Qt::AlignTop, rateText);
}

void SpeedGraph::drawCurve(QPainter& p, const QRect& area, const std::deque<double>& samples,
                           double yMax, const QColor& color)
{
    const int n = static_cast<int>(samples.size());
    if (area.width() < 4 || area.height() < 4 || n < 2 || yMax <= 0.0)
        return;

    const double xStep = static_cast<double>(area.width()) / (n - 1);

    // Build filled polygon — data grows upward from bottom of this half
    QVector<QPointF> points;
    points.reserve(n + 2);
    for (int i = 0; i < n; ++i) {
        const double x = area.left() + i * xStep;
        const double yFrac = std::clamp(samples[static_cast<size_t>(i)] / yMax, 0.0, 1.0);
        const double y = area.bottom() - yFrac * area.height();
        points.append(QPointF(x, y));
    }
    // Close along bottom edge
    points.append(QPointF(points.last().x(), area.bottom()));
    points.append(QPointF(points.first().x(), area.bottom()));

    // Filled area
    QColor fillColor = color;
    fillColor.setAlpha(100);
    p.setPen(Qt::NoPen);
    p.setBrush(fillColor);
    p.drawPolygon(QPolygonF(points));

    // Line on top of fill
    QVector<QPointF> line(points.begin(), points.begin() + n);
    p.setPen(QPen(color, 1.0));
    p.setBrush(Qt::NoBrush);
    p.drawPolyline(QPolygonF(line));
}

void SpeedGraph::paintEvent(QPaintEvent* /*event*/)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRect r = rect();
    const GraphPalette pal = graphPalette();

    // Dark navy by default (eMule), light or theme-following on request
    p.fillRect(r, pal.background);

    // Thin border
    p.setPen(QPen(pal.border, 1));
    p.drawRect(r.adjusted(0, 0, -1, -1));

    // Split into top (upload) and bottom (download) halves
    const int midY = r.top() + r.height() / 2;
    const QRect upArea(r.left() + 1, r.top() + 1, r.width() - 2, midY - r.top() - 1);
    const QRect downArea(r.left() + 1, midY + 1, r.width() - 2, r.bottom() - midY - 1);

    // Scrolling grid overlay on both halves
    drawGrid(p, upArea, pal.grid);
    drawGrid(p, downArea, pal.grid);

    // Divider line
    p.setPen(QPen(pal.border, 1));
    p.drawLine(r.left(), midY, r.right(), midY);

    // Format current rate label with unit
    auto fmtRate = [](double val) -> QString {
        if (val >= 1000.0)
            return QStringLiteral("%1 KB/s").arg(val, 0, 'f', 0);
        return QStringLiteral("%1 KB/s").arg(val, 0, 'f', 1);
    };

    const double curUp = m_upData.empty() ? 0.0 : m_upData.back();
    const double curDown = m_downData.empty() ? 0.0 : m_downData.back();

    // Upload half on top (red, ▲), download half below (green, ▼)
    drawLabel(p, upArea, pal.upload, pal.text, true, fmtRate(curUp));
    drawLabel(p, downArea, pal.download, pal.text, false, fmtRate(curDown));

    const qreal dpr = devicePixelRatioF();
    const std::pair colors{pal.upload.rgba(), pal.download.rgba()};
    if (m_curves.isNull() || m_curves.size() != (QSizeF(size()) * dpr).toSize()
        || m_curves.devicePixelRatio() != dpr || m_curveColors != colors) {
        m_curveColors = colors;
        m_curves = QPixmap((QSizeF(size()) * dpr).toSize());
        m_curves.setDevicePixelRatio(dpr);
        m_curves.fill(Qt::transparent);
        QPainter cp(&m_curves);
        cp.setRenderHint(QPainter::Antialiasing, true);

        // Compute Y scales with minimum floor
        double upMax = 0.0;
        for (double v : m_upData)
            upMax = std::max(upMax, v);
        const double upScale = std::max(m_minUpScale, niceYMax(upMax));

        double downMax = 0.0;
        for (double v : m_downData)
            downMax = std::max(downMax, v);
        const double downScale = std::max(m_minDownScale, niceYMax(downMax));

        drawCurve(cp, upArea, m_upData, upScale, pal.upload);
        drawCurve(cp, downArea, m_downData, downScale, pal.download);
    }
    p.drawPixmap(0, 0, m_curves);
}

} // namespace eMule
