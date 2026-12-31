#pragma once

/// @file RangeSelect.h
/// @brief View mixin: Shift ranges as in every MFC SysListView32 (issue #368).
///
/// Three differences to plain Qt:
///   * Shift+click/arrow selects exactly anchor..row. Qt keeps older rows, and also those of
///     the last range once a row was inserted in between (a poll). Ctrl+Shift still adds.
///   * The anchor survives a model reset: ViewSelection saves and restores it. Qt would go on
///     from the row clicked last.
///   * An anchor inside a collapsed parent counts as that parent; Qt starts at the first row.

#include "controls/NoNeighbourSelect.h"

#include <QInputEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPersistentModelIndex>
#include <QRect>
#include <QTreeView>

#include <type_traits>

namespace eMule {

/// The row a Shift range starts at. Found by dynamic_cast from a plain view pointer.
class SelectionAnchor {
public:
    virtual ~SelectionAnchor() = default;
    [[nodiscard]] QModelIndex selectionAnchor() const { return m_anchor; }
    void setSelectionAnchor(const QModelIndex& index) { m_anchor = index; }

protected:
    QPersistentModelIndex m_anchor;
};

template<class Base>
class RangeSelect : public NoNeighbourSelect<Base>, public SelectionAnchor {
public:
    using NoNeighbourSelect<Base>::NoNeighbourSelect;

protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        const bool shift = event->modifiers().testFlag(Qt::ShiftModifier);
        if (shift && !m_anchor.isValid())
            m_anchor = this->currentIndex();
        NoNeighbourSelect<Base>::mousePressEvent(event);
        if (!shift)
            m_anchor = this->indexAt(event->position().toPoint());
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        const bool shift = event->modifiers().testFlag(Qt::ShiftModifier);
        const QPersistentModelIndex before = this->currentIndex();
        if (shift && !m_anchor.isValid())
            m_anchor = before;
        NoNeighbourSelect<Base>::keyPressEvent(event);
        if (!shift && this->currentIndex() != before)
            m_anchor = this->currentIndex();
    }

    QItemSelectionModel::SelectionFlags selectionCommand(const QModelIndex& index,
                                                         const QEvent* event = nullptr) const override
    {
        auto flags = NoNeighbourSelect<Base>::selectionCommand(index, event);
        if (this->selectionMode() != QAbstractItemView::ExtendedSelection
            || !flags.testFlag(QItemSelectionModel::Select) || !flags.testFlag(QItemSelectionModel::Current)
            || !event || !event->isInputEvent())
            return flags;
        const auto mods = static_cast<const QInputEvent*>(event)->modifiers();
        if (mods.testFlag(Qt::ShiftModifier) && !mods.testFlag(Qt::ControlModifier))
            flags |= QItemSelectionModel::Clear;
        return flags;
    }

    /// Qt has moved current to the range's end before it calls this for a Shift range.
    void setSelection(const QRect& rect, QItemSelectionModel::SelectionFlags command) override
    {
        if (command.testFlag(QItemSelectionModel::Current) && command.testFlag(QItemSelectionModel::Select)
            && this->selectionMode() == QAbstractItemView::ExtendedSelection) {
            const QRect end = this->visualRect(this->currentIndex());
            QRect start = this->visualRect(shownAnchor());
            if (!start.isValid())
                start = end;   // filtered out: the clicked row alone
            if (end.isValid()) {
                const QPoint to = end.center();
                const int x = this->selectionBehavior() == QAbstractItemView::SelectRows ? to.x() : start.center().x();
                NoNeighbourSelect<Base>::setSelection(QRect(QPoint(x, start.center().y()), to), command);
                return;
            }
        }
        NoNeighbourSelect<Base>::setSelection(rect, command);
    }

private:
    /// The anchor, or the topmost collapsed parent hiding it
    [[nodiscard]] QModelIndex shownAnchor() const
    {
        QModelIndex shown = m_anchor;
        if constexpr (std::is_base_of_v<QTreeView, Base>) {
            for (QModelIndex p = shown.parent(); p.isValid(); p = p.parent())
                if (!this->isExpanded(p))
                    shown = p;
        }
        return shown;
    }
};

} // namespace eMule
