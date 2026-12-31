#include "pch.h"
/// @file FocusMarker.cpp
/// @brief Outlines the widget that has the keyboard focus — implementation.

#include "utils/FocusMarker.h"

#include <QAbstractScrollArea>
#include <QApplication>
#include <QEvent>
#include <QPainter>
#include <QRegion>
#include <QTabBar>
#include <QTimer>
#include <QToolButton>

namespace eMule {

namespace {

constexpr int kLineWidth = 2;

/// Only the outline exists (mask): what is below scrolls and repaints as before.
class MarkerFrame : public QWidget {
public:
    explicit MarkerFrame(QWidget* target) : QWidget(target)
    {
        setObjectName(QStringLiteral("focusMarker"));
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setFocusPolicy(Qt::NoFocus);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter(this).fillRect(rect(), QApplication::palette().color(QPalette::Active, QPalette::Highlight));
    }

    void resizeEvent(QResizeEvent*) override
    {
        setMask(QRegion(rect()) - QRegion(rect().adjusted(kLineWidth, kLineWidth, -kLineWidth, -kLineWidth)));
    }
};

} // namespace

FocusMarker::FocusMarker(QObject* parent) : QObject(parent)
{
    connect(qApp, &QApplication::focusChanged, this, [this](QWidget*, QWidget* now) { onFocusChanged(now); });
}

bool FocusMarker::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_target) {
        if (event->type() == QEvent::Resize)
            place();
        else if (event->type() == QEvent::Paint && m_frame && m_frame->geometry() != markedRect(m_target))
            QTimer::singleShot(0, this, &FocusMarker::place);   // a tab bar: other tab, or scrolled
    }
    return QObject::eventFilter(watched, event);
}

// ---------------------------------------------------------------------------
// Private
// ---------------------------------------------------------------------------

void FocusMarker::onFocusChanged(QWidget* now)
{
    if (now)
        now->window()->setAttribute(Qt::WA_KeyboardFocusChange);   // the style's own focus rectangles
    if (now == m_target)
        return;
    if (m_target)
        m_target->removeEventFilter(this);
    delete m_frame;
    m_target = nullptr;
    // a combo box list and other pop-ups: the highlighted row says enough
    if (!now || now->window()->windowType() == Qt::Popup || markedRect(now).isEmpty())
        return;
    m_target = now;
    m_frame = new MarkerFrame(now);
    now->installEventFilter(this);
    place();
    m_frame->show();
}

void FocusMarker::place()
{
    if (!m_target || !m_frame)
        return;
    m_frame->setGeometry(markedRect(m_target));
    m_frame->raise();
}

QRect FocusMarker::markedRect(const QWidget* w)
{
    if (const auto* bar = qobject_cast<const QTabBar*>(w))
        return bar->tabRect(bar->currentIndex());
    if (qobject_cast<const QAbstractScrollArea*>(w) || qobject_cast<const QToolButton*>(w))
        return w->rect();
    return {};
}

} // namespace eMule
