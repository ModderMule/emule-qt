/// @file tst_DiskWaitWatch.cpp
/// @brief Slow-disk hint (DiskWaitWatch) and FolderLister's worker-thread path checks.

#include "controls/TreeLoadSpinner.h"
#include "utils/DiskWaitWatch.h"
#include "utils/FolderLister.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QStandardItemModel>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeView>
#include <QTreeWidget>

using namespace eMule;

class TestDiskWaitWatch : public QObject {
    Q_OBJECT

private slots:
    void watch_waitsOnlyPastTheDelay();
    void watch_foundFromAChild();
    void pathStates_answersLaterOffThread();
    void pathStates_countsOnTheWatch();
    void makeLocalFolders_createsAndReportsFailure();
    void spinner_showsOnlyForSlowLoads();
    void spinner_indexOfTreeWidgetItem();
};

void TestDiskWaitWatch::watch_waitsOnlyPastTheDelay()
{
    QObject owner;
    DiskWaitWatch watch(&owner);
    QSignalSpy spy(&watch, &DiskWaitWatch::waitingChanged);

    // a quick read never shows
    watch.begin();
    watch.end();
    QTest::qWait(DiskWaitWatch::kDelayMs + 100);
    QCOMPARE(spy.count(), 0);

    // a slow one does, until the last read is over
    watch.begin();
    watch.begin();
    QTRY_VERIFY(watch.waiting());
    watch.end();
    QVERIFY(watch.waiting());
    watch.end();
    QVERIFY(!watch.waiting());
    QCOMPARE(spy.count(), 2);

    watch.end();   // unpaired: ignored
    QVERIFY(!watch.waiting());
}

void TestDiskWaitWatch::watch_foundFromAChild()
{
    QObject window;
    auto* watch = new DiskWaitWatch(&window);
    QObject model(&window);
    QObject deeper(&model);
    QCOMPARE(DiskWaitWatch::of(&deeper), watch);
    QCOMPARE(DiskWaitWatch::of(&window), watch);
    QObject loner;
    QCOMPARE(DiskWaitWatch::of(&loner), nullptr);
}

void TestDiskWaitWatch::pathStates_answersLaterOffThread()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString dir = tmp.filePath(QStringLiteral("sub"));
    QVERIFY(QDir().mkpath(dir));
    const QString file = tmp.filePath(QStringLiteral("f.bin"));
    QFile f(file);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.close();
    const QString gone = tmp.filePath(QStringLiteral("gone"));

    QObject ctx;
    bool called = false;
    QList<PathState> got;
    FolderLister::pathStates(nullptr, {dir, file, gone}, &ctx, [&](bool ok, const QList<PathState>& states) {
        QVERIFY(ok);
        called = true;
        got = states;
    });
    QVERIFY(!called);   // never answers in the call
    QTRY_VERIFY(called);
    QCOMPARE(got, (QList<PathState>{PathState::Folder, PathState::File, PathState::Missing}));
}

void TestDiskWaitWatch::pathStates_countsOnTheWatch()
{
    QObject window;
    auto* watch = new DiskWaitWatch(&window);
    QObject ctx(&window);
    bool called = false;
    FolderLister::pathStates(nullptr, {QDir::tempPath()}, &ctx, [&](bool, const QList<PathState>&) { called = true; });
    QTRY_VERIFY(called);
    // the answer ended the read: a later begin starts the delay afresh
    QSignalSpy spy(watch, &DiskWaitWatch::waitingChanged);
    QTest::qWait(DiskWaitWatch::kDelayMs + 100);
    QCOMPARE(spy.count(), 0);
    QVERIFY(!watch->waiting());
}

void TestDiskWaitWatch::makeLocalFolders_createsAndReportsFailure()
{
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString nested = tmp.filePath(QStringLiteral("a/b/c"));
    QObject ctx;
    QString failed = QStringLiteral("unset");
    FolderLister::makeLocalFolders({nested}, &ctx, [&](const QString& f) { failed = f; });
    QTRY_VERIFY(failed != QLatin1String("unset"));
    QVERIFY(failed.isEmpty());
    QVERIFY(QFileInfo(nested).isDir());

    // a file in the way
    const QString file = tmp.filePath(QStringLiteral("x"));
    QFile f(file);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.close();
    const QString blocked = file + QStringLiteral("/y");
    failed = QStringLiteral("unset");
    FolderLister::makeLocalFolders({blocked}, &ctx, [&](const QString& f) { failed = f; });
    QTRY_VERIFY(failed != QLatin1String("unset"));
    QCOMPARE(failed, blocked);
}

void TestDiskWaitWatch::spinner_showsOnlyForSlowLoads()
{
    QStandardItemModel model;
    auto* folder = new QStandardItem(QStringLiteral("Site Rips"));
    folder->appendRow(new QStandardItem(QStringLiteral("child")));
    model.appendRow(folder);
    QTreeView view;
    view.setModel(&model);
    view.resize(300, 200);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    auto* spinner = new TreeLoadSpinner(&view);
    const QModelIndex idx = model.index(0, 0);

    // quick: never shows
    spinner->setLoading(idx, true);
    spinner->setLoading(idx, false);
    QTest::qWait(DiskWaitWatch::kDelayMs + 150);
    QVERIFY(!spinner->isVisible());

    // slow: shows after the delay, stays while a nested load runs, goes after the last
    spinner->setLoading(idx, true);
    spinner->setLoading(idx, true);
    QTest::qWait(DiskWaitWatch::kDelayMs / 2);
    QVERIFY(!spinner->isVisible());
    QTRY_VERIFY(spinner->isVisible());
    QCOMPARE(spinner->geometry(), view.viewport()->geometry());
    spinner->setLoading(idx, false);
    QVERIFY(spinner->isVisible());
    spinner->setLoading(idx, false);
    QVERIFY(!spinner->isVisible());

    // the row goes while loading: dropped, no answer needed
    spinner->setLoading(idx, true);
    QTRY_VERIFY(spinner->isVisible());
    model.removeRow(0);
    QTRY_VERIFY(!spinner->isVisible());

    spinner->setLoading({}, true);   // drive list: ignored
    QTest::qWait(DiskWaitWatch::kDelayMs + 150);
    QVERIFY(!spinner->isVisible());
}

void TestDiskWaitWatch::spinner_indexOfTreeWidgetItem()
{
    QTreeWidget tree;
    auto* top = new QTreeWidgetItem(&tree, {QStringLiteral("a")});
    new QTreeWidgetItem(&tree, {QStringLiteral("b")});
    new QTreeWidgetItem(top, {QStringLiteral("a1")});
    auto* deep = new QTreeWidgetItem(top, {QStringLiteral("a2")});
    QCOMPARE(TreeLoadSpinner::indexOf(&tree, deep).data().toString(), QStringLiteral("a2"));
    QCOMPARE(TreeLoadSpinner::indexOf(&tree, tree.topLevelItem(1)).data().toString(), QStringLiteral("b"));
    QVERIFY(!TreeLoadSpinner::indexOf(&tree, nullptr).isValid());
}

QTEST_MAIN(TestDiskWaitWatch)
#include "tst_DiskWaitWatch.moc"
