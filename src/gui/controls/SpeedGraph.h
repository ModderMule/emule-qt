#pragma once

/// @file SpeedGraph.h
/// @brief Compact dual-pane speed graph for the toolbar — upload top, download bottom.

#include <QPixmap>
#include <QRgb>
#include <QTimer>
#include <QWidget>

#include <deque>
#include <utility>

namespace eMule {

/// Compact speed graph widget displayed in the main toolbar.
/// Two halves: upload (red, top) and download (green, bottom),
/// each with independent auto-scaling, arrow indicators, and a scrolling grid.
class SpeedGraph : public QWidget {
    Q_OBJECT

public:
    explicit SpeedGraph(QWidget* parent = nullptr);

    /// Append one sample. The samples come from the daemon's StatsHistory, not from
    /// this process — see MainWindow's GetSpeedHistory poll.
    void appendSample(double downKBs, double upKBs);

    /// Drop every sample. Used when the daemon reports a different history epoch,
    /// i.e. what we hold is no longer a prefix of what it has.
    void clear();

    /// Set the visible time range; resizes the internal ring buffer.
    void setTimeRangeMinutes(int minutes);

    [[nodiscard]] QSize sizeHint() const override { return {250, 50}; }
    [[nodiscard]] QSize minimumSizeHint() const override { return {180, 40}; }

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    /// Round a value up to a "nice" Y-axis maximum.
    static double niceYMax(double raw);

    /// Draw grid lines over a rectangular area.
    void drawGrid(QPainter& p, const QRect& area, const QColor& color);

    /// Arrow and rate of one half (upload or download).
    void drawLabel(QPainter& p, const QRect& area, const QColor& color, const QColor& textColor,
                   bool isUpload, const QString& rateText);
    /// The filled curve of one half.
    void drawCurve(QPainter& p, const QRect& area, const std::deque<double>& samples,
                   double yMax, const QColor& color);
    /// New samples: the curves are drawn again.
    void dataChanged();

    std::deque<double> m_downData;
    std::deque<double> m_upData;
    int m_maxPoints = 900; // 15 min * 60s

    double m_minUpScale = 100.0;   // minimum Y scale for upload (KB/s)
    double m_minDownScale = 300.0; // minimum Y scale for download (KB/s)

    /// Both curves as drawn last. The grid scrolls 5 times a second, the curves (two
    /// antialiased polygons of 900 points) change once.
    QPixmap m_curves;
    std::pair<QRgb, QRgb> m_curveColors;   ///< upload, download in m_curves

    // Scrolling grid
    QTimer m_gridTimer;
    int m_gridXOffset = 0;
};

} // namespace eMule
