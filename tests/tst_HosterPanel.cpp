#include "pch.h"
/// @file tst_HosterPanel.cpp
/// @brief Hoster tab: package rows built from pushed items, type icons, folder links.
///
/// No daemon: items go in as the IpcClient's push signals, as the core would send them.

#include "TestHelpers.h"

#include "app/IpcClient.h"
#include "app/UiState.h"
#include "prefs/Preferences.h"
#include "controls/HighSpeedCreditsLabel.h"

#include <QDateTime>
#include "dialogs/HosterProxyDialog.h"
#include "dialogs/HosterPuzzleDialog.h"
#include "panels/HosterPanel.h"
#include "panels/LinkGrabberPanel.h"
#include "controls/ActionSidebar.h"
#include "panels/HosterUploadsPanel.h"
#include "utils/StringUtils.h"
#include "IpcMessage.h"
#include "IpcProtocol.h"

#include <QApplication>
#include <QCheckBox>
#include <QCborArray>
#include <QCborMap>
#include <QDialog>
#include <QDir>
#include <QDragEnterEvent>
#include <QElapsedTimer>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QMenu>
#include <QMimeData>
#include <QPushButton>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTabBar>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>

using namespace eMule;
using namespace Qt::StringLiterals;
using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

QCborMap item(qint64 id, const QString& name, qint64 pkg, const QString& package, int state = 5,
              qint64 size = 100, qint64 done = 50, const QString& host = QStringLiteral("a.test"))
{
    return QCborMap{{QStringLiteral("id"), id},
                    {QStringLiteral("url"), QStringLiteral("https://%1/%2").arg(host).arg(id)},
                    {QStringLiteral("host"), host},
                    {QStringLiteral("name"), name},
                    {QStringLiteral("size"), size},
                    {QStringLiteral("done"), done},
                    {QStringLiteral("speed"), qint64(10)},
                    {QStringLiteral("state"), state},
                    {QStringLiteral("packageId"), pkg},
                    {QStringLiteral("package"), package}};
}

void emitItem(IpcClient& ipc, const QCborMap& it)
{
    IpcMessage msg(IpcMsgType::PushHosterItem, 0);
    msg.append(it);
    emit ipc.hosterItemChanged(msg);
}

void push(IpcClient& ipc, const QCborMap& it)
{
    emitItem(ipc, it);
    QCoreApplication::processEvents();   // packages and counts are summed when the loop turns
}

void pushRemoved(IpcClient& ipc, qint64 id)
{
    IpcMessage msg(IpcMsgType::PushHosterItemRemoved, 0);
    msg.append(id);
    emit ipc.hosterItemRemoved(msg);
    QCoreApplication::processEvents();
}

/// The core's ed3k status with these "hoster" switches.
void pushStatus(IpcClient& ipc, bool grabber, bool grabAll = false, bool clipboard = false)
{
    IpcMessage msg(IpcMsgType::PushEd3kStatus, 0);
    msg.append(QCborMap{{QStringLiteral("hoster"), QCborMap{{QStringLiteral("enabled"), true},
                                                            {QStringLiteral("linkGrabber"), grabber},
                                                            {QStringLiteral("grabAll"), grabAll},
                                                            {QStringLiteral("clipboard"), clipboard}}}});
    emit ipc.ed3kStatusChanged(msg);
}

QCborMap grabberLink(qint64 id, qint64 pkg, const QString& name, int status, bool enabled = true)
{
    return QCborMap{{QStringLiteral("id"), id},
                    {QStringLiteral("packageId"), pkg},
                    {QStringLiteral("url"), QStringLiteral("https://a.test/%1").arg(name)},
                    {QStringLiteral("name"), name},
                    {QStringLiteral("host"), QStringLiteral("a.test")},
                    {QStringLiteral("size"), qint64(1000)},
                    {QStringLiteral("status"), status},
                    {QStringLiteral("enabled"), enabled},
                    {QStringLiteral("dupe"), false}};
}

void shoot(QWidget* w, const QString& name)
{
    const QString dir = qEnvironmentVariable("EMULE_TEST_SHOTS");
    if (dir.isEmpty())
        return;
    w->resize(900, 260);
    w->show();
    QTest::qWait(50);
    w->grab().save(QDir(dir).filePath(name));
}

} // namespace

class tst_HosterPanel : public QObject {
    Q_OBJECT

private slots:
    /// "Find links on ed3k": one switch in both tabs, as the core has it; not sent: back
    void findOnEd3k_oneSwitchInBothTabs()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* downloads = panel.findChild<QCheckBox*>(QStringLiteral("hosterFindOnEd3k"));
        auto* grabber = panel.findChild<QCheckBox*>(QStringLiteral("grabberFindOnEd3k"));
        QVERIFY(downloads && grabber);
        QVERIFY(downloads->isChecked() && grabber->isChecked());
        for (const bool on : {false, true}) {
            IpcMessage msg(IpcMsgType::PushEd3kStatus, 0);
            msg.append(QCborMap{{QStringLiteral("hoster"), QCborMap{{QStringLiteral("enabled"), true},
                                                                    {QStringLiteral("linkGrabber"), true},
                                                                    {QStringLiteral("findOnEd3k"), on}}}});
            emit ipc.ed3kStatusChanged(msg);
            QCOMPARE(downloads->isChecked(), on);
            QCOMPARE(grabber->isChecked(), on);
        }
        shoot(&panel, QStringLiteral("find-downloads.png"));
        // Downloads keeps its two buttons beside the switch; the Link Grabber's are in its sidebar
        const auto buttonsIn = [](const QWidget* page) {
            QStringList out;
            for (const auto* b : page->findChildren<QPushButton*>())
                out << b->text();
            return out;
        };
        QCOMPARE(buttonsIn(downloads->parentWidget()), (QStringList{HosterPanel::tr("Add Links..."), HosterPanel::tr("Open DLC...")}));
        QVERIFY(buttonsIn(grabber->parentWidget()).isEmpty());
        const auto* bar = grabber->parentWidget()->findChild<ActionSidebar*>();
        QVERIFY(bar);
        QCOMPARE(bar->actions().first()->text(), LinkGrabberPanel::tr("Add Links..."));
        panel.showLinkGrabber();
        shoot(&panel, QStringLiteral("find-grabber.png"));
        grabber->click();   // no core
        QVERIFY(downloads->isChecked() && grabber->isChecked());
    }

    // links fetched for an ed3k node: one package per node, read only, menu greyed
    void servedRowsAreReadOnly()
    {
        const auto restore = qScopeGuard([ext = thePrefs.showExtControls(), was = theUiState.showHosterProxyCache()] {
            thePrefs.setShowExtControls(ext);
            theUiState.setShowHosterProxyCache(was);
        });
        thePrefs.setShowExtControls(true);
        theUiState.setShowHosterProxyCache(true);
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        // the menus below pop up for real: a panel never shown has no native window, and
        // Cocoa crashed reading the popup's parent geometry (run from the IDE)
        panel.resize(900, 300);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        const qint64 base = qint64(1) << 40;
        const auto served = [base](qint64 n, const QString& name, int servedState) {
            QCborMap it = item(base + n, name, base + 1, {}, 5);
            it.insert(QStringLiteral("served"), true);
            it.insert(QStringLiteral("servedState"), servedState);
            it.insert(QStringLiteral("node"), QStringLiteral("0123456789abcdef0123456789abcdef"));
            it.insert(QStringLiteral("nodeName"), QStringLiteral("alice"));
            return it;
        };
        push(ipc, served(1, QStringLiteral("a.mkv"), 1));
        push(ipc, served(2, QStringLiteral("b.mkv"), 2));
        push(ipc, item(7, QStringLiteral("own.mkv"), 0, {}));
        QCOMPARE(tree->topLevelItemCount(), 2);
        QTreeWidgetItem* root = nullptr;
        QTreeWidgetItem* own = nullptr;
        for (int i = 0; i < tree->topLevelItemCount(); ++i)
            (tree->topLevelItem(i)->childCount() > 0 ? root : own) = tree->topLevelItem(i);
        QVERIFY(root && own);
        QCOMPARE(root->childCount(), 1);
        QTreeWidgetItem* pkg = root->child(0);
        QCOMPARE(pkg->text(0), QStringLiteral("Hoster proxy for alice"));
        QCOMPARE(pkg->childCount(), 2);
        QCOMPARE(pkg->child(0)->text(5), QStringLiteral("Fetching for the node"));
        QCOMPARE(pkg->child(1)->text(5), QStringLiteral("Waiting for the node"));
        QCOMPARE(pkg->child(0)->text(6), QStringLiteral("hoster proxy"));

        // every entry greyed on a served row or its package; an own row's menu works
        const auto menuEnabled = [&](QTreeWidgetItem* row) {
            tree->clearSelection();
            row->setSelected(true);
            int enabled = -1;
            QTimer::singleShot(0, [&enabled] {
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                if (!menu)
                    return;
                enabled = int(std::ranges::count_if(menu->actions(), [](const QAction* a) { return a->isEnabled() && !a->isSeparator(); }));
                menu->close();
            });
            emit tree->customContextMenuRequested(tree->visualItemRect(row).center());
            return enabled;
        };
        QCOMPARE(menuEnabled(pkg->child(0)), 0);
        QCOMPARE(menuEnabled(pkg), 0);
        QCOMPARE(menuEnabled(root), 0);
        QVERIFY(menuEnabled(own) > 0);
        pushRemoved(ipc, base + 2);
        pushRemoved(ipc, base + 1);
        QTRY_COMPARE(tree->topLevelItemCount(), 1);   // the summary is paced: up to 0.5 s
    }

    // Priority column: an item's own (blank at Default, tooltip names its package's), the package's
    // on its row; the menu's Priority entry checked when all selected share one
    void priorityColumnAndMenu()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        panel.resize(900, 300);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        constexpr int colPriority = 9;
        QCOMPARE(tree->headerItem()->text(colPriority), u"Priority"_s);
        QCborMap a = item(1, u"a.mkv"_s, 2, u"Pack"_s);
        a.insert(u"packagePriority"_s, 1);
        QCborMap b = item(2, u"b.mkv"_s, 2, u"Pack"_s);
        b.insert(u"packagePriority"_s, 1);
        b.insert(u"priority"_s, -3);
        push(ipc, a);
        push(ipc, b);
        QTRY_COMPARE(tree->topLevelItemCount(), 1);
        QTreeWidgetItem* pkg = tree->topLevelItem(0);
        QTRY_COMPARE(pkg->text(colPriority), u"High"_s);
        QTreeWidgetItem* rowA = pkg->child(0)->text(0) == u"a.mkv"_s ? pkg->child(0) : pkg->child(1);
        QTreeWidgetItem* rowB = rowA == pkg->child(0) ? pkg->child(1) : pkg->child(0);
        QCOMPARE(rowA->text(colPriority), QString());
        QCOMPARE(rowA->data(colPriority, Qt::UserRole).toInt(), 1);   // sorted as its package's
        QVERIFY(rowA->toolTip(colPriority).contains(u"High"_s));
        QCOMPARE(rowB->text(colPriority), u"Lowest"_s);

        const auto checkedPriority = [&](const QList<QTreeWidgetItem*>& rows) {
            tree->clearSelection();
            for (QTreeWidgetItem* r : rows)
                r->setSelected(true);
            QString checked = u"-"_s;
            QTimer::singleShot(0, [&checked] {
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                if (!menu)
                    return;
                for (QAction* a : menu->actions())
                    if (a->menu() && a->text() == u"Priority"_s)
                        for (QAction* p : a->menu()->actions())
                            if (p->isChecked())
                                checked = p->text();
                menu->close();
            });
            emit tree->customContextMenuRequested(tree->visualItemRect(rows.first()).center());
            return checked;
        };
        QCOMPARE(checkedPriority({pkg}), u"High"_s);
        QCOMPARE(checkedPriority({rowA}), u"Default"_s);
        QCOMPARE(checkedPriority({rowB}), u"Lowest"_s);
        QCOMPARE(checkedPriority({rowA, rowB}), u"-"_s);   // mixed: none checked
    }

    // Extract: a complete package, a complete set of a package with several, a loose one-part archive
    void extractOnlyWhatIsComplete()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        panel.resize(900, 300);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        const auto archive = [](qint64 id, const QString& name, const QString& set, bool part, qint64 pkg, const QString& package,
                                int state, int reason = 32) {
            QCborMap it = item(id, name, pkg, package, state);
            it.insert(u"archiveSet"_s, set);
            it.insert(u"archivePart"_s, part);
            it.insert(u"reason"_s, state == 8 ? reason : 0);
            it.insert(u"movePermille"_s, -1);
            it.insert(u"file"_s, QString(u"/nowhere/"_s + name));
            return it;
        };
        const auto enabled = [&](qint64 id, bool package = false) {
            tree->clearSelection();
            QTreeWidgetItem* row = nullptr;
            for (QTreeWidgetItemIterator it(tree); *it; ++it)
                if ((*it)->data(0, Qt::UserRole + 1).toLongLong() == id)
                    row = package ? (*it)->parent() : *it;
            if (!row)
                return -1;
            tree->expandAll();
            row->setSelected(true);
            int on = -1;
            QTimer::singleShot(0, [&on] {
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                if (!menu)
                    return;
                for (const QAction* a : menu->actions())
                    if (a->text() == u"Extract"_s)
                        on = a->isEnabled() ? 1 : 0;
                menu->close();
            });
            emit tree->customContextMenuRequested(tree->visualItemRect(row).center());
            return on;
        };
        // no package
        push(ipc, archive(1, u"one.zip"_s, u"one"_s, false, 0, {}, 8));
        push(ipc, archive(2, u"half.zip"_s, u"half"_s, false, 0, {}, 5));
        push(ipc, archive(3, u"split.part1.rar"_s, u"split"_s, true, 0, {}, 8));
        push(ipc, item(4, u"film.mkv"_s, 0, {}, 8));
        QCOMPARE(enabled(1), 1);
        QCOMPARE(enabled(2), 0);
        QCOMPARE(enabled(3), 0);
        QCOMPARE(enabled(4), 0);
        // one set in two parts: once both are there, not while it is being extracted
        push(ipc, archive(11, u"p.part1.rar"_s, u"p"_s, true, 5, u"P"_s, 8, 30));
        push(ipc, archive(12, u"p.part2.rar"_s, u"p"_s, true, 5, u"P"_s, 5));
        QCOMPARE(enabled(11), 0);
        QCOMPARE(enabled(11, true), 0);
        push(ipc, archive(12, u"p.part2.rar"_s, u"p"_s, true, 5, u"P"_s, 8, 30));
        QCOMPARE(enabled(12), 1);
        QCOMPARE(enabled(11, true), 1);
        push(ipc, archive(11, u"p.part1.rar"_s, u"p"_s, true, 5, u"P"_s, 8, 31));
        QCOMPARE(enabled(11, true), 0);
        // two sets: the complete one, although the other still loads
        push(ipc, archive(21, u"a.zip"_s, u"a"_s, false, 6, u"M"_s, 8));
        push(ipc, archive(22, u"b.zip"_s, u"b"_s, false, 6, u"M"_s, 5));
        QCOMPARE(enabled(21), 1);
        QCOMPARE(enabled(22), 0);
        QCOMPARE(enabled(21, true), 1);
    }

    // "Find links on ed3k" of a package or link: "Show more controls" only; the first entry says
    // what it follows
    void findMenuOverridesTheSwitch()
    {
        const bool ext = thePrefs.showExtControls();
        const auto restore = qScopeGuard([ext] { thePrefs.setShowExtControls(ext); });
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        panel.resize(900, 300);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        QCborMap a = item(1, u"a.mkv"_s, 2, u"Pack"_s);
        a.insert(u"packageFind"_s, -1);
        QCborMap b = item(2, u"b.mkv"_s, 2, u"Pack"_s);
        b.insert(u"packageFind"_s, -1);
        b.insert(u"find"_s, 1);
        push(ipc, a);
        push(ipc, b);
        QTRY_COMPARE(tree->topLevelItemCount(), 1);
        QTreeWidgetItem* pkg = tree->topLevelItem(0);
        QTRY_COMPARE(pkg->childCount(), 2);
        QTreeWidgetItem* rowA = pkg->child(0)->text(0) == u"a.mkv"_s ? pkg->child(0) : pkg->child(1);
        QTreeWidgetItem* rowB = rowA == pkg->child(0) ? pkg->child(1) : pkg->child(0);
        // the entries, the checked one with a *; empty: no such submenu
        const auto entries = [&](QTreeWidgetItem* row, QTreeWidgetItem* with = nullptr) {
            tree->clearSelection();
            row->setSelected(true);
            if (with)
                with->setSelected(true);
            QStringList out;
            QTimer::singleShot(0, [&out] {
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                if (!menu)
                    return;
                if (const auto* sub = menu->findChild<QMenu*>(QStringLiteral("hosterFindMenu")))
                    for (const QAction* e : sub->actions())
                        out << (e->isChecked() ? u"*"_s : QString()) + e->text();
                menu->close();
            });
            emit tree->customContextMenuRequested(tree->visualItemRect(row).center());
            return out;
        };
        thePrefs.setShowExtControls(false);
        QVERIFY(entries(rowA).isEmpty());
        thePrefs.setShowExtControls(true);
        QCOMPARE(entries(pkg), (QStringList{u"Global (On)"_s, u"On"_s, u"*Off"_s}));
        QCOMPARE(entries(rowA), (QStringList{u"*As its package (Off)"_s, u"On"_s, u"Off"_s}));
        QCOMPARE(entries(rowB), (QStringList{u"As its package (Off)"_s, u"*On"_s, u"Off"_s}));
        // links of packages that differ: neither "Global" nor one package's value
        QCborMap c = item(3, u"c.mkv"_s, 3, u"Other"_s);
        c.insert(u"packageFind"_s, 1);
        push(ipc, c);
        QTRY_COMPARE(tree->topLevelItemCount(), 2);
        pkg = tree->topLevelItem(0)->childCount() == 2 ? tree->topLevelItem(0) : tree->topLevelItem(1);
        QTreeWidgetItem* other = tree->topLevelItem(pkg == tree->topLevelItem(0) ? 1 : 0);
        rowA = pkg->child(0)->text(0) == u"a.mkv"_s ? pkg->child(0) : pkg->child(1);
        QTreeWidgetItem* rowC = other->childCount() > 0 ? other->child(0) : other;
        QCOMPARE(entries(rowA, rowC), (QStringList{u"*Default"_s, u"On"_s, u"Off"_s}));
    }

    // Number column: 1..n by id (order added), package = its first item, proxy rows blank, gaps close
    void numberColumnFollowsAddedOrder()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        constexpr int colNumber = 7;
        QCOMPARE(tree->headerItem()->text(colNumber), u"Number"_s);
        QCOMPARE(tree->header()->visualIndex(0), 0);           // name stays first
        QCOMPARE(tree->header()->visualIndex(colNumber), 7);   // fresh layout: behind Status (6, Remaining moved behind Speed)
        QVERIFY(!tree->header()->isSectionHidden(colNumber));
        QCborMap served = item((qint64(1) << 40) + 1, u"node.mkv"_s, (qint64(1) << 40) + 1, {});
        served.insert(QStringLiteral("served"), true);
        push(ipc, served);
        push(ipc, item(9, u"c.mkv"_s, 0, {}));
        push(ipc, item(5, u"b2.mkv"_s, 2, u"Pack"_s));
        push(ipc, item(3, u"a.mkv"_s, 0, {}));
        push(ipc, item(4, u"b1.mkv"_s, 2, u"Pack"_s));
        QHash<QString, QString> number;
        const auto collect = [&] {
            number.clear();
            for (int i = 0; i < tree->topLevelItemCount(); ++i) {
                QTreeWidgetItem* top = tree->topLevelItem(i);
                number.insert(top->text(0), top->text(colNumber));
                for (int c = 0; c < top->childCount(); ++c)
                    number.insert(top->child(c)->text(0), top->child(c)->text(colNumber));
            }
        };
        QTRY_VERIFY((collect(), number.value(u"c.mkv"_s) == u"4"_s));
        QCOMPARE(number.value(u"a.mkv"_s), u"1"_s);
        QCOMPARE(number.value(u"b1.mkv"_s), u"2"_s);
        QCOMPARE(number.value(u"b2.mkv"_s), u"3"_s);
        QCOMPARE(number.value(u"node.mkv"_s), QString());
        const QStringList keys = number.keys();
        const auto pack = std::ranges::find_if(keys, [](const QString& k) { return k.startsWith(u"Pack"_s); });
        QVERIFY(pack != keys.cend());
        QCOMPARE(number.value(*pack), u"2"_s);
        pushRemoved(ipc, 3);
        QTRY_VERIFY((collect(), number.value(u"c.mkv"_s) == u"3"_s));
        QCOMPARE(number.value(u"b1.mkv"_s), u"1"_s);
    }

    // "Show proxy downloads" (ext controls): blobs as read-only rows; one a node's row names shows there only
    void proxyCacheRowsFollowTheSwitch()
    {
        const bool ext = thePrefs.showExtControls();
        const bool was = theUiState.showHosterProxyCache();
        thePrefs.setShowExtControls(true);
        theUiState.setShowHosterProxyCache(false);
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        auto* box = panel.findChild<QCheckBox*>(QStringLiteral("hosterShowProxyCache"));
        QVERIFY(tree && box);
        const auto blob = [](const QString& link, const QString& name, bool whole, bool fetching, bool served) {
            return QCborMap{{QStringLiteral("link"), link},
                            {QStringLiteral("size"), qint64(10 << 20)},
                            {QStringLiteral("name"), name},
                            {QStringLiteral("host"), QStringLiteral("a.test")},
                            {QStringLiteral("held"), qint64(whole ? 10 << 20 : 4 << 20)},
                            {QStringLiteral("whole"), whole},
                            {QStringLiteral("fetching"), fetching},
                            {QStringLiteral("served"), served}};
        };
        const auto pushCache = [&ipc](const QCborArray& rows) {
            IpcMessage msg(IpcMsgType::PushProxyCache, 0);
            msg.append(QCborMap{{QStringLiteral("rows"), rows}});
            emit ipc.proxyCacheChanged(msg);
        };
        const QCborArray rows{blob(u"aa"_s, u"a.mkv"_s, false, true, false), blob(u"bb"_s, u"b.mkv"_s, false, false, false),
                              blob(u"cc"_s, u"c.mkv"_s, true, false, false), blob(u"dd"_s, u"d.mkv"_s, false, true, true)};
        pushCache(rows);
        QCOMPARE(tree->topLevelItemCount(), 0);   // switch off

        box->setChecked(true);
        QCOMPARE(tree->topLevelItemCount(), 1);
        QTreeWidgetItem* pkg = tree->topLevelItem(0);
        QCOMPARE(pkg->text(0), u"Proxy downloads"_s);
        QCOMPARE(pkg->childCount(), 3);   // d.mkv: its node's row
        QHash<QString, QString> status;
        for (int i = 0; i < pkg->childCount(); ++i) {
            status.insert(pkg->child(i)->text(0), pkg->child(i)->text(5));
            QCOMPARE(pkg->child(i)->text(6), u"proxy cache"_s);
        }
        QCOMPARE(status.value(u"a.mkv"_s), u"Fetching for the node"_s);
        QCOMPARE(status.value(u"b.mkv"_s), u"Partial, nobody asking"_s);
        QCOMPARE(status.value(u"c.mkv"_s), u"Complete"_s);

        // idle isn't paused: nothing to resume. A failed fetch tells why and counts as an error
        const auto hasButton = [&panel](const QString& text) {
            const auto buttons = panel.findChildren<QAbstractButton*>();
            return std::ranges::any_of(buttons, [&](const QAbstractButton* b) { return b->text() == text; });
        };
        QVERIFY(hasButton(u"Paused (0)"_s));
        QCborMap failed = blob(u"bb"_s, u"b.mkv"_s, false, false, false);
        failed.insert(u"error"_s, u"captcha"_s);
        failed.insert(u"held"_s, 0);
        QCborMap empty = blob(u"ee"_s, u"e.mkv"_s, false, false, false);
        empty.insert(u"held"_s, 0);
        pushCache(QCborArray{failed, empty, rows.at(2)});
        status.clear();
        for (int i = 0; i < pkg->childCount(); ++i)
            status.insert(pkg->child(i)->text(0), pkg->child(i)->text(5));
        QCOMPARE(status.value(u"b.mkv"_s), u"Failed: captcha not solved"_s);
        QCOMPARE(status.value(u"e.mkv"_s), u"Nothing fetched, nobody asking"_s);
        QVERIFY(hasButton(u"Paused (0)"_s));
        QVERIFY(hasButton(u"Error (1)"_s));

        pushCache(QCborArray{rows.at(2)});   // a and b evicted
        QCOMPARE(tree->topLevelItem(0)->childCount(), 1);

        box->setChecked(false);
        QCOMPARE(tree->topLevelItemCount(), 0);
        box->setChecked(true);
        thePrefs.setShowExtControls(false);
        panel.applyDisplayOptions();
        QCOMPARE(tree->topLevelItemCount(), 0);   // ext controls off: no cache rows
        thePrefs.setShowExtControls(ext);
        theUiState.setShowHosterProxyCache(was);
    }

    // The switch takes links fetched for nodes too; several links of one node are a package in "Proxy downloads"
    void servedRowsFollowTheSwitch()
    {
        const bool ext = thePrefs.showExtControls();
        const bool was = theUiState.showHosterProxyCache();
        const auto restore = qScopeGuard([=] {
            thePrefs.setShowExtControls(ext);
            theUiState.setShowHosterProxyCache(was);
        });
        thePrefs.setShowExtControls(true);
        theUiState.setShowHosterProxyCache(true);
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        auto* box = panel.findChild<QCheckBox*>(QStringLiteral("hosterShowProxyCache"));
        QVERIFY(tree && box);
        constexpr qint64 base = qint64(1) << 40;
        const auto served = [](qint64 id, const QString& name, qint64 pkg) {
            QCborMap it = item(id, name, pkg, {});
            it.insert(u"served"_s, true);
            it.insert(u"nodeName"_s, u"Bob"_s);
            return it;
        };
        const auto top = [tree](const QString& name) -> QTreeWidgetItem* {
            for (int i = 0; i < tree->topLevelItemCount(); ++i)
                if (tree->topLevelItem(i)->text(0) == name)
                    return tree->topLevelItem(i);
            return nullptr;
        };
        push(ipc, item(1, u"own.mkv"_s, 0, {}));
        push(ipc, served(base + 1, u"a.mkv"_s, 0));
        QTRY_VERIFY(top(u"Proxy downloads"_s));
        QTreeWidgetItem* root = top(u"Proxy downloads"_s);
        QCOMPARE(tree->topLevelItemCount(), 2);
        QVERIFY(!root->icon(0).isNull());
        QCOMPARE(root->childCount(), 1);
        QCOMPARE(root->child(0)->text(0), u"a.mkv"_s);   // a single file: no package

        // the node asks for a second link: both move into its package
        push(ipc, served(base + 1, u"a.mkv"_s, base + 1));
        push(ipc, served(base + 2, u"b.mkv"_s, base + 1));
        QTRY_COMPARE(root->text(5), u"Downloading, 0 of 2 complete"_s);
        QCOMPARE(root->childCount(), 1);
        QCOMPARE(root->child(0)->text(0), u"Hoster proxy for Bob"_s);
        QCOMPARE(root->child(0)->childCount(), 2);
        QCOMPARE(root->data(1, Qt::UserRole).toLongLong(), 200);

        box->setChecked(false);
        QCOMPARE(tree->topLevelItemCount(), 1);
        QVERIFY(top(u"own.mkv"_s));
        // pushes while hidden: not shown, but there once switched on
        push(ipc, served(base + 3, u"c.mkv"_s, base + 1));
        pushRemoved(ipc, base + 1);
        QCOMPARE(tree->topLevelItemCount(), 1);
        box->setChecked(true);
        root = top(u"Proxy downloads"_s);
        QVERIFY(root);
        QCOMPARE(root->child(0)->childCount(), 2);

        // the last ones go: no empty package stays
        pushRemoved(ipc, base + 2);
        pushRemoved(ipc, base + 3);
        QTRY_COMPARE(tree->topLevelItemCount(), 1);
    }

    void proxyItemsTellWhereTheyStand()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        QCborMap it = item(1, QStringLiteral("a.mkv"), 0, {}, 4);
        it.insert(QStringLiteral("viaProxy"), true);
        it.insert(QStringLiteral("reason"), 42);   // ProxyOverPrice
        it.insert(QStringLiteral("reasonArg"), QStringLiteral("2500000"));
        push(ipc, it);
        QCOMPARE(tree->topLevelItemCount(), 1);
        QVERIFY(tree->topLevelItem(0)->text(5).contains(HosterProxyDialog::creditsText(2'500'000)));
        QCOMPARE(tree->topLevelItem(0)->text(6), QStringLiteral("credit proxy"));
        // done and not proven: said so
        it = item(1, QStringLiteral("a.mkv"), 0, {}, 8, 100, 100);
        it.insert(QStringLiteral("viaProxy"), true);
        it.insert(QStringLiteral("unverified"), true);
        push(ipc, it);
        QVERIFY(tree->topLevelItem(0)->text(5).contains(QStringLiteral("not verified")));
        // every reason the core sends has words (40-54: proxies)
        for (int reason = 40; reason <= 54; ++reason) {
            it = item(2, QStringLiteral("b.bin"), 0, {}, 3);
            it.insert(QStringLiteral("viaProxy"), true);
            it.insert(QStringLiteral("reason"), reason);
            it.insert(QStringLiteral("reasonArg"), QStringLiteral("2"));
            push(ipc, it);
            const auto rows = tree->findItems(QStringLiteral("b.bin"), Qt::MatchExactly);
            QCOMPARE(rows.size(), 1);
            QVERIFY2(rows.first()->text(5).contains(QLatin1String(": ")), qPrintable(QString::number(reason)));
        }
    }
    /// The bottom bar says where a proxy download stands, also a paused one
    void proxyFeedbackInBottomBar()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* label = panel.findChild<QLabel*>(QStringLiteral("proxyFeedback"));
        QVERIFY(label);
        push(ipc, item(1, QStringLiteral("a.mkv"), 0, {}, 7));
        QVERIFY(label->text().isEmpty());
        QCborMap it = item(1, QStringLiteral("a.mkv"), 0, {}, 7);
        it.insert(QStringLiteral("viaProxy"), true);
        push(ipc, it);
        QVERIFY(label->text().contains(QStringLiteral("a.mkv: Paused")));
        it.insert(QStringLiteral("state"), 4);
        it.insert(QStringLiteral("reason"), 41);   // ProxyNone
        push(ipc, it);
        QVERIFY(label->text().contains(QStringLiteral("No premium uploader")));
        // another one moves: it is told about; the selected one wins
        QCborMap b = item(2, QStringLiteral("b.mkv"), 0, {}, 4);
        b.insert(QStringLiteral("viaProxy"), true);
        b.insert(QStringLiteral("reason"), 40);
        push(ipc, b);
        QVERIFY(label->text().startsWith(QStringLiteral("b.mkv")));
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        tree->findItems(QStringLiteral("a.mkv"), Qt::MatchExactly).first()->setSelected(true);
        QVERIFY(label->text().startsWith(QStringLiteral("a.mkv")));
        panel.setCreditStatus(QCborMap{{QStringLiteral("configured"), true}, {QStringLiteral("balance"), qint64(1'000'000)}});
        shoot(&panel, QStringLiteral("hoster-proxy-feedback.png"));
        pushRemoved(ipc, 1);
        pushRemoved(ipc, 2);
        QVERIFY(label->text().isEmpty());
    }
    void highSpeedCreditsCounter()
    {
        HosterPanel panel;
        const auto labels = panel.findChildren<QLabel*>();
        const auto it = std::ranges::find_if(labels, [](QLabel* l) { return dynamic_cast<HighSpeedCreditsLabel*>(l); });
        QVERIFY(it != labels.end());
        QLabel* label = *it;
        QVERIFY(label->isHidden());   // no ed3k node
        panel.setCreditStatus(QCborMap{{QStringLiteral("balance"), qint64(-1)}});
        QVERIFY(!label->isHidden());
        QVERIFY(label->text().endsWith(u'-'));   // not read
        panel.setCreditStatus(QCborMap{{QStringLiteral("configured"), true},
                                       {QStringLiteral("balance"), qint64(1'234'590'000)}});
        QVERIFY(!label->isHidden());
        QVERIFY(label->text().endsWith(QLocale().toString(1234.5, 'f', 1)));   // rounded down
        // the tip's 2nd row: earned and spent, not settled yet
        const QString zero = QLocale().toString(0.0, 'f', 1);
        QCOMPARE(label->toolTip().section(u'\n', 1, 1), QStringLiteral("Pending: %1 earned, %1 spent").arg(zero));
        panel.setCreditStatus(QCborMap{{QStringLiteral("configured"), true}, {QStringLiteral("balance"), qint64(0)},
                                       {QStringLiteral("pending"), qint64(560'000'000)}, {QStringLiteral("coin"), 1},
                                       {QStringLiteral("pendingReceipts"), 3}});
        QCOMPARE(label->toolTip().section(u'\n', 1, 1),
                 QStringLiteral("Pending: %1 earned, %2 spent").arg(QLocale().toString(560.0, 'f', 1), zero));
        QCOMPARE(label->toolTip().section(u'\n', 2, 2), QStringLiteral("No gas: a peer is asked to settle them"));
        // the counter: balance and what is pending, earned less spent
        QVERIFY(label->text().endsWith(QStringLiteral("(+%1 pending)").arg(QLocale().toString(560.0, 'f', 1))));
        // PushEd3kCredits merges into the status
        panel.setCreditCounters(QCborMap{{QStringLiteral("pending"), qint64(1'000'000)}, {QStringLiteral("spent"), qint64(3'500'000)},
                                         {QStringLiteral("coin"), 2}, {QStringLiteral("nextSettle"),
                                         QDateTime::currentSecsSinceEpoch() + 14 * 3600}});
        QVERIFY(label->text().endsWith(QStringLiteral("(\u2212%1 pending)").arg(QLocale().toString(2.5, 'f', 1))));
        QCOMPARE(label->toolTip().section(u'\n', 2, 2), QStringLiteral("Next settlement in about 14 h"));
        // a downloader at the weekly limit: said in the tip, gone with the next week
        const qint64 weekEnd = 1'798'675'200;
        panel.setCreditCounters(QCborMap{{QStringLiteral("cappedPeers"), 1}, {QStringLiteral("weekEnd"), weekEnd}});
        QCOMPARE(label->toolTip().section(u'\n', 2, 2),
                 QStringLiteral("Clients at the weekly limit of 10 GiB: 1. Uploads to them earn no credits until %1.")
                     .arg(QLocale().toString(QDateTime::fromSecsSinceEpoch(weekEnd), QLocale::ShortFormat)));
        panel.setCreditCounters(QCborMap{{QStringLiteral("cappedPeers"), 0}});
        QVERIFY(!label->toolTip().contains(QStringLiteral("weekly limit")));
        // nothing pending: the balance alone
        panel.setCreditCounters(QCborMap{{QStringLiteral("pending"), qint64(0)}, {QStringLiteral("spent"), qint64(0)}});
        QVERIFY(label->text().endsWith(zero));
        QCOMPARE(HighSpeedCreditsLabel::counterText(1'234'590'000, 56'000'000),
                 QStringLiteral("HighSpeed Credits:   %1 (+%2 pending)").arg(QLocale().toString(1234.5, 'f', 1), QLocale().toString(56.0, 'f', 1)));
        panel.setCreditStatus({});
        QVERIFY(label->isHidden());
    }
    void proxyDetailsListTheProxies()
    {
        HosterProxyDialog dlg(nullptr, 1, QStringLiteral("a.mkv"));
        dlg.apply(QCborMap{{QStringLiteral("spent"), qint64(8'000'000)},
                           {QStringLiteral("spentToday"), qint64(9'000'000)},
                           {QStringLiteral("disputes"), 1},
                           {QStringLiteral("proxies"),
                            QCborArray{QCborMap{{QStringLiteral("node"), QStringLiteral("0123456789abcdef0123456789abcdef")},
                                                {QStringLiteral("state"), QStringLiteral("turn")},
                                                {QStringLiteral("pieces"), 2},
                                                {QStringLiteral("price"), qint64(1'500'000)},
                                                {QStringLiteral("paid"), qint64(8'000'000)},
                                                {QStringLiteral("sampled"), true}},
                                       QCborMap{{QStringLiteral("node"), QStringLiteral("ff")},
                                                {QStringLiteral("state"), QStringLiteral("dropped")},
                                                {QStringLiteral("note"), QStringLiteral("why")}}}}});
        auto* tree = dlg.findChild<QTreeWidget*>();
        QVERIFY(tree);
        QCOMPARE(tree->topLevelItemCount(), 2);
        QCOMPARE(tree->topLevelItem(0)->text(0), QStringLiteral("01234567"));
        QCOMPARE(tree->topLevelItem(0)->text(2), QStringLiteral("2"));
        QCOMPARE(tree->topLevelItem(0)->text(5), HosterProxyDialog::creditsText(8'000'000));
        QCOMPARE(tree->topLevelItem(1)->toolTip(1), QStringLiteral("why"));
        dlg.apply(QCborMap{});
        QCOMPARE(tree->topLevelItemCount(), 0);
    }
    void packagesHoldTheirItems()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);

        push(ipc, item(1, QStringLiteral("part1.rar"), 7, QStringLiteral("Release")));
        push(ipc, item(2, QStringLiteral("part2.rar"), 7, QStringLiteral("Release"), 8, 100, 100,
                       QStringLiteral("b.test")));
        push(ipc, item(3, QStringLiteral("movie.mkv"), 0, {}));
        QCOMPARE(tree->topLevelItemCount(), 2);   // one package, one plain item

        QTreeWidgetItem* pkg = nullptr;
        for (int i = 0; i < tree->topLevelItemCount(); ++i)
            if (tree->topLevelItem(i)->childCount() > 0)
                pkg = tree->topLevelItem(i);
        QVERIFY(pkg);
        QCOMPARE(pkg->text(0), QStringLiteral("Release"));
        QCOMPARE(pkg->childCount(), 2);
        QVERIFY(!pkg->isExpanded());   // packages start collapsed
        QVERIFY(!pkg->icon(0).isNull());
        QVERIFY(!pkg->child(0)->icon(0).isNull());   // the file's type, as the Transfer window
        QTRY_COMPARE(pkg->text(1), formatByteSize(200));   // the summary is paced (slow Debug build: >0 ms)
        QCOMPARE(pkg->text(2), QStringLiteral("75.0%"));
        QVERIFY(pkg->text(4).contains(QStringLiteral("a.test")));
        QVERIFY(pkg->text(4).contains(QStringLiteral("b.test")));
        QVERIFY(pkg->text(5).contains(HosterPanel::tr("%1 of %2 complete").arg(1).arg(2)));
        shoot(&panel, QStringLiteral("hoster-packages.png"));

        // an item that leaves for top level, then the last one: the package row goes
        push(ipc, item(1, QStringLiteral("part1.rar"), 0, {}));
        QCOMPARE(pkg->childCount(), 1);
        QCOMPARE(tree->topLevelItemCount(), 3);
        pushRemoved(ipc, 2);
        QTRY_COMPARE(tree->topLevelItemCount(), 2);
        for (int i = 0; i < tree->topLevelItemCount(); ++i)
            QCOMPARE(tree->topLevelItem(i)->childCount(), 0);
    }

    /// Thousands of new rows in a burst (link checks at start) sort once, not per row: the GUI hung
    void aBurstOfNewRowsSortsOnce()
    {
        theUiState.setHosterFilter(0);
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        tree->sortByColumn(0, Qt::AscendingOrder);
        constexpr int kRows = 3000;
        QElapsedTimer timer;
        timer.start();
        for (int i = 1; i <= kRows; ++i)
            emitItem(ipc, item(i, QStringLiteral("file %1.rar").arg((i * 7919) % 10007, 5, 10, QLatin1Char('0')), 7,
                           QStringLiteral("Release")));
        QCoreApplication::processEvents();
        QVERIFY2(timer.elapsed() < 10000, qPrintable(QStringLiteral("%1 ms").arg(timer.elapsed())));
        QVERIFY(tree->isSortingEnabled());
        QCOMPARE(tree->topLevelItemCount(), 1);
        QTreeWidgetItem* pkg = tree->topLevelItem(0);
        QCOMPARE(pkg->childCount(), kRows);
        for (int i = 1; i < kRows; ++i)
            QVERIFY(pkg->child(i - 1)->text(0) <= pkg->child(i)->text(0));
        QCOMPARE(pkg->text(1), formatByteSize(100 * kRows));
    }

    /// The same when every row comes in a loop turn of its own, as over a socket: totals, counts
    /// and the sort went over all rows per turn
    void rowsOfManyLoopTurnsAreSummedTogether()
    {
        theUiState.setHosterFilter(0);
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        tree->sortByColumn(0, Qt::AscendingOrder);
        constexpr int kRows = 3000;
        QElapsedTimer timer;
        timer.start();
        for (int i = 1; i <= kRows; ++i) {
            emitItem(ipc, item(i, QStringLiteral("file %1.rar").arg((i * 7919) % 10007, 5, 10, QLatin1Char('0')), 7,
                               QStringLiteral("Release")));
            QCoreApplication::processEvents();
        }
        qInfo("%lld ms", static_cast<long long>(timer.elapsed()));
        QVERIFY2(timer.elapsed() < eMule::testing::timeLimitMs(3000), qPrintable(QStringLiteral("%1 ms").arg(timer.elapsed())));
        QTRY_VERIFY(tree->isSortingEnabled());
        QTreeWidgetItem* pkg = tree->topLevelItem(0);
        QTRY_COMPARE(pkg->text(1), formatByteSize(100 * kRows));
        for (int i = 1; i < kRows; ++i)
            QVERIFY(pkg->child(i - 1)->text(0) <= pkg->child(i)->text(0));
    }

    /// Sorted by a live column: progress pushes sort a burst once, not the tree per push
    void progressPushesSortTogether()
    {
        theUiState.setHosterFilter(0);
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        constexpr int kRows = 500;
        const auto withSpeed = [](int i, int round) {
            QCborMap m = item(i, QStringLiteral("file %1.rar").arg(i), 0, {});
            m[QStringLiteral("speed")] = qint64((i * 7919LL * round) % 10007);
            return m;
        };
        for (int i = 1; i <= kRows; ++i)
            emitItem(ipc, withSpeed(i, 1));
        tree->sortByColumn(3, Qt::AscendingOrder);
        QTRY_VERIFY(tree->isSortingEnabled());
        QSignalSpy sorts(tree->model(), &QAbstractItemModel::layoutChanged);
        for (int i = 1; i <= kRows; ++i)
            emitItem(ipc, withSpeed(i, 2));
        QCoreApplication::processEvents();
        QTRY_VERIFY(tree->isSortingEnabled());
        QVERIFY2(sorts.count() <= 2, qPrintable(QString::number(sorts.count())));
        for (int i = 1; i < kRows; ++i)
            QVERIFY(tree->topLevelItem(i - 1)->data(3, Qt::UserRole).toLongLong()
                    <= tree->topLevelItem(i)->data(3, Qt::UserRole).toLongLong());

        // sorted by name: nothing moves, nothing sorts
        tree->sortByColumn(0, Qt::AscendingOrder);
        sorts.clear();
        for (int i = 1; i <= kRows; ++i)
            emitItem(ipc, withSpeed(i, 3));
        QVERIFY(tree->isSortingEnabled());
        QCoreApplication::processEvents();
        QCOMPARE(sorts.count(), 0);
    }

    /// The status filter row hides rows of other states; a package shows while an item does
    void statusFilterHidesRows()
    {
        theUiState.setHosterFilter(0);
        theUiState.setShowHosterStatusFilter(true);
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        push(ipc, item(1, QStringLiteral("a.rar"), 7, QStringLiteral("Release"), 5));    // downloading
        push(ipc, item(2, QStringLiteral("b.rar"), 7, QStringLiteral("Release"), 8));    // complete
        push(ipc, item(3, QStringLiteral("c.mkv"), 0, {}, 7));                           // paused
        push(ipc, item(4, QStringLiteral("d.mkv"), 0, {}, 12));                          // failed

        const auto button = [&panel](const QString& name) -> QToolButton* {
            for (auto* b : panel.findChildren<QToolButton*>())
                if (b->text().startsWith(name + QStringLiteral(" (")))
                    return b;
            return nullptr;
        };
        QToolButton* complete = button(HosterPanel::tr("Complete"));
        QVERIFY(complete);
        QTRY_COMPARE(complete->text(), HosterPanel::tr("Complete") + QStringLiteral(" (1)"));   // counts are paced
        QCOMPARE(button(HosterPanel::tr("All"))->text(), HosterPanel::tr("All") + QStringLiteral(" (4)"));

        const auto visibleNames = [tree] {
            QStringList out;
            for (QTreeWidgetItemIterator it(tree); *it; ++it)
                if (!(*it)->isHidden() && (!(*it)->parent() || !(*it)->parent()->isHidden()))
                    out << (*it)->text(0);
            out.sort();
            return out;
        };
        complete->click();
        QCOMPARE(visibleNames(), (QStringList{QStringLiteral("Release"), QStringLiteral("b.rar")}));
        QCOMPARE(theUiState.hosterFilter(), 2);
        button(HosterPanel::tr("Error"))->click();
        QCOMPARE(visibleNames(), QStringList{QStringLiteral("d.mkv")});

        // a state change moves the row in or out
        push(ipc, item(3, QStringLiteral("c.mkv"), 0, {}, 12));
        QCOMPARE(visibleNames(), (QStringList{QStringLiteral("c.mkv"), QStringLiteral("d.mkv")}));

        // the row off in Display options: everything shows, the choice is kept
        theUiState.setShowHosterStatusFilter(false);
        panel.applyDisplayOptions();
        QCOMPARE(visibleNames().size(), 5);
        QCOMPARE(theUiState.hosterFilter(), 5);
        theUiState.setShowHosterStatusFilter(true);
        panel.applyDisplayOptions();
        QCOMPARE(visibleNames().size(), 2);
        theUiState.setHosterFilter(0);
    }

    /// a done file on an unplugged disk: no 100 %, under Error, its package tells too
    void missingFilesAreNotComplete()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        QCborMap gone = item(1, QStringLiteral("a.mkv"), 7, QStringLiteral("Release"), 8);
        gone.insert(QStringLiteral("missing"), QStringLiteral("/Volumes/WD/in"));
        push(ipc, gone);
        QTRY_COMPARE(tree->topLevelItemCount(), 1);
        QTreeWidgetItem* pkg = tree->topLevelItem(0);
        QTreeWidgetItem* row = pkg->child(0);
        QVERIFY(row);
        QCOMPARE(row->data(2, Qt::UserRole).toDouble(), 0.0);
        QVERIFY(row->text(5).contains(QDir::toNativeSeparators(QStringLiteral("/Volumes/WD/in"))));
        QTRY_VERIFY(pkg->text(5).startsWith(HosterPanel::tr("Files missing")));
        QCOMPARE(pkg->data(2, Qt::UserRole).toDouble(), 0.0);
        // back
        push(ipc, item(1, QStringLiteral("a.mkv"), 7, QStringLiteral("Release"), 8));
        QCOMPARE(row->data(2, Qt::UserRole).toDouble(), 100.0);
        QTRY_COMPARE(pkg->text(5), HosterPanel::tr("Complete"));
    }

    /// Esc clears the selection, as on the Transfer list; with none it travels on
    void escapeDeselects()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        push(ipc, item(1, QStringLiteral("a.bin"), 0, {}));
        push(ipc, item(2, QStringLiteral("b.bin"), 0, {}));
        tree->selectAll();
        QCOMPARE(tree->selectedItems().size(), 2);
        QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QApplication::sendEvent(tree, &esc);
        QVERIFY(esc.isAccepted());
        QVERIFY(tree->selectedItems().isEmpty());
        QKeyEvent again(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QApplication::sendEvent(tree, &again);
        QVERIFY(tree->selectedItems().isEmpty());
    }

    /// the bar: Add Links (the text box) and Open DLC, beside the engine's version
    void barHasAddLinksAndOpenDlc()
    {
        HosterPanel panel;
        QStringList texts;
        for (auto* b : panel.findChildren<QPushButton*>())
            texts << b->text();
        QVERIFY2(texts.contains(HosterPanel::tr("Add Links...")), qPrintable(texts.join(u'|')));
        QVERIFY2(texts.contains(HosterPanel::tr("Open DLC...")), qPrintable(texts.join(u'|')));
    }

    /// every tab has the sidebar; its buttons follow the selection; closing one closes all
    void sidebarOnEveryTab()
    {
        theUiState.setHosterFilter(0);
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        pushStatus(ipc, true, false, true);   // Link Grabber on
        const auto bars = panel.findChildren<ActionSidebar*>();
        QCOMPARE(bars.size(), panel.findChild<QTabWidget*>()->count());

        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        auto* bar = tree->parentWidget()->findChild<ActionSidebar*>();
        QVERIFY(bar);
        const auto action = [bar](const QString& text) -> QAction* {
            for (QAction* a : bar->actions())
                if (a->text() == text)
                    return a;
            return nullptr;
        };
        QCOMPARE(bar->actions().first()->text(), HosterPanel::tr("Add Links..."));
        push(ipc, item(1, QStringLiteral("a.rar"), 0, {}, 5));   // downloading
        push(ipc, item(2, QStringLiteral("b.rar"), 0, {}, 7));   // paused
        QAction* pause = action(HosterPanel::tr("&Pause"));
        QAction* resume = action(HosterPanel::tr("&Resume"));
        QVERIFY(pause && resume);
        QVERIFY(!pause->isEnabled() && !resume->isEnabled());
        const auto select = [tree](const QString& name) {
            tree->clearSelection();
            tree->findItems(name, Qt::MatchExactly | Qt::MatchRecursive).first()->setSelected(true);
        };
        select(QStringLiteral("a.rar"));
        QVERIFY(pause->isEnabled() && !resume->isEnabled());
        select(QStringLiteral("b.rar"));
        QVERIFY(!pause->isEnabled() && resume->isEnabled());
        push(ipc, item(2, QStringLiteral("b.rar"), 0, {}, 5));   // resumed: no new selection
        QTRY_VERIFY(pause->isEnabled() && !resume->isEnabled());

        shoot(&panel, QStringLiteral("hoster-sidebar.png"));
        bar->setClosed(true);
        QVERIFY(std::ranges::all_of(bars, [](const ActionSidebar* b) { return b->isHidden(); }));
        bar->setClosed(false);
        QVERIFY(std::ranges::none_of(bars, [](const ActionSidebar* b) { return b->isHidden(); }));
    }

    /// Transfers and Torrents: Connect below Find, "Show more controls" only
    void sidebarConnect()
    {
        const auto restore = qScopeGuard([ext = thePrefs.showExtControls()] { thePrefs.setShowExtControls(ext); });
        thePrefs.setShowExtControls(false);
        QTreeWidget list;
        ActionSidebar bar(QStringLiteral("test"), nullptr);
        bar.addFind(&list);
        QAction* connectAction = bar.addConnect(QStringLiteral("Connect"));
        QCOMPARE(bar.actions().last(), connectAction);
        QAction* separator = bar.actions().at(bar.actions().size() - 2);
        QVERIFY(separator->isSeparator());
        QVERIFY(!connectAction->isVisible() && !separator->isVisible());

        thePrefs.setShowExtControls(true);
        bar.applyExtControls();
        QVERIFY(connectAction->isVisible() && separator->isVisible());

        const qint64 key = connectAction->icon().cacheKey();
        bar.setConnectState(ActionSidebar::ConnectState::Disconnect, QStringLiteral("Disconnect"));
        QCOMPARE(connectAction->text(), QStringLiteral("Disconnect"));
        QVERIFY(connectAction->icon().cacheKey() != key);
    }

    /// a container's links: several packages listed with their names, one package editable
    void containerLinksAsk()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        const auto link = [](const QString& url, const QString& name, const QString& pkg) {
            return QCborMap{{QStringLiteral("url"), url}, {QStringLiteral("name"), name}, {QStringLiteral("package"), pkg},
                            {QStringLiteral("passwords"), QCborArray{QStringLiteral("pw")}}};
        };
        int rows = -1;
        QStringList texts;
        QString packageName = QStringLiteral("<none>");
        QString title;
        const auto inspect = [&] {
            auto* dlg = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dlg)
                return;
            title = dlg->windowTitle();
            auto* list = dlg->findChild<QListWidget*>();
            rows = list ? list->count() : -1;
            texts.clear();
            for (int i = 0; list && i < list->count(); ++i)
                texts << list->item(i)->text();
            if (auto* edit = dlg->findChild<QLineEdit*>())
                packageName = edit->text();
            dlg->reject();
        };
        const auto send = [&ipc](const QCborArray& links) {
            IpcMessage msg(IpcMsgType::PushHosterLinks, 0);
            msg.append(qint64(0));
            msg.append(links);
            msg.append(QCborMap{{QStringLiteral("token"), qint64(1)}, {QStringLiteral("fileName"), QStringLiteral("set.dlc")}});
            emit ipc.hosterLinksExpanded(msg);
            QCoreApplication::processEvents();   // the dialog opens queued
        };

        QTimer::singleShot(50, inspect);
        send({link(QStringLiteral("https://a.test/1"), QStringLiteral("one.rar"), QStringLiteral("Pkg A")),
              link(QStringLiteral("https://a.test/2"), QStringLiteral("two.rar"), QStringLiteral("Pkg B"))});
        QCOMPARE(rows, 2);
        QCOMPARE(title, HosterPanel::tr("Links of %1").arg(QStringLiteral("set.dlc")));
        QVERIFY2(texts.first().startsWith(QStringLiteral("[Pkg A] one.rar")), qPrintable(texts.first()));
        QCOMPARE(packageName, QStringLiteral("set"));   // a container file: its name, even with several packages

        QTimer::singleShot(50, inspect);
        send({link(QStringLiteral("https://a.test/1"), QStringLiteral("one.rar"), QStringLiteral("Pkg A"))});
        QCOMPARE(rows, 1);
        QCOMPARE(texts.first(), QStringLiteral("one.rar"));
        QCOMPARE(packageName, QStringLiteral("set"));   // one package: still the file's name

        // no package in the container: the file's name
        packageName.clear();
        QTimer::singleShot(50, inspect);
        send({QCborMap{{QStringLiteral("url"), QStringLiteral("https://a.test/3")}}});
        QCOMPARE(packageName, QStringLiteral("set"));
    }

    /// no links: a box saying why, worded by code
    void containerFailureWarns()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        QString text;
        // polled: a box that opens late must not stay on a real screen (it once did)
        QTimer closer;
        closer.setInterval(10);
        connect(&closer, &QTimer::timeout, this, [&] {
            // not activeModalWidget(): null when the app has no focus (run from a terminal)
            for (QWidget* w : QApplication::topLevelWidgets())
                if (auto* box = qobject_cast<QMessageBox*>(w); box && box->isVisible()) {
                    text = box->text();
                    box->reject();
                    closer.stop();
                    return;
                }
        });
        closer.start();
        IpcMessage msg(IpcMsgType::PushHosterLinks, 0);
        msg.append(qint64(0));
        msg.append(QCborArray{});
        msg.append(QCborMap{{QStringLiteral("fileName"), QStringLiteral("x.dlc")}, {QStringLiteral("code"), QStringLiteral("limit")},
                            {QStringLiteral("text"), QStringLiteral("Server claims: DLC Limit reached.")}});
        emit ipc.hosterLinksExpanded(msg);
        QTRY_VERIFY_WITH_TIMEOUT(!text.isEmpty(), 5000);   // the box opens queued
        QVERIFY2(text.startsWith(QStringLiteral("x.dlc: ")), qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("too many")), qPrintable(text));
    }

    /// a .dlc dragged over the list: the list takes no drops, the panel does (Torrents and
    /// Usenet take .torrent and .nzb the same way); other files are not taken
    void dropOnListReachesPanel()
    {
        HosterPanel panel;
        panel.resize(600, 300);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel));
        auto* tree = panel.findChild<QTreeWidget*>(QStringLiteral("hosterList"));
        QVERIFY(tree);
        QTemporaryDir tmp;
        const QString dlc = tmp.filePath(QStringLiteral("set.DLC"));
        const QString txt = tmp.filePath(QStringLiteral("notes.txt"));
        for (const QString& p : {dlc, txt}) {
            QFile f(p);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("x");
        }
        const auto accepted = [&](const QString& path) {
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(path)});
#if QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)
            const QPointF at(tree->viewport()->rect().center());
#else
            const QPoint at = tree->viewport()->rect().center();   // QPointF from Qt 6.12 on
#endif
            QDragEnterEvent ev(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QApplication::sendEvent(tree->viewport(), &ev);
            return ev.isAccepted();
        };
        QVERIFY(accepted(dlc));
        QVERIFY(!accepted(txt));
    }

    /// an extraction that ends wanting a password asks once per package; rows loaded wanting
    /// one do not (the menu's Set Password covers them)
    void passwordAskedOnceWhenExtractionWantsOne()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        const auto with = [](qint64 id, int reason) {
            QCborMap it = item(id, QStringLiteral("p%1.rar").arg(id), 7, QStringLiteral("Pack"), 8);   // Complete
            it.insert(QStringLiteral("reason"), reason);
            return it;
        };
        const auto dialogs = [] {
            QList<QInputDialog*> open;
            for (QWidget* w : QApplication::topLevelWidgets())
                if (auto* d = qobject_cast<QInputDialog*>(w); d && d->isVisible())
                    open << d;
            return open;
        };
        push(ipc, with(1, 34));   // first seen wanting one
        push(ipc, with(2, 31));
        push(ipc, with(3, 31));
        QCoreApplication::processEvents();
        QVERIFY(dialogs().isEmpty());
        push(ipc, with(2, 34));
        push(ipc, with(3, 34));   // same package: the open dialog stays the only one
        QTRY_COMPARE(dialogs().size(), 1);
        QCoreApplication::processEvents();
        QCOMPARE(dialogs().size(), 1);
        QVERIFY(dialogs().first()->labelText().contains(QStringLiteral("Pack")));
        QCOMPARE(dialogs().first()->textEchoMode(), QLineEdit::Password);
        dialogs().first()->reject();
        QTRY_VERIFY(dialogs().isEmpty());
    }

    // the box's own reject ran before the button's slot: "Skip hoster" arrived as a plain skip
    void puzzleSkipHosterSendsFlag()
    {
        for (const QString& label : {QStringLiteral("Skip hoster"), QStringLiteral("Skip")}) {
            HosterPuzzleDialog dlg({}, QStringLiteral("a.test"), QStringLiteral("f.bin"), {}, 60);
            int calls = 0;
            bool skipHoster = false;
            connect(&dlg, &HosterPuzzleDialog::answered, this, [&](const QString& text, bool flag) {
                ++calls;
                skipHoster = flag;
                QVERIFY(text.isEmpty());
            });
            QPushButton* button = nullptr;
            for (auto* b : dlg.findChildren<QPushButton*>())
                if (b->text() == label)
                    button = b;
            QVERIFY(button);
            button->click();
            QCOMPARE(calls, 1);
            QCOMPARE(skipHoster, label == QLatin1String("Skip hoster"));
        }
    }

    /// a captcha page for a login: browser button, pasted response; ended elsewhere: nothing sent
    void puzzleBrowserPage()
    {
        const QUrl page(QStringLiteral("https://a.test/api/v2/reCaptcha.html?id=1"));
        HosterPuzzleDialog dlg({}, QStringLiteral("a.test"), {}, {}, 60, nullptr, page, QStringLiteral("me"));
        const auto buttons = dlg.findChildren<QPushButton*>();
        QVERIFY(std::ranges::any_of(buttons, [](QPushButton* b) { return b->text() == QLatin1String("Open Browser"); }));
        QString got;
        connect(&dlg, &HosterPuzzleDialog::answered, this, [&](const QString& text, bool) { got = text; });
        dlg.show();
        shoot(&dlg, QStringLiteral("puzzle-page.png"));
        dlg.findChild<QLineEdit*>()->setText(QStringLiteral(" 03AGdBq "));
        dlg.accept();
        QCOMPARE(got, QStringLiteral("03AGdBq"));
        // an image puzzle, or a page that is no https: no button
        HosterPuzzleDialog plain({}, QStringLiteral("a.test"), {}, {}, 60, nullptr, QUrl(QStringLiteral("file:///etc/hosts")));
        const auto none = plain.findChildren<QPushButton*>();
        QVERIFY(std::ranges::none_of(none, [](QPushButton* b) { return b->text() == QLatin1String("Open Browser"); }));
        int calls = 0;
        connect(&plain, &HosterPuzzleDialog::answered, this, [&] { ++calls; });
        plain.closeSilently();
        QCOMPARE(calls, 0);
    }

    /// the Link Grabber switch: a second tab beside Downloads; off, no tab bar at all
    void grabberTabFollowsStatus()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* tabs = panel.findChild<QTabWidget*>();
        QVERIFY(tabs);
#ifdef EMULE_HAVE_HOSTER_UPLOAD
        constexpr int base = 2;   // Downloads, Uploads
#else
        constexpr int base = 1;
#endif
        QCOMPARE(tabs->count(), base);
        QCOMPARE(tabs->tabBar()->isHidden(), base == 1);
        pushStatus(ipc, true, false, true);
        QCOMPARE(tabs->count(), base + 1);
        QVERIFY(!tabs->tabBar()->isHidden());
        QVERIFY(panel.linkGrabberOn());
        QVERIFY(panel.watchesClipboard());
        QVERIFY(tabs->tabText(1).startsWith(LinkGrabberPanel::tr("Link Grabber")));
        pushStatus(ipc, false);
        QCOMPARE(tabs->count(), base);
        QCOMPARE(tabs->tabBar()->isHidden(), base == 1);
        QVERIFY(!panel.watchesClipboard());
    }

#ifdef EMULE_HAVE_HOSTER_UPLOAD
    /// PushHosterUploads: job rows, volume children, progress, the tab's label
    void uploadsTabFromPushes()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        auto* uploads = panel.findChild<HosterUploadsPanel*>();
        QVERIFY(uploads);
        auto* tree = uploads->findChild<QTreeWidget*>();
        QVERIFY(tree);
        const auto link = [](const QString& host, const QString& url) {
            return QCborMap{{QStringLiteral("host"), host}, {QStringLiteral("url"), url}, {QStringLiteral("at"), qint64(1)}};
        };
        const QCborMap vol1{{QStringLiteral("name"), QStringLiteral("a.zip.001")}, {QStringLiteral("size"), qint64(600)},
                            {QStringLiteral("links"), QCborArray{link(QStringLiteral("h1.com"), QStringLiteral("https://h1.com/f/1"))}}};
        const QCborMap vol2{{QStringLiteral("name"), QStringLiteral("a.zip.002")}, {QStringLiteral("size"), qint64(400)},
                            {QStringLiteral("links"), QCborArray{}}};
        const QCborMap job{{QStringLiteral("id"), QStringLiteral("00112233aabbccdd")},
                           {QStringLiteral("md4"), QStringLiteral("00112233445566778899aabbccddeeff")},
                           {QStringLiteral("name"), QStringLiteral("a.mkv")},
                           {QStringLiteral("size"), qint64(1000)},
                           {QStringLiteral("mode"), QStringLiteral("plain")},
                           {QStringLiteral("hosts"), QCborArray{QStringLiteral("h1.com"), QStringLiteral("h2.com")}},
                           {QStringLiteral("copies"), 2},
                           {QStringLiteral("state"), QStringLiteral("uploading")},
                           {QStringLiteral("created"), qint64(1'700'000'000'000)},
                           {QStringLiteral("uploaded"), qint64(1000)},
                           {QStringLiteral("running"), QCborArray{QCborMap{{QStringLiteral("volume"), 1}, {QStringLiteral("host"), QStringLiteral("h2.com")}}}},
                           {QStringLiteral("volumes"), QCborArray{vol1, vol2}}};
        IpcMessage msg(IpcMsgType::PushHosterUploads, 0);
        msg.append(QCborMap{{QStringLiteral("enabled"), true}, {QStringLiteral("jobs"), QCborArray{job}},
                            {QStringLiteral("keep"), QCborArray{QStringLiteral("00112233445566778899aabbccddeeff")}}});
        emit ipc.hosterUploadsChanged(msg);
        QCOMPARE(tree->topLevelItemCount(), 1);
        QTreeWidgetItem* row = tree->topLevelItem(0);
        QCOMPARE(row->text(0), QStringLiteral("a.mkv"));
        QCOMPARE(row->data(2, Qt::UserRole).toDouble(), 50.0);   // 1000 of 2 copies × 1000
        QVERIFY(row->text(3).contains(QStringLiteral("h2.com")));
        QVERIFY(row->text(8).contains(HosterUploadsPanel::tr("kept on hosters")));
        QCOMPARE(row->childCount(), 2);
        QCOMPARE(row->child(0)->text(5), QStringLiteral("h1.com"));
        QCOMPARE(row->child(0)->data(2, Qt::UserRole).toDouble(), 50.0);   // 1 of 2 copies
        QVERIFY(row->child(1)->text(3).contains(QStringLiteral("h2.com")));
        auto* tabs = panel.findChild<QTabWidget*>();
        QCOMPARE(tabs->tabText(tabs->indexOf(uploads)), HosterPanel::tr("Uploads (%1, %2 running)").arg(1).arg(1));
        tree->expandAll();
        tabs->setCurrentWidget(uploads);
        shoot(&panel, QStringLiteral("hoster-uploads.png"));
        // gone from the core's list: gone here
        IpcMessage empty(IpcMsgType::PushHosterUploads, 0);
        empty.append(QCborMap{{QStringLiteral("enabled"), true}, {QStringLiteral("jobs"), QCborArray{}}});
        emit ipc.hosterUploadsChanged(empty);
        QCOMPARE(tree->topLevelItemCount(), 0);
        QCOMPARE(tabs->tabText(tabs->indexOf(uploads)), HosterPanel::tr("Uploads (%1)").arg(0));
    }
#endif

    /// a premium login that ran out: one Yes/No window, from a check's push or the status,
    /// again only for an expiry 30 days later; none while switched off
    void renewAsk_oncePerExpiry()
    {
        QCOMPARE(HosterPanel::renewUrl(QStringLiteral("Files.example")), QUrl(QStringLiteral("https://files.example/")));
        QVERIFY(HosterPanel::renewUrl(QStringLiteral("evil.example/x?")).isEmpty());
        QVERIFY(HosterPanel::renewUrl(QStringLiteral("nodomain")).isEmpty());

        const bool was = theUiState.hosterRenewAsk();
        const auto restore = qScopeGuard([was] { theUiState.setHosterRenewAsk(was); });
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        const QString host = QStringLiteral("renew.example");
        constexpr qint64 kAt = 1'800'000'000;
        constexpr qint64 kDay = 24 * 3600;
        const auto checked = [&](qint64 expiredAt) {
            IpcMessage msg(IpcMsgType::PushHosterAccount, 0);
            msg.append(host);
            msg.append(QStringLiteral("me"));
            QCborMap r{{QStringLiteral("valid"), true}, {QStringLiteral("error"), QString()}};
            if (expiredAt > 0)
                r.insert(QStringLiteral("expiredAt"), expiredAt);
            msg.append(r);
            emit ipc.hosterAccountChecked(msg);
            QCoreApplication::processEvents();
        };
        const auto status = [&](qint64 expiredAt) {
            IpcMessage msg(IpcMsgType::PushEd3kStatus, 0);
            msg.append(QCborMap{{QStringLiteral("hoster"),
                                 QCborMap{{QStringLiteral("enabled"), true},
                                          {QStringLiteral("accounts"),
                                           QCborArray{QCborMap{{QStringLiteral("host"), host}, {QStringLiteral("user"), QStringLiteral("me")},
                                                               {QStringLiteral("expiredAt"), expiredAt}}}}}}});
            emit ipc.ed3kStatusChanged(msg);
            QCoreApplication::processEvents();
        };
        const auto boxes = [] {
            QList<QMessageBox*> out;
            for (QWidget* w : QApplication::topLevelWidgets())
                if (auto* b = qobject_cast<QMessageBox*>(w); b && b->isVisible() && b->objectName() == QLatin1StringView("hosterRenewBox"))
                    out << b;
            return out;
        };
        const auto answerNo = [&] {
            for (QMessageBox* b : boxes())
                b->done(QMessageBox::No);
            QCoreApplication::processEvents();
        };
        checked(0);
        QVERIFY(boxes().isEmpty());
        theUiState.setHosterRenewAsk(false);
        checked(kAt);
        QVERIFY(boxes().isEmpty());
        theUiState.setHosterRenewAsk(true);
        status(kAt);   // ran out while nobody was asked
        QCOMPARE(boxes().size(), 1);
        QVERIFY(boxes().first()->text().contains(host));
        QVERIFY(boxes().first()->button(QMessageBox::Yes) && boxes().first()->button(QMessageBox::No));
        QVERIFY(!boxes().first()->isModal());
        status(kAt);
        checked(kAt);
        QCOMPARE(boxes().size(), 1);
        answerNo();
        checked(kAt + 29 * kDay);
        QVERIFY(boxes().isEmpty());
        checked(kAt + 31 * kDay);
        QCOMPARE(boxes().size(), 1);
        answerNo();
        QVERIFY(boxes().isEmpty());
    }

    /// the core's list: packages hold their links, a delta moves and removes them
    void grabberListFromPushes()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        pushStatus(ipc, true);
        LinkGrabberPanel* grabber = panel.linkGrabber();
        QVERIFY(grabber);
        auto* tree = grabber->findChild<QTreeWidget*>();
        QVERIFY(tree);
        IpcMessage all(IpcMsgType::PushLinkGrabber, 0);
        all.append(QCborMap{
            {QStringLiteral("all"), true},
            {QStringLiteral("packages"),
             QCborArray{QCborMap{{QStringLiteral("id"), qint64(1)}, {QStringLiteral("name"), QStringLiteral("Movie")},
                                 {QStringLiteral("destDir"), QStringLiteral("/data/dl")},
                                 {QStringLiteral("passwords"), QCborArray{QStringLiteral("pw")}},
                                 {QStringLiteral("priority"), 2}},
                        QCborMap{{QStringLiteral("id"), qint64(2)}, {QStringLiteral("name"), QStringLiteral("Clip")}}}},
            {QStringLiteral("links"),
             QCborArray{grabberLink(10, 1, QStringLiteral("Movie.part1.rar"), 1),
                        grabberLink(11, 1, QStringLiteral("Movie.part2.rar"), 2, false),
                        grabberLink(12, 2, QStringLiteral("Clip.mkv"), 0)}},
            {QStringLiteral("crawling"), 1}});
        emit ipc.linkGrabberChanged(all);
        QCOMPARE(tree->topLevelItemCount(), 2);
        QTreeWidgetItem* movie = nullptr;
        for (int i = 0; i < tree->topLevelItemCount(); ++i)
            if (tree->topLevelItem(i)->text(0).startsWith(QStringLiteral("Movie")))
                movie = tree->topLevelItem(i);
        QVERIFY(movie);
        QCOMPARE(movie->text(0), QStringLiteral("Movie (2)"));
        QCOMPARE(movie->childCount(), 2);
        QCOMPARE(movie->text(1), formatByteSize(2000));
        QVERIFY(movie->text(3).contains(LinkGrabberPanel::tr("%1 offline").arg(1)));
        QVERIFY(movie->toolTip(0).contains(QStringLiteral("pw")));
        // the disabled link: unticked
        QTreeWidgetItem* part2 = nullptr;
        for (int i = 0; i < movie->childCount(); ++i)
            if (movie->child(i)->text(0) == QStringLiteral("Movie.part2.rar"))
                part2 = movie->child(i);
        QVERIFY(part2);
        QCOMPARE(part2->checkState(0), Qt::Unchecked);
        QCOMPARE(part2->text(3), LinkGrabberPanel::tr("Offline"));
        // Priority: the package's on its row; a link at Default sorts by it, the tooltip says so
        constexpr int colPriority = 8;
        QCOMPARE(movie->text(colPriority), u"Higher"_s);
        QCOMPARE(part2->text(colPriority), QString());
        QCOMPARE(part2->data(colPriority, Qt::UserRole).toInt(), 2);
        QVERIFY(part2->toolTip(colPriority).contains(u"Higher"_s));
        // the download folder: on packages and links, hidden until asked for
        QVERIFY(tree->isColumnHidden(6));
        QCOMPARE(movie->text(6), QDir::toNativeSeparators(QStringLiteral("/data/dl")));
        QCOMPARE(part2->text(6), movie->text(6));
        auto* tabs = panel.findChild<QTabWidget*>();
        QCOMPARE(tabs->tabText(1), HosterPanel::tr("Link Grabber (%1, crawling)").arg(2));
        panel.showLinkGrabber();
        QCOMPARE(tabs->currentWidget(), grabber);
        shoot(&panel, QStringLiteral("hoster-linkgrabber.png"));

        // Clip.mkv joins Movie, part2 goes; Clip's package goes with its last link
        IpcMessage delta(IpcMsgType::PushLinkGrabber, 0);
        delta.append(QCborMap{{QStringLiteral("links"), QCborArray{grabberLink(12, 1, QStringLiteral("Clip.mkv"), 1)}},
                              {QStringLiteral("removedLinks"), QCborArray{qint64(11)}},
                              {QStringLiteral("removedPackages"), QCborArray{qint64(2)}},
                              {QStringLiteral("crawling"), 0}});
        emit ipc.linkGrabberChanged(delta);
        QCOMPARE(tree->topLevelItemCount(), 1);
        QCOMPARE(tree->topLevelItem(0)->childCount(), 2);
        QCOMPARE(tree->topLevelItem(0)->text(0), QStringLiteral("Movie (2)"));
        for (int i = 0; i < 2; ++i)   // the one moved in too
            QCOMPARE(tree->topLevelItem(0)->child(i)->text(6), QDir::toNativeSeparators(QStringLiteral("/data/dl")));
        QCOMPARE(grabber->packageCount(), 1);
        QCOMPARE(tabs->tabText(1), HosterPanel::tr("Link Grabber (%1)").arg(1));
    }

    /// links the core put into the Link Grabber: its tab shows, no dialog
    void grabbedContainerShowsGrabber()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        pushStatus(ipc, true, true);
        auto* tabs = panel.findChild<QTabWidget*>();
        QCOMPARE(tabs->currentIndex(), 0);
        bool dialog = false;
        QTimer::singleShot(50, [&] {
            if (QWidget* w = QApplication::activeModalWidget()) {
                dialog = true;
                w->close();
            }
        });
        IpcMessage msg(IpcMsgType::PushHosterLinks, 0);
        msg.append(qint64(0));
        msg.append(QCborArray{});
        msg.append(QCborMap{{QStringLiteral("token"), qint64(5)}, {QStringLiteral("fileName"), QStringLiteral("set.dlc")},
                            {QStringLiteral("grabbed"), true}, {QStringLiteral("count"), 3}});
        emit ipc.hosterLinksExpanded(msg);
        QTest::qWait(100);
        QVERIFY(!dialog);
        QCOMPARE(tabs->currentWidget(), panel.linkGrabber());
    }

    /// a copied link's crawl result for another GUI (its token unknown here): no dialog
    void otherGuisGrabNotAsked()
    {
        IpcClient ipc;
        HosterPanel panel;
        panel.setIpcClient(&ipc);
        bool dialog = false;
        QTimer::singleShot(50, [&] {
            if (QWidget* w = QApplication::activeModalWidget()) {
                dialog = true;
                w->close();
            }
        });
        IpcMessage msg(IpcMsgType::PushHosterLinks, 0);
        msg.append(qint64(0));
        msg.append(QCborArray{QCborMap{{QStringLiteral("url"), QStringLiteral("https://a.test/x")}}});
        msg.append(QCborMap{{QStringLiteral("token"), qint64(9)}, {QStringLiteral("grab"), true}});
        emit ipc.hosterLinksExpanded(msg);
        QTest::qWait(100);
        QVERIFY(!dialog);
    }
};

// Qt widgets' message boxes: a native NSAlert runs its own modal loop the tests cannot close
#define EMULE_TEST_MAIN_NO_NATIVE(T)                                          \
    int main(int argc, char** argv)                                           \
    {                                                                         \
        QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);              \
        QApplication app(argc, argv);                                         \
        app.setAttribute(Qt::AA_Use96Dpi, true);                              \
        T tc;                                                                 \
        QTEST_SET_MAIN_SOURCE_PATH                                            \
        return QTest::qExec(&tc, argc, argv);                                 \
    }
EMULE_TEST_MAIN_NO_NATIVE(tst_HosterPanel)
#include "tst_HosterPanel.moc"
