#pragma once

/// @file FitDialog.h
/// @brief Common parent of all dialogs: usable on any screen and at any size (issue #271).
///
/// A layout minimum taller than the screen puts the buttons under the taskbar (150 %
/// scaling, 800x600). On the first show the content moves into one scroll area, the
/// button row stays below it. Scroll bars are the last resort: lists and text boxes give
/// way first, only below the layout minimum the content scrolls. The window opens large
/// enough to need none, as far as the screen allows, and follows content that grows later.

#include <QDialog>
#include <QSize>

namespace eMule {

class ContentScrollArea;

class FitDialog : public QDialog {
    Q_OBJECT

public:
    explicit FitDialog(QWidget* parent = nullptr, Qt::WindowFlags flags = {});

    void setVisible(bool visible) override;

protected:
    /// Wraps the content and sets the opening size; first call only. Subclasses that
    /// resize before the first show call it ahead of that.
    void fit();

    /// Back to the preferred size after parts of the content were shown or hidden.
    void refit();

    /// Smallest size without scroll bars at @p width. Valid after fit().
    [[nodiscard]] QSize unscrolledSize(int width) const;

private:
    [[nodiscard]] QSize contentNeed(int width) const;
    [[nodiscard]] QSize grownBudget() const;
    void wrapContent(QLayout* inner);
    void growToContent(bool force);

    ContentScrollArea* m_area = nullptr;
    QWidget* m_content = nullptr;
    QWidget* m_row = nullptr;   ///< the button row's scroll area; null without one
    bool m_shown = false;
    QSize m_contentNeed;        ///< what the content needed last
};

} // namespace eMule
