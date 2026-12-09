#pragma once

/// @file SpinBoxWidth.h
/// @brief One width for the number fields of every dialog.
///
/// A spin box's size hint is measured from the widest *number* it can hold, so a field
/// of 0..16 is a sliver, and a word standing in for a number ("Off" for 0) scrolls its
/// first letters out of view. Every field gets at least the width of a seven-digit
/// number; one whose text needs more (special value, suffix) gets that instead.

#include <QObject>

class QAbstractSpinBox;
class QEvent;
class QWidget;

namespace eMule::SpinBoxWidth {

/// Widen @p spin to the common width, or more where its own text needs it.
/// Time fields and item-view editors keep their size.
void fit(QAbstractSpinBox* spin);

/// fit() every spin box below @p root.
void fitAll(QWidget* root);

/// App-wide filter: fits each spin box of a dialog when it is polished -- that is when
/// its size hint is first asked for, so before DialogSizing measures the dialog -- and
/// again when the dialog is shown, for fields polished before they had a dialog parent.
/// Panels are left alone.
class DialogFilter : public QObject {
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
};

} // namespace eMule::SpinBoxWidth
