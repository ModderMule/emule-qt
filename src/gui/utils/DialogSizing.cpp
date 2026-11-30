#include "pch.h"
/// @file DialogSizing.cpp
/// @brief Content-driven dialog minimum sizes — see DialogSizing.h.

#include "utils/DialogSizing.h"

#include "controls/ContentScrollArea.h"

#include <QAbstractScrollArea>
#include <QBoxLayout>
#include <QFormLayout>
#include <QGuiApplication>
#include <QLayout>
#include <QList>
#include <QScreen>
#include <QStackedWidget>
#include <QTabBar>
#include <QTabWidget>
#include <QWidget>

#include <algorithm>

namespace eMule::DialogSizing {

// ── helpers ────────────────────────────────────────────────────────────

namespace {

/// The screen the hand-picked sizes were made for. Smaller screens scale them down.
constexpr QSize kDesignedScreen{1024, 768};

/// @p designedMin scaled down to a screen smaller than kDesignedScreen -- a floor picked
/// for a desktop locks a window at full height on 800x600 (issue #36). Content still wins.
QSize scaledFloor(QSize designedMin, QSize budget)
{
    const QSize designedBudget(kDesignedScreen.width() - 40, kDesignedScreen.height() - 60);
    const auto scaled = [](int floor, int have, int designed) {
        return have >= designed ? floor : floor * have / designed;
    };
    return {scaled(designedMin.width(), budget.width(), designedBudget.width()),
            scaled(designedMin.height(), budget.height(), designedBudget.height())};
}

/// What @p dialog may shrink to, and the size it would like to open at.
struct Fitted {
    QSize minimum;
    QSize preferred;
};

/// @p layout's minimum, with FitDialog's scroll areas counted at what they hold: where a
/// window opens, not how small it may get.
QSize unscrolledMinimum(const QLayout* layout)
{
    QSize size = layout->totalMinimumSize();
    for (int i = 0; i < layout->count(); ++i) {
        const auto* area = qobject_cast<const ContentScrollArea*>(layout->itemAt(i)->widget());
        if (!area || !area->isWholeWindow() || !area->widget())
            continue;
        const QSize content = area->widget()->minimumSizeHint();
        size.setWidth(std::max(size.width(), content.width()));
        size.rheight() += std::max(0, content.height() - area->minimumSizeHint().height());
    }
    return size;
}

/// The size at which nothing in @p dialog is clipped.
///
/// Width comes from the layout *minimum* — the size hint of a wrapping label is as wide
/// as its text, so a long file name would otherwise blow the dialog across the screen.
///
/// The height depends on what the content is (see Fit). A form row's layout minimum is a
/// single line of text, so a dialog of labels has to claim its preferred height, measured
/// at the width it will really have -- unless that is taller than the screen: then a
/// scroll area has to take the rest, and the minimum falls back to the layout's own.
Fitted contentSize(QWidget* dialog, QSize floor, Fit fit, QSize budget)
{
    QLayout* layout = dialog->layout();
    if (!layout)
        return {floor.boundedTo(budget), floor.boundedTo(budget)};

    // Invalidate first, and the whole tree of them: activate() is happy to hand back
    // hints cached before the content was swapped, and invalidating the dialog's own
    // layout does not reach the nested ones. That stale data is how a re-fit ends up
    // sizing the window for the item the user just navigated away from.
    for (QLayout* nested : dialog->findChildren<QLayout*>())
        nested->invalidate();
    layout->invalidate();
    layout->activate();

    const QSize layoutMin = layout->totalMinimumSize();
    const QSize opensMin  = unscrolledMinimum(layout);
    // cut to the screen before measuring: wrapped text at a wider width needs fewer lines
    const int   width     = std::min(std::max(floor.width(), opensMin.width()), budget.width());
    const int   minHeight = std::max(floor.height(), opensMin.height());
    int         preferred = minHeight;

    if (fit != Fit::Layout)
        preferred = std::max(preferred, neededHeight(layout, width));
    const QSize opens(width, preferred);

    // Content that scrolls or gives way may be dragged down to the layout's own minimum:
    // the hand-picked floor is the opening size only, never a lock (issues #17, #234)
    if (fit != Fit::Content)
        return {layoutMin.boundedTo(budget), opens.boundedTo(budget)};

    const int minimum = preferred <= budget.height() ? preferred : minHeight;
    return {QSize(width, minimum).boundedTo(budget), opens.boundedTo(budget)};
}

/// True when all of @p dialog's content sits in one ContentScrollArea (DetailDialog with
/// ContentScroll::On): nothing clips at any size, so Fit::Content needn't lock the height.
bool scrollsWhole(const QWidget* dialog)
{
    const QLayout* layout = dialog->layout();
    for (int i = 0; layout && i < layout->count(); ++i) {
        if (qobject_cast<const ContentScrollArea*>(layout->itemAt(i)->widget()))
            return true;
    }
    return false;
}

/// Widest tab row a dialog was sized for so far.
constexpr char kWidestTabTitles[] = "_emule_widestTabTitles";

/// The dialog width at which no tab title of @p dialog is elided, 0 without tabs.
///
/// A tab bar without scroll buttons (the macOS style) squeezes its tabs into whatever
/// width it gets, and its minimum hint is the squeezed one — so the layout never asks
/// for the room the titles need.
int tabTitlesWidth(const QWidget* dialog)
{
    int width = 0;
    for (const QTabWidget* tabs : dialog->findChildren<QTabWidget*>()) {
        if (tabs->tabBar()->usesScrollButtons())
            continue;

        int needed = tabs->tabBar()->sizeHint().width();
        for (const QWidget* w = tabs; w && w != dialog; w = w->parentWidget()) {
            const QWidget* parent = w->parentWidget();
            if (parent && parent->layout()) {
                const QMargins m = parent->layout()->contentsMargins();
                needed += m.left() + m.right();
            }
        }
        width = std::max(width, needed);
    }
    return width;
}

/// How tall @p tabs has to be at @p width: every page at its minimum, except that a page
/// whose height follows its width (a form of wrapping labels) gets its wrapped height.
/// Lists and text edits give way, so their preferred height does not count.
int tabPagesHeight(const QTabWidget* tabs, int width)
{
    int maxMin = 0, maxMinWidth = 0, maxNeeded = 0;
    for (int i = 0; i < tabs->count(); ++i) {
        const QSize min = tabs->widget(i)->minimumSizeHint();
        maxMin      = std::max(maxMin, min.height());
        maxMinWidth = std::max(maxMinWidth, min.width());
    }

    // Tab frame and bar, as the widget itself adds them to its pages' minimum
    const QSize chrome  = tabs->minimumSizeHint() - QSize(maxMinWidth, maxMin);
    const int pageWidth = width - std::max(0, chrome.width());

    for (int i = 0; i < tabs->count(); ++i) {
        const QWidget* page = tabs->widget(i);
        int needed = page->minimumSizeHint().height();
        if (page->hasHeightForWidth())
            needed = std::max(needed, page->heightForWidth(pageWidth));
        maxNeeded = std::max(maxNeeded, needed);
    }
    return tabs->minimumSizeHint().height() + maxNeeded - maxMin;
}

/// Has a minimum of its own well below its preferred height
bool givesWay(const QWidget* widget)
{
    return qobject_cast<const QAbstractScrollArea*>(widget) || qobject_cast<const QStackedWidget*>(widget)
           || qobject_cast<const QTabWidget*>(widget);
}

/// The pages of a tab or stacked widget
QList<QWidget*> pagesOf(const QWidget* widget)
{
    QList<QWidget*> pages;
    if (const auto* tabs = qobject_cast<const QTabWidget*>(widget)) {
        for (int i = 0; i < tabs->count(); ++i)
            pages << tabs->widget(i);
    } else if (const auto* stack = qobject_cast<const QStackedWidget*>(widget)) {
        for (int i = 0; i < stack->count(); ++i)
            pages << stack->widget(i);
    }
    return pages;
}

/// @p widget's minimum at @p width, its pages' wrapped text included
int minimumPagesHeight(const QWidget* widget, const QList<QWidget*>& pages, int width)
{
    QSize pageMin;
    for (const QWidget* page : pages)
        pageMin = pageMin.expandedTo(page->minimumSizeHint());
    const QSize chrome = (widget->minimumSizeHint() - pageMin).expandedTo(QSize(0, 0));

    int needed = pageMin.height();
    for (const QWidget* page : pages) {
        if (page->layout() && !givesWay(page))
            needed = std::max(needed, minimumHeight(page->layout(), width - chrome.width()));
    }
    return chrome.height() + needed;
}

/// Anything below @p layout that gives way?
bool holdsGivingWay(const QLayout* layout)
{
    for (int i = 0; i < layout->count(); ++i) {
        const QLayoutItem* item = layout->itemAt(i);
        const QWidget* widget = item->widget();
        if (givesWay(widget))
            return true;
        const QLayout* nested = const_cast<QLayoutItem*>(item)->layout();
        if (!nested && widget)
            nested = widget->layout();
        if (nested && holdsGivingWay(nested))
            return true;
    }
    return false;
}

} // anonymous namespace

// ── public API ─────────────────────────────────────────────────────────

/// A minimum taller than the budget would push the button row under the dock or off the
/// bottom edge, which is worse than a scrollbar.
QSize screenBudget(const QWidget* dialog)
{
    const QScreen* screen = dialog->screen();
    if (!screen)
        screen = QGuiApplication::primaryScreen();
    if (!screen)
        return {QWIDGETSIZE_MAX, QWIDGETSIZE_MAX};

    // Wayland never tells a client where the panels are, and a client-side title bar is
    // taller than the 60 px below allows for: a window sized to the full screen there
    // has its bottom edge under the panel and cannot be dragged smaller (issue #181)
    const QRect avail = screen->availableGeometry();
    const int panels = avail == screen->geometry() ? std::min(80, avail.height() / 10) : 0;
    return {std::max(320, avail.width() - 40), std::max(240, avail.height() - 60 - panels)};
}

/// How tall @p layout has to be at @p width for nothing inside it to be clipped.
///
/// totalSizeHint() is the base: it counts the margins and spacings correctly, but asks
/// every item how tall it would like to be at no particular width, so anything that wraps
/// is counted a line or more short. This adds what each item really needs at the width it
/// is going to get. Doing it this way round rather than through totalHeightForWidth() is
/// deliberate — that one answers with its own idea of the spacings, dropping them.
int neededHeight(QLayout* layout, int width)
{
    int height = layout->totalSizeHint().height();

    const QMargins margins = layout->contentsMargins();
    const int      inner   = width - margins.left() - margins.right();

    for (int i = 0; i < layout->count(); ++i) {
        const QLayoutItem* item   = layout->itemAt(i);
        const QWidget*     widget = item->widget();
        int                needed = -1;

        if (const auto* tabs = qobject_cast<const QTabWidget*>(widget)) {
            // Replaces the hint, also downwards: Qt's is the tallest *preferred* page,
            // and a page's text edit or list asks for far more than it needs (issue #36)
            height += tabPagesHeight(tabs, inner) - item->sizeHint().height();
            continue;
        }
        if (auto* nested = qobject_cast<QVBoxLayout*>(const_cast<QLayoutItem*>(item)->layout())) {
            // A nested column (DetailDialog's content) -- signed, so a tab widget inside
            // can bring the height down too
            height += neededHeight(nested, inner) - item->sizeHint().height();
            continue;
        }
        if (const auto* area = qobject_cast<const ContentScrollArea*>(widget)) {
            // Has to be asked by name: QWidgetItem answers heightForWidth() from the
            // scroll area's own viewport layout, so the form inside is invisible to
            // every generic measurement.
            needed = area->contentHeightForWidth(inner);
        } else if (widget && qobject_cast<QVBoxLayout*>(widget->layout())) {
            // A plain stacked container — its children each get the full width, so the
            // same rule applies one level down. Everything else (a form, a group box) is
            // left to Qt: those implement heightForWidth themselves.
            needed = neededHeight(widget->layout(), inner);
        } else if (item->hasHeightForWidth()) {
            needed = item->heightForWidth(inner);
        }

        if (needed > 0)
            height += std::max(0, needed - item->sizeHint().height());
    }

    return height;
}

int minimumHeight(QLayout* layout, int width)
{
    const int minimum = layout->totalMinimumSize().height();
    if (!layout->hasHeightForWidth())
        return minimum;

    QMargins margins = layout->contentsMargins();
    if (const QWidget* parent = layout->parentWidget(); parent && parent->layout() == layout)
        margins += parent->contentsMargins();   // a group box's frame
    const int inner = width - margins.left() - margins.right();

    if (!qobject_cast<QVBoxLayout*>(layout)) {
        if (const auto* form = qobject_cast<QFormLayout*>(layout)) {
            int height = layout->totalHeightForWidth(width);
            for (int i = 0; i < form->count(); ++i) {
                const QLayoutItem* item = form->itemAt(i);
                if (givesWay(item->widget()))
                    height -= std::max(0, item->sizeHint().height() - item->minimumSize().height());
            }
            return std::max(minimum, height);
        }
        return holdsGivingWay(layout) ? minimum : std::max(minimum, layout->totalHeightForWidth(width));
    }

    int height = minimum;
    for (int i = 0; i < layout->count(); ++i) {
        QLayoutItem* item = layout->itemAt(i);
        QWidget* widget = item->widget();
        if (item->isEmpty())
            continue;
        int needed = 0;
        if (const QList<QWidget*> pages = pagesOf(widget); !pages.isEmpty()) {
            needed = minimumPagesHeight(widget, pages, inner);
        } else if (!givesWay(widget) && item->hasHeightForWidth()) {
            QLayout* nested = item->layout() ? item->layout() : widget ? widget->layout() : nullptr;
            needed = nested ? minimumHeight(nested, inner) : item->heightForWidth(inner);
        }
        height += std::max(0, needed - item->minimumSize().height());
    }
    return height;
}

void applySize(QWidget* dialog, QSize designedMin, QSize designedDefault, Fit fit)
{
    if (!dialog)
        return;

    if (fit == Fit::Content && scrollsWhole(dialog))
        fit = Fit::Scroll;

    const QSize budget = screenBudget(dialog);
    const QSize floor  = scaledFloor(designedMin, budget);
    QSize       needed;

    // Measure, apply, measure again. A word-wrapping label answers sizeHint() differently
    // once it has been laid out at the narrower width it ends up with, so the first
    // measurement can be a line short — and the line it is short of is the one the user
    // would not be able to read. It settles after a pass or two; the count is the stop.
    for (int pass = 0; pass < 4; ++pass) {
        const Fitted measured = contentSize(dialog, floor, fit, budget);
        if (measured.minimum == needed)
            break;

        needed = measured.minimum;
        dialog->setMinimumSize(needed);

        // Only the first call places the window. Once it is up the user's own size wins —
        // a detail dialog re-fits itself after every walker step, and snapping back to the
        // default there would undo their resize on every arrow click.
        // The default is bounded like the minimum: a hand-picked 700 px is taller than a
        // scaled laptop screen, and a window whose bottom edge is under the taskbar cannot
        // be dragged smaller.
        // The default alone is widened for the tab titles: they stay a wish, so the
        // user can still drag the window narrower.
        // A window that is up follows only when the tab row got wider than it ever was
        // (a walker step onto a file with one more page) — not on every re-fit, which
        // would undo a narrower size the user chose.
        const int titles = tabTitlesWidth(dialog);
        const int widest = dialog->property(kWidestTabTitles).toInt();
        dialog->setProperty(kWidestTabTitles, std::max(titles, widest));

        const QSize wished(std::max(designedDefault.width(), titles), designedDefault.height());
        const QSize grown(titles > widest ? std::max(dialog->width(), titles) : dialog->width(),
                          dialog->height());
        dialog->resize(dialog->isVisible()
                           ? grown.expandedTo(needed).boundedTo(budget.expandedTo(dialog->size()))
                           : wished.expandedTo(measured.preferred).boundedTo(budget));
    }
}

void enableHeightForWidth(QWidget* widget)
{
    if (!widget)
        return;

    QSizePolicy policy = widget->sizePolicy();
    policy.setHeightForWidth(true);
    widget->setSizePolicy(policy);
}

} // namespace eMule::DialogSizing
