#pragma once

/// @file FocusMarker.h
/// @brief Outlines the widget that has the keyboard focus (issue #368).
///
/// Styles mark focused edit fields and buttons themselves, but not lists, text views, tab bars
/// and tool buttons. Those get a frame in the highlight colour. Styles also hide their own focus
/// rectangles until Tab was pressed once; here they show from the start.

#include <QObject>
#include <QPointer>
#include <QRect>

class QWidget;

namespace eMule {

class FocusMarker : public QObject {
public:
    /// One per application; @p parent is the QApplication.
    explicit FocusMarker(QObject* parent);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void onFocusChanged(QWidget* now);
    /// Put the frame where the target is now
    void place();
    /// Area to outline, in @p w's coordinates; empty = its style does it
    [[nodiscard]] static QRect markedRect(const QWidget* w);

    QPointer<QWidget> m_target;
    QPointer<QWidget> m_frame;   ///< child of the target, goes with it
};

} // namespace eMule
