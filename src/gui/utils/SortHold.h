#pragma once

/// @file SortHold.h
/// @brief Keeps a sorted view's sorting off until the event loop turns again.
///
/// A QTreeWidget sorts all rows again on the next setHidden / setSelected / child(i) /
/// indexOfChild / removeChild after any row was added. Thousands of rows added one by one
/// (a refresh, a burst of pushes) sorted the whole list per row: the GUI hung for minutes.
/// hold() before adding rows: the burst sorts once, when the loop runs.

#include <QElapsedTimer>
#include <QHeaderView>
#include <QPointer>
#include <QTimer>
#include <QTreeView>
#include <QTreeWidget>

#include <algorithm>
#include <utility>

namespace eMule {

class SortHold {
public:
    explicit SortHold(QTreeView* view = nullptr) : m_view(view)
    {
        m_timer.setSingleShot(true);
        QObject::connect(&m_timer, &QTimer::timeout, &m_timer, [this] { release(); });
    }
    ~SortHold() { release(); }   // the view may outlive us: it must not stay unsorted
    SortHold(const SortHold&) = delete;
    SortHold& operator=(const SortHold&) = delete;

    /// The wait after work that took @p ms: none for a small list, 10x the cost for a large one
    /// (at most 0.5 s), so rows that come one per loop turn do not have it all done per row.
    [[nodiscard]] static int paceMs(qint64 ms) { return static_cast<int>(std::min<qint64>(ms * 10, 500)); }

    /// Sorting off till the loop turns, longer when the last sort was slow (no-op when sorting is off or already held)
    void hold()
    {
        if (m_held || !m_view || !m_view->isSortingEnabled())
            return;
        m_held = true;
        m_view->setSortingEnabled(false);
        m_view->header()->setSortIndicatorShown(true);   // the arrow stays
        m_timer.start(paceMs(m_lastSortMs));   // was: a singleShot on the view, which may outlive us
    }

    /// Sorting back on now: sorts once. For callers that need the order at once.
    void release()
    {
        m_timer.stop();
        if (!std::exchange(m_held, false) || !m_view)
            return;
        QElapsedTimer took;
        took.start();
        m_view->setSortingEnabled(true);
        m_lastSortMs = took.elapsed();
    }

    [[nodiscard]] bool held() const { return m_held; }

    /// The view, when made after its owner or made again: a hold of the one before ends
    void setView(QTreeView* view)
    {
        release();
        m_view = view;
        m_lastSortMs = 0;
    }

private:
    QPointer<QTreeView> m_view;
    QTimer m_timer;
    qint64 m_lastSortMs = 0;
    bool m_held = false;
};

/// The selected top-level rows of @p from move to @p to, which sorts once at the end.
/// Taking rows out leaves @p from in order.
inline void moveSelectedRows(QTreeWidget* from, QTreeWidget* to)
{
    SortHold toHold(to);
    toHold.hold();
    QList<QTreeWidgetItem*> moved;
    for (int last = from->topLevelItemCount() - 1; last >= 0; --last) {
        const QTreeWidgetItem* item = from->topLevelItem(last);
        if (item->isSelected() && !item->isHidden())
            moved.append(from->takeTopLevelItem(last));
    }
    std::ranges::reverse(moved);
    to->addTopLevelItems(moved);
    toHold.release();
}

} // namespace eMule
