/// @file tst_RangeSelect.cpp
/// @brief Shift ranges as in MFC lists, kept over a refresh, and the focus frame (issue #368).

#include "controls/RangeSelect.h"
#include "utils/FocusMarker.h"
#include "utils/ViewSelection.h"

#include <QLineEdit>
#include <QStandardItemModel>
#include <QTabBar>
#include <QTest>
#include <QTreeWidget>
#include <QVBoxLayout>

using namespace eMule;

namespace {

struct List {
    QStandardItemModel model;
    RangeSelect<QTreeView> view;

    List()
    {
        fill();
        view.setModel(&model);
        view.setSelectionMode(QAbstractItemView::ExtendedSelection);
        view.resize(300, 400);
        view.show();
    }

    void fill()
    {
        model.clear();
        for (const char c : {'A', 'B', 'C', 'D', 'E', 'F', 'G'})
            model.appendRow({new QStandardItem(QString(QLatin1Char(c))), new QStandardItem(QStringLiteral("x"))});
    }

    void click(const QString& name, Qt::KeyboardModifiers mods = {})
    {
        const QModelIndex idx = model.findItems(name, Qt::MatchExactly | Qt::MatchRecursive).value(0)->index();
        QTest::mouseClick(view.viewport(), Qt::LeftButton, mods, view.visualRect(idx).center());
    }

    QString selected() const
    {
        QStringList out;
        for (const QModelIndex& idx : view.selectionModel()->selectedRows())
            out << idx.data().toString();
        out.sort();
        return out.join(QString());
    }

    QString keyAt(int row) const { return model.index(row, 0).data().toString(); }
};

const auto kB = QStringLiteral("B");
const auto kD = QStringLiteral("D");
const auto kE = QStringLiteral("E");
const auto kF = QStringLiteral("F");

} // namespace

class tst_RangeSelect : public QObject {
    Q_OBJECT

private slots:
    /// always anchor..click, up and down, whatever was selected before
    void shiftClick_selectsExactlyTheRange()
    {
        List list;
        list.click(kD);
        list.click(kF, Qt::ShiftModifier);
        QCOMPARE(list.selected(), QStringLiteral("DEF"));
        list.click(kE, Qt::ShiftModifier);
        QCOMPARE(list.selected(), QStringLiteral("DE"));
        list.click(kB, Qt::ShiftModifier);
        QCOMPARE(list.selected(), QStringLiteral("BCD"));
        // a ctrl-clicked row starts the next range, the others go
        list.click(kF, Qt::ControlModifier);
        QCOMPARE(list.selected(), QStringLiteral("BCDF"));
        list.click(kE, Qt::ShiftModifier);
        QCOMPARE(list.selected(), QStringLiteral("EF"));
        QTest::keyClick(&list.view, Qt::Key_Up, Qt::ShiftModifier);
        QCOMPARE(list.selected(), QStringLiteral("DEF"));
    }

    /// Qt freezes the range when a row arrives, so a shorter one kept the old rows
    void rowArrives_rangeStillShrinks()
    {
        List list;
        list.click(kB);
        list.click(kF, Qt::ShiftModifier);
        list.model.appendRow(new QStandardItem(QStringLiteral("H")));
        list.click(kD, Qt::ShiftModifier);
        QCOMPARE(list.selected(), QStringLiteral("BCD"));
    }

    /// after a reset the range goes on from its anchor, not from the row clicked last
    void reset_keepsSelectionAndAnchor()
    {
        List list;
        const RowKeyFn keyOf = [&list](int row) { return list.keyAt(row); };
        list.click(kB);
        list.click(kD, Qt::ShiftModifier);
        const ViewSelection state = captureViewSelection(&list.view, keyOf);
        list.fill();
        QCOMPARE(list.selected(), QString());
        restoreViewSelection(&list.view, state, keyOf);
        QCOMPARE(list.selected(), QStringLiteral("BCD"));
        list.click(kF, Qt::ShiftModifier);
        QCOMPARE(list.selected(), QStringLiteral("BCDEF"));
        QTest::keyClick(&list.view, Qt::Key_Up, Qt::ShiftModifier);
        QCOMPARE(list.selected(), QStringLiteral("BCDE"));
    }

    /// Qt takes the top of the list for an anchor it cannot see
    void anchorInCollapsedParent_startsAtTheParent()
    {
        List list;
        QStandardItem* parent = list.model.item(3);
        parent->appendRow({new QStandardItem(QStringLiteral("child")), new QStandardItem});
        list.view.expand(parent->index());
        list.click(QStringLiteral("child"));
        list.view.collapse(parent->index());
        list.click(kF, Qt::ShiftModifier);
        QCOMPARE(list.selected(), QStringLiteral("DEF"));
    }

    void itemTreeRefill_keepsSelectionAndOpenParents()
    {
        RangeSelect<QTreeWidget> tree;
        tree.setColumnCount(2);
        tree.setSelectionMode(QAbstractItemView::ExtendedSelection);
        const auto fill = [&tree](const QStringList& children) {
            tree.clear();
            for (const char* name : {"P", "Q"}) {
                auto* parent = new QTreeWidgetItem(&tree, {QString::fromLatin1(name)});
                for (const QString& c : children)
                    new QTreeWidgetItem(parent, {parent->text(0) + c});
            }
        };
        const ItemKeyFn keyOf = [](const QTreeWidgetItem* item) { return item->text(0); };
        fill({QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3")});
        tree.topLevelItem(1)->setExpanded(true);
        tree.topLevelItem(1)->child(0)->setSelected(true);
        tree.topLevelItem(1)->child(2)->setSelected(true);

        const ViewSelection state = captureItemSelection(&tree, keyOf);
        fill({QStringLiteral("0"), QStringLiteral("1"), QStringLiteral("2")});   // Q3 left
        restoreItemSelection(&tree, state, keyOf);
        QVERIFY(!tree.topLevelItem(0)->isExpanded());
        QVERIFY(tree.topLevelItem(1)->isExpanded());
        QCOMPARE(tree.selectedItems(), QList<QTreeWidgetItem*>{tree.topLevelItem(1)->child(1)});
    }

    void focusMarker_followsTheFocus()
    {
        FocusMarker marker(nullptr);
        QWidget window;
        auto* layout = new QVBoxLayout(&window);
        auto* edit = new QLineEdit;
        auto* tree = new QTreeWidget;
        auto* tabs = new QTabBar;
        tabs->addTab(QStringLiteral("one"));
        tabs->addTab(QStringLiteral("two"));
        for (QWidget* w : {static_cast<QWidget*>(edit), static_cast<QWidget*>(tree), static_cast<QWidget*>(tabs)})
            layout->addWidget(w);
        window.show();
        window.activateWindow();
        if (!QTest::qWaitForWindowActive(&window))
            QSKIP("no window activation here");
        const auto frameOf = [](const QWidget* w) { return w->findChild<QWidget*>(QStringLiteral("focusMarker")); };

        tree->setFocus();
        QVERIFY(frameOf(tree));
        QCOMPARE(frameOf(tree)->geometry(), tree->rect());
        window.resize(500, 500);
        QTRY_COMPARE(frameOf(tree)->geometry(), tree->rect());

        tabs->setFocus();
        QVERIFY(!frameOf(tree));
        QVERIFY(frameOf(tabs));
        tabs->setCurrentIndex(1);
        QTRY_COMPARE(frameOf(tabs)->geometry(), tabs->tabRect(1));

        edit->setFocus();   // its style draws one
        QVERIFY(!frameOf(tabs) && !frameOf(edit));
    }
};

QTEST_MAIN(tst_RangeSelect)
#include "tst_RangeSelect.moc"
