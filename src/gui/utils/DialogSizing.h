#pragma once

/// @file DialogSizing.h
/// @brief One place that decides how small a dialog is allowed to get.
///
/// Qt derives a window's minimum size from its layout only "unless a minimum size has
/// already been set" (QLayout::SetDefaultConstraint). Every dialog that hand-picks a
/// setMinimumSize()/setFixedSize() therefore *disables* that safety net: the layout is
/// forced to distribute the missing pixels and the form rows are painted clipped, which
/// is exactly what the Client Details dialog did on a short window.
///
/// The numbers in the dialogs were picked for one font, one language and one platform,
/// so they stay as a floor only — the content raises them whenever it needs more. They
/// were also picked for a 1024x768 screen: a smaller one scales them down (issue #36).
///
/// The minimum holds until the dialog is shown: FitDialog then scrolls the content below
/// it, so no window is locked to a size (issue #271).

#include <QSize>

class QLayout;
class QWidget;

namespace eMule::DialogSizing {

/// How much room the content is entitled to.
enum class Fit {
    /// Nothing may be squeezed — a dialog of labels and form rows. Their layout minimum
    /// is one text line per row, so honouring it is what produced the half-height rows
    /// in the first place; the *preferred* height is the readable one.
    Content,

    /// The content gives way — lists, text edits, the Options pages. Their preferred
    /// height is a suggestion, so inflating the window to it would only add empty space;
    /// the layout minimum is the honest floor here (and the one Qt would apply itself,
    /// were the dialog not overriding it). designedMin only sets the opening size.
    Layout,

    /// Opens like Content, but may be dragged down to the layout minimum: every page that
    /// would clip sits in a scroll area. For the tabbed detail dialogs, whose full height
    /// is taller than a laptop screen less its panels (issue #181). designedMin only sets
    /// the opening size. A Content dialog whose whole content sits in a ContentScrollArea
    /// is treated as Scroll (issue #234).
    Scroll,
};

/// How large @p dialog may grow before it stops fitting on its screen -- the available
/// area less room for the window frame. Where the platform reports no work area (Wayland:
/// the available area is the whole screen), panels are guessed in as well.
[[nodiscard]] QSize screenBudget(const QWidget* dialog);

/// Give @p dialog a minimum size that shows all of its content, and a default size at
/// least that large. Both are clamped to what the screen can actually display.
/// Fit::Content taller than the screen opens at the screen's height but may shrink to
/// the layout minimum -- the content's scroll area takes the rest.
/// The default is also widened until every tab title is readable where the style
/// elides them (macOS), as far as the screen allows.
/// A dialog that is already up is widened the same way, but only when its tab row
/// grew beyond anything it was sized for before.
///
/// @param designedMin      the hand-picked floor the call site used to pass to
///                         setMinimumSize(); pass 0 for a dimension the content owns.
///                         A minimum for Fit::Content only, else just the opening size.
/// @param designedDefault  the hand-picked default from resize() -- or a size the user
///                         left the dialog at; grown to the minimum, cut to the screen.
/// @param fit              which height the content is entitled to; see Fit.
///
/// Call at the *end* of the constructor, once the content widgets exist. Safe to call
/// again after the content was rebuilt: a dialog the user has already enlarged is only
/// ever grown, never snapped back to its default.
void applySize(QWidget* dialog, QSize designedMin, QSize designedDefault = {},
               Fit fit = Fit::Content);

/// How tall @p layout has to be at @p width for nothing inside it to be clipped —
/// totalSizeHint() plus whatever wrapping adds at that width. Exposed because a scroll
/// area has to measure its own content by the same rule.
int neededHeight(QLayout* layout, int width);

/// How small @p layout may get at @p width before something is cut off: neededHeight()
/// with lists, text boxes, tab and stacked pages at their minimum. Qt's own
/// minimumHeightForWidth() asks nested widgets for their preferred height.
int minimumHeight(QLayout* layout, int width);

/// Let @p widget's height follow its width through the layout chain.
///
/// QWidgetItem::hasHeightForWidth() reads the *size policy* flag, not whether the widget
/// implements heightForWidth(). So every widget between a word-wrapping label and the
/// window has to opt in — miss one and the layout budgets the label's single-line hint
/// while the wrapped lines are painted outside the row, i.e. invisibly.
void enableHeightForWidth(QWidget* widget);

} // namespace eMule::DialogSizing
