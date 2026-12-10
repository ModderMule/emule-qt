/// @file tst_SharedHashingView.cpp
/// @brief The "Hashing" node in Shared Files: rows of GetHashingFiles (name, folder, size,
/// progress, status), updated in place, gone files dropped, total reported.

#include "panels/SharedHashingView.h"

#include <QCborArray>
#include <QCborMap>
#include <QSignalSpy>
#include <QTest>
#include <QTreeWidget>

using namespace eMule;

namespace {

enum Col { ColName, ColFolder, ColSize, ColProgress, ColStatus };

QCborMap row(const QString& path, qint64 size, qint64 done, int state)
{
    return QCborMap{{QStringLiteral("path"), path},
                    {QStringLiteral("size"), size},
                    {QStringLiteral("done"), done},
                    {QStringLiteral("state"), state}};
}

QTreeWidgetItem* itemNamed(QTreeWidget* list, const QString& name)
{
    for (int i = 0; i < list->topLevelItemCount(); ++i)
        if (list->topLevelItem(i)->text(ColName) == name)
            return list->topLevelItem(i);
    return nullptr;
}

} // namespace

class tst_SharedHashingView : public QObject {
    Q_OBJECT

private slots:
    void rowsUpdateInPlace();
};

void tst_SharedHashingView::rowsUpdateInPlace()
{
    SharedHashingView view;
    QSignalSpy total(&view, &SharedHashingView::totalChanged);
    view.showRows({row(QStringLiteral("/data/a.mkv"), 1000, 250, 0), row(QStringLiteral("/data/sub/b.iso"), 4000, 0, 2)}, 40);
    QCOMPARE(view.list()->topLevelItemCount(), 2);
    QCOMPARE(total.last().at(0).toLongLong(), 40);

    QTreeWidgetItem* a = itemNamed(view.list(), QStringLiteral("a.mkv"));
    QVERIFY(a);
    QCOMPARE(a->text(ColProgress), QStringLiteral("25.0%"));
    QCOMPARE(a->data(ColProgress, Qt::UserRole).toDouble(), 25.0);
    QVERIFY(a->text(ColFolder).endsWith(QStringLiteral("data")));
    // the core's path, as the menu's open/copy/unshare send it
    QCOMPARE(a->data(0, Qt::UserRole + 1).toString(), QStringLiteral("/data/a.mkv"));
    QCOMPARE(a->text(ColStatus), QStringLiteral("Hashing"));
    QCOMPARE(itemNamed(view.list(), QStringLiteral("b.iso"))->text(ColStatus), QStringLiteral("Waiting"));

    // a done, b now read: same b item, a gone
    QTreeWidgetItem* b = itemNamed(view.list(), QStringLiteral("b.iso"));
    view.showRows({row(QStringLiteral("/data/sub/b.iso"), 4000, 1000, 0)}, 39);
    QCOMPARE(view.list()->topLevelItemCount(), 1);
    QCOMPARE(view.list()->topLevelItem(0), b);
    QCOMPARE(b->text(ColStatus), QStringLiteral("Hashing"));
    QCOMPARE(b->data(ColProgress, Qt::UserRole).toDouble(), 25.0);

    view.showRows({}, 0);
    QCOMPARE(view.list()->topLevelItemCount(), 0);
    QCOMPARE(total.last().at(0).toLongLong(), 0);
}

QTEST_MAIN(tst_SharedHashingView)
#include "tst_SharedHashingView.moc"
