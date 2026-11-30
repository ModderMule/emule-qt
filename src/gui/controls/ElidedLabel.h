#pragma once

/// @file ElidedLabel.h
/// @brief A one-line label that cuts long text at its width instead of widening the window.

#include <QFontMetrics>
#include <QLabel>
#include <QPainter>
#include <QPaintEvent>

namespace eMule {

/// The whole text is the tooltip.
class ElidedLabel : public QLabel {
public:
    explicit ElidedLabel(QWidget* parent = nullptr) : QLabel(parent)
    {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    }

    void setFullText(const QString& text)
    {
        setText(text);
        setToolTip(text.toHtmlEscaped());
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        const QRect r = contentsRect();
        p.setPen(palette().color(foregroundRole()));
        p.drawText(r, int(Qt::AlignLeft | Qt::AlignVCenter) | Qt::TextSingleLine,
                   fontMetrics().elidedText(text(), Qt::ElideMiddle, r.width()));
    }
};

} // namespace eMule
