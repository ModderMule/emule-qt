#pragma once

/// @file AddedOrderColumn.h
/// @brief A "Number" column: rows numbered 1..n in the order they were added (as Slot # of
/// the upload list). Hoster Downloads and Link Grabber: links expire, users go by added order.

#include "app/UiState.h"

#include <QHash>
#include <QHeaderView>
#include <QMap>
#include <QTreeWidget>
#include <QTreeWidgetItem>

#include <functional>

namespace eMule {

/// Numbers the rows of @p rows (key: the core's id, counted up on each add) 1..n in key
/// order into @p column; text + UserRole (numeric sort). Rows @p skip takes stay blank.
/// A parent row in @p parents takes its first child's number. Unchanged rows are not touched.
inline void numberInAddedOrder(const QMap<qint64, QTreeWidgetItem*>& rows,
                               const QMap<qint64, QTreeWidgetItem*>& parents, int column,
                               const std::function<bool(const QTreeWidgetItem*)>& skip = {})
{
    const auto set = [column](QTreeWidgetItem* row, qint64 n) {
        const QVariant v = n > 0 ? QVariant(n) : QVariant();
        if (row->data(column, Qt::UserRole) == v)
            return;
        row->setData(column, Qt::UserRole, v);
        row->setText(column, n > 0 ? QString::number(n) : QString());
    };
    qint64 n = 0;
    QHash<const QTreeWidgetItem*, qint64> first;
    for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
        QTreeWidgetItem* row = it.value();
        if (!row)
            continue;
        if (skip && skip(row)) {
            set(row, 0);
            continue;
        }
        set(row, ++n);
        if (const QTreeWidgetItem* parent = row->parent())
            first.try_emplace(parent, n);   // key order: the first is the smallest
    }
    for (QTreeWidgetItem* parent : parents)
        if (parent)
            set(parent, first.value(parent, 0));
}

/// The column's place in a header bound to UiState under @p key: right behind @p afterColumn
/// (Status), narrow, on a fresh layout and on one saved before the column existed. Also on
/// a layout that has it first (an early build put it there): the name stays first.
/// @p savedCount: the saved layout's section count, read before bindColumns()
/// (UiState::headerStateSectionCount). Hideable from the header menu like any column.
inline void placeAddedOrderColumn(QTreeWidget* tree, const QString& key, int column, int afterColumn,
                                  int savedCount)
{
    QHeaderView* hdr = tree->header();
    const bool isNew = savedCount <= column;
    if (!isNew && hdr->visualIndex(column) != 0)
        return;   // the user's layout has it
    const int from = hdr->visualIndex(column);
    int to = hdr->visualIndex(afterColumn);
    if (to < from)
        ++to;   // behind it; moving down already shifts it left by one
    hdr->moveSection(from, to);
    if (isNew)
        hdr->resizeSection(column, 50);
    theUiState.captureHeaderState(hdr, key);
}

} // namespace eMule
