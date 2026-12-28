/// @file tst_ForwardingList.cpp
/// @brief The Forwarding list (GetEd3kForwarding) and the buddy icon of the client lists.

#include "controls/ClientListModel.h"
#include "controls/ForwardingListModel.h"
#include "utils/ClientIcons.h"
#include "utils/CountryFlags.h"

#include <QAbstractItemModelTester>
#include <QCborArray>
#include <QSignalSpy>
#include <QTest>

using namespace eMule;
using namespace Qt::StringLiterals;

class tst_ForwardingList : public QObject {
    Q_OBJECT

private slots:
    void rowsAndPaths();
    void updatesInPlace();
    void summaryTellsWhenOff();
    void buddyIsASecondIcon();
    void aNameIsNoMarkup();

private:
    static QCborMap reply(qint64 speed, int paths = 2);
    static int iconWidth(const QIcon& icon) { return icon.availableSizes().constFirst().width(); }
};

QCborMap tst_ForwardingList::reply(qint64 speed, int paths)
{
    QCborArray through;
    const QStringList roles{u"middle"_s, u"gate"_s, QString()};
    for (int i = 0; i < paths; ++i) {
        QCborMap p{{u"path"_s, i + 1}, {u"role"_s, roles.value(i)}, {u"open"_s, i < 2}, {u"streams"_s, 1},
                   {u"out"_s, 4096}, {u"in"_s, 1024}, {u"speed"_s, speed}, {u"age"_s, 120}};
        if (i == 0) {
            p.insert(u"next"_s, u"0badcafe"_s);
            p.insert(u"nextName"_s, u"mule"_s);
        }
        through.append(p);
    }
    const QCborMap neighbour{{u"userName"_s, u"alice"_s}, {u"userHash"_s, u"00112233445566778899aabbccddeeff"_s},
                             {u"isConnected"_s, true}, {u"paths"_s, paths}, {u"streams"_s, paths},
                             {u"speed"_s, speed}, {u"given"_s, 10240}, {u"taken"_s, 2048}, {u"limit"_s, 16384},
                             {u"waiting"_s, false}, {u"buddy"_s, u"served"_s}, {u"forwarded"_s, through}};
    const QCborMap own{{u"path"_s, 9}, {u"hops"_s, QCborArray{u"aaaaaaaa"_s, u"bbbbbbbb"_s}}, {u"answered"_s, 1},
                       {u"built"_s, false}, {u"gate"_s, false}, {u"streams"_s, 0}, {u"speed"_s, 0}};
    return {{u"running"_s, true}, {u"forwarding"_s, true},
            {u"totals"_s, QCborMap{{u"paths"_s, paths}, {u"bytes"_s, 5120}, {u"speed"_s, speed}, {u"refused"_s, 3}}},
            {u"own"_s, QCborArray{own}}, {u"neighbours"_s, QCborArray{neighbour}}};
}

void tst_ForwardingList::aNameIsNoMarkup()
{
    QCborMap m = reply(0);
    QCborMap n = m.value(u"neighbours"_s).toArray().at(0).toMap();
    n.insert(u"userName"_s, u"<img src=\"file://host/x.png\">"_s);
    m.insert(u"neighbours"_s, QCborArray{n});
    ForwardingListModel list;
    list.setForwarding(m);
    const QString tip = list.index(1, 0).data(Qt::ToolTipRole).toString();
    QVERIFY(!tip.contains(u"<img"_s));
    QVERIFY(tip.contains(u"&lt;img"_s));
}

void tst_ForwardingList::rowsAndPaths()
{
    ForwardingListModel m;
    QAbstractItemModelTester tester(&m);
    m.setForwarding(reply(2048, 3));
    QCOMPARE(m.rowCount(), 2);
    QCOMPARE(m.neighbourCount(), 1);
    const QModelIndex own = m.index(0, 0), alice = m.index(1, 0);
    QCOMPARE(m.rowCount(own), 1);
    QCOMPARE(m.index(0, 0, own).data().toString(), u"aaaaaaaa → bbbbbbbb"_s);
    QCOMPARE(m.index(0, ForwardingListModel::ColStatus, own).data().toString(), u"Building (1 of 2)"_s);
    QCOMPARE(m.rowCount(alice), 3);
    QCOMPARE(m.index(1, ForwardingListModel::ColForwarded).data(Qt::UserRole).toLongLong(), 10240);
    QCOMPARE(m.index(1, ForwardingListModel::ColForUs).data(Qt::UserRole).toLongLong(), 2048);
    QCOMPARE(m.index(1, ForwardingListModel::ColStatus).data().toString(), u"Forwarding"_s);
    QCOMPARE(m.index(0, 0, alice).data().toString(), u"To mule (0badcafe)"_s);
    QCOMPARE(m.index(0, ForwardingListModel::ColStatus, alice).data().toString(), u"Middle hop"_s);
    QCOMPARE(m.index(1, 0, alice).data().toString(), u"Ends here"_s);
    QCOMPARE(m.index(1, ForwardingListModel::ColStatus, alice).data().toString(), u"Last hop, gate"_s);
    QCOMPARE(m.index(2, ForwardingListModel::ColStatus, alice).data().toString(), u"Building"_s);
    QCOMPARE(m.index(0, ForwardingListModel::ColForwarded, alice).data(Qt::UserRole).toLongLong(), 5120);
    // a path row stands for its neighbour
    QCOMPARE(m.rowAt(m.index(1, 0, alice))->key, u"ed3k:00112233445566778899aabbccddeeff"_s);
    QCOMPARE(m.indexOfKey(u"ed3k:00112233445566778899aabbccddeeff"_s), alice);
}

void tst_ForwardingList::updatesInPlace()
{
    ForwardingListModel m;
    m.setForwarding(reply(0));
    QSignalSpy reset(&m, &QAbstractItemModel::modelReset);
    m.setForwarding(reply(4096));
    QCOMPARE(reset.count(), 0);
    QCOMPARE(m.index(1, ForwardingListModel::ColSpeed).data(Qt::UserRole).toLongLong(), 4096);
    m.setForwarding(reply(4096, 1));   // a path ended
    QCOMPARE(reset.count(), 1);
    m.clear();
    QCOMPARE(m.rowCount(), 0);
}

void tst_ForwardingList::summaryTellsWhenOff()
{
    ForwardingListModel m;
    QVERIFY(m.summary().contains(u"off"_s));
    m.setForwarding(reply(0));
    QVERIFY2(m.summary().contains(u"2 path"_s) && m.summary().contains(u"refused 3"_s), qPrintable(m.summary()));
}

void tst_ForwardingList::buddyIsASecondIcon()
{
    CountryFlags::setSettings(false);
    QCOMPARE(buddyRoleOf(u"served"_s), BuddyRole::Served);
    QCOMPARE(buddyRoleOf(u"served4"_s), BuddyRole::ServedV4);
    QCOMPARE(buddyRoleOf(u"served6"_s), BuddyRole::ServedV6);
    QCOMPARE(buddyRoleOf(u"served46"_s), BuddyRole::ServedBoth);
    QVERIFY(buddyText(BuddyRole::ServedV4, true).endsWith(u"over IPv4"_s));
    QVERIFY(buddyText(BuddyRole::ServedV6, true).endsWith(u"over IPv6"_s));
    QVERIFY(buddyText(BuddyRole::ServedBoth, true).endsWith(u"over IPv4 and IPv6"_s));
    QCOMPARE(buddyRoleOf(u"ours"_s), BuddyRole::Ours);
    QCOMPARE(buddyRoleOf({}), BuddyRole::None);
    const QIcon base = ed3kClientIcon();
    const QIcon served = withBuddyIcon(base, BuddyRole::Served), ours = withBuddyIcon(base, BuddyRole::Ours);
    QCOMPARE(withBuddyIcon(base, BuddyRole::None).cacheKey(), base.cacheKey());
    QCOMPARE(iconWidth(served), qRound(36 * qApp->devicePixelRatio()));
    QVERIFY(served.pixmap(36, 16).toImage() != ours.pixmap(36, 16).toImage());
    // a download source: state, software, buddy
    QCOMPARE(iconWidth(withBuddyIcon(iconPair(base, base), BuddyRole::Ours)), qRound(56 * qApp->devicePixelRatio()));

    ClientListModel model(ClientListMode::KnownClients);
    ClientRow plain, served2k;
    plain.userHash = u"a"_s;
    served2k.userHash = u"b"_s;
    served2k.buddy = BuddyRole::Served;
    model.setClients({plain, served2k});
    const auto icon = [&model](int row) { return model.index(row, 0).data(Qt::DecorationRole).value<QIcon>(); };
    QCOMPARE(iconWidth(icon(1)), qRound(36 * qApp->devicePixelRatio()));
    QVERIFY(iconWidth(icon(0)) != iconWidth(icon(1)));
    QVERIFY(!model.index(1, 0).data(Qt::ToolTipRole).toString().isEmpty());
    QVERIFY(model.index(0, 0).data(Qt::ToolTipRole).toString().isEmpty());
}

QTEST_MAIN(tst_ForwardingList)
#include "tst_ForwardingList.moc"
