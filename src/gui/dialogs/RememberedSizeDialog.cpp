#include "pch.h"
/// @file RememberedSizeDialog.cpp
/// @brief Dialog that remembers its last size — see RememberedSizeDialog.h.

#include "dialogs/RememberedSizeDialog.h"

#include "app/UiState.h"
#include "utils/DialogSizing.h"

#include <algorithm>

namespace eMule {

RememberedSizeDialog::RememberedSizeDialog(QWidget* parent, Qt::WindowFlags flags)
    : FitDialog(parent, flags)
{
}

void RememberedSizeDialog::setVisible(bool visible)
{
    // Before QDialog::setVisible(): it centres the window on its parent with the size
    // it has at that moment, so resizing afterwards would leave it off-centre
    if (visible && !isVisible() && !m_restored) {
        m_restored = true;
        fit();
        restoreSize();
    }
    // Every close path -- OK, Cancel, Esc, the close button, done() -- ends in a hide
    if (!visible && isVisible())
        storeSize();

    FitDialog::setVisible(visible);
}

QString RememberedSizeDialog::sizeKey() const
{
    QString name = QString::fromLatin1(metaObject()->className());
    if (const qsizetype sep = name.lastIndexOf(QLatin1String("::")); sep >= 0)
        name = name.mid(sep + 2);
    return name;
}

// ── private ────────────────────────────────────────────────────────────

void RememberedSizeDialog::restoreSize()
{
    const QSize stored = theUiState.dialogSize(sizeKey());
    if (!stored.isValid())
        return;

    // Cut like DialogSizing cuts the default: a size left on a big monitor must not
    // follow the user to a small one
    const QSize budget = DialogSizing::screenBudget(this);
    resize(stored.expandedTo(unscrolledSize(std::min(stored.width(), budget.width())))
               .boundedTo(budget));
}

void RememberedSizeDialog::storeSize() const
{
    if (isMaximized() || isFullScreen() || isMinimized())
        return;
    theUiState.setDialogSize(sizeKey(), size());
}

} // namespace eMule
