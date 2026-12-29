/// @file tst_SharedHashingView.cpp
/// @brief The "Hashing" node in Shared Files: rows of GetHashingFiles (name, folder, size,
/// progress, status, networks), updated in place, gone files dropped, total reported;
/// a file in eD2K's and ed3k's queue is one row with both networks.

#include "prefs/Preferences.h"
#include "panels/SharedHashingView.h"

#include "utils/FileMissingNotice.h"
#include "utils/FolderMounts.h"

#include <QCborArray>
#include <QCborMap>
#include <QFile>
#include <QFrame>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeWidget>

using namespace eMule;

namespace {

enum Col { ColName, ColFolder, ColSize, ColProgress, ColStatus, ColNetworks };

QCborMap row(const QString& path, qint64 size, qint64 done, int state, int net = 0)
{
    QCborMap m{{QStringLiteral("path"), path},
               {QStringLiteral("size"), size},
               {QStringLiteral("done"), done},
               {QStringLiteral("state"), state}};
    if (net != 0)
        m.insert(QStringLiteral("net"), net);   // the core leaves eD2K's out
    return m;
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
    void networksMerged();
    void openingWaitsForASlowDriveInTheBackground();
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

void tst_SharedHashingView::networksMerged()
{
    SharedHashingView view;
    // eD2K's row first (its progress stays), then ed3k's of the same file, and an ed3k-only one
    view.showRows({row(QStringLiteral("/data/a.mkv"), 1000, 500, 0), row(QStringLiteral("/data/a.mkv"), 1000, 0, 2, 1),
                   row(QStringLiteral("/data/c.iso"), 2000, 200, 0, 1)},
                  3);
    QCOMPARE(view.list()->topLevelItemCount(), 2);
    QTreeWidgetItem* a = itemNamed(view.list(), QStringLiteral("a.mkv"));
    QTreeWidgetItem* c = itemNamed(view.list(), QStringLiteral("c.iso"));
    QVERIFY(a && c);
    QCOMPARE(a->data(ColProgress, Qt::UserRole).toDouble(), 50.0);
    QCOMPARE(a->toolTip(ColNetworks), QStringLiteral("eD2K, ed3k"));
    QCOMPARE(c->toolTip(ColNetworks), QStringLiteral("ed3k"));
    QVERIFY(!c->icon(ColNetworks).isNull());

    // Display option: names instead of the icons, on rows already there too
    QCOMPARE(c->text(ColNetworks), QString());
    thePrefs.setShowNetworkNames(true);
    const auto restore = qScopeGuard([] { thePrefs.setShowNetworkNames(false); });
    view.showRows({row(QStringLiteral("/data/a.mkv"), 1000, 500, 0), row(QStringLiteral("/data/a.mkv"), 1000, 0, 2, 1),
                   row(QStringLiteral("/data/c.iso"), 2000, 200, 0, 1)},
                  3);
    QCOMPARE(a->text(ColNetworks), QStringLiteral("eD2K, ed3k"));
    QCOMPARE(c->text(ColNetworks), QStringLiteral("ed3k"));
    QVERIFY(c->icon(ColNetworks).isNull());
    thePrefs.setShowNetworkNames(false);

    // eD2K done with a: ed3k's alone
    view.showRows({row(QStringLiteral("/data/a.mkv"), 1000, 100, 0, 1)}, 1);
    QCOMPARE(view.list()->topLevelItemCount(), 1);
    QCOMPARE(view.list()->topLevelItem(0), a);
    QCOMPARE(a->toolTip(ColNetworks), QStringLiteral("ed3k"));
    QCOMPARE(a->text(ColNetworks), QString());
    QVERIFY(!a->icon(ColNetworks).isNull());
    QCOMPARE(a->data(ColProgress, Qt::UserRole).toDouble(), 10.0);
}

/// The check before Open File / Open Folder of every list (FileMissingNotice)
void tst_SharedHashingView::openingWaitsForASlowDriveInTheBackground()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString path = tmp.filePath(QStringLiteral("a.mkv"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.close();
    const auto notices = [](const QWidget& w) { return w.findChildren<QFrame*>(QStringLiteral("fileMissingNotice")).size(); };

    QWidget window;
    int opened = 0;
    const auto open = [&opened] { ++opened; };
    // local disk: at once
    whenLocalFile(&window, path, {}, open);
    QCOMPARE(opened, 1);

    setManualFolderMounts({tmp.path()});
    const auto restore = qScopeGuard([] { setManualFolderMounts({}); });
    whenLocalFile(&window, path, {}, open);
    QCOMPARE(opened, 1);   // the window goes on meanwhile
    QTRY_COMPARE(opened, 2);
    QCOMPARE(notices(window), 0);

    whenLocalFile(&window, tmp.filePath(QStringLiteral("gone.mkv")), {}, open);
    QTRY_COMPARE(notices(window), 1);
    QCOMPARE(opened, 2);

    // the first one there; and nothing for a window closed meanwhile
    QString found;
    findLocalFile(&window, {QString(), tmp.filePath(QStringLiteral("gone.mkv")), path}, [&found](const QString& f) { found = f; });
    QTRY_COMPARE(found, path);
    {
        QWidget closed;
        whenLocalFile(&closed, path, {}, open);
    }
    QTest::qWait(200);
    QCOMPARE(opened, 2);
}

QTEST_MAIN(tst_SharedHashingView)
#include "tst_SharedHashingView.moc"
