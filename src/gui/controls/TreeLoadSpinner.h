#pragma once

/// @file TreeLoadSpinner.h
/// @brief A turning spinner after a tree row's text while its folders load from a slow
/// disk. Shows only once a load runs past DiskWaitWatch::kDelayMs; a quick one never
/// flashes it. Paints on an overlay above the view's viewport, so any model works.

#include <QElapsedTimer>
#include <QPersistentModelIndex>
#include <QPointer>
#include <QTimer>
#include <QWidget>

#include <vector>

class QTreeView;
class QTreeWidget;
class QTreeWidgetItem;

namespace eMule {

class TreeLoadSpinner : public QWidget {
    Q_OBJECT

public:
    explicit TreeLoadSpinner(QTreeView* view);

    /// A load of @p index's folders begins (true) or is over (false); nested loads
    /// of one row count up and down
    void setLoading(const QModelIndex& index, bool loading);

    /// @p item's model index in @p tree (QTreeWidget::indexFromItem is protected)
    [[nodiscard]] static QModelIndex indexOf(const QTreeWidget* tree, const QTreeWidgetItem* item);

protected:
    void paintEvent(QPaintEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    struct Load {
        QPersistentModelIndex index;
        int pending = 0;
        QElapsedTimer since;
    };

    /// Where the spinner of @p index goes, viewport coordinates; empty when hidden
    [[nodiscard]] QRect spinnerRect(const QModelIndex& index) const;
    void tick();
    void followViewport();

    QPointer<QTreeView> m_view;
    std::vector<Load> m_loads;
    QTimer m_timer;
    int m_step = 0;
};

} // namespace eMule
