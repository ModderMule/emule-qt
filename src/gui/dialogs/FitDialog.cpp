#include "pch.h"
/// @file FitDialog.cpp
/// @brief Dialog that fits any screen — see FitDialog.h.

#include "dialogs/FitDialog.h"

#include "controls/ContentScrollArea.h"
#include "utils/DialogSizing.h"

#include <QAbstractButton>
#include <QBoxLayout>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QLabel>
#include <QPushButton>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollBar>
#include <QStyle>
#include <QTimer>

#include <algorithm>
#include <functional>
#include <utility>

namespace eMule {

namespace {

/// What a visible @p bar takes from the viewport of @p area
int scrollBarRoom(const QWidget* area, const QScrollBar* bar)
{
    const QSize hint = bar->sizeHint();
    return std::min(hint.width(), hint.height())
           + area->style()->pixelMetric(QStyle::PM_ScrollView_ScrollBarSpacing, nullptr, area);
}

/// Holds the dialog's content. The scroll area asks heightForWidth() how tall it has to
/// be: the minimum, so lists and text boxes shrink before anything scrolls.
class FitContent final : public QWidget {
public:
    std::function<void()> onLayoutChanged;

    [[nodiscard]] int heightForWidth(int width) const override
    {
        return layout() ? DialogSizing::minimumHeight(layout(), width) : -1;
    }

protected:
    bool event(QEvent* e) override
    {
        const bool handled = QWidget::event(e);
        if (e->type() == QEvent::LayoutRequest && onLayoutChanged)
            onLayoutChanged();
        return handled;
    }
};

/// No tab stop, and its height is the window's business, not its width's
void initArea(QScrollArea* area, QWidget* content)
{
    area->setFocusPolicy(Qt::NoFocus);
    QSizePolicy policy = area->sizePolicy();
    policy.setHeightForWidth(false);
    area->setSizePolicy(policy);
    area->setWidget(content);
    content->setAutoFillBackground(false);   // setWidget() turned it on
}

class FitArea final : public ContentScrollArea {
public:
    explicit FitArea(FitContent* content)
    {
        setWholeWindow(true);
        initArea(this, content);
    }

    std::function<void()> onResized;

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        ContentScrollArea::resizeEvent(event);
        if (onResized)
            onResized();
    }
};

/// The button row: always visible, scrolls sideways where the window is narrower
class ButtonRowArea final : public ContentScrollArea {
public:
    explicit ButtonRowArea(QWidget* row)
    {
        setWholeWindow(true);
        initArea(this, row);
        setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    }

    [[nodiscard]] QSize sizeHint() const override
    {
        return {widget()->sizeHint().width(), rowHeight()};
    }
    [[nodiscard]] QSize minimumSizeHint() const override
    {
        return {std::min(80, widget()->minimumSizeHint().width()), rowHeight()};
    }

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        ContentScrollArea::resizeEvent(event);
        if (std::exchange(m_height, rowHeight()) != rowHeight())
            updateGeometry();
    }

    bool eventFilter(QObject* watched, QEvent* event) override
    {
        const bool handled = ContentScrollArea::eventFilter(watched, event);
        if (watched == widget() && event->type() == QEvent::LayoutRequest)
            updateGeometry();
        return handled;
    }

private:
    [[nodiscard]] int rowHeight() const
    {
        const bool overflows = isVisible() && width() < widget()->minimumSizeHint().width();
        return widget()->sizeHint().height() + (overflows ? scrollBarRoom(this, horizontalScrollBar()) : 0);
    }

    int m_height = -1;
};

/// Only buttons (labels or spacers between them), at least one push button.
bool isButtonRow(QLayout* layout)
{
    if (!qobject_cast<QHBoxLayout*>(layout) && !qobject_cast<QGridLayout*>(layout))
        return false;
    bool button = false;
    for (int i = 0; i < layout->count(); ++i) {
        QLayoutItem* item = layout->itemAt(i);
        if (QLayout* nested = item->layout()) {
            if (nested->count() > 0 && !isButtonRow(nested))
                return false;
            button = button || nested->count() > 0;
            continue;
        }
        const QWidget* w = item->widget();
        if (!w)
            continue;
        const bool push = qobject_cast<const QPushButton*>(w) || qobject_cast<const QDialogButtonBox*>(w);
        if (!push && !qobject_cast<const QAbstractButton*>(w) && !qobject_cast<const QLabel*>(w))
            return false;
        button = button || push;
    }
    return button;
}

/// Puts @p row on a widget of its own; null for an empty @p row.
QWidget* hostOf(QWidget* row)
{
    if (!row)
        return nullptr;
    auto* host = new QWidget;
    auto* hostLayout = new QHBoxLayout(host);
    hostLayout->setContentsMargins(0, 0, 0, 0);
    hostLayout->addWidget(row);
    return host;
}

/// Takes the button row at the end of @p layout out of it; null when there is none.
QWidget* takeButtonRow(QLayout* layout)
{
    // a sidebar beside a column that ends in the buttons (Options)
    if (auto* columns = qobject_cast<QHBoxLayout*>(layout); columns && columns->count() > 1) {
        auto* column = qobject_cast<QVBoxLayout*>(columns->itemAt(columns->count() - 1)->layout());
        if (!column || column->count() < 2 || !column->itemAt(column->count() - 1)->layout())
            return nullptr;
        return takeButtonRow(column);
    }
    if (auto* box = qobject_cast<QVBoxLayout*>(layout); box && box->count() > 1) {
        const int last = box->count() - 1;
        QLayoutItem* item = box->itemAt(last);
        if (QWidget* w = item->widget()) {
            if (!qobject_cast<QDialogButtonBox*>(w) && !qobject_cast<QPushButton*>(w)
                && !(w->layout() && isButtonRow(w->layout())))
                return nullptr;
            if (qobject_cast<QPushButton*>(w) && item->alignment())
                return nullptr;   // a lone aligned button would be stretched
            delete box->takeAt(last);
            return hostOf(w);
        }
        if (item->layout() && isButtonRow(item->layout())) {
            QLayout* row = item->layout();
            box->takeAt(last);   // the item is the layout itself
            row->setParent(nullptr);
            auto* host = new QWidget;
            host->setLayout(row);
            return host;
        }
        return nullptr;
    }

    QDialogButtonBox* buttons = nullptr;
    for (int i = layout->count() - 1; i >= 0 && !buttons; --i)
        buttons = qobject_cast<QDialogButtonBox*>(layout->itemAt(i)->widget());
    if (!buttons || layout->count() < 2)
        return nullptr;
    if (auto* form = qobject_cast<QFormLayout*>(layout)) {
        const QFormLayout::TakeRowResult taken = form->takeRow(buttons);
        delete taken.labelItem;
        delete taken.fieldItem;
        return hostOf(buttons);
    }
    if (qobject_cast<QGridLayout*>(layout)) {
        layout->removeWidget(buttons);
        return hostOf(buttons);
    }
    return nullptr;
}

} // namespace

FitDialog::FitDialog(QWidget* parent, Qt::WindowFlags flags)
    : QDialog(parent, flags)
{
}

void FitDialog::setVisible(bool visible)
{
    // Before QDialog::setVisible(): it centres the window with the size it has then
    if (visible && !m_shown) {
        m_shown = true;
        fit();
        // a wrapping label knows its height only once laid out at its final width
        QTimer::singleShot(0, this, [this] { growToContent(true); });
    }
    QDialog::setVisible(visible);
}

void FitDialog::fit()
{
    QLayout* inner = layout();
    if (m_area || !inner)
        return;

    ensurePolished();
    inner->activate();
    QSize open = size();
    if (!testAttribute(Qt::WA_Resized)) {
        open = inner->totalSizeHint();
        if (inner->hasHeightForWidth())
            open.setHeight(inner->totalHeightForWidth(open.width()));
    }
    open = open.expandedTo(minimumSize());   // a hand-picked floor is the opening size only

    wrapContent(inner);

    if (minimumWidth() == maximumWidth())
        setMaximumWidth(QWIDGETSIZE_MAX);
    if (minimumHeight() == maximumHeight())
        setMaximumHeight(QWIDGETSIZE_MAX);
    setMinimumSize(0, 0);   // the layout's own from here on

    const QSize budget = DialogSizing::screenBudget(this);
    open = open.expandedTo(unscrolledSize(std::min(open.width(), budget.width())));
    if (open.height() > budget.height())
        open.rwidth() += scrollBarRoom(m_area, m_area->verticalScrollBar());   // no second bar because of the first
    resize(open.boundedTo(budget));
}

void FitDialog::refit()
{
    if (!m_area) {
        adjustSize();   // fit() takes it from there
        return;
    }
    if (isMaximized() || isFullScreen())
        return;
    m_content->layout()->activate();
    const QSize need = unscrolledSize(width());
    const int preferred = DialogSizing::neededHeight(layout(), need.width());
    resize(need.expandedTo(QSize(need.width(), preferred)).boundedTo(grownBudget()));
}

QSize FitDialog::unscrolledSize(int width) const
{
    if (!m_area)
        return {};
    const int rowWidth = m_row ? m_row->sizeHint().width() : 0;
    QSize need = contentNeed(std::max(width, rowWidth)).expandedTo(QSize(rowWidth, 0));
    if (m_row)
        need.rheight() += m_row->sizeHint().height();
    return need;
}

// ── private ────────────────────────────────────────────────────────────

/// What the content needs to stay unscrolled at @p width
QSize FitDialog::contentNeed(int width) const
{
    const QSize minimum = m_content->minimumSizeHint();
    const int   w       = std::max(width, minimum.width());
    const int   h       = m_content->layout()->hasHeightForWidth() ? m_content->heightForWidth(w)
                                                                   : minimum.height();
    return {minimum.width(), h};
}

/// The screen's room, or the window's own size where the user made it larger
QSize FitDialog::grownBudget() const
{
    return DialogSizing::screenBudget(this).expandedTo(size());
}

void FitDialog::wrapContent(QLayout* inner)
{
    QWidget* const focus = focusWidget();
    const QMargins margins = inner->contentsMargins();
    int spacing = inner->spacing();
    if (spacing < 0)
        spacing = style()->pixelMetric(QStyle::PM_LayoutVerticalSpacing, nullptr, this);

    QWidget* row = takeButtonRow(inner);
    if (row) {
        const QMargins own = row->layout()->contentsMargins();
        row->layout()->setContentsMargins(own.left() + margins.left(), own.top() + std::max(0, spacing),
                                          own.right() + margins.right(), own.bottom() + margins.bottom());
        inner->setContentsMargins(margins.left(), margins.top(), margins.right(), 0);
    }

    auto* content = new FitContent;
    content->setLayout(inner);   // takes the child widgets along
    auto* area = new FitArea(content);

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    outer->addWidget(area, 1);
    if (row) {
        auto* rowArea = new ButtonRowArea(row);
        outer->addWidget(rowArea);
        m_row = rowArea;
    }
    m_area    = area;
    m_content = content;

    if (focus)
        focus->setFocus();   // reparenting drops it

    content->onLayoutChanged = [this] { growToContent(false); };
    area->onResized = [this] { m_contentNeed = contentNeed(m_area->maximumViewportSize().width()); };
}

/// Content that grows takes the window along, as Qt's own minimum size did -- unless
/// the user made the window smaller than its content.
/// @param force also when it did not fit before (first layout)
void FitDialog::growToContent(bool force)
{
    if (!m_area)
        return;
    const QSize view = m_area->maximumViewportSize();
    const QSize need = contentNeed(view.width());
    const QSize had  = std::exchange(m_contentNeed, need);
    if (!isVisible() || isMaximized() || isFullScreen())
        return;

    const auto missing = [force](int needs, int hadNeed, int has) {
        return needs > has && (force || hadNeed <= has) ? needs - has : 0;
    };
    const QSize more(missing(need.width(), had.width(), view.width()),
                     missing(need.height(), had.height(), view.height()));
    const QSize target = (size() + more).boundedTo(grownBudget());
    if (target == size())
        return;
    resize(target);

    // the buttons must not end up below the screen
    if (const QScreen* onScreen = screen()) {
        const QRect avail = onScreen->availableGeometry();
        const QRect frame = frameGeometry();
        const QPoint at(std::max(avail.left(), std::min(frame.left(), avail.right() - frame.width() + 1)),
                        std::max(avail.top(), std::min(frame.top(), avail.bottom() - frame.height() + 1)));
        if (frame.bottom() > avail.bottom() || frame.right() > avail.right())
            move(at);
    }
}

} // namespace eMule
