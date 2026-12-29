/// @file tst_TorrentListModel.cpp
/// @brief The Torrents tab's row model: decode, upsert/remove, sort, state names.

#include "prefs/Preferences.h"
#include "controls/FolderTreeModel.h"
#include "controls/RowReply.h"
#include "controls/SortableItems.h"
#include "controls/TorrentListModel.h"
#include "controls/TorrentProgressDelegate.h"
#include "utils/ShareRatio.h"

#include <QScopeGuard>
#include <QAbstractItemModelTester>
#include <QCborArray>
#include <QCborMap>
#include <QIcon>
#include <QSet>
#include <QSignalSpy>
#include <QTest>

using namespace eMule;

namespace {

QCborMap row(const QString& id, const QString& name, qint64 size, double progress, int state,
             qint64 rateDown = 0)
{
    return QCborMap{
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("size"), size},
        {QStringLiteral("done"), qint64(double(size) * progress)},
        {QStringLiteral("progress"), progress},
        {QStringLiteral("state"), state},
        {QStringLiteral("rateDown"), rateDown},
        {QStringLiteral("hasMetadata"), true},
        {QStringLiteral("hashV1"), QStringLiteral("0123456789abcdef0123456789abcdef01234567")},
        {QStringLiteral("pieceMap"), QByteArray("\x00\x80\xff", 3)},
        {QStringLiteral("eta"), qint64(-1)},
    };
}

QString sortedColumn(QSortFilterProxyModel& proxy, int column, Qt::SortOrder order)
{
    proxy.sort(column, order);
    QStringList names;
    for (int r = 0; r < proxy.rowCount(); ++r)
        names << proxy.index(r, TorrentListModel::ColName).data().toString();
    return names.join(QLatin1Char(','));
}

} // namespace

class tst_TorrentListModel : public QObject {
    Q_OBJECT

private slots:
    void decodesRow();
    void trackerColumn();
    void missingNameFallsBack();
    void upsertAndRemove();
    void setRowsMergesByKey();
    void aReplyWithChangesOnly();
    void sortsByValueNotText();
    // #219: lifetime / session upload and download columns
    void transferColumns();
    // #218: qBittorrent's ratio rule, not infinite for files that were on disk
    void shareRatioRule();
    void stateNames();
    void barRoles();
    void bucketColours();
    void filesAsChildren();
    void filesInFolders();
    // FolderTreeModel (built here for the Torrent Creator's picker): UNC roots (#213)
    void folderTreeAddedRoots();
    void networksColumn();
};

void tst_TorrentListModel::decodesRow()
{
    const TorrentRow r = torrentRowFromCbor(row(QStringLiteral("bt:v1:AA"), QStringLiteral("Ubuntu"),
                                                1000, 0.5, 3, 2048));
    QCOMPARE(r.id, QStringLiteral("bt:v1:AA"));
    QCOMPARE(r.name, QStringLiteral("Ubuntu"));
    QCOMPARE(r.size, 1000);
    QCOMPARE(r.done, 500);
    QCOMPARE(r.state, TorrentState::Downloading);
    QCOMPARE(r.rateDown, 2048);
    QCOMPARE(r.pieceMap.size(), 3);
    // absent keys keep their "unknown" defaults
    QCOMPARE(r.peersTotal, -1);
    QCOMPARE(r.queuePosition, -1);
    QCOMPARE(r.eta, -1);
}

void tst_TorrentListModel::missingNameFallsBack()
{
    QCborMap m = row(QStringLiteral("bt:v1:AA"), {}, 0, 0, 2);
    QCOMPARE(torrentRowFromCbor(m).name, QStringLiteral("0123456789abcdef0123456789abcdef01234567"));
    // an out-of-range state is clamped, not cast blindly
    m.insert(QStringLiteral("state"), 99);
    QCOMPARE(torrentRowFromCbor(m).state, TorrentState::Moving);
}

void tst_TorrentListModel::upsertAndRemove()
{
    TorrentListModel model;
    QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    QSignalSpy reset(&model, &QAbstractItemModel::modelReset);

    model.upsertRow(torrentRowFromCbor(row(QStringLiteral("a"), QStringLiteral("A"), 10, 0, 3)));
    model.upsertRow(torrentRowFromCbor(row(QStringLiteral("b"), QStringLiteral("B"), 20, 0, 3)));
    QCOMPARE(model.rowCount(), 2);
    QCOMPARE(inserted.count(), 2);

    // same id: in place, no new row
    model.upsertRow(torrentRowFromCbor(row(QStringLiteral("a"), QStringLiteral("A2"), 10, 1, 5)));
    QCOMPARE(model.rowCount(), 2);
    QCOMPARE(changed.count(), 1);
    QCOMPARE(model.findById(QStringLiteral("a"))->name, QStringLiteral("A2"));

    model.removeRow(QStringLiteral("a"));
    model.removeRow(QStringLiteral("nope"));   // unknown id: ignored
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(model.idAt(0), QStringLiteral("b"));
    QCOMPARE(reset.count(), 0);   // never a reset: the view keeps its selection

    // an empty id is not a row
    model.upsertRow(TorrentRow{});
    QCOMPARE(model.rowCount(), 1);
}

void tst_TorrentListModel::setRowsMergesByKey()
{
    TorrentListModel model;
    model.setRows({torrentRowFromCbor(row(QStringLiteral("a"), QStringLiteral("A"), 1, 0, 3)),
                   torrentRowFromCbor(row(QStringLiteral("b"), QStringLiteral("B"), 1, 0, 3))});
    QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);

    model.setRows({torrentRowFromCbor(row(QStringLiteral("b"), QStringLiteral("B"), 1, 0, 5)),
                   torrentRowFromCbor(row(QStringLiteral("c"), QStringLiteral("C"), 1, 0, 3))});
    QCOMPARE(model.rowCount(), 2);
    QCOMPARE(removed.count(), 1);
    QCOMPARE(reset.count(), 0);
    QVERIFY(!model.findById(QStringLiteral("a")));
    QCOMPARE(model.findById(QStringLiteral("b"))->state, TorrentState::Seeding);
    QVERIFY(model.findById(QStringLiteral("c")));
}

void tst_TorrentListModel::aReplyWithChangesOnly()
{
    TorrentListModel model;
    QAbstractItemModelTester tester(&model);
    const auto reply = [&model](qint64 serial, bool full, qint64 count, const QCborArray& rows, const QCborArray& removed = {}) {
        return applyRowReply(model, QCborMap{{QStringLiteral("serial"), serial}, {QStringLiteral("full"), full},
                                             {QStringLiteral("count"), count}, {QStringLiteral("rows"), rows},
                                             {QStringLiteral("removed"), removed}}, torrentRowFromCbor);
    };
    const auto t = [](const char* id, double progress) { return row(QLatin1String(id), QLatin1String(id), 1000, progress, 3); };
    QCOMPARE(reply(5, true, 3, {t("a", 0), t("b", 0), t("c", 0)}), 5);
    // one changed, one gone, one new; the one not named stays
    QCOMPARE(reply(6, false, 3, {t("b", 0.5), t("d", 0)}, {QStringLiteral("a")}), 6);
    QCOMPARE(model.count(), 3);
    QVERIFY(!model.findById(QStringLiteral("a")));
    QVERIFY(model.findById(QStringLiteral("c")));
    QCOMPARE(model.findById(QStringLiteral("b"))->progress, 0.5);
    // a push in between is not undone by a reply that does not name its row
    model.upsertRow(torrentRowFromCbor(t("c", 0.9)));
    QCOMPARE(reply(7, false, 3, {}), 7);
    QCOMPARE(model.findById(QStringLiteral("c"))->progress, 0.9);
    // removed and added again: it stays
    QCOMPARE(reply(8, false, 3, {t("d", 0.1)}, {QStringLiteral("d")}), 8);
    QVERIFY(model.findById(QStringLiteral("d")));
    // another count than the core's: all of it next
    QCOMPARE(reply(9, false, 4, {}), 0);
    QCOMPARE(reply(10, true, 1, {t("z", 0)}), 10);
    QCOMPARE(model.count(), 1);
}

void tst_TorrentListModel::sortsByValueNotText()
{
    TorrentListModel model;
    // "9.77 KB" sorts after "1.00 MB" as text; the raw size must win
    model.setRows({
        torrentRowFromCbor(row(QStringLiteral("a"), QStringLiteral("Alpha"), 10'000, 0.07, 3, 900)),
        torrentRowFromCbor(row(QStringLiteral("b"), QStringLiteral("Bravo"), 1'048'576, 1.0, 5, 0)),
        torrentRowFromCbor(row(QStringLiteral("c"), QStringLiteral("Charlie"), 500, 0.5, 8, 50'000)),
    });
    SortValueProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);

    QCOMPARE(sortedColumn(proxy, TorrentListModel::ColSize, Qt::AscendingOrder),
             QStringLiteral("Charlie,Alpha,Bravo"));
    QCOMPARE(sortedColumn(proxy, TorrentListModel::ColProgress, Qt::DescendingOrder),
             QStringLiteral("Bravo,Charlie,Alpha"));
    QCOMPARE(sortedColumn(proxy, TorrentListModel::ColDownSpeed, Qt::DescendingOrder),
             QStringLiteral("Charlie,Alpha,Bravo"));
    // busy first, errors last
    QCOMPARE(sortedColumn(proxy, TorrentListModel::ColStatus, Qt::AscendingOrder),
             QStringLiteral("Alpha,Bravo,Charlie"));
    QCOMPARE(sortedColumn(proxy, TorrentListModel::ColName, Qt::DescendingOrder),
             QStringLiteral("Charlie,Bravo,Alpha"));
}

void tst_TorrentListModel::transferColumns()
{
    QCborMap a = row(QStringLiteral("a"), QStringLiteral("Alpha"), 1000, 1.0, 5);
    a.insert(QStringLiteral("uploaded"), qint64(9'000'000));
    a.insert(QStringLiteral("sessionUploaded"), qint64(2'000));
    a.insert(QStringLiteral("downloaded"), qint64(1'000));
    QCborMap b = row(QStringLiteral("b"), QStringLiteral("Bravo"), 1000, 1.0, 5);
    b.insert(QStringLiteral("uploaded"), qint64(500));
    b.insert(QStringLiteral("sessionUploaded"), qint64(500));
    b.insert(QStringLiteral("downloaded"), qint64(1'048'576));

    const TorrentRow ra = torrentRowFromCbor(a);
    QCOMPARE(ra.sessionUploaded, 2'000);
    // absent = 0, not unknown
    QCOMPARE(torrentRowFromCbor(row(QStringLiteral("c"), QStringLiteral("C"), 1, 1.0, 5)).sessionUploaded, 0);

    TorrentListModel model;
    model.setRows({ra, torrentRowFromCbor(b)});
    QCOMPARE(model.headerData(TorrentListModel::ColUploaded, Qt::Horizontal).toString(),
             QStringLiteral("Uploaded"));
    QVERIFY(!model.index(0, TorrentListModel::ColSessionUploaded).data().toString().isEmpty());

    SortValueProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    QCOMPARE(sortedColumn(proxy, TorrentListModel::ColUploaded, Qt::DescendingOrder),
             QStringLiteral("Alpha,Bravo"));
    QCOMPARE(sortedColumn(proxy, TorrentListModel::ColSessionUploaded, Qt::DescendingOrder),
             QStringLiteral("Alpha,Bravo"));
    QCOMPARE(sortedColumn(proxy, TorrentListModel::ColDownloaded, Qt::DescendingOrder),
             QStringLiteral("Bravo,Alpha"));
}

void tst_TorrentListModel::shareRatioRule()
{
    constexpr qint64 GB = 1'000'000'000;
    // seeded from files already on disk: base = what we have
    QCOMPARE(shareRatio(GB / 2, 0, GB), 0.5);
    // downloaded under 1 % of have: lost stats, base = have
    QCOMPARE(shareRatio(GB, GB / 200, GB), 1.0);
    // a real download
    QCOMPARE(shareRatio(GB, GB / 2, GB), 2.0);
    QCOMPARE(shareRatio(0, 0, 0), kShareRatioNone);
    QCOMPARE(shareRatio(0, 0, GB), 0.0);
    QCOMPARE(shareRatio(1, 0, 0), kShareRatioInfinite);
    QCOMPARE(shareRatio(qint64(kMaxShareRatio) * 10, 10, 10), kShareRatioInfinite);

    QCborMap m = row(QStringLiteral("a"), QStringLiteral("Alpha"), GB, 1.0, 5);
    m.insert(QStringLiteral("uploaded"), GB / 2);
    m.insert(QStringLiteral("downloaded"), qint64(0));
    m.insert(QStringLiteral("haveBytes"), GB);
    TorrentListModel model;
    model.setRows({torrentRowFromCbor(m)});
    const QString shown = model.index(0, TorrentListModel::ColRatio).data().toString();
    QVERIFY2(shown != QStringLiteral("∞"), qPrintable(shown));
    QCOMPARE(model.index(0, TorrentListModel::ColRatio).data(Qt::UserRole).toDouble(), 0.5);
}

void tst_TorrentListModel::stateNames()
{
    QSet<QString> seen;
    for (int s = 0; s <= int(TorrentState::Moving); ++s) {
        const QString name = torrentStateName(static_cast<TorrentState>(s));
        QVERIFY2(!name.isEmpty(), qPrintable(QString::number(s)));
        QVERIFY2(!seen.contains(name), qPrintable(name));
        seen.insert(name);
    }
    QCOMPARE(torrentStateName(TorrentState::Seeding), QStringLiteral("Seeding"));
    QVERIFY(torrentStateActive(TorrentState::Downloading));
    QVERIFY(!torrentStateActive(TorrentState::Paused));
    QVERIFY(!torrentStateActive(TorrentState::Seeding));

    // the Status column names the error
    TorrentListModel model;
    QCborMap m = row(QStringLiteral("e"), QStringLiteral("E"), 1, 0, 8);
    m.insert(QStringLiteral("error"), QStringLiteral("disk full"));
    model.upsertRow(torrentRowFromCbor(m));
    QVERIFY(model.index(0, TorrentListModel::ColStatus).data().toString().contains(
        QStringLiteral("disk full")));
}

void tst_TorrentListModel::barRoles()
{
    TorrentListModel model;
    model.upsertRow(torrentRowFromCbor(row(QStringLiteral("a"), QStringLiteral("A"), 100, 0.25, 7)));
    model.upsertRow(torrentRowFromCbor(row(QStringLiteral("b"), QStringLiteral("B"), 100, 1.0, 5)));
    const QModelIndex a = model.index(0, TorrentListModel::ColProgress);
    const QModelIndex b = model.index(1, TorrentListModel::ColProgress);
    QCOMPARE(a.data(kTorrentBarRole).toByteArray().size(), 3);
    QCOMPARE(a.data(kTorrentBarPercentRole).toDouble(), 25.0);
    QVERIFY(a.data(kTorrentBarPausedRole).toBool());
    QVERIFY(!a.data(kTorrentBarCompleteRole).toBool());
    QVERIFY(b.data(kTorrentBarCompleteRole).toBool());
    // parts no peer has
    QCborMap lacking = row(QStringLiteral("a"), QStringLiteral("A"), 100, 0.25, 3);
    lacking.insert(QStringLiteral("lackMap"), QByteArray("\x01\x00\x00", 3));
    model.upsertRow(torrentRowFromCbor(lacking));
    QCOMPARE(a.data(kTorrentBarLackRole).toByteArray(), QByteArray("\x01\x00\x00", 3));
    QVERIFY(b.data(kTorrentBarLackRole).toByteArray().isEmpty());
    // bar roles belong to the Progress column only
    QVERIFY(!model.index(0, TorrentListModel::ColName).data(kTorrentBarRole).isValid());
}

void tst_TorrentListModel::bucketColours()
{
    // empty: blue with peers, red without; full: grey; half: in between
    const QColor blue = TorrentProgressDelegate::bucketColor(0, true, false);
    const QColor red = TorrentProgressDelegate::bucketColor(0, false, false);
    const QColor have = TorrentProgressDelegate::bucketColor(255, true, false);
    QVERIFY(blue.blue() > blue.red());
    QVERIFY(red.red() > red.blue());
    QCOMPARE(have.red(), have.blue());
    const QColor half = TorrentProgressDelegate::bucketColor(128, true, false);
    QVERIFY(half != blue && half != have);
}

void tst_TorrentListModel::filesAsChildren()
{
    TorrentListModel model;
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
    QCborMap multi = row(QStringLiteral("m"), QStringLiteral("Album"), 30, 0, 3);
    multi.insert(QStringLiteral("numFiles"), 3);
    QCborMap single = row(QStringLiteral("s"), QStringLiteral("one.mkv"), 10, 0, 3);
    single.insert(QStringLiteral("numFiles"), 1);
    model.upsertRow(torrentRowFromCbor(single));
    model.upsertRow(torrentRowFromCbor(multi));

    const QModelIndex s = model.index(0, 0);
    const QModelIndex m = model.index(1, 0);
    QVERIFY(!model.hasChildren(s));          // single file: no arrow
    QVERIFY(model.hasChildren(m));           // the arrow shows before the files load
    QCOMPARE(model.rowCount(m), 0);
    QVERIFY(model.canFetchMore(m));
    QSignalSpy wanted(&model, &TorrentListModel::filesWanted);
    model.fetchMore(m);
    QCOMPARE(wanted.count(), 1);
    QCOMPARE(wanted.first().first().toString(), QStringLiteral("m"));

    const auto file = [](int index, const QString& path, qint64 size, qint64 done, int prio, bool pad = false) {
        return QCborMap{{QStringLiteral("index"), index}, {QStringLiteral("path"), path},
                        {QStringLiteral("size"), size}, {QStringLiteral("done"), done},
                        {QStringLiteral("priority"), prio}, {QStringLiteral("pad"), pad}};
    };
    model.setFiles(QStringLiteral("m"), QCborArray{file(0, QStringLiteral("Album/01.mp3"), 10, 10, 4),
                                                   file(1, QStringLiteral(".pad/1"), 5, 0, 4, true),
                                                   file(2, QStringLiteral("Album/cover.jpg"), 15, 0, 0)});
    QVERIFY(!model.canFetchMore(m));
    QCOMPARE(model.rowCount(m), 2);          // the pad file is left out
    const QModelIndex c0 = model.index(0, TorrentListModel::ColName, m);
    const QModelIndex c1 = model.index(1, TorrentListModel::ColStatus, m);
    QCOMPARE(c0.data().toString(), QStringLiteral("01.mp3"));
    QCOMPARE(c0.data(Qt::ToolTipRole).toString(), QStringLiteral("Album/01.mp3"));
    QCOMPARE(c0.parent(), m);
    QCOMPARE(model.idOf(c0), QStringLiteral("m"));
    QCOMPARE(model.fileAt(c1)->index, 2);
    QCOMPARE(c1.data().toString(), torrentFilePriorityName(0));
    QVERIFY(model.index(1, TorrentListModel::ColProgress, m).data(kTorrentBarPausedRole).toBool());
    QVERIFY(model.index(0, TorrentListModel::ColProgress, m).data(kTorrentBarCompleteRole).toBool());
    QCOMPARE(model.priorities(QStringLiteral("m")), (QList<int>{4, 4, 0}));   // pad files too

    // a row before it goes: the files keep their torrent
    model.removeRow(QStringLiteral("s"));
    const QModelIndex m2 = model.index(0, 0);
    QCOMPARE(model.idOf(model.index(0, 0, m2)), QStringLiteral("m"));
    QCOMPARE(model.index(0, 0, m2).parent().row(), 0);

    // same file list: in place
    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
    model.setFiles(QStringLiteral("m"), QCborArray{file(0, QStringLiteral("Album/01.mp3"), 10, 10, 4),
                                                   file(2, QStringLiteral("Album/cover.jpg"), 15, 15, 7)});
    QCOMPARE(removed.count(), 0);
    QCOMPARE(model.rowCount(m2), 2);

    // #310: done over size never shows past 100 %
    model.setFiles(QStringLiteral("m"), QCborArray{file(0, QStringLiteral("Album/01.mp3"), 1000, 1052, 4),
                                                   file(2, QStringLiteral("Album/cover.jpg"), 15, 15, 7)});
    const QModelIndex over = model.index(0, TorrentListModel::ColProgress, m2);
    QCOMPARE(over.data(kTorrentBarPercentRole).toDouble(), 100.0);
    QCOMPARE(over.data(Qt::UserRole).toDouble(), 1.0);
    model.removeRow(QStringLiteral("m"));
    QCOMPARE(model.rowCount(), 0);
}

// Report 101: folders and files as a tree, not a flat list
void tst_TorrentListModel::filesInFolders()
{
    TorrentListModel model;
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
    for (const char* id : {"x", "t"}) {
        QCborMap m = row(QString::fromLatin1(id), QStringLiteral("Show"), 100, 0, 3);
        m.insert(QStringLiteral("numFiles"), 4);
        model.upsertRow(torrentRowFromCbor(m));
    }
    const QString id = QStringLiteral("t");
    const auto files = [](int subPrio, qint64 done, const QString& last = QStringLiteral("Show/S1/subs/en.srt")) {
        const auto file = [](int index, const QString& path, qint64 size, qint64 have, int prio) {
            return QCborMap{{QStringLiteral("index"), index}, {QStringLiteral("path"), path},
                            {QStringLiteral("size"), size}, {QStringLiteral("done"), have},
                            {QStringLiteral("priority"), prio}};
        };
        return QCborArray{file(0, QStringLiteral("Show/readme.txt"), 10, 10, 4),
                          file(1, QStringLiteral("Show/S1/e1.mkv"), 60, done, 4),
                          file(2, QStringLiteral("Show/S1/e2.mkv"), 20, 0, 4),
                          file(3, last, 20, 0, subPrio)};
    };
    model.setFiles(id, files(0, 40));

    // the torrent's own folder is left out: readme.txt and S1 are right below it
    const QModelIndex t = model.index(1, 0);
    QCOMPARE(model.rowCount(t), 2);
    QVERIFY(!model.hasChildren(model.index(0, 0, t)));
    const QModelIndex s1 = model.index(1, 0, t);
    QCOMPARE(s1.data().toString(), QStringLiteral("S1"));
    QVERIFY(model.hasChildren(s1));
    QVERIFY(!model.canFetchMore(s1));
    QCOMPARE(model.rowCount(s1), 3);
    const QModelIndex subs = model.index(2, 0, s1);
    const QModelIndex srt = model.index(0, 0, subs);
    QCOMPARE(srt.data().toString(), QStringLiteral("en.srt"));
    QCOMPARE(srt.parent(), subs);
    QCOMPARE(subs.parent(), s1);
    QCOMPARE(s1.parent(), t);
    QCOMPARE(model.idOf(srt), id);
    QCOMPARE(model.fileAt(srt)->index, 3);

    // a folder: no file, but its files' sums and priority
    QVERIFY(!model.fileAt(s1) && !TorrentListModel::isTorrent(s1) && TorrentListModel::isTorrent(t));
    QList<int> under = model.filesUnder(s1);
    std::ranges::sort(under);
    QCOMPARE(under, (QList<int>{1, 2, 3}));
    QCOMPARE(model.filesUnder(srt), (QList<int>{3}));
    // Open Folder: a file's folder, a folder itself, below the save path
    QCOMPARE(model.folderOf(srt), QStringLiteral("Show/S1/subs"));
    QCOMPARE(model.folderOf(s1), QStringLiteral("Show/S1"));
    QCOMPARE(model.folderOf(model.index(0, 0, t)), QStringLiteral("Show"));
    QVERIFY(model.folderOf(t).isEmpty());
    QVERIFY(model.filesUnder(t).isEmpty());
    QCOMPARE(s1.siblingAtColumn(TorrentListModel::ColSize).data(Qt::UserRole).toLongLong(), 100);
    QCOMPARE(s1.siblingAtColumn(TorrentListModel::ColDone).data(Qt::UserRole).toLongLong(), 40);
    QCOMPARE(s1.siblingAtColumn(TorrentListModel::ColStatus).data().toString(), QStringLiteral("Mixed"));
    QCOMPARE(subs.siblingAtColumn(TorrentListModel::ColStatus).data().toString(), torrentFilePriorityName(0));

    // a poll changes values only: rows, and so open folders and the selection, stay
    const QPersistentModelIndex kept(srt);
    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    model.setFiles(id, files(4, 60));
    QCOMPARE(removed.count(), 0);
    QVERIFY(changed.count() > 0);
    QVERIFY(kept.isValid());
    QCOMPARE(s1.siblingAtColumn(TorrentListModel::ColDone).data(Qt::UserRole).toLongLong(), 60);
    QCOMPARE(s1.siblingAtColumn(TorrentListModel::ColStatus).data().toString(), torrentFilePriorityName(4));

    // a torrent above it goes: its files stay with it
    model.removeRow(QStringLiteral("x"));
    QCOMPARE(model.idOf(kept), id);

    // other paths: built anew
    model.setFiles(id, files(4, 60, QStringLiteral("Show/en.srt")));
    QCOMPARE(removed.count(), 2);
    QVERIFY(!kept.isValid());
    QCOMPARE(model.rowCount(model.index(0, 0)), 3);
}

void tst_TorrentListModel::folderTreeAddedRoots()
{
    using eMule::FolderTreeModel;
    // local: drives read off the GUI thread. No model tester: it would fetch the real disk
    FolderTreeModel model(nullptr, true);
    QSignalSpy loaded(&model, &FolderTreeModel::rootsLoaded);
    QCOMPARE(model.rowCount(), 0);   // nothing read on the GUI thread
    model.addRoot(QStringLiteral("//nas/zeta"), QStringLiteral("\\\\nas\\zeta"));   // held until the drives
    QCOMPARE(model.rowCount(), 0);
    // sleeping external disks wake in seconds: hasSubfolders() reads each volume
    QTRY_COMPARE_WITH_TIMEOUT(loaded.count(), 1, 60000);
    const int drives = model.rowCount() - 1;
    QVERIFY(drives > 0);

    QSignalSpy checks(&model, &FolderTreeModel::checksChanged);
    model.addRoot(QStringLiteral("//nas/alpha"), QStringLiteral("\\\\nas\\alpha"));
    model.addRoot(QStringLiteral("//NAS/Alpha"), QStringLiteral("dup"));   // same share
    QCOMPARE(model.rowCount(), drives + 2);
    // after the drives, by name
    QCOMPARE(model.index(drives, 0).data().toString(), QStringLiteral("\\\\nas\\alpha"));
    QCOMPARE(model.filePath(model.index(drives + 1, 0)), QStringLiteral("//nas/zeta"));
    QVERIFY(model.isAddedRoot(model.index(drives, 0)));
    QVERIFY(!model.isAddedRoot(model.index(0, 0)));

    model.setCheckedPaths({QStringLiteral("//nas/alpha/movies"), QStringLiteral("//nas/zeta")});
    model.removeRoot(QStringLiteral("//nas/alpha"));
    QCOMPARE(model.rowCount(), drives + 1);
    QCOMPARE(model.checkedPaths(), QStringList{QStringLiteral("//nas/zeta")});
    QCOMPARE(checks.count(), 1);

    model.removeRoot(QStringLiteral("/"));   // a drive is never removed
    QCOMPARE(model.rowCount(), drives + 1);
}

// #261: Public / I2P by the torrent's I2P mode, ed3k when joined
void tst_TorrentListModel::networksColumn()
{
    const auto nets = [](QCborMap m) {
        TorrentListModel model;
        model.setRows({torrentRowFromCbor(m)});
        const QModelIndex i = model.index(0, TorrentListModel::ColNetworks);
        if (model.data(i, Qt::DecorationRole).value<QIcon>().isNull())
            return QStringLiteral("no icon");
        return model.data(i, Qt::ToolTipRole).toString();
    };
    QCborMap m = row(QStringLiteral("bt:v1:AA"), QStringLiteral("a"), 10, 0, 3);
    QCOMPARE(nets(m), QStringLiteral("Public"));
    m.insert(QStringLiteral("i2pMode"), 1);
    QCOMPARE(nets(m), QStringLiteral("I2P"));
    m.insert(QStringLiteral("i2pMode"), 2);
    m.insert(QStringLiteral("ed3kJoined"), true);
    QCOMPARE(nets(m), QStringLiteral("Public, I2P, ed3k"));
    // an older core: the i2p flag alone means I2P only
    m.remove(QStringLiteral("i2pMode"));
    m.insert(QStringLiteral("i2p"), true);
    QCOMPARE(torrentRowFromCbor(m).i2pMode, 1);
    QCOMPARE(TorrentListModel().headerData(TorrentListModel::ColNetworks, Qt::Horizontal).toString(),
             QStringLiteral("Networks"));

    // Display option: names instead of the icons
    TorrentListModel model;
    model.setRows({torrentRowFromCbor(m)});
    const QModelIndex cell = model.index(0, TorrentListModel::ColNetworks);
    QCOMPARE(cell.data().toString(), QString());
    thePrefs.setShowNetworkNames(true);
    const auto restore = qScopeGuard([] { thePrefs.setShowNetworkNames(false); });
    QCOMPARE(cell.data().toString(), QStringLiteral("I2P, ed3k"));
    QVERIFY(!cell.data(Qt::DecorationRole).isValid());
}

void tst_TorrentListModel::trackerColumn()
{
    QCborMap m = row(QStringLiteral("bt:v1:AA"), QStringLiteral("a"), 10, 0, 3);
    const QString url = QStringLiteral("udp://t.example:80/announce");
    m.insert(QStringLiteral("tracker"), url);
    TorrentListModel model;
    model.setRows({torrentRowFromCbor(m)});
    QCOMPARE(model.data(model.index(0, TorrentListModel::ColTracker), Qt::DisplayRole).toString(), url);
    QCOMPARE(model.headerData(TorrentListModel::ColTracker, Qt::Horizontal).toString(), QStringLiteral("Tracker"));
}

QTEST_MAIN(tst_TorrentListModel)
#include "tst_TorrentListModel.moc"
