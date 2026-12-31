/// @file tst_ClientSelection.cpp
/// @brief Client list selection across a poll refresh (issue #253).
///
/// A client leaving the Uploading list made Qt's SingleSelection view select the
/// neighbour row — also when the leaving row was only current, not selected. MFC
/// selects nothing (UploadListCtrl.cpp:447 RemoveClient). Runs the panel's exact
/// refresh: save → setClients (keyed row removal) → restore.

#include "controls/ClientListModel.h"
#include "utils/ClientSelection.h"
#include "utils/ViewNavigation.h"

#include <QTest>
#include <QTreeView>

#include <array>

using namespace eMule;
using namespace Qt::StringLiterals;

namespace {

ClientRow client(const QString& hash)
{
    ClientRow r;
    r.userHash = hash;
    r.userName = hash;
    return r;
}

std::vector<ClientRow> clients(const QStringList& hashes)
{
    std::vector<ClientRow> rows;
    for (const QString& h : hashes)
        rows.push_back(client(h));
    return rows;
}

/// One client list as TransferPanel builds it: model, sort proxy, row view.
struct ClientList {
    ClientListModel model{ClientListMode::Uploading};
    ClientFilterProxy proxy;
    QTreeView view;

    explicit ClientList(QAbstractItemView::SelectionMode mode = QAbstractItemView::SingleSelection)
    {
        model.setClients(clients({u"A"_s, u"B"_s, u"C"_s, u"D"_s}));
        proxy.setSourceModel(&model);
        view.setModel(&proxy);
        view.setSelectionMode(mode);
        view.setSelectionBehavior(QAbstractItemView::SelectRows);
    }

    QModelIndex row(int r) const { return proxy.index(r, 0); }

    /// TransferPanel::applyClients without the scroll bars
    void refresh(const QStringList& hashes)
    {
        const QStringList keys = ClientSelection::save(&view, &model);
        model.setClients(clients(hashes));
        ClientSelection::restore(&view, &model, keys);
    }

    QStringList selected() const
    {
        QStringList out;
        for (const QModelIndex& idx : view.selectionModel()->selectedRows(0))
            out << model.clientAt(proxy.mapToSource(idx).row())->userHash;
        out.sort();
        return out;
    }
};

} // namespace

class tst_ClientSelection : public QObject {
    Q_OBJECT

private slots:
    void selectedRowLeaves_selectsNothing()
    {
        ClientList list;
        list.view.setCurrentIndex(list.row(1));   // click B
        QCOMPARE(list.selected(), QStringList{u"B"_s});

        list.refresh({u"A"_s, u"C"_s, u"D"_s});
        QCOMPARE(list.selected(), QStringList{});
    }

    void unselectedCurrentRowLeaves_selectsNothing()
    {
        // current without selection: focus, or a Ctrl+click deselect
        ClientList list;
        list.view.selectionModel()->setCurrentIndex(list.row(1), QItemSelectionModel::NoUpdate);
        QCOMPARE(list.selected(), QStringList{});

        list.refresh({u"A"_s, u"C"_s, u"D"_s});
        QCOMPARE(list.selected(), QStringList{});
    }

    void noUserHash_rowsStayApart()
    {
        // no hello yet: all share the zero hash (issue #370)
        const auto rows = [](std::initializer_list<int> ids) {
            std::vector<ClientRow> out;
            for (const int id : ids) {
                ClientRow r = client(QString(32, u'0'));
                r.rowId = id;
                r.detailsKey = u"client:%1"_s.arg(id);
                out.push_back(r);
            }
            return out;
        };
        ClientList list;
        list.model.setClients(rows({1, 2, 3}));
        list.view.setCurrentIndex(list.row(1));
        const QStringList keys = ClientSelection::save(&list.view, &list.model);
        list.model.setClients(rows({1, 2, 3}));
        ClientSelection::restore(&list.view, &list.model, keys);
        QCOMPARE(list.view.selectionModel()->selectedRows(0).size(), 1);
        const auto* sel = list.model.clientAt(list.proxy.mapToSource(list.view.currentIndex()).row());
        QVERIFY(sel);
        QCOMPARE(sel->rowId, 2);
        QCOMPARE(sel->requestKey(), u"client:2"_s);
    }

    void hashAndDetails_data()
    {
        QTest::addColumn<QString>("userHash");
        QTest::addColumn<QString>("detailsKey");
        QTest::addColumn<bool>("hash");      // friends, chat, shared files, Unban
        QTest::addColumn<bool>("details");
        const QString node(32, u'b');
        QTest::newRow("eD2K") << node << QString() << true << true;
        QTest::newRow("no hello") << QString(32, u'0') << u"client:7"_s << false << true;
        QTest::newRow("empty") << QString() << QString() << false << false;
        QTest::newRow("ed3k") << QString(u"ed3k:"_s + node) << QString() << false << true;
        QTest::newRow("ed3k anonymous") << QString(u"ed3k:anon:"_s + node) << QString() << false << true;
        QTest::newRow("ed3k web source") << QString(u"ed3k:web:"_s + node + node) << QString() << false << false;
        QTest::newRow("BitTorrent") << u"bt:1|10.0.0.1"_s << QString() << false << false;
        QTest::newRow("candidate") << u"cand:torrent:00"_s << QString() << false << false;
    }
    void hashAndDetails()
    {
        QFETCH(QString, userHash);
        QFETCH(QString, detailsKey);
        ClientIdentity id;
        id.userHash = userHash;
        id.detailsKey = detailsKey;
        QTEST(id.hasUserHash(), "hash");
        QTEST(id.hasDetails(), "details");
    }

    void detailsWalk_skipsRowsWithoutDetails()
    {
        // a BitTorrent peer between two ed3k nodes: Next stopped on it, the dialog stayed (#370)
        const QString first = u"ed3k:"_s + QString(32, u'a');
        const QString last = u"ed3k:"_s + QString(32, u'b');
        ClientList list;
        list.model.setClients(clients({first, u"bt:1|10.0.0.1"_s, last}));
        const auto accept = [](const QModelIndex& i) { return i.data(ClientListModel::DetailsRole).toBool(); };
        const QModelIndex to = ViewNav::step(&list.view, list.row(0), 1, accept);
        QCOMPARE(to.row(), 2);
        QCOMPARE(list.selected(), QStringList{last});
        QCOMPARE(ViewNav::peekStep(&list.view, to, -1, accept).row(), 0);
        QVERIFY(!ViewNav::peekStep(&list.view, to, 1, accept).isValid());
    }

    void otherRowLeaves_selectionStays()
    {
        ClientList list;
        list.view.setCurrentIndex(list.row(1));

        list.refresh({u"A"_s, u"B"_s, u"D"_s});
        QCOMPARE(list.selected(), QStringList{u"B"_s});
        QCOMPARE(list.view.currentIndex().row(), 1);
    }

    void nothingSelected_rowLeaves_staysEmpty()
    {
        ClientList list;
        list.refresh({u"B"_s, u"C"_s, u"D"_s});
        QCOMPARE(list.selected(), QStringList{});
    }

    void multiSelection_keepsSurvivorsOnly()
    {
        // Known Clients is ExtendedSelection
        ClientList list(QAbstractItemView::ExtendedSelection);
        auto* sel = list.view.selectionModel();
        sel->setCurrentIndex(list.row(0), QItemSelectionModel::NoUpdate);
        sel->select(list.row(0), QItemSelectionModel::Select | QItemSelectionModel::Rows);
        sel->select(list.row(2), QItemSelectionModel::Select | QItemSelectionModel::Rows);

        list.refresh({u"B"_s, u"C"_s, u"D"_s});
        QCOMPARE(list.selected(), QStringList{u"C"_s});
    }

    void networkFilter()
    {
        ClientList list;
        auto rows = clients({u"2k"_s, u"3k"_s, u"nt"_s, u"two"_s, u"bt"_s, u"nntp"_s, u"host"_s});
        for (std::size_t i : {1u, 2u, 3u})
            rows[i].network = ClientNetwork::Ed3k;
        rows[2].ed3kJoin = u"torrent"_s;
        rows[3].ed3kJoins = {u"torrent"_s, u"usenet"_s};   // Known Clients: files of two joins
        rows[4].network = ClientNetwork::Bt;
        rows[5].network = ClientNetwork::Usenet;
        rows[6].network = ClientNetwork::Hoster;
        list.model.setClients(rows);

        const auto shown = [&list] {
            QStringList out;
            for (int r = 0; r < list.proxy.rowCount(); ++r)
                out << list.model.clientAt(list.proxy.mapToSource(list.row(r)).row())->userHash;
            return out;
        };
        const std::array<QStringList, ClientFilterProxy::NetworkFilterCount> expected{
            QStringList{u"2k"_s, u"3k"_s, u"nt"_s, u"two"_s, u"bt"_s, u"nntp"_s, u"host"_s},
            QStringList{u"2k"_s}, QStringList{u"3k"_s, u"nt"_s, u"two"_s},
            QStringList{u"nt"_s, u"two"_s, u"bt"_s}, QStringList{u"two"_s, u"nntp"_s}};
        const auto counts = list.proxy.networkCounts();
        for (int f = 0; f < ClientFilterProxy::NetworkFilterCount; ++f) {
            list.proxy.setNetworkFilter(f);
            QCOMPARE(shown(), expected[std::size_t(f)]);
            QCOMPARE(counts[std::size_t(f)], int(expected[std::size_t(f)].size()));
        }

        // a refresh keeps the filter; a hidden row is not selected
        list.proxy.setNetworkFilter(ClientFilterProxy::Ed2kClients);
        list.view.setCurrentIndex(list.row(0));
        rows.erase(rows.begin() + 1);
        list.model.setClients(rows);
        QCOMPARE(shown(), QStringList{u"2k"_s});
        list.proxy.setNetworkFilter(ClientFilterProxy::Ed3kClients);
        QCOMPARE(list.selected(), QStringList{});
    }

    // hoster proxy upload: hoster icon right of the ed3k icon, Hoster in Networks
    void ed3kProxyRow_showsHosterSecond()
    {
        ClientListModel model{ClientListMode::Uploading};
        auto rows = clients({u"plain"_s, u"proxy"_s});
        for (auto& r : rows)
            r.network = ClientNetwork::Ed3k;
        rows[1].ed3kProxy = true;
        model.setClients(rows);

        const auto iconWidth = [&model](int r) {
            const auto icon = model.data(model.index(r, 0), Qt::DecorationRole).value<QIcon>();
            const QList<QSize> sizes = icon.availableSizes();
            return sizes.isEmpty() ? icon.actualSize(QSize(64, 16)).width() : sizes.constFirst().width();
        };
        QVERIFY(iconWidth(1) > iconWidth(0));
        const int nets = model.networksColumn();
        QVERIFY(nets >= 0);
        QCOMPARE(model.data(model.index(0, nets), Qt::UserRole).toString(), u"ed3k"_s);
        QVERIFY(model.data(model.index(1, nets), Qt::UserRole).toString().contains(u"Hoster"_s));
        QVERIFY(model.data(model.index(1, 0), Qt::ToolTipRole).toString().contains(u"Hoster proxy"_s));
    }
};

QTEST_MAIN(tst_ClientSelection)
#include "tst_ClientSelection.moc"
