/// @file tst_Ed3kProxyCacheView.cpp
/// @brief The hoster proxy's "Proxy cache" node in Shared Files (proxy.md §10.1): rows of
/// GetProxyCache (name, size, host, have, last use, pinned, seeded, uploaded, users, fetched, on disk) and the row menu (Seed /
/// Stop Seeding, Export Copy... only for a whole blob, Remove) sending ProxyCacheAction.

#include "app/IpcClient.h"
#include "panels/Ed3kProxyCacheView.h"
#include "utils/StringUtils.h"

#include "IpcMessage.h"
#include "IpcProtocol.h"

#include <QAction>
#include <QCborArray>
#include <QCborMap>
#include <QDateTime>
#include <QMenu>
#include <QTest>
#include <QTreeWidget>

using namespace eMule;
using Ipc::IpcMessage;
using Ipc::IpcMsgType;

namespace {

const QString kLinkA = QStringLiteral("aa").repeated(32);
const QString kLinkB = QStringLiteral("bb").repeated(32);

QCborMap row(const QString& link, const QString& name, qint64 size, qint64 have, qint64 total, bool seed, qint64 pinnedUntil)
{
    return QCborMap{
        {QStringLiteral("link"), link},
        {QStringLiteral("size"), size},
        {QStringLiteral("name"), name},
        {QStringLiteral("host"), QStringLiteral("hoster.example")},
        {QStringLiteral("have"), have},
        {QStringLiteral("total"), total},
        {QStringLiteral("lastUse"), QDateTime::currentSecsSinceEpoch() - 60},
        {QStringLiteral("pinnedUntil"), pinnedUntil},
        {QStringLiteral("seed"), seed},
        {QStringLiteral("whole"), have == total},
        {QStringLiteral("root"), have == total ? QStringLiteral("cc").repeated(32) : QString()},
        {QStringLiteral("sold"), size / 2},
        {QStringLiteral("uploaded"), size * 3},
        {QStringLiteral("users"), have},
        {QStringLiteral("onDisk"), size / 4},
    };
}

QAction* actionNamed(QMenu& menu, const QString& text)
{
    for (QAction* a : menu.actions())
        if (a->text() == text)
            return a;
    return nullptr;
}

} // namespace

class tst_Ed3kProxyCacheView : public QObject {
    Q_OBJECT

private slots:
    void rowsShowTheStore();
    void menuSendsActions();
    void pushesOnlyWhileOnScreen();
};

void tst_Ed3kProxyCacheView::rowsShowTheStore()
{
    Ed3kProxyCacheView view;
    const qint64 later = QDateTime::currentSecsSinceEpoch() + 86400;
    view.showRows(QCborArray{row(kLinkA, QStringLiteral("movie.mkv"), qint64(8) << 20, 2, 2, true, later),
                             row(kLinkB, QString(), qint64(12) << 20, 1, 3, false, 0)});
    QTreeWidget* list = view.list();
    QCOMPARE(list->topLevelItemCount(), 2);
    QCOMPARE(list->columnCount(), 11);
    QTreeWidgetItem* a = nullptr;
    QTreeWidgetItem* b = nullptr;
    for (int i = 0; i < 2; ++i) {
        auto* it = list->topLevelItem(i);
        (it->text(0) == QStringLiteral("movie.mkv") ? a : b) = it;
    }
    QVERIFY(a && b);
    QCOMPARE(a->text(2), QStringLiteral("hoster.example"));
    QCOMPARE(a->text(3), QStringLiteral("Complete"));
    QVERIFY(a->text(5).startsWith(QStringLiteral("until")));
    QCOMPARE(a->text(6), QStringLiteral("Yes"));
    QCOMPARE(a->text(7), formatByteSize(qint64(24) << 20));
    QCOMPARE(a->text(8), QStringLiteral("2"));
    QCOMPARE(a->text(9), formatByteSize(qint64(4) << 20));
    QCOMPARE(a->text(10), formatByteSize(qint64(2) << 20));
    // by number, not by text: 36 MiB before 24 MiB
    list->sortByColumn(7, Qt::DescendingOrder);
    QCOMPARE(list->topLevelItem(0), b);
    // no name claimed: the link id's start
    QCOMPARE(b->text(0), kLinkB.left(16));
    QCOMPARE(b->text(3), QStringLiteral("1 of 3 pieces"));
    QCOMPARE(b->text(5), QStringLiteral("No"));
    QCOMPARE(b->text(6), QStringLiteral("No"));
}

void tst_Ed3kProxyCacheView::menuSendsActions()
{
    Ed3kProxyCacheView view;
    view.showRows(QCborArray{row(kLinkA, QStringLiteral("movie.mkv"), qint64(8) << 20, 2, 2, true, 0),
                             row(kLinkB, QStringLiteral("part.bin"), qint64(12) << 20, 1, 3, false, 0)});
    QList<IpcMessage> sent;
    view.setSendHook([&sent](const IpcMessage& m) { sent.append(m); });
    view.setFolderPicker([] { return QStringLiteral("/tmp/exported"); });
    {
        QMenu menu;
        view.addRowActions(&menu, kLinkA, qint64(8) << 20);
        QAction* stop = actionNamed(menu, QStringLiteral("Stop Seeding"));
        QAction* exp = actionNamed(menu, QStringLiteral("Export Copy..."));
        QVERIFY(stop && stop->isEnabled());
        QVERIFY(exp && exp->isEnabled());
        QVERIFY(actionNamed(menu, QStringLiteral("Remove")));
        // no preview or open in place
        QVERIFY(!actionNamed(menu, QStringLiteral("Open")));
        QVERIFY(!actionNamed(menu, QStringLiteral("Preview")));
        stop->trigger();
        exp->trigger();
    }
    QCOMPARE(sent.size(), 2);
    QVERIFY(sent.at(0).type() == IpcMsgType::ProxyCacheAction);
    QCOMPARE(sent.at(0).fieldInt(0), 3);
    QCOMPARE(sent.at(0).fieldString(1), kLinkA);
    QCOMPARE(sent.at(0).fieldInt(2), qint64(8) << 20);
    QCOMPARE(sent.at(1).fieldInt(0), 4);
    QCOMPARE(sent.at(1).fieldString(3), QStringLiteral("/tmp/exported"));
    {
        // a partial blob: no export; seeding can be switched on
        QMenu menu;
        view.addRowActions(&menu, kLinkB, qint64(12) << 20);
        QVERIFY(!actionNamed(menu, QStringLiteral("Export Copy..."))->isEnabled());
        QAction* seed = actionNamed(menu, QStringLiteral("Seed"));
        QVERIFY(seed && seed->isEnabled());
        seed->trigger();
    }
    QCOMPARE(sent.size(), 3);
    QCOMPARE(sent.at(2).fieldInt(0), 2);
    view.act(1, kLinkB, qint64(12) << 20);
    QCOMPARE(sent.at(3).fieldInt(0), 1);
}

void tst_Ed3kProxyCacheView::pushesOnlyWhileOnScreen()
{
    IpcClient ipc;
    {
        QWidget window;
        auto* view = new Ed3kProxyCacheView(&window);
        view->setIpcClient(&ipc);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QVERIFY(ipc.subscriptionMask() & Ipc::PushGroupHoster);
        window.showMinimized();
        QTRY_VERIFY(!(ipc.subscriptionMask() & Ipc::PushGroupHoster));
        window.showNormal();
        QTRY_VERIFY(ipc.subscriptionMask() & Ipc::PushGroupHoster);
    }
    QVERIFY(!(ipc.subscriptionMask() & Ipc::PushGroupHoster));   // gone: given back
}

QTEST_MAIN(tst_Ed3kProxyCacheView)
#include "tst_Ed3kProxyCacheView.moc"
