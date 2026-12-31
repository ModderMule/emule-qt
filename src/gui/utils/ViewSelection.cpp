#include "pch.h"
/// @file ViewSelection.cpp
/// @brief Save/restore a multi-row selection across a model reset, by stable key.

#include "utils/ViewSelection.h"

#include "controls/RangeSelect.h"

#include <QAbstractItemView>
#include <QHash>
#include <QItemSelectionModel>
#include <QScrollBar>
#include <QSet>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>

#include <algorithm>

namespace eMule {

ViewSelection captureViewSelection(const QAbstractItemView* view, const RowKeyFn& keyOf)
{
    ViewSelection state;
    if (!view || !view->selectionModel())
        return state;

    state.scrollValue = view->verticalScrollBar()->value();

    // selection order is click order; keep view order
    auto rows = view->selectionModel()->selectedRows(0);
    std::ranges::sort(rows, {}, &QModelIndex::row);
    state.keys.reserve(rows.size());
    for (const QModelIndex& idx : std::as_const(rows)) {
        const QString key = keyOf(idx.row());
        if (!key.isEmpty() && !state.keys.contains(key))
            state.keys.append(key);
    }

    if (const QModelIndex current = view->selectionModel()->currentIndex(); current.isValid())
        state.currentKey = keyOf(current.row());
    if (const auto* range = dynamic_cast<const SelectionAnchor*>(view); range && range->selectionAnchor().isValid())
        state.anchorKey = keyOf(range->selectionAnchor().row());
    return state;
}

void restoreViewSelection(QAbstractItemView* view, const ViewSelection& state, const RowKeyFn& keyOf)
{
    if (!view || !view->model() || !view->selectionModel())
        return;
    view->verticalScrollBar()->setValue(state.scrollValue);
    if (state.keys.isEmpty())
        return;

    const QAbstractItemModel* model = view->model();
    const int rowCount = model->rowCount();
    const int lastCol = model->columnCount() - 1;

    // one pass instead of a scan per key
    QHash<QString, int> rowByKey;
    rowByKey.reserve(rowCount);
    for (int row = 0; row < rowCount; ++row)
        rowByKey.insert(keyOf(row), row);

    QItemSelection selection;
    QModelIndex currentIdx;
    for (const QString& key : state.keys) {
        const auto it = rowByKey.constFind(key);
        if (it == rowByKey.cend())
            continue;   // gone since the save
        const QModelIndex first = model->index(it.value(), 0);
        // whole row, hidden columns included, or selectedRows() won't report it
        selection.select(first, model->index(it.value(), lastCol));
        if (key == state.currentKey)
            currentIdx = first;
    }

    if (selection.isEmpty())
        return;
    if (!currentIdx.isValid())
        currentIdx = selection.indexes().constFirst();   // anchor vanished — take a survivor

    // view->setCurrentIndex() would ClearAndSelect the current row only
    view->selectionModel()->setCurrentIndex(currentIdx, QItemSelectionModel::NoUpdate);
    view->selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect);
    if (auto* range = dynamic_cast<SelectionAnchor*>(view); range && !state.anchorKey.isEmpty())
        if (const auto it = rowByKey.constFind(state.anchorKey); it != rowByKey.cend())
            range->setSelectionAnchor(model->index(it.value(), 0));

    view->verticalScrollBar()->setValue(state.scrollValue);
}

ViewSelection captureItemSelection(const QTreeWidget* tree, const ItemKeyFn& keyOf)
{
    ViewSelection state;
    state.scrollValue = tree->verticalScrollBar()->value();
    if (const QTreeWidgetItem* current = tree->currentItem())
        state.currentKey = keyOf(current);
    if (const auto* range = dynamic_cast<const SelectionAnchor*>(tree))
        if (const QTreeWidgetItem* anchor = tree->itemFromIndex(range->selectionAnchor()))
            state.anchorKey = keyOf(anchor);
    for (QTreeWidgetItemIterator it(const_cast<QTreeWidget*>(tree)); *it; ++it) {
        const bool open = (*it)->childCount() > 0 && (*it)->isExpanded();
        if (!open && !(*it)->isSelected())
            continue;
        const QString key = keyOf(*it);
        if (key.isEmpty())
            continue;
        if (open)
            state.expandedKeys.append(key);
        if ((*it)->isSelected())
            state.keys.append(key);
    }
    return state;
}

void restoreItemSelection(QTreeWidget* tree, const ViewSelection& state, const ItemKeyFn& keyOf)
{
    const QSet<QString> selected(state.keys.cbegin(), state.keys.cend());
    const QSet<QString> expanded(state.expandedKeys.cbegin(), state.expandedKeys.cend());
    QList<QTreeWidgetItem*> rows;
    QTreeWidgetItem* current = nullptr;
    QTreeWidgetItem* anchor = nullptr;
    for (QTreeWidgetItemIterator it(tree); *it; ++it) {
        const QString key = keyOf(*it);
        if (key.isEmpty())
            continue;
        if (expanded.contains(key))
            (*it)->setExpanded(true);
        if (selected.contains(key) && !(*it)->isHidden())
            rows.append(*it);
        if (key == state.currentKey)
            current = *it;
        if (key == state.anchorKey)
            anchor = *it;
    }
    if (!current && !rows.isEmpty())
        current = rows.constFirst();
    if (current)
        tree->setCurrentItem(current, 0, QItemSelectionModel::NoUpdate);
    // one select() for all: a signal and a repaint per row otherwise
    QItemSelection selection;
    for (QTreeWidgetItem* row : std::as_const(rows)) {
        const QModelIndex first = tree->indexFromItem(row, 0);
        selection.append(QItemSelectionRange(first, first.siblingAtColumn(tree->columnCount() - 1)));
    }
    tree->selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect);
    if (auto* range = dynamic_cast<SelectionAnchor*>(tree); range && anchor)
        range->setSelectionAnchor(tree->indexFromItem(anchor, 0));
    tree->doItemsLayout();   // filled just now: the scroll range is still the old one
    tree->verticalScrollBar()->setValue(state.scrollValue);
}

} // namespace eMule
