#pragma once

/// @file ViewSelection.h
/// @brief Save/restore a multi-row selection across a model reset, by stable key.
///
/// A reset (AbstractTableModel::setRows) wipes the view's selection. Restoring
/// it has two traps that both collapse a multi-selection to one row:
/// QAbstractItemView::setCurrentIndex() ClearAndSelects, and selectedRows()
/// only reports a row whose every model column is selected — hidden ones too.

#include <QString>
#include <QStringList>

#include <functional>

class QAbstractItemView;
class QTreeWidget;
class QTreeWidgetItem;

namespace eMule {

/// A view's selection, keyed so it survives a reset and a re-sort.
struct ViewSelection {
    QStringList keys;      ///< every selected row, in view order
    QString currentKey;    ///< current row
    QString anchorKey;     ///< where a Shift range starts (RangeSelect views)
    QStringList expandedKeys;   ///< open parents (item trees only)
    int scrollValue = 0;

    [[nodiscard]] bool isEmpty() const { return keys.isEmpty(); }
};

/// Stable key of the row at @p viewRow (a row of the view's own model).
using RowKeyFn = std::function<QString(int viewRow)>;

[[nodiscard]] ViewSelection captureViewSelection(const QAbstractItemView* view, const RowKeyFn& keyOf);

/// Re-select every row of @p state still present; rows that vanished are skipped.
void restoreViewSelection(QAbstractItemView* view, const ViewSelection& state, const RowKeyFn& keyOf);

/// Stable key of an item at any depth; empty = not kept.
using ItemKeyFn = std::function<QString(const QTreeWidgetItem*)>;

/// The same for an item tree that is cleared and filled again; open parents too.
[[nodiscard]] ViewSelection captureItemSelection(const QTreeWidget* tree, const ItemKeyFn& keyOf);
void restoreItemSelection(QTreeWidget* tree, const ViewSelection& state, const ItemKeyFn& keyOf);

} // namespace eMule
