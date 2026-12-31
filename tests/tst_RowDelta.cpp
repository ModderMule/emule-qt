/// @file tst_RowDelta.cpp
/// @brief Lists that send only their changed rows: RowDelta, and Known Clients on it.

#include "KnownClientRows.h"
#include "RowDelta.h"
#include "TestHelpers.h"
#include "client/ClientList.h"
#include "client/UpDownClient.h"
#include "controls/RowStore.h"

#include <QCborArray>
#include <QElapsedTimer>
#include <QTest>

#include <functional>
#include <map>
#include <vector>

using namespace eMule;

namespace {
QCborArray s_nodes;   ///< the ed3k nodes of Known Clients
}

// the ed3k side of GetKnownClients
namespace eMule::Ed3kUploadsBridge {
void appendKnown(QCborArray& clients)
{
    for (const auto& n : std::as_const(s_nodes))
        clients.append(n);
}
}

namespace {

/// One list and one client of it.
struct List {
    std::map<QString, size_t> core;   ///< key → stamp, the row is the stamp
    std::map<QString, size_t> held;
    QSet<QString> busy;
    RowDelta<QString> delta;
    uint64 serial = 0;
    qint64 now = 0;
    qsizetype sent = 0;
    bool full = false;

    QCborMap reply(qint64 afterMs = 0)
    {
        now += afterMs;
        delta.begin(serial, now);
        QCborArray rows;
        for (const auto& [key, stamp] : core)
            if (delta.wants(key, stamp, busy.contains(key)))
                rows.append(QCborArray{key, qint64(stamp)});
        return delta.end(rows);
    }
    void take(const QCborMap& r)
    {
        full = r.value(QStringLiteral("full")).toBool();
        if (full)
            held.clear();
        for (const auto& key : r.value(QStringLiteral("removed")).toArray())
            held.erase(key.toString());
        const QCborArray rows = r.value(QStringLiteral("rows")).toArray();
        sent = rows.size();
        for (const auto& row : rows)
            held[row.toArray().at(0).toString()] = size_t(row.toArray().at(1).toInteger());
        serial = uint64(r.value(QStringLiteral("serial")).toInteger());
        QCOMPARE(r.value(QStringLiteral("count")).toInteger(), qint64(core.size()));
        QCOMPARE(held, core);
    }
    void poll(qint64 afterMs = 0) { take(reply(afterMs)); }
};

List listOf(int rows)
{
    List l;
    for (int i = 0; i < rows; ++i)
        l.core[QStringLiteral("row %1").arg(i)] = size_t(i) + 1;
    return l;
}

UpDownClient* addClient(ClientList& list, int n)
{
    auto* c = new UpDownClient;
    uint8 hash[16]{};
    hash[0] = uint8(n >> 8);
    hash[1] = uint8(n);
    hash[5] = 14;
    c->setUserHash(hash);
    c->setUserName(QStringLiteral("user %1").arg(n));
    list.addClient(c, true);
    return c;
}

ClientRow clientRow(const QCborMap& m)
{
    ClientRow r;
    r.rowId = m.value(QStringLiteral("rowId")).toInteger();
    r.userName = m.value(QStringLiteral("userName")).toString();
    r.downloadState = m.value(QStringLiteral("downloadState")).toString();
    r.addr = m.value(QStringLiteral("addr")).toString();
    return r;
}

/// The GUI's end of Known Clients
struct KnownGui {
    RowDelta<qint64> delta;
    ClientRowStore store;
    qint64 now = 0;
    qsizetype sent = 0;

    bool poll(const ClientList& list, qint64 afterMs = 0)
    {
        now += afterMs;
        const QCborMap r = KnownClientRows::changes(&list, delta, uint64(store.serial()), now);
        std::vector<ClientRow> rows;
        for (const auto& v : r.value(QStringLiteral("rows")).toArray())
            rows.push_back(clientRow(v.toMap()));
        sent = qsizetype(rows.size());
        return store.apply(r, std::move(rows));
    }
};

} // namespace

class tst_RowDelta : public QObject {
    Q_OBJECT

private slots:
    void cleanup() { s_nodes = {}; }
    void onlyChangesAreSent();
    void busyRowsAlwaysAndOnceAfter();
    void addedRemovedAndAddedAgain();
    void aLostReplyIsMadeUpFor();
    void everyRowWithinTheRefresh();
    void wholeListWhenInDoubt();
    void manyRemovedAtOnce();
    void clients_everyVisibleChangeIsSent_data();
    void clients_everyVisibleChangeIsSent();
    void clients_comeAndGo();
    void clients_ed3kNodes();
    void clients_cost();
};

void tst_RowDelta::onlyChangesAreSent()
{
    List l = listOf(500);
    l.poll();
    QVERIFY(l.full);
    QCOMPARE(l.sent, 500);
    l.poll();
    QCOMPARE(l.sent, 0);
    l.core[QStringLiteral("row 7")] = 9999;
    l.poll();
    QVERIFY(!l.full);
    QCOMPARE(l.sent, 1);
    l.poll();
    QCOMPARE(l.sent, 0);
}

void tst_RowDelta::busyRowsAlwaysAndOnceAfter()
{
    List l = listOf(50);
    l.poll();
    l.busy.insert(QStringLiteral("row 3"));
    l.poll();
    QCOMPARE(l.sent, 1);
    l.poll();
    QCOMPARE(l.sent, 1);
    l.busy.clear();
    l.poll();
    QCOMPARE(l.sent, 1);
    l.poll();
    QCOMPARE(l.sent, 0);
}

void tst_RowDelta::addedRemovedAndAddedAgain()
{
    List l = listOf(5);
    l.poll();
    l.core.erase(QStringLiteral("row 1"));
    l.core[QStringLiteral("new")] = 77;
    l.poll();
    QCOMPARE(l.sent, 1);
    // gone and back between two replies the client reads
    l.core.erase(QStringLiteral("row 2"));
    (void)l.reply();
    l.core[QStringLiteral("row 2")] = 3;
    l.poll();
    QCOMPARE(l.sent, 1);
}

void tst_RowDelta::aLostReplyIsMadeUpFor()
{
    List l = listOf(20);
    l.poll();
    l.core[QStringLiteral("row 4")] = 400;
    l.core.erase(QStringLiteral("row 5"));
    (void)l.reply();   // never read; also two requests with one serial
    l.poll();
    QVERIFY(!l.full);
    QCOMPARE(l.sent, 1);
}

void tst_RowDelta::everyRowWithinTheRefresh()
{
    List l = listOf(3000);
    l.poll();
    qsizetype all = 0, most = 0;
    for (int t = 0; t < 41; ++t) {   // 61.5 s
        l.poll(1500);
        QVERIFY(!l.full);
        all += l.sent;
        most = std::max(most, l.sent);
    }
    QVERIFY2(all >= 3000 && all < 3300, qPrintable(QString::number(all)));
    QVERIFY2(most < 200, qPrintable(QString::number(most)));   // spread out
}

void tst_RowDelta::wholeListWhenInDoubt()
{
    List l = listOf(10);
    l.poll();
    l.poll(RefreshTurn::kRefreshMs);   // away for long
    QVERIFY(l.full);
    RowSerial::resyncAll();            // preferences
    l.poll();
    QVERIFY(l.full);
    l.poll();
    QVERIFY(!l.full);
    l.serial += 1'000'000;             // not ours
    l.poll();
    QVERIFY(l.full);
    l.serial = 5;                      // of an earlier core
    l.poll();
    QVERIFY(l.full);
    l.delta = {};                      // a new connection
    l.poll();
    QVERIFY(l.full);
}

void tst_RowDelta::manyRemovedAtOnce()
{
    List l = listOf(10'000);
    l.poll();
    const uint64 old = l.serial;
    for (int i = 0; i < 9'000; ++i)
        l.core.erase(QStringLiteral("row %1").arg(i));
    l.poll();   // more than the log keeps, still all in this reply
    QVERIFY(!l.full);
    QCOMPARE(l.held.size(), std::size_t(1'000));
    l.poll();
    QVERIFY(!l.full);
    l.serial = old;   // older than the log: all rows
    l.poll();
    QVERIFY(l.full);
}

void tst_RowDelta::clients_everyVisibleChangeIsSent_data()
{
    using Change = std::function<void(UpDownClient&)>;
    QTest::addColumn<Change>("change");
    const auto row = [](const char* name, Change c) { QTest::newRow(name) << std::move(c); };
    row("name", [](UpDownClient& c) { c.setUserName(QStringLiteral("other")); });
    row("hash", [](UpDownClient& c) {
        const uint8 hash[16]{9, 9, 9};
        c.setUserHash(hash);
    });
    row("address", [](UpDownClient& c) { c.setConnectAddress(Address::fromString(QStringLiteral("80.1.2.3"))); });
    row("port", [](UpDownClient& c) { c.setUserPort(4711); });
    row("download state", [](UpDownClient& c) { c.setDownloadState(DownloadState::OnQueue); });
    row("upload state", [](UpDownClient& c) { c.setUploadState(UploadState::OnUploadQueue); });
    row("source origin", [](UpDownClient& c) { c.setSourceFrom(SourceFrom::Kademlia); });
}

void tst_RowDelta::clients_everyVisibleChangeIsSent()
{
    using Change = std::function<void(UpDownClient&)>;
    QFETCH(Change, change);
    ClientList list;
    for (int i = 0; i < 40; ++i)
        addClient(list, i);
    KnownGui gui;
    QVERIFY(gui.poll(list));
    QCOMPARE(gui.sent, 40);
    gui.poll(list);
    QCOMPARE(gui.sent, 0);

    UpDownClient* c = list.items()[17];
    const size_t before = KnownClientRows::stampOf(*c);
    change(*c);
    QVERIFY(KnownClientRows::stampOf(*c) != before);
    gui.poll(list);
    QCOMPARE(gui.sent, 1);
    list.deleteAll();
}

void tst_RowDelta::clients_comeAndGo()
{
    ClientList list;
    for (int i = 0; i < 30; ++i)
        addClient(list, i);
    KnownGui gui;
    gui.poll(list);
    QCOMPARE(gui.store.rows().size(), std::size_t(30));

    for (const UpDownClient* c : list.items())
        QCOMPARE(list.findByRowId(c->rowId()), c);
    QCOMPARE(list.findByRowId(0), nullptr);

    // one goes, another with the same hash comes: two rows, told apart by rowId
    UpDownClient* gone = list.items()[3];
    list.removeClient(gone);
    delete gone;
    addClient(list, 3)->setUserName(QStringLiteral("again"));
    QVERIFY(gui.poll(list));
    QCOMPARE(gui.sent, 1);
    QCOMPARE(gui.store.rows().size(), std::size_t(30));
    QCOMPARE(std::ranges::count_if(gui.store.rows(), [](const ClientRow& r) { return r.userName == QLatin1String("again"); }), 1);
    QVERIFY(gui.store.serial() != 0);
    QVERIFY(!gui.poll(list));
    list.deleteAll();
    QVERIFY(gui.poll(list));
    QVERIFY(gui.store.rows().empty());
}

void tst_RowDelta::clients_ed3kNodes()
{
    const auto node = [](const QString& id, const QString& key, qint64 waited, const QString& state) {
        return QCborMap{{QStringLiteral("network"), QStringLiteral("ed3k")}, {QStringLiteral("userHash"), id},
                        {QStringLiteral("key"), key}, {QStringLiteral("waitStartTime"), waited},
                        {QStringLiteral("downloadState"), state}};
    };
    ClientList list;
    addClient(list, 1);
    const QString a(32, u'a'), b(32, u'b');
    // the same ID under both keys: two rows
    s_nodes = {node(a, QStringLiteral("Node"), 5, {}), node(a, QStringLiteral("Anonymous"), 5, {}),
               node(b, QStringLiteral("Node"), 5, {})};
    KnownGui gui;
    gui.poll(list);
    QCOMPARE(gui.store.rows().size(), std::size_t(4));
    // time passing is no change
    s_nodes[2] = node(b, QStringLiteral("Node"), 2000, {});
    gui.poll(list);
    QCOMPARE(gui.sent, 0);
    s_nodes[2] = node(b, QStringLiteral("Node"), 2000, QStringLiteral("OnQueue"));
    QVERIFY(gui.poll(list));
    QCOMPARE(gui.sent, 1);
    s_nodes.removeAt(0);
    QVERIFY(gui.poll(list));
    QCOMPARE(gui.store.rows().size(), std::size_t(3));
    list.deleteAll();
}

void tst_RowDelta::clients_cost()
{
    ClientList list;
    for (int i = 0; i < 10'000; ++i)
        addClient(list, i);
    QElapsedTimer t;
    t.start();
    constexpr int kRounds = 5;
    qsizetype wholeBytes = 0, changeBytes = 0;
    for (int i = 0; i < kRounds; ++i)
        wholeBytes = QCborValue(KnownClientRows::all(&list)).toCbor().size();
    const double whole = double(t.nsecsElapsed()) / 1e6 / kRounds;
    RowDelta<qint64> delta;
    uint64 since = uint64(KnownClientRows::changes(&list, delta, 0, 0).value(QStringLiteral("serial")).toInteger());
    t.start();
    for (int i = 1; i <= kRounds; ++i) {
        const QCborMap r = KnownClientRows::changes(&list, delta, since, i * 1500);
        since = uint64(r.value(QStringLiteral("serial")).toInteger());
        changeBytes = QCborValue(r).toCbor().size();
    }
    const double changes = double(t.nsecsElapsed()) / 1e6 / kRounds;
    qInfo("10000 idle clients: whole list %.1f ms, %lld bytes; changes %.1f ms, %lld bytes", whole, qlonglong(wholeBytes),
          changes, qlonglong(changeBytes));
    QVERIFY(changeBytes * 5 < wholeBytes);
    list.deleteAll();
}

QTEST_MAIN(tst_RowDelta)
#include "tst_RowDelta.moc"
