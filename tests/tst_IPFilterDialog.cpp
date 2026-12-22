/// @file tst_IPFilterDialog.cpp
/// @brief IP Filter dialog column layout: default widths, movable, saved, header menu.

#include "app/UiState.h"
#include "controls/AbstractListView.h"
#include "dialogs/IPFilterDialog.h"
#include "utils/IpcFeedback.h"

#include "IpcMessage.h"

#include <QCborMap>
#include <QHeaderView>
#include <QMenu>
#include <QMessageBox>
#include <QTableView>
#include <QTest>

using namespace eMule;

class tst_IPFilterDialog : public QObject {
    Q_OBJECT

private slots:
    void columnsUseTableBase();
    void keepsColumnLayout();
    void reloadSaysWhyTheFileWasRefused();
    void sortKeepsTheSelectionOnItsRanges();
};

void tst_IPFilterDialog::columnsUseTableBase()
{
    IPFilterDialog dlg(nullptr);
    auto* view = dlg.findChild<QTableView*>();
    QVERIFY(dynamic_cast<ListTableView*>(view));
    const QHeaderView* h = view->horizontalHeader();
    QVERIFY(h->sectionsMovable());
    QCOMPARE(h->contextMenuPolicy(), Qt::CustomContextMenu);   // column menu
    QCOMPARE(h->sectionSize(IpFilterModel::ColLevel), 50);
}

void tst_IPFilterDialog::keepsColumnLayout()
{
    {
        IPFilterDialog dlg(nullptr);
        auto* view = dlg.findChild<QTableView*>();
        QHeaderView* h = view->horizontalHeader();
        h->resizeSection(IpFilterModel::ColStart, 111);
        h->moveSection(h->visualIndex(IpFilterModel::ColHits), 1);
        // Hide through the header menu, as a user does
        emit h->customContextMenuRequested(QPoint(5, 5));
        auto* menu = view->findChild<QMenu*>();
        QVERIFY(menu);
        const QList<QAction*> actions = menu->actions();
        QCOMPARE(actions.size(), IpFilterModel::ColCount - 1);   // first column can't hide
        actions.at(IpFilterModel::ColLevel - 1)->trigger();
        menu->close();
    }
    IPFilterDialog dlg(nullptr);
    const QHeaderView* h = dlg.findChild<QTableView*>()->horizontalHeader();
    QCOMPARE(h->sectionSize(IpFilterModel::ColStart), 111);
    QCOMPARE(h->visualIndex(IpFilterModel::ColHits), 1);
    QVERIFY(h->isSectionHidden(IpFilterModel::ColLevel));
}

// the core's refusal of a too large file becomes a box with both sizes
void tst_IPFilterDialog::reloadSaysWhyTheFileWasRefused()
{
    using Ipc::IpcMessage;
    const QString title = QStringLiteral("IP Filter");
    const auto boxText = [&title](const IpcMessage& reply, bool expected) {
        QWidget parent;
        if (IpcFeedback::checkIpFilterReload(reply, &parent, title) != expected)
            return QStringLiteral("wrong result");
        const auto* box = parent.findChild<QMessageBox*>();
        return box ? box->text() : QString();
    };
    const auto refusal = [](int entries) {
        IpcMessage msg = IpcMessage::makeError(1, 413, QStringLiteral("too large"));
        msg.append(QCborMap{{QStringLiteral("sizeMB"), 700}, {QStringLiteral("limitMB"), 512},
                            {QStringLiteral("entries"), entries}});
        return msg;
    };
    const QString kept = boxText(refusal(5), false);
    QVERIFY2(kept.contains(u"700 MB") && kept.contains(u"512 MB") && kept.contains(u"stay in use"), qPrintable(kept));
    const QString none = boxText(refusal(0), false);
    QVERIFY2(none.contains(u"700 MB") && none.contains(u"No IP ranges"), qPrintable(none));
    // loaded, and a dropped connection: no box
    QCOMPARE(boxText(IpcMessage::makeResult(1, true, QCborValue(5)), true), QString());
    QCOMPARE(boxText(IpcMessage(), false), QString());
}

void tst_IPFilterDialog::sortKeepsTheSelectionOnItsRanges()
{
    IPFilterDialog dlg(nullptr);
    auto* view = dlg.findChild<QTableView*>();
    auto* model = dlg.findChild<IpFilterModel*>();
    QVERIFY(model);
    model->setRows(IpFilterModel::parse("4\t1\t1\t100\t0\tc\n4\t2\t2\t100\t0\ta\n4\t3\t3\t100\t0\tb\n"));
    const QPersistentModelIndex second = model->index(1, IpFilterModel::ColDesc);
    view->selectRow(1);
    model->sort(IpFilterModel::ColDesc, Qt::DescendingOrder);   // c b a
    QCOMPARE(second.row(), 2);
    QCOMPARE(second.data().toString(), QStringLiteral("a"));
    const QModelIndexList selected = view->selectionModel()->selectedRows(IpFilterModel::ColDesc);
    QCOMPARE(selected.size(), 1);
    QCOMPARE(selected.first().data().toString(), QStringLiteral("a"));
}

QTEST_MAIN(tst_IPFilterDialog)
#include "tst_IPFilterDialog.moc"
