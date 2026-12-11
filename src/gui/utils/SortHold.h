#pragma once

/// @file SortHold.h
/// @brief Keeps a sorted view's sorting off until the event loop turns again.
///
/// A QTreeWidget sorts all rows again on the next setHidden / setSelected / child(i) /
/// indexOfChild / removeChild after any row was added. Thousands of rows added one by one
/// (a refresh, a burst of pushes) sorted the whole list per row: the GUI hung for minutes.
/// hold() before adding rows: the burst sorts once, when the loop runs.

#include <QHeaderView>
#include <QPointer>
#include <QTimer>
#include <QTreeView>

#include <utility>

namespace eMule {

class SortHold {
public:
    explicit SortHold(QTreeView* view = nullptr) : m_view(view) {}
    SortHold(const SortHold&) = delete;
    SortHold& operator=(const SortHold&) = delete;

    /// Sorting off till the loop turns (no-op when sorting is off or already held)
    void hold()
    {
        if (m_held || !m_view || !m_view->isSortingEnabled())
            return;
        m_held = true;
        m_view->setSortingEnabled(false);
        m_view->header()->setSortIndicatorShown(true);   // the arrow stays
        QTimer::singleShot(0, m_view, [this] { release(); });
    }

    /// Sorting back on now: sorts once. For callers that need the order at once.
    void release()
    {
        if (std::exchange(m_held, false) && m_view)
            m_view->setSortingEnabled(true);
    }

    [[nodiscard]] bool held() const { return m_held; }

    /// The view, when made after its owner
    void setView(QTreeView* view) { m_view = view; }

private:
    QPointer<QTreeView> m_view;
    bool m_held = false;
};

} // namespace eMule
