#include "pch.h"
/// @file TreeLoadSpinner.cpp
/// @brief Spinner after a loading tree row — implementation.

#include "controls/TreeLoadSpinner.h"

#include "utils/DiskWaitWatch.h"

#include <QEvent>
#include <QPainter>
#include <QScrollBar>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QTreeView>
#include <QTreeWidget>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace eMule {

namespace {
constexpr int kSpokes = 12;
constexpr int kStepMs = 80;
} // namespace

TreeLoadSpinner::TreeLoadSpinner(QTreeView* view)
    : QWidget(view)   // not the viewport: its scroll() would move us along
    , m_view(view)
{
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setFocusPolicy(Qt::NoFocus);
    hide();
    m_timer.setInterval(kStepMs);
    connect(&m_timer, &QTimer::timeout, this, &TreeLoadSpinner::tick);
    view->viewport()->installEventFilter(this);
    connect(view->verticalScrollBar(), &QScrollBar::valueChanged, this, qOverload<>(&QWidget::update));
    connect(view->horizontalScrollBar(), &QScrollBar::valueChanged, this, qOverload<>(&QWidget::update));
    followViewport();
}

void TreeLoadSpinner::setLoading(const QModelIndex& index, bool loading)
{
    if (!index.isValid())
        return;   // the drive list: the window's own hint covers it
    auto it = std::ranges::find_if(m_loads, [&index](const Load& l) { return l.index == index; });
    if (loading) {
        if (it == m_loads.end()) {
            Load l;
            l.index = index;
            l.since.start();
            m_loads.push_back(std::move(l));
            it = m_loads.end() - 1;
        }
        ++it->pending;
        if (!m_timer.isActive())
            m_timer.start();
        return;
    }
    if (it == m_loads.end())
        return;
    if (--it->pending <= 0)
        m_loads.erase(it);
    tick();
}

QModelIndex TreeLoadSpinner::indexOf(const QTreeWidget* tree, const QTreeWidgetItem* item)
{
    if (!tree || !item)
        return {};
    if (const QTreeWidgetItem* parent = item->parent())
        return tree->model()->index(parent->indexOfChild(const_cast<QTreeWidgetItem*>(item)), 0,
                                    indexOf(tree, parent));
    return tree->model()->index(tree->indexOfTopLevelItem(const_cast<QTreeWidgetItem*>(item)), 0);
}

void TreeLoadSpinner::paintEvent(QPaintEvent*)
{
    if (!m_view)
        return;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    QColor ink = palette().color(QPalette::Text);
    for (const Load& l : m_loads) {
        if (!l.index.isValid() || l.since.elapsed() < DiskWaitWatch::kDelayMs)
            continue;
        const QRect r = spinnerRect(l.index);
        if (r.isEmpty())
            continue;
        const QPointF c = QRectF(r).center();
        const qreal outer = r.width() / 2.0;
        const qreal inner = outer * 0.45;
        QPen pen;
        pen.setWidthF(std::max(1.5, r.width() / 9.0));
        pen.setCapStyle(Qt::RoundCap);
        for (int i = 0; i < kSpokes; ++i) {
            // the head spoke darkest, the tail fading out
            const int age = (m_step - i + kSpokes) % kSpokes;
            ink.setAlphaF(1.0 - age / qreal(kSpokes) * 0.85);
            pen.setColor(ink);
            p.setPen(pen);
            const qreal a = i * 2 * std::numbers::pi / kSpokes;
            const QPointF dir(std::cos(a), std::sin(a));
            p.drawLine(c + dir * inner, c + dir * outer);
        }
    }
}

bool TreeLoadSpinner::eventFilter(QObject* watched, QEvent* event)
{
    if (m_view && watched == m_view->viewport() && (event->type() == QEvent::Resize || event->type() == QEvent::Move))
        followViewport();
    return QWidget::eventFilter(watched, event);
}

// ---------------------------------------------------------------------------

QRect TreeLoadSpinner::spinnerRect(const QModelIndex& index) const
{
    const QRect cell = m_view->visualRect(index);
    if (cell.isEmpty())
        return {};   // collapsed away or scrolled off
    // the text's end, as the style lays the cell out (check box, icon, text)
    QStyleOptionViewItem opt;
    opt.initFrom(m_view);
    opt.rect = cell;
    opt.index = index;
    opt.text = index.data(Qt::DisplayRole).toString();
    opt.features = QStyleOptionViewItem::HasDisplay;
    if (!index.data(Qt::DecorationRole).isNull()) {
        opt.features |= QStyleOptionViewItem::HasDecoration;
        const int icon = m_view->style()->pixelMetric(QStyle::PM_SmallIconSize, nullptr, m_view);
        opt.decorationSize = m_view->iconSize().isValid() ? m_view->iconSize() : QSize(icon, icon);
    }
    if (index.flags() & Qt::ItemIsUserCheckable)
        opt.features |= QStyleOptionViewItem::HasCheckIndicator;
    if (const QVariant f = index.data(Qt::FontRole); f.canConvert<QFont>())
        opt.font = f.value<QFont>();
    opt.fontMetrics = QFontMetrics(opt.font);
    const QRect text = m_view->style()->subElementRect(QStyle::SE_ItemViewItemText, &opt, m_view);
    const int side = std::min(cell.height() - 4, opt.fontMetrics.height());
    // the delegate indents the text by the focus margin; a half line clear of it
    const int margin = m_view->style()->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, m_view) + 1;
    const int gap = margin + side / 2;
    const int x = std::min(text.left() + margin + opt.fontMetrics.horizontalAdvance(opt.text) + gap,
                           text.right() + gap);
    return {x, cell.top() + (cell.height() - side) / 2, side, side};
}

void TreeLoadSpinner::tick()
{
    std::erase_if(m_loads, [](const Load& l) { return !l.index.isValid(); });   // row gone
    if (m_loads.empty()) {
        m_timer.stop();
        hide();
        return;
    }
    m_step = (m_step + 1) % kSpokes;
    const bool due = std::ranges::any_of(m_loads, [](const Load& l) {
        return l.since.elapsed() >= DiskWaitWatch::kDelayMs;
    });
    if (due && !isVisible()) {
        followViewport();
        show();
        raise();
    }
    update();
}

void TreeLoadSpinner::followViewport()
{
    if (m_view)
        setGeometry(m_view->viewport()->geometry());
}

} // namespace eMule
