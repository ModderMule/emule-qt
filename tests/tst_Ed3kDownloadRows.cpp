/// @file tst_Ed3kDownloadRows.cpp
/// @brief The ed3k rows of the Transfers download list (controls/Ed3kDownloadRows) from
/// hand-built GetEd3kDownloads CBOR: the block runs (utils/BlockRuns) as the eD2K bar's gaps,
/// pending blocks and sources per 4 MiB piece; the bar painted by eD2K's painter.

#include "prefs/Preferences.h"
#include "controls/CategoryFilterProxy.h"
#include "controls/DownloadInfoRows.h"
#include "controls/DownloadListModel.h"
#include "controls/DownloadProgressDelegate.h"
#include "controls/Ed3kDownloadRows.h"
#include "utils/BlockRuns.h"

#include <QScopeGuard>
#include <QAbstractItemModelTester>
#include <QCborArray>
#include <QCborMap>
#include <QIcon>
#include <QImage>
#include <QPainter>
#include <QTest>

using namespace eMule;

namespace {

constexpr qint64 kBlock = 256 * 1024;
constexpr qint64 kPiece = 16 * kBlock;

std::vector<bool> bits(std::initializer_list<int> v)
{
    std::vector<bool> out;
    for (const int b : v)
        out.push_back(b != 0);
    return out;
}

} // namespace

class tst_Ed3kDownloadRows : public QObject {
    Q_OBJECT

private slots:
    void runsRoundTrip();
    void damagedRunsAreRefused();
    void aRowCarriesTheBlocks();
    void anOlderCoreDrawsOneRun();
    void theBarIsPaintedByPiece();
    void aNetworkJobRow();
    void aCompletingRowShowsItsStep();
    void missingFilesAreNotComplete();
    void infoRowsAreNoSources();
    void jobRowsKnowTheirWindow();
    void networksColumn();
    void candidatesShowAsNetworksAndSources();
    void networksShowTheirGlobes();
    void aFolderHoldsItsFiles();
    void aFolderIsFoundByItsFiles();
    void aFolderWithoutItsListSaysSo();
};

namespace {

QCborMap member(const QString& root, const QString& path, int state = 0)
{
    return QCborMap{{QStringLiteral("root"), root}, {QStringLiteral("name"), path.section(QLatin1Char('/'), -1)},
                    {QStringLiteral("size"), 1000}, {QStringLiteral("done"), 250}, {QStringLiteral("state"), state},
                    {QStringLiteral("sources"), 2}, {QStringLiteral("set"), QStringLiteral("set|7")},
                    {QStringLiteral("setPath"), path}};
}

QCborMap folderRow()
{
    return QCborMap{{QStringLiteral("root"), QStringLiteral("set|7")}, {QStringLiteral("network"), QStringLiteral("set")},
                    {QStringLiteral("name"), QStringLiteral("Holiday")}, {QStringLiteral("size"), 2000},
                    {QStringLiteral("done"), 500}, {QStringLiteral("files"), 2}};
}

std::vector<DownloadRow> rowsOf(const QCborArray& downloads)
{
    return ed3kDownloadRows(QCborMap{{QStringLiteral("downloads"), downloads}});
}

} // namespace

/// An ed3k folder: one row, its files below it, their sources below those.
void tst_Ed3kDownloadRows::aFolderHoldsItsFiles()
{
    const QCborMap alone{{QStringLiteral("root"), QStringLiteral("cc")}, {QStringLiteral("name"), QStringLiteral("alone.bin")},
                         {QStringLiteral("size"), 10}};
    DownloadListModel model;
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
    model.setDownloads(rowsOf({member(QStringLiteral("aa"), QStringLiteral("day 1/a.jpg")), alone,
                               member(QStringLiteral("bb"), QStringLiteral("b.jpg")), folderRow()}));
    QCOMPARE(model.rowCount(), 2);
    QCOMPARE(model.downloadCount(), 4);
    QCOMPARE(model.fileCount(), 3);

    const QModelIndex folder = model.index(1, 0);
    QCOMPARE(model.hashOf(folder), QStringLiteral("set|7"));
    QVERIFY(model.downloadOf(folder)->isFolder());
    QVERIFY(!model.downloadOf(folder)->isNetworkJob());
    QVERIFY(folder.data(kFolderRowRole).toBool());
    QVERIFY(!model.isSourceRow(folder));
    QCOMPARE(model.rowCount(folder), 2);
    QCOMPARE(model.membersOf(QStringLiteral("set|7")).size(), std::size_t(2));

    // a member is a download, its name with the subfolder
    const QModelIndex a = model.index(0, 0, folder);
    QCOMPARE(a.parent(), folder);
    QVERIFY(!model.isSourceRow(a));
    QCOMPARE(model.hashOf(a), QStringLiteral("aa"));
    QCOMPARE(a.data().toString(), QStringLiteral("day 1/a.jpg"));
    QCOMPARE(model.indexAt(0).data().toString(), QStringLiteral("alone.bin"));

    // its sources are one level down
    SourceRow src;
    src.userHash = QStringLiteral("n1");
    src.userName = QStringLiteral("peer");
    model.setSources(QStringLiteral("aa"), {src});
    const QPersistentModelIndex source(model.index(0, 0, a));
    QVERIFY(model.isSourceRow(source));
    QCOMPARE(source.parent(), a);
    QCOMPARE(model.sourceAt(source)->userName, QStringLiteral("peer"));
    QCOMPARE(model.hashOf(source), QStringLiteral("aa"));

    // a file above leaves, one of the folder completes: the rest stays where it is
    const QPersistentModelIndex b(model.index(1, 0, folder));
    model.setDownloads(rowsOf({member(QStringLiteral("aa"), QStringLiteral("day 1/a.jpg")),
                               member(QStringLiteral("bb"), QStringLiteral("b.jpg"), 3), folderRow()}));
    QCOMPARE(model.rowCount(), 1);
    QVERIFY(source.isValid() && b.isValid());
    QCOMPARE(model.hashOf(b), QStringLiteral("bb"));
    QVERIFY(model.downloadOf(b)->isComplete());
    QCOMPARE(b.parent().row(), 0);

    // more members; then the folder goes with what it holds, one file stays on its own
    model.setDownloads(rowsOf({member(QStringLiteral("dd"), QStringLiteral("d.jpg")), member(QStringLiteral("bb"), QStringLiteral("b.jpg")),
                               member(QStringLiteral("aa"), QStringLiteral("day 1/a.jpg")), folderRow()}));
    QCOMPARE(model.rowCount(model.index(0, 0)), 3);
    model.setDownloads(rowsOf({member(QStringLiteral("bb"), QStringLiteral("b.jpg"))}));
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(model.downloadCount(), 1);
    QCOMPARE(model.index(0, 0).data().toString(), QStringLiteral("b.jpg"));   // no folder: the plain name

    // and back below it
    model.setDownloads(rowsOf({member(QStringLiteral("bb"), QStringLiteral("b.jpg")), folderRow()}));
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(model.rowCount(model.index(0, 0)), 1);
    model.setDownloads({});
    QCOMPARE(model.rowCount(), 0);
}

/// The filter box and the sort: through the view's proxies.
void tst_Ed3kDownloadRows::aFolderIsFoundByItsFiles()
{
    DownloadListModel model;
    DownloadSortProxy sorted;
    sorted.setSourceModel(&model);
    sorted.setSortRole(Qt::UserRole);
    CategoryFilterProxy shown;
    shown.setSourceModel(&sorted);
    shown.sort(DownloadListModel::ColFileName, Qt::DescendingOrder);
    model.setDownloads(rowsOf({member(QStringLiteral("aa"), QStringLiteral("a.jpg")), member(QStringLiteral("bb"), QStringLiteral("b.jpg")), folderRow()}));
    QCOMPARE(shown.rowCount(), 1);
    const QModelIndex folder = shown.index(0, 0);
    QCOMPARE(shown.rowCount(folder), 2);
    QCOMPARE(shown.index(0, 0, folder).data().toString(), QStringLiteral("b.jpg"));
    shown.setTextFilter({QStringLiteral("a.jpg")}, 0);
    QCOMPARE(shown.rowCount(), 1);
    shown.setTextFilter({QStringLiteral("holiday")}, 0);
    QCOMPARE(shown.rowCount(), 1);
    shown.setTextFilter({QStringLiteral("nothing")}, 0);
    QCOMPARE(shown.rowCount(), 0);
}

void tst_Ed3kDownloadRows::aFolderWithoutItsListSaysSo()
{
    DownloadListModel model;
    QCborMap row = folderRow();
    row.insert(QStringLiteral("size"), 0);
    row.insert(QStringLiteral("files"), 0);
    const auto status = [&](int list) {
        row.insert(QStringLiteral("listState"), list);
        model.setDownloads(rowsOf({row}));
        return model.index(0, DownloadListModel::ColStatus).data().toString();
    };
    QCOMPARE(status(1), QStringLiteral("Searching for file list…"));
    QCOMPARE(status(2), QStringLiteral("File list not found yet"));
    QCOMPARE(status(0), QStringLiteral("Waiting"));
}

void tst_Ed3kDownloadRows::aCompletingRowShowsItsStep()
{
    QCborMap m;
    m.insert(QStringLiteral("root"), QStringLiteral("ab"));
    m.insert(QStringLiteral("size"), qint64(1000));
    m.insert(QStringLiteral("done"), qint64(1000));
    m.insert(QStringLiteral("state"), 2);
    m.insert(QStringLiteral("completionPermille"), 425);
    QCborMap list;
    list.insert(QStringLiteral("downloads"), QCborArray{m});
    QCOMPARE(ed3kDownloadRows(list).at(0).fileOp, 1);   // hashing
    QCOMPARE(ed3kDownloadRows(list).at(0).completionPermille, 425);

    m.insert(QStringLiteral("copying"), true);
    list.insert(QStringLiteral("downloads"), QCborArray{m});
    QCOMPARE(ed3kDownloadRows(list).at(0).fileOp, 2);

    m.insert(QStringLiteral("state"), 3);   // complete: no step left
    list.insert(QStringLiteral("downloads"), QCborArray{m});
    QCOMPARE(ed3kDownloadRows(list).at(0).completionPermille, -1);
}

// Its disk unplugged: 0 %, all red, under Error, not under Complete; Complete again once back
void tst_Ed3kDownloadRows::missingFilesAreNotComplete()
{
    QCborMap m{{QStringLiteral("root"), QStringLiteral("ab")}, {QStringLiteral("name"), QStringLiteral("x.bin")},
               {QStringLiteral("size"), 1000}, {QStringLiteral("done"), 1000}, {QStringLiteral("state"), 3},
               {QStringLiteral("missing"), QStringLiteral("/Volumes/WD/in")}};
    DownloadListModel model;
    const auto show = [&] { model.setDownloads(ed3kDownloadRows(QCborMap{{QStringLiteral("downloads"), QCborArray{m}}})); };
    const auto at = [&](int col, int role) { return model.index(0, col).data(role); };
    show();
    QVERIFY(at(DownloadListModel::ColStatus, Qt::DisplayRole).toString().contains(QStringLiteral("WD")));
    QCOMPARE(at(DownloadListModel::ColProgress, Qt::UserRole).toDouble(), 0.0);
    const auto bar = at(DownloadListModel::ColProgress, DownloadListModel::BarDataRole).value<DownloadBarData>();
    QCOMPARE(bar.gaps, (QList<qint64>{0, 999}));
    const auto facts = at(0, kCategoryFactsRole).value<CategoryRowFacts>();
    QCOMPARE(int(facts.state), int(CategoryRowFacts::Erroneous));
    QVERIFY(facts.unfinished);

    m.remove(QStringLiteral("missing"));
    show();
    QCOMPARE(at(DownloadListModel::ColStatus, Qt::DisplayRole).toString(), QStringLiteral("Complete"));
    QCOMPARE(at(DownloadListModel::ColProgress, Qt::UserRole).toDouble(), 100.0);
}

void tst_Ed3kDownloadRows::runsRoundTrip()
{
    const std::vector<std::vector<bool>> cases = {
        {},
        bits({1}),
        bits({0}),
        bits({1, 1, 0, 0, 0, 1}),
        bits({0, 1, 0, 1, 0, 1, 1}),
        std::vector<bool>(1000, true),
        std::vector<bool>(70000, false),   // a run over two varint bytes
    };
    for (const auto& c : cases) {
        const QByteArray runs = encodeBlockRuns(c);
        const auto back = decodeBlockRuns(runs, c.size());
        QVERIFY(back.has_value());
        QVERIFY(*back == c);
    }
    // in order, half done: a few bytes only
    std::vector<bool> half(4000, false);
    std::fill(half.begin(), half.begin() + 2000, true);
    QCOMPARE(encodeBlockRuns(half).size(), 4);
    // first block clear: a set run of 0 first
    QCOMPARE(encodeBlockRuns(bits({0, 1})), QByteArray("\x00\x01\x01", 3));
}

void tst_Ed3kDownloadRows::damagedRunsAreRefused()
{
    QVERIFY(!decodeBlockRuns(QByteArray("\x02", 1), 3));          // short of the count
    QVERIFY(!decodeBlockRuns(QByteArray("\x02\x02", 2), 3));      // over it
    QVERIFY(!decodeBlockRuns(QByteArray("\x81", 1), 3));          // cut off varint
    QVERIFY(!decodeBlockRuns(QByteArray(), kMaxBlockRunBits + 1));
    QVERIFY(decodeBlockRuns(QByteArray(), 0).has_value());
    QCOMPARE(blockRanges(bits({1, 0, 0, 1, 0}), false, 10, 45), (QList<qint64>{10, 29, 40, 44}));
    QCOMPARE(blockRanges(bits({0, 0}), false, 10, 15), (QList<qint64>{0, 14}));
}

void tst_Ed3kDownloadRows::aRowCarriesTheBlocks()
{
    // 2 pieces + 1 block: blocks 0-1 held, 2-3 asked for, the rest missing; sources 3 and 0
    const qint64 size = 2 * kPiece + kBlock - 100;
    std::vector<bool> held(33, false);
    held[0] = held[1] = true;
    std::vector<bool> pending(33, false);
    pending[2] = pending[3] = true;
    QCborMap m{{QStringLiteral("root"), QStringLiteral("ab").repeated(32)},
               {QStringLiteral("name"), QStringLiteral("film.mkv")},
               {QStringLiteral("size"), size},
               {QStringLiteral("done"), 2 * kBlock},
               {QStringLiteral("state"), 0},
               {QStringLiteral("priority"), 2},
               {QStringLiteral("sources"), 3},
               {QStringLiteral("transferring"), 1},
               {QStringLiteral("blockSize"), kBlock},
               {QStringLiteral("blocks"), encodeBlockRuns(held)},
               {QStringLiteral("pending"), encodeBlockRuns(pending)},
               {QStringLiteral("pieceSize"), kPiece},
               {QStringLiteral("avail"), QByteArray("\x03\x00\x01", 3)}};
    const auto rows = ed3kDownloadRows(QCborMap{{QStringLiteral("downloads"), QCborArray{m}}});
    QCOMPARE(rows.size(), std::size_t(1));
    const DownloadRow& r = rows.front();
    QVERIFY(r.isEd3k());
    QCOMPARE(r.priority, QStringLiteral("high"));
    QCOMPARE(r.status, QStringLiteral("ready"));
    QVERIFY(r.hasBarRanges);
    QCOMPARE(r.gaps, (QList<qint64>{2 * kBlock, size - 1}));
    QCOMPARE(r.pending, (QList<qint64>{2 * kBlock, 4 * kBlock - 1}));
    QCOMPARE(r.partFreq, (QList<quint16>{3, 0, 1}));
    QCOMPARE(r.partFreqUnit, kPiece);
    // part detail: piece 0 started, the others empty
    QCOMPARE(r.partMap, QByteArray("\x01\x00\x00", 3));

    // what the progress cell hands the painter
    DownloadListModel model;
    model.setDownloads(rows);
    const auto bar = model.index(0, DownloadListModel::ColProgress).data(DownloadListModel::BarDataRole).value<DownloadBarData>();
    QCOMPARE(bar.fileSize, size);
    QCOMPARE(bar.gaps, r.gaps);
    QCOMPARE(bar.pending, r.pending);
    QCOMPARE(bar.freqUnit, kPiece);
    QCOMPARE(bar.partMap, r.partMap);
}

void tst_Ed3kDownloadRows::anOlderCoreDrawsOneRun()
{
    QCborMap m{{QStringLiteral("size"), 1000}, {QStringLiteral("done"), 400}, {QStringLiteral("state"), 1}};
    const DownloadRow r = ed3kDownloadRow(m);
    QVERIFY(r.isPaused);
    QCOMPARE(r.gaps, (QList<qint64>{400, 999}));
    QVERIFY(r.pending.isEmpty());
    // complete: no gaps at all
    QCborMap done{{QStringLiteral("size"), 1000}, {QStringLiteral("done"), 1000}, {QStringLiteral("state"), 3}};
    QVERIFY(ed3kDownloadRow(done).gaps.isEmpty());
}

void tst_Ed3kDownloadRows::theBarIsPaintedByPiece()
{
    // piece 0 missing with 1 source (blue), piece 1 missing with none (red), piece 2 held
    const qint64 size = 3 * kPiece;
    DownloadBarData bar;
    bar.fileSize = size;
    bar.gaps = {0, 2 * kPiece - 1};
    bar.partFreq = {1, 0, 0};
    bar.freqUnit = kPiece;
    QImage img(300, 10, QImage::Format_RGB32);
    img.fill(Qt::white);
    {
        QPainter p(&img);
        paintDownloadBar(p, img.rect(), bar, 33.0, false, false);
    }
    const QColor first = img.pixelColor(50, 6);
    const QColor second = img.pixelColor(150, 6);
    const QColor third = img.pixelColor(250, 6);
    QVERIFY2(first.blue() > 200 && first.red() < 60, qPrintable(first.name()));   // a source: blue
    QVERIFY2(second.red() > 200 && second.blue() < 60, qPrintable(second.name())); // none: red
    QVERIFY2(third.red() < 140 && third.blue() < 140, qPrintable(third.name()));   // held: dark
}

// single transfer mode: a torrent joined with ed3k as a Transfers row (SingleTransfer::transferRow)
void tst_Ed3kDownloadRows::aNetworkJobRow()
{
    const QCborMap m{{QStringLiteral("root"), QStringLiteral("torrent|bt:v1:AB")},
                     {QStringLiteral("network"), QStringLiteral("torrent")},
                     {QStringLiteral("name"), QStringLiteral("Big Buck Bunny")},
                     {QStringLiteral("size"), 1000}, {QStringLiteral("done"), 250},
                     {QStringLiteral("rate"), 50}, {QStringLiteral("sources"), 4}, {QStringLiteral("transferring"), 4},
                     {QStringLiteral("state"), 0}, {QStringLiteral("mode"), true}};
    const DownloadRow r = ed3kDownloadRow(m);
    QVERIFY(r.isEd3k());
    QVERIFY(r.isNetworkJob());
    QCOMPARE(r.hash, QStringLiteral("torrent|bt:v1:AB"));
    QCOMPARE(r.ed3kNetwork, QStringLiteral("torrent"));
    QCOMPARE(r.status, QStringLiteral("ready"));
    QCOMPARE(r.timeRemaining, qint64(15));

    DownloadListModel model;
    model.setDownloads({r});
    // #261: the name stays plain, the Networks column says BitTorrent + ed3k
    QCOMPARE(model.data(model.index(0, DownloadListModel::ColFileName), Qt::DisplayRole).toString(),
             QStringLiteral("Big Buck Bunny"));
    QCOMPARE(model.data(model.index(0, DownloadListModel::ColNetworks), Qt::ToolTipRole).toString(),
             QStringLiteral("BitTorrent, ed3k"));
    {   // names in the cell with the Display option only
        const QModelIndex cell = model.index(0, DownloadListModel::ColNetworks);
        QCOMPARE(cell.data().toString(), QString());
        QVERIFY(!cell.data(Qt::DecorationRole).value<QIcon>().isNull());
        thePrefs.setShowNetworkNames(true);
        const auto restore = qScopeGuard([] { thePrefs.setShowNetworkNames(false); });
        QCOMPARE(cell.data().toString(), QStringLiteral("BitTorrent, ed3k"));
        QVERIFY(!cell.data(Qt::DecorationRole).isValid());
    }
    const QString tip = model.data(model.index(0, DownloadListModel::ColFileName), Qt::ToolTipRole).toString();
    QVERIFY2(tip.contains(QStringLiteral("single transfer mode")), qPrintable(tip));
    QVERIFY2(!tip.contains(r.hash), qPrintable(tip));   // its key is no eD2K hash
    // a plain ed3k root is no network job
    QVERIFY(!ed3kDownloadRow(QCborMap{{QStringLiteral("root"), QString(64, u'a')}}).isNetworkJob());
}

// a line per network, the lookup and dropped candidates: child rows, but no sources
void tst_Ed3kDownloadRows::infoRowsAreNoSources()
{
    const auto net = downloadInfoRow({{QStringLiteral("info"), QStringLiteral("network")}, {QStringLiteral("net"), QStringLiteral("cand:torrent")},
                                      {QStringLiteral("userHash"), QStringLiteral("info:net:cand:torrent")},
                                      {QStringLiteral("sources"), 8}, {QStringLiteral("transferring"), 3}, {QStringLiteral("datarate"), 500}});
    QVERIFY(net);
    QVERIFY(net->info == SourceInfo::Network && !net->isClient());
    QCOMPARE(net->software, QStringLiteral("8 (3)"));
    QCOMPARE(net->datarate, 500);
    const auto lookup = downloadInfoRow({{QStringLiteral("info"), QStringLiteral("lookup")}, {QStringLiteral("searching"), true}});
    QVERIFY(lookup);
    QVERIFY(lookup->info == SourceInfo::Lookup && lookup->hasInsight() && !lookup->infoStatus.isEmpty());
    const auto dropped = downloadInfoRow({{QStringLiteral("info"), QStringLiteral("dropped")}, {QStringLiteral("candNet"), QStringLiteral("torrent")},
                                          {QStringLiteral("userName"), QStringLiteral("fake.mkv")}, {QStringLiteral("why"), 0}});
    QVERIFY(dropped);
    QVERIFY(dropped->info == SourceInfo::Dropped && dropped->infoTip.contains(QStringLiteral("fake.mkv")));
    // a source, or a kind of a newer core
    QVERIFY(!downloadInfoRow({{QStringLiteral("userName"), QStringLiteral("peer")}}));
    QVERIFY(!downloadInfoRow({{QStringLiteral("info"), QStringLiteral("later")}}));
    QVERIFY(net->hasInsight() && !dropped->hasInsight());
    // details need something to ask for: a user hash, a row key or an ed3k node (#370)
    SourceRow known;
    known.userHash = QString(32, QLatin1Char('a'));
    QVERIFY(known.isClient() && !known.hasInsight());
    QVERIFY(!SourceRow{}.isClient());
}

// "Show all downloads": a job that keeps its own window, and one of a network in single mode
void tst_Ed3kDownloadRows::jobRowsKnowTheirWindow()
{
    QCborMap m{{QStringLiteral("root"), QStringLiteral("hoster|h42")}, {QStringLiteral("network"), QStringLiteral("hoster")},
               {QStringLiteral("name"), QStringLiteral("a.rar")}, {QStringLiteral("size"), 10},
               {QStringLiteral("link"), QStringLiteral("https://example.org/a.rar")}};
    const DownloadRow own = ed3kDownloadRow(m);
    QVERIFY(own.isNetworkJob() && !own.networkMode);
    QCOMPARE(own.networkId(), QStringLiteral("h42"));
    QCOMPARE(own.networkLink, QStringLiteral("https://example.org/a.rar"));
    m.insert(QStringLiteral("mode"), true);
    QVERIFY(ed3kDownloadRow(m).networkMode);
}

// #261: own network first, then the joined ones; icons side by side
void tst_Ed3kDownloadRows::networksColumn()
{
    const auto nets = [](const DownloadRow& r) -> QString {
        DownloadListModel model;
        model.setDownloads({r});
        const QModelIndex i = model.index(0, DownloadListModel::ColNetworks);
        const auto icon = model.data(i, Qt::DecorationRole).value<QIcon>();
        const QString text = model.data(i, Qt::ToolTipRole).toString();
        // one 16 px icon per network, 2 px apart (the delegate reads the aspect ratio)
        const int count = int(text.count(QStringLiteral(", "))) + 1;
        const QList<QSize> sizes = icon.availableSizes();
        if (sizes.isEmpty() || sizes.constFirst().width() * 16 != sizes.constFirst().height() * (16 + (count - 1) * 18))
            return QStringLiteral("bad icon");
        return text;
    };
    DownloadRow ed2k;
    ed2k.hash = QStringLiteral("00112233445566778899aabbccddeeff");
    QCOMPARE(nets(ed2k), QStringLiteral("eD2K"));
    ed2k.jointEd3k = true;
    QCOMPARE(nets(ed2k), QStringLiteral("eD2K, ed3k"));

    // an ed3k root known as a torrent and an eD2K file, under the anonymous key
    const QCborMap m{{QStringLiteral("root"), QString(64, u'b')},
                     {QStringLiteral("key"), QStringLiteral("Anonymous")},
                     {QStringLiteral("aliases"), QCborArray{
                          QCborMap{{QStringLiteral("network"), QStringLiteral("torrent")}, {QStringLiteral("name"), QStringLiteral("t")}},
                          QCborMap{{QStringLiteral("network"), QStringLiteral("ed2k")}, {QStringLiteral("id"), QStringLiteral("x")}},
                          QCborMap{{QStringLiteral("network"), QStringLiteral("torrent")}, {QStringLiteral("name"), QStringLiteral("t2")}}}}};
    const DownloadRow root = ed3kDownloadRow(m);
    QCOMPARE(root.ed3kAliasNets, (QStringList{QStringLiteral("torrent"), QStringLiteral("ed2k")}));
    QCOMPARE(nets(root), QStringLiteral("ed3k (anonymous key), eD2K, BitTorrent"));
    QCOMPARE(nets(ed3kDownloadRow(QCborMap{{QStringLiteral("root"), QString(64, u'c')}})), QStringLiteral("ed3k"));

    // single transfer mode, not joined: its own network only
    DownloadRow job = ed3kDownloadRow(QCborMap{{QStringLiteral("root"), QStringLiteral("usenet|7")},
                                               {QStringLiteral("network"), QStringLiteral("usenet")},
                                               {QStringLiteral("joined"), false}});
    QCOMPARE(nets(job), QStringLiteral("Usenet"));
    // joined, and a torrent has the file too
    job = ed3kDownloadRow(QCborMap{{QStringLiteral("root"), QStringLiteral("usenet|7")},
                                   {QStringLiteral("network"), QStringLiteral("usenet")},
                                   {QStringLiteral("joined"), true},
                                   {QStringLiteral("ed3kNets"), QCborArray{QStringLiteral("torrent")}}});
    QCOMPARE(nets(job), QStringLiteral("Usenet, ed3k, BitTorrent"));
    // an eD2K file: also what its ed3k root is known as
    ed2k.ed3kAliasNets = {QStringLiteral("hoster"), QStringLiteral("torrent")};
    QCOMPARE(nets(ed2k), QStringLiteral("eD2K, ed3k, BitTorrent, Hoster"));
}

// #320: candidate files in the Networks column and as source rows with the candidate icon
void tst_Ed3kDownloadRows::candidatesShowAsNetworksAndSources()
{
    const QString hash = QString(64, u'd');
    const QCborMap m{{QStringLiteral("root"), hash},
                     {QStringLiteral("candidates"),
                      QCborArray{QCborMap{{QStringLiteral("net"), QStringLiteral("torrent")}, {QStringLiteral("proven"), true},
                                          {QStringLiteral("name"), QStringLiteral("same.movie.bin")}, {QStringLiteral("bytes"), 10}},
                                 QCborMap{{QStringLiteral("net"), QStringLiteral("ed2k")}, {QStringLiteral("name"), QStringLiteral("same.bin")}},
                                 QCborMap{{QStringLiteral("net"), QStringLiteral("usenet")}}}}};   // unknown: left out
    const DownloadRow row = ed3kDownloadRow(m);
    QCOMPARE(row.candidates.size(), qsizetype(2));
    QVERIFY(row.candidates.at(0).proven && !row.candidates.at(1).proven);

    DownloadListModel model;
    model.setDownloads({row});
    const QModelIndex nets = model.index(0, DownloadListModel::ColNetworks);
    QCOMPARE(model.data(nets, Qt::UserRole).toString(), QStringLiteral("ed3k, BitTorrent candidate, eD2K candidate"));
    const QString tip = model.data(nets, Qt::ToolTipRole).toString();
    QVERIFY2(tip.contains(QStringLiteral("same.movie.bin")) && tip.contains(QStringLiteral("under test")), qPrintable(tip));
    const QList<QSize> sizes = model.data(nets, Qt::DecorationRole).value<QIcon>().availableSizes();
    QVERIFY(!sizes.isEmpty() && sizes.constFirst().width() * 16 == sizes.constFirst().height() * (16 + 2 * 18));
    // an eD2K download's ed3k candidate is its joint root: one ed3k entry, "?" until proven
    QList<TransferNet> joint{TransferNet::Ed2k, TransferNet::Ed3k, TransferNet::Torrent};
    appendCandidateNets(joint, {TransferCandidate{CandidateNet::Ed3k, false, {}, 0}});
    QCOMPARE(joint, (QList<TransferNet>{TransferNet::Ed2k, TransferNet::CandEd3kTest, TransferNet::Torrent}));
    joint = {TransferNet::Ed2k, TransferNet::Ed3kAnon};
    appendCandidateNets(joint, {TransferCandidate{CandidateNet::Ed3k, true, {}, 0}, TransferCandidate{CandidateNet::Torrent, false, {}, 0}});
    QCOMPARE(joint, (QList<TransferNet>{TransferNet::Ed2k, TransferNet::CandEd3k, TransferNet::CandTorrentTest}));
    // two of one network: proven wins, one entry
    joint = {TransferNet::Public};
    appendCandidateNets(joint, {TransferCandidate{CandidateNet::Ed2k, false, {}, 0}, TransferCandidate{CandidateNet::Ed2k, true, {}, 0}});
    QCOMPARE(joint, (QList<TransferNet>{TransferNet::Public, TransferNet::CandEd2k}));
    // expandable with only candidates feeding it
    QVERIFY(model.hasChildren(model.index(0, 0)));

    SourceRow src;
    src.userName = QStringLiteral("same.movie.bin");
    src.userHash = QStringLiteral("cand:torrent:07");
    src.candidate = CandidateNet::Torrent;
    src.candidateProven = true;
    src.candidateSources = 12;
    src.downloadState = QStringLiteral("Downloading");
    src.software = QStringLiteral("BitTorrent candidate");
    model.setSources(hash, {src});
    const QModelIndex s = model.index(0, DownloadListModel::ColFileName, model.index(0, 0));
    QVERIFY(s.isValid());
    QCOMPARE(model.data(s.siblingAtColumn(DownloadListModel::ColStatus), Qt::DisplayRole).toString(), QStringLiteral("Candidate, proven"));
    QCOMPARE(model.data(s.siblingAtColumn(DownloadListModel::ColSize), Qt::DisplayRole).toString(), QStringLiteral("BitTorrent candidate"));
    QVERIFY(!model.data(s, Qt::DecorationRole).value<QIcon>().isNull());
    const QString srcTip = sourceTooltipText(src, false);
    QVERIFY2(srcTip.contains(QStringLiteral("proven")) && srcTip.contains(QStringLiteral("12")), qPrintable(srcTip));
    // under test and proven: two icons
    QVERIFY(candidateClientIcon(CandidateNet::Torrent, true).cacheKey() != candidateClientIcon(CandidateNet::Torrent, false).cacheKey());
    // EMULE_SCREENSHOT_DIR: the icons at 4x, to look at
    if (const QString dir = qEnvironmentVariable("EMULE_SCREENSHOT_DIR"); !dir.isEmpty()) {
        int n = 0;
        for (const CandidateNet net : {CandidateNet::Ed2k, CandidateNet::Ed3k, CandidateNet::Torrent})
            for (const bool proven : {false, true})
                QVERIFY(candidateClientIcon(net, proven).pixmap(64, 64).save(QStringLiteral("%1/candidate-%2.png").arg(dir).arg(n++)));
    }
}

// the Networks column: blue globe = eD2K and its Kad (once), red globe = ed3k; never the client icons
void tst_Ed3kDownloadRows::networksShowTheirGlobes()
{
    const auto img = [](const QIcon& icon, int w) { return icon.pixmap(QSize(w, 16), 2.0).toImage().convertToFormat(QImage::Format_ARGB32); };
    const QImage ed2k = img(transferNetsIcon({TransferNet::Ed2k}), 16);
    const QImage ed3k = img(transferNetsIcon({TransferNet::Ed3k}), 16);
    QVERIFY(!ed2k.isNull() && !ed3k.isNull());
    QVERIFY(ed2k != ed3k);
    QCOMPARE(img(transferNetsIcon({TransferNet::Ed2k, TransferNet::Kad}), 16), ed2k);
    QCOMPARE(img(transferNetsIcon({TransferNet::Kad}), 16), ed2k);
    QVERIFY(img(transferNetsIcon({TransferNet::Ed3kAnon}), 16) != ed3k);
    QVERIFY(img(transferNetsIcon({TransferNet::CandEd2k}), 16) != ed2k);
    // under test and proven differ
    QVERIFY(img(transferNetsIcon({TransferNet::CandEd2kTest}), 16) != img(transferNetsIcon({TransferNet::CandEd2k}), 16));
    QVERIFY(img(transferNetsIcon({TransferNet::CandEd3kTest}), 16) != img(transferNetsIcon({TransferNet::CandEd3k}), 16));
    QVERIFY(img(transferNetsIcon({TransferNet::CandTorrentTest}), 16) != img(transferNetsIcon({TransferNet::CandTorrent}), 16));
    // the user name column keeps the client icons
    QVERIFY(img(ed3kClientIcon(), 16) != ed3k);
    if (const QString dir = qEnvironmentVariable("EMULE_SCREENSHOT_DIR"); !dir.isEmpty())
        QVERIFY(transferNetsIcon({TransferNet::Ed2k, TransferNet::Ed3k, TransferNet::Ed3kAnon, TransferNet::CandEd2k, TransferNet::CandEd3kTest,
                                  TransferNet::Torrent}).pixmap(QSize(106, 16), 2.0).save(dir + QStringLiteral("/networks.png")));
}

QTEST_MAIN(tst_Ed3kDownloadRows)
#include "tst_Ed3kDownloadRows.moc"
