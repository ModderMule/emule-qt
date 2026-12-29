/// @file tst_SharedFilesModel.cpp
/// @brief The shared-files model takes a new list and single rows without a reset.

#include "prefs/Preferences.h"
#include "TestHelpers.h"

#include "controls/FilterEdit.h"
#include "controls/HashProgressBar.h"
#include "controls/SharedFilesModel.h"
#include "protocol/ED2KLink.h"
#include "dialogs/FileDetailsMerge.h"
#include "utils/SharedDirState.h"

#include <QScopeGuard>
#include <QAbstractItemModelTester>
#include <QElapsedTimer>
#include <QHeaderView>
#include <QPersistentModelIndex>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTreeWidget>

using namespace eMule;

class tst_SharedFilesModel : public QObject {
    Q_OBJECT

private slots:
    void hashProgressBar_showsAndHidesAfterTheEnd();
    void mergeFileDetails_sumsAgreesAndLists();
    void mergeFileDetails_ownCommentMergesLikeMfc();
    void altSort_sessionFiguresAndKadFirst();
    void sharedDirState_matchesWholeFoldersOnly();
    void sharedDirState_unshareWithSubdirs();
    void sharedDirState_keepsUncRoots();
    void sharedDirState_nestsUnderNearestSharedParent();
    void sharedDirState_collectsSubdirectoriesFromDisk();
    void sharedDirState_followsSymlinksOnce();
    void firstListIsAReset();
    void sameListAgainTouchesNothing();
    void newListKeepsSurvivorsInPlace();
    void upsertUpdatesOneRowOrAppends();
    void removeFilesDropsTheRowsAndKeepsTheIndexRight();
    void lookupsInsideTheChangeSignalsAreRight();
    void thousandsOfFilesLeaveAtOnce();
    void hashesMatchInEitherCase();
    void pathAndLinkComeBackAsSent();
    void browsedRowsWithoutAHashFallBackToAReset();
    void aLargeListIsDiffedQuickly();
    void completeSourcesReadAsARange();
    void hiddenColumnsCarryMfcsText();
    void sharedNetworksCellIsIconsOnly();
    void rowsWithoutAValueSortLastBothWays();
    void sizeSortsByMagnitudeNotByDigits();
    void textFilterMatchesTheCellText();
    void treeTextFilterFollowsRows();
    void filterEditSwitchesLists();
    void networkFilterSplitsByOrigin();
    void categoryFilterAndColumn();
    void categoryNodesFollowMfc();
    void incompleteCategoryFilterSplitsPartFiles();
    void incomingFilterIsMainDirOnly();
    void fileSetMenuFollowsMfc();
    void numericColumnsAreRightAligned();
    void ratioColumns();
    void powerShareSourceColumns();
};

namespace {

SharedFileRow row(int id, const char* name, int64_t requests = 0)
{
    SharedFileRow r;
    r.hash = QStringLiteral("%1").arg(id, 32, 16, QLatin1Char('0')).toUpper();
    r.fileName = QString::fromLatin1(name);
    r.fileSize = 1000 + id;
    r.requests = requests;
    return r;
}

QString names(const SharedFilesModel& model)
{
    QStringList out;
    for (int i = 0; i < model.fileCount(); ++i)
        out << model.fileAt(i)->fileName;
    return out.join(QLatin1Char(','));
}

} // namespace

void tst_SharedFilesModel::firstListIsAReset()
{
    SharedFilesModel model;
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
    QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
    QVERIFY(model.setFiles({row(1, "a"), row(2, "b")}));
    QCOMPARE(reset.count(), 1);
    QCOMPARE(model.fileCount(), 2);
    QVERIFY(model.containsHash(row(2, "b").hash));
}

void tst_SharedFilesModel::sameListAgainTouchesNothing()
{
    SharedFilesModel model;
    model.setFiles({row(1, "a"), row(2, "b"), row(3, "c")});

    QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
    // the daemon's map order is not stable; the list order here must be
    QVERIFY(!model.setFiles({row(3, "c"), row(1, "a"), row(2, "b")}));
    QCOMPARE(reset.count() + changed.count() + inserted.count() + removed.count(), 0);
    QCOMPARE(names(model), QStringLiteral("a,b,c"));
}

void tst_SharedFilesModel::newListKeepsSurvivorsInPlace()
{
    SharedFilesModel model;
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
    model.setFiles({row(1, "a"), row(2, "b"), row(3, "c"), row(4, "d"), row(5, "e")});
    const QPersistentModelIndex keepC(model.index(2, 0));
    const QPersistentModelIndex keepE(model.index(4, 0));

    QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
    QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);

    // a and d left (b too: two runs), c changed, f and g are new
    QVERIFY(!model.setFiles({row(7, "g"), row(5, "e"), row(3, "c", 9), row(6, "f")}));

    QCOMPARE(reset.count(), 0);
    QCOMPARE(removed.count(), 2);     // [d] and [a, b]
    QCOMPARE(changed.count(), 1);     // only c
    QCOMPARE(inserted.count(), 1);    // one batch
    QCOMPARE(names(model), QStringLiteral("c,e,g,f"));
    QVERIFY(keepC.isValid() && keepE.isValid());
    QCOMPARE(keepC.row(), 0);
    QCOMPARE(keepE.row(), 1);
    QCOMPARE(model.findByHash(row(3, "c").hash)->requests, 9);
    QVERIFY(!model.containsHash(row(1, "a").hash));
    QCOMPARE(model.findByHash(row(6, "f").hash)->fileName, QStringLiteral("f"));
}

void tst_SharedFilesModel::upsertUpdatesOneRowOrAppends()
{
    SharedFilesModel model;
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
    model.setFiles({row(1, "a"), row(2, "b")});

    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);

    model.upsertFiles({row(2, "b", 5)});
    QCOMPARE(changed.count(), 1);
    QCOMPARE(changed.first().at(0).toModelIndex().row(), 1);
    QCOMPARE(inserted.count(), 0);

    model.upsertFiles({row(2, "b", 5)});   // nothing new in it
    QCOMPARE(changed.count(), 1);

    // one known, two new, one of the new ones twice
    model.upsertFiles({row(1, "a", 3), row(3, "c"), row(4, "d"), row(3, "c", 8)});
    QCOMPARE(inserted.count(), 1);
    QCOMPARE(names(model), QStringLiteral("a,b,c,d"));
    QCOMPARE(model.findByHash(row(3, "c").hash)->requests, 8);
    QCOMPARE(model.findByHash(row(1, "a").hash)->requests, 3);
}

void tst_SharedFilesModel::removeFilesDropsTheRowsAndKeepsTheIndexRight()
{
    SharedFilesModel model;
    QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
    model.setFiles({row(1, "a"), row(2, "b"), row(3, "c")});

    QVERIFY(model.removeFiles({row(1, "a").hash}) == SharedFilesModel::Removal::Rows);
    QVERIFY(model.removeFiles({row(1, "a").hash}) == SharedFilesModel::Removal::None);
    QCOMPARE(names(model), QStringLiteral("b,c"));
    // the rows behind it moved: lookups and updates must land on the right one
    QCOMPARE(model.findByHash(row(3, "c").hash)->fileName, QStringLiteral("c"));
    model.upsertFiles({row(3, "c", 4)});
    QCOMPARE(model.fileAt(1)->requests, 4);

    model.clear();
    QVERIFY(!model.containsHash(row(2, "b").hash));
    model.upsertFiles({row(2, "b")});
    QCOMPARE(model.fileCount(), 1);
}

// selection slots run inside these signals and look rows up by hash
void tst_SharedFilesModel::lookupsInsideTheChangeSignalsAreRight()
{
    SharedFilesModel model;
    model.setFiles({row(1, "a"), row(2, "b"), row(3, "c"), row(4, "d"), row(5, "e")});
    int calls = 0;
    const auto check = [&] {
        ++calls;
        for (int i = 0; i < model.fileCount(); ++i)
            QCOMPARE(model.findByHash(model.hashAt(i)), model.fileAt(i));
    };
    connect(&model, &QAbstractItemModel::rowsRemoved, this, check);
    connect(&model, &QAbstractItemModel::rowsInserted, this, check);
    connect(&model, &QAbstractItemModel::dataChanged, this, check);
    connect(&model, &QAbstractItemModel::modelReset, this, check);
    model.removeFiles({row(2, "b").hash, row(4, "d").hash});   // two runs
    QCOMPARE(calls, 2);
    model.setFiles({row(3, "c", 7), row(5, "e"), row(6, "f")});   // one leaves, one changes, one comes
    QCOMPARE(calls, 5);
    model.resetFiles({row(8, "h"), row(3, "c")});
    QVERIFY(!model.containsHash(row(5, "e").hash));
    model.clear();
    QCOMPARE(calls, 7);
    QVERIFY(!model.findByHash(row(3, "c").hash));
}

void tst_SharedFilesModel::thousandsOfFilesLeaveAtOnce()
{
    constexpr int kRows = 20000;
    std::vector<SharedFileRow> files;
    QStringList third;
    QStringList rest;
    for (int i = 0; i < kRows; ++i) {
        files.push_back(row(i + 1, "f"));
        (i % 3 == 0 ? third : rest) << files.back().hash;
    }
    SharedFilesModel model;
    SharedFilesSortProxy proxy;
    proxy.setSourceModel(&model);
    model.setFiles(files);

    QElapsedTimer clock;
    clock.start();
    QVERIFY(model.removeFiles(third) == SharedFilesModel::Removal::Rows);
    const qint64 ms = clock.elapsed();
    qInfo("%lld of %d files left in %lld ms", qint64(third.size()), kRows, ms);
    QCOMPARE(model.fileCount(), int(rest.size()));
    QCOMPARE(proxy.rowCount(), int(rest.size()));
    for (int i = 0; i < model.fileCount(); i += 997)
        QCOMPARE(model.findByHash(rest[i]), model.fileAt(i));
    QVERIFY2(ms < eMule::testing::timeLimitMs(5000), qPrintable(QStringLiteral("%1 ms").arg(ms)));

    // most of the list: a reset
    QVERIFY(model.removeFiles(rest) == SharedFilesModel::Removal::Reset);
    QCOMPARE(model.fileCount(), 0);
}

void tst_SharedFilesModel::hashesMatchInEitherCase()
{
    SharedFilesModel model;
    SharedFileRow upper = row(0xABCDEF, "x");
    model.setFiles({upper});
    QVERIFY(model.containsHash(upper.hash.toString().toLower()));
    SharedFileRow lower = upper;
    lower.hash = upper.hash.toString().toLower();
    lower.requests = 2;
    model.upsertFiles({lower});
    QCOMPARE(model.fileCount(), 1);
    QVERIFY(model.removeFiles({upper.hash.toString().toLower()}) == SharedFilesModel::Removal::Rows);
}

// Neither is kept as sent: the row's other fields give them back
void tst_SharedFilesModel::pathAndLinkComeBackAsSent()
{
    SharedFileRow r = row(0xAB, "A & B [1080p], caf\u00e9.mkv");
    r.path = QStringLiteral("/data/films");
    QVERIFY(r.filePath().isEmpty());
    for (const QString& full : QStringList{QStringLiteral("/data/films/") + r.fileName, QStringLiteral("/data/films/other name.mkv"), QString()}) {
        r.setFilePath(full);
        QCOMPARE(r.filePath(), full);
    }
    r.path = QStringLiteral("C:/");
    r.setFilePath(QStringLiteral("C:/") + r.fileName);
    QCOMPARE(r.filePath(), QStringLiteral("C:/") + r.fileName);

    ED2KFileLink link;
    link.name = r.fileName;
    link.size = static_cast<uint64>(r.fileSize);
    link.hash = r.hash.bytes();
    QVERIFY(r.ed2kLink().isEmpty());
    r.setEd2kLink(link.toLink());
    QCOMPARE(r.ed2kLink(), link.toLink());
    std::array<uint8, 20> aich{};
    for (std::size_t i = 0; i < aich.size(); ++i)
        aich[i] = static_cast<uint8>(i * 13 + 7);
    link.aichHash = AICHHash(aich.data());
    link.hasValidAICHHash = true;
    const QString full = link.toLink({.aichHash = true});
    QVERIFY(full.contains(QStringLiteral("|h=")));
    r.setEd2kLink(full);
    QCOMPARE(r.ed2kLink(), full);
    r.setEd2kLink({});
    QVERIFY(r.ed2kLink().isEmpty());

    // rare parts copy and compare by value
    SharedFileRow copy = r;
    QVERIFY(copy == r);
    (void)copy.rare.edit();
    QVERIFY(copy == r);
    copy.rare.edit().artist = QStringLiteral("x");
    QVERIFY(copy != r);
    QVERIFY(r.rare->artist.isEmpty());
}

void tst_SharedFilesModel::browsedRowsWithoutAHashFallBackToAReset()
{
    SharedFilesModel model;
    SharedFileRow unshared;
    unshared.fileName = QStringLiteral("not shared.bin");
    model.resetFiles({unshared, unshared, row(1, "a")});
    QCOMPARE(model.fileCount(), 3);
    QVERIFY(model.containsHash(row(1, "a").hash));

    QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
    QVERIFY(model.setFiles({row(1, "a"), row(2, "b")}));   // back to the shared list
    QCOMPARE(reset.count(), 1);
    QCOMPARE(names(model), QStringLiteral("a,b"));
}

void tst_SharedFilesModel::aLargeListIsDiffedQuickly()
{
    constexpr int kFiles = 50000;
    std::vector<SharedFileRow> rows;
    rows.reserve(kFiles);
    for (int i = 0; i < kFiles; ++i)
        rows.push_back(row(i + 1, qPrintable(QStringLiteral("file %1").arg(i))));

    SharedFilesModel model;
    model.setFiles(rows);

    // every 100th file changed, every 1000th left, a few are new
    std::vector<SharedFileRow> next;
    next.reserve(kFiles);
    for (int i = 0; i < kFiles; ++i) {
        if (i % 1000 == 999)
            continue;
        next.push_back(rows[static_cast<size_t>(i)]);
        if (i % 100 == 0)
            next.back().requests = 1;
    }
    for (int i = 0; i < 10; ++i)
        next.push_back(row(kFiles + 1 + i, qPrintable(QStringLiteral("new %1").arg(i))));

    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    QElapsedTimer timer;
    timer.start();
    QVERIFY(!model.setFiles(std::move(next)));
    const qint64 ms = timer.elapsed();
    qInfo("diff of %d rows: %lld ms", kFiles, static_cast<long long>(ms));
    QCOMPARE(model.fileCount(), kFiles - 50 + 10);
    QCOMPARE(changed.count(), 500);
    // MSVC debug (checked iterators, debug heap) lands right at 2 s on a quiet machine
#if defined(_MSC_VER) && defined(_DEBUG)
    constexpr qint64 kBudgetMs = 10000;
#else
    constexpr qint64 kBudgetMs = 2000;
#endif
    QVERIFY2(ms < kBudgetMs, "the diff is no longer linear");
}

// MFC CSharedFilesCtrl::GetItemDisplayText case 10 (SharedFilesCtrl.cpp:641-648)
void tst_SharedFilesModel::completeSourcesReadAsARange()
{
    SharedFilesModel model;
    SharedFileRow same = row(1, "same"), below = row(2, "below"), range = row(3, "range"),
                  none = row(4, "none");
    same.completeSourcesLo = same.completeSourcesHi = 7;
    below.completeSourcesHi = 5;
    range.completeSourcesLo = 3;
    range.completeSourcesHi = 9;
    model.setFiles({same, below, range, none});

    const auto text = [&](int r) {
        return model.index(r, SharedFilesModel::ColCompleteSources).data().toString();
    };
    QCOMPARE(text(0), QStringLiteral("7"));
    QCOMPARE(text(1), QStringLiteral("< 5"));
    QCOMPARE(text(2), QStringLiteral("3 - 9"));
    QCOMPARE(text(3), QStringLiteral("0"));   // lo == hi wins over lo == 0 here
}

void tst_SharedFilesModel::hiddenColumnsCarryMfcsText()
{
    SharedFilesModel model;
    SharedFileRow r = row(0xAB, "song.mp3");
    r.acceptedUploads = 2;
    r.allTimeAccepted = 11;
    r.rare.edit().artist = QStringLiteral("Artist");
    r.rare.edit().album = QStringLiteral("Album");
    r.rare.edit().title = QStringLiteral("Title");
    r.length = 3725;
    r.bitrate = 192;
    r.codec = QStringLiteral("MP3");
    model.setFiles({r, row(2, "bare.bin")});

    const auto text = [&](int rowNo, int col) { return model.index(rowNo, col).data().toString(); };
    QCOMPARE(text(0, SharedFilesModel::ColFileId), r.hash.toString());
    QCOMPARE(text(0, SharedFilesModel::ColAccepted), QStringLiteral("2 (11)"));
    QCOMPARE(text(0, SharedFilesModel::ColArtist), QStringLiteral("Artist"));
    QCOMPARE(text(0, SharedFilesModel::ColAlbum), QStringLiteral("Album"));
    QCOMPARE(text(0, SharedFilesModel::ColTitle), QStringLiteral("Title"));
    QCOMPARE(text(0, SharedFilesModel::ColLength), QStringLiteral("1:02:05"));
    QCOMPARE(text(0, SharedFilesModel::ColBitrate), QStringLiteral("192 Kbit/s"));
    QCOMPARE(text(0, SharedFilesModel::ColCodec), QStringLiteral("MP3"));
    // no tag, no text
    QCOMPARE(text(1, SharedFilesModel::ColLength), QString());
    QCOMPARE(text(1, SharedFilesModel::ColBitrate), QString());

    QCOMPARE(model.headerData(SharedFilesModel::ColAccepted, Qt::Horizontal).toString(),
             QStringLiteral("Accepted Requests"));
}

// MFC paints two icons and no text (SharedFilesCtrl.cpp:585-595); "Yes|No" is the tip
void tst_SharedFilesModel::sharedNetworksCellIsIconsOnly()
{
    SharedFilesModel model;
    SharedFileRow both = row(1, "both"), kad = row(2, "kad"), none = row(3, "none"), ed3k = row(4, "ed3k"), anon = row(5, "anon");
    both.publishedED2K = both.kadPublished = true;
    kad.kadPublished = true;
    none.ed3kKey = QStringLiteral("Node");   // hashed, its records not out: no icon
    ed3k.ed3kPublished = anon.ed3kPublished = true;
    ed3k.ed3kKey = QStringLiteral("Node");
    anon.ed3kKey = QStringLiteral("Anonymous");
    model.setFiles({both, kad, none, ed3k, anon});

    const auto cell = [&](int r) { return model.index(r, SharedFilesModel::ColSharedNetworks); };
    QCOMPARE(model.headerData(SharedFilesModel::ColSharedNetworks, Qt::Horizontal).toString(),
             QStringLiteral("Shared eD2K|Kad|ed3k"));
    for (int r = 0; r < 5; ++r)
        QCOMPARE(cell(r).data().toString(), QString());
    QVERIFY(cell(0).data(Qt::DecorationRole).isValid());
    QVERIFY(cell(1).data(Qt::DecorationRole).isValid());
    QVERIFY(!cell(2).data(Qt::DecorationRole).isValid());
    QVERIFY(cell(0).data(Qt::ToolTipRole).toString().contains(QStringLiteral("Yes|Yes|No")));
    QVERIFY(cell(1).data(Qt::ToolTipRole).toString().contains(QStringLiteral("No|Yes|No")));
    QVERIFY(cell(3).data(Qt::ToolTipRole).toString().contains(QStringLiteral("No|No|Yes")));
    // ed3k right of Kad; grey under the anonymous key
    const auto image = [&](int r) { return cell(r).data(Qt::DecorationRole).value<QPixmap>().toImage(); };
    const QImage node = image(3), grey = image(4);
    QVERIFY(!node.isNull());
    QVERIFY(node != grey);
    int left = 0, right = 0;
    for (int y = 0; y < node.height(); ++y)
        for (int x = 0; x < node.width(); ++x)
            if (qAlpha(node.pixel(x, y)) > 0)
                ++(x < 40 ? left : right);
    QCOMPARE(left, 0);
    QVERIFY(right > 0);
    // Display option: names instead of the icons
    thePrefs.setShowNetworkNames(true);
    const auto restore = qScopeGuard([] { thePrefs.setShowNetworkNames(false); });
    QCOMPARE(cell(0).data().toString(), QStringLiteral("eD2K, Kad"));
    QCOMPARE(cell(2).data().toString(), QString());
    QCOMPARE(cell(4).data().toString(), QStringLiteral("ed3k (anonymous key)"));
    QVERIFY(!cell(0).data(Qt::DecorationRole).isValid());
    // eD2K is the first sort key, Kad the second, ed3k the third
    QVERIFY(cell(1).data(Qt::UserRole).toInt() > cell(3).data(Qt::UserRole).toInt());
    QVERIFY(cell(3).data(Qt::UserRole).toInt() > cell(2).data(Qt::UserRole).toInt());
    QVERIFY(cell(0).data(Qt::UserRole).toInt() > cell(1).data(Qt::UserRole).toInt());
    QVERIFY(cell(1).data(Qt::UserRole).toInt() > cell(2).data(Qt::UserRole).toInt());
}

// MFC's "undefined at bottom" comparers (SharedFilesCtrl.cpp:1211-1228)
void tst_SharedFilesModel::rowsWithoutAValueSortLastBothWays()
{
    SharedFilesModel model;
    SharedFileRow a = row(1, "a"), b = row(2, "b"), bare = row(3, "bare");
    a.rare.edit().artist = QStringLiteral("Abba");
    a.length = 100;
    b.rare.edit().artist = QStringLiteral("Zappa");
    b.length = 300;
    model.setFiles({bare, b, a});

    SharedFilesSortProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    const auto order = [&] {
        QStringList out;
        for (int i = 0; i < proxy.rowCount(); ++i)
            out << proxy.index(i, 0).data().toString();
        return out.join(QLatin1Char(','));
    };
    for (const int column : {SharedFilesModel::ColArtist, SharedFilesModel::ColLength}) {
        proxy.sort(column, Qt::AscendingOrder);
        QCOMPARE(order(), QStringLiteral("a,b,bare"));
        proxy.sort(column, Qt::DescendingOrder);
        QCOMPARE(order(), QStringLiteral("b,a,bare"));
    }
}

// int64_t is `long` on Linux: a comparator testing for LongLong fell through to
// the text branch there, and 1.5 GB sorted below 700 MB.
void tst_SharedFilesModel::sizeSortsByMagnitudeNotByDigits()
{
    SharedFilesModel model;
    SharedFileRow mb = row(1, "mb"), gb = row(2, "gb"), kb = row(3, "kb");
    mb.fileSize = 700'000'000;
    gb.fileSize = 1'500'000'000;
    kb.fileSize = 90'000;
    model.setFiles({mb, gb, kb});

    SharedFilesSortProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    const auto order = [&] {
        QStringList out;
        for (int i = 0; i < proxy.rowCount(); ++i)
            out << proxy.index(i, 0).data().toString();
        return out.join(QLatin1Char(','));
    };
    proxy.sort(SharedFilesModel::ColSize, Qt::AscendingOrder);
    QCOMPARE(order(), QStringLiteral("kb,mb,gb"));
    proxy.sort(SharedFilesModel::ColSize, Qt::DescendingOrder);
    QCOMPARE(order(), QStringLiteral("gb,mb,kb"));
}

// MFC CSharedFilesCtrl::IsFilteredOut (SharedFilesCtrl.cpp:1450-1470)
void tst_SharedFilesModel::networkFilterSplitsByOrigin()
{
    using P = SharedFilesSortProxy;
    SharedFileRow own = row(1, "own.iso"), bt = row(2, "bt.iso"), usenet = row(3, "usenet.iso"),
                  hoster = row(4, "hoster.iso"), both = row(5, "both.iso"), unshared = row(6, "unshared.iso");
    bt.fromTorrent = both.fromTorrent = true;
    usenet.fromUsenet = true;
    hoster.fromHoster = both.fromHoster = true;
    unshared.shareChecked = false;   // a browsed folder's
    usenet.isPartFile = true;

    SharedFilesModel model;
    model.setFiles({own, bt, usenet, hoster, both, unshared});
    P proxy;
    proxy.setSourceModel(&model);
    const auto listed = [&proxy] {
        QStringList out;
        for (int i = 0; i < proxy.rowCount(); ++i)
            out << proxy.index(i, 0).data().toString();
        out.sort();
        return out.join(QLatin1Char(','));
    };
    using Counts = std::array<int, P::NetworkFilterCount>;
    QCOMPARE(proxy.networkCounts(), (Counts{6, 2, 1, 1, 2}));
    proxy.setNetworkFilter(P::TorrentFiles);
    QCOMPARE(listed(), QStringLiteral("both.iso,bt.iso"));
    proxy.setNetworkFilter(P::Ed2kFiles);
    QCOMPARE(listed(), QStringLiteral("own.iso"));
    proxy.setNetworkFilter(P::UsenetFiles);
    QCOMPARE(listed(), QStringLiteral("usenet.iso"));
    proxy.setNetworkFilter(P::HosterFiles);
    QCOMPARE(listed(), QStringLiteral("both.iso,hoster.iso"));

    // the counts follow the folder and text filters, not the network
    proxy.setTextFilter({QStringLiteral("-own")}, SharedFilesModel::ColFileName);
    QCOMPARE(proxy.networkCounts(), (Counts{5, 2, 0, 1, 2}));
    proxy.setFolderFilter(SharedFilterType::Incomplete);
    QCOMPARE(proxy.networkCounts(), (Counts{1, 0, 0, 1, 0}));
    QCOMPARE(proxy.rowCount(), 0);

    // a row that gains an origin moves
    proxy.setFolderFilter(SharedFilterType::AllShared);
    own.fromHoster = true;
    model.upsertFiles({own});
    QCOMPARE(listed(), QStringLiteral("both.iso,hoster.iso"));   // still text-filtered
    proxy.setTextFilter({}, SharedFilesModel::ColFileName);
    QCOMPARE(listed(), QStringLiteral("both.iso,hoster.iso,own.iso"));
}

void tst_SharedFilesModel::categoryFilterAndColumn()
{
    SharedFileRow none = row(1, "none.iso"), movie = row(2, "movie.mkv"), part = row(3, "part.mkv"), gone = row(4, "gone.mkv");
    movie.category = part.category = 1;
    part.isPartFile = true;
    gone.category = 7;
    SharedFilesModel model;
    model.setFiles({none, movie, part, gone});
    model.setCategoryNames({QStringLiteral("All"), QStringLiteral("Movies")});
    const auto text = [&](int r) { return model.index(r, SharedFilesModel::ColCategory).data().toString(); };
    QCOMPARE(text(0), QString());
    QCOMPARE(text(1), QStringLiteral("Movies"));
    QCOMPARE(text(3), QStringLiteral("Cat 7"));

    SharedFilesSortProxy proxy;
    proxy.setSourceModel(&model);
    QCOMPARE(proxy.rowCount(), 4);
    proxy.setCategoryFilter(1);
    QCOMPARE(proxy.rowCount(), 2);
    QCOMPARE(proxy.networkCounts()[SharedFilesSortProxy::AllNetworks], 2);
    QCOMPARE(proxy.rowsInCategory(0), 4);
    QCOMPARE(proxy.rowsInCategory(7), 1);
    // filed elsewhere: it leaves the list
    movie.category = 0;
    model.upsertFiles({movie});
    QCOMPARE(proxy.rowCount(), 1);
    proxy.setCategoryFilter(0);
    QCOMPARE(proxy.rowCount(), 4);
}

// Hashing / Proxy cache / My ed3k Sets rows under the filter box
void tst_SharedFilesModel::treeTextFilterFollowsRows()
{
    QTreeWidget tree;
    tree.setColumnCount(2);
    tree.setSelectionMode(QAbstractItemView::ExtendedSelection);
    auto* linux = new QTreeWidgetItem(&tree, {QStringLiteral("linux.iso"), QStringLiteral("Waiting")});
    auto* notes = new QTreeWidgetItem(&tree, {QStringLiteral("notes.txt"), QStringLiteral("Hashing")});
    tree.selectAll();
    TreeTextFilter filter(&tree);

    filter.set({QStringLiteral("LINUX")}, 0);
    QVERIFY(!linux->isHidden());
    QVERIFY(notes->isHidden());
    QCOMPARE(tree.selectedItems(), QList<QTreeWidgetItem*>{linux});   // actions skip hidden rows

    // rows added or changed later
    auto* late = new QTreeWidgetItem(&tree, {QStringLiteral("late.txt"), QStringLiteral("Waiting")});
    QTRY_VERIFY(late->isHidden());
    late->setText(0, QStringLiteral("late-linux.txt"));
    QTRY_VERIFY(!late->isHidden());

    filter.set({QStringLiteral("hashing")}, 1);
    QVERIFY(linux->isHidden());
    QVERIFY(!notes->isHidden());

    filter.set({}, 1);
    QVERIFY(!linux->isHidden() && !notes->isHidden() && !late->isHidden());
}

void tst_SharedFilesModel::filterEditSwitchesLists()
{
    QTreeWidget files, hashing;
    files.setHeaderLabels({QStringLiteral("File Name"), QStringLiteral("Size"), QStringLiteral("Type")});
    hashing.setHeaderLabels({QStringLiteral("Name"), QStringLiteral("Folder")});
    FilterEdit edit;
    edit.setHeader(files.header(), 2);
    edit.setText(QStringLiteral("iso"));
    QSignalSpy changed(&edit, &FilterEdit::filterChanged);

    edit.setHeader(hashing.header(), 0);
    QCOMPARE(edit.text(), QStringLiteral("iso"));
    QCOMPARE(edit.placeholderText(), QStringLiteral("Name"));
    QCOMPARE(changed.size(), 1);
    QCOMPARE(changed.last().at(1).toInt(), 0);

    edit.setHeader(files.header(), 2);
    QCOMPARE(edit.placeholderText(), QStringLiteral("Type"));
    QCOMPARE(changed.last().at(1).toInt(), 2);
    edit.setHeader(hashing.header(), 2);   // no such column there
    QCOMPARE(edit.filterColumn(), 0);
}

void tst_SharedFilesModel::textFilterMatchesTheCellText()
{
    SharedFilesModel model;
    SharedFileRow a = row(1, "Linux Distro.iso"), b = row(2, "linux notes.txt"),
                  c = row(3, "holiday.avi");
    b.completeSourcesHi = 5;
    model.setFiles({a, b, c});

    SharedFilesSortProxy proxy;
    proxy.setSourceModel(&model);
    QCOMPARE(proxy.rowCount(), 3);

    proxy.setTextFilter({QStringLiteral("LINUX")}, SharedFilesModel::ColFileName);
    QCOMPARE(proxy.rowCount(), 2);
    proxy.setTextFilter({QStringLiteral("linux"), QStringLiteral("-notes")},
                        SharedFilesModel::ColFileName);
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, 0).data().toString(), a.fileName);

    // the formatted cell, not the raw value
    proxy.setTextFilter({QStringLiteral("<")}, SharedFilesModel::ColCompleteSources);
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, 0).data().toString(), b.fileName);

    // on top of the folder filter
    proxy.setTextFilter({QStringLiteral("linux")}, SharedFilesModel::ColFileName);
    proxy.setFolderFilter(SharedFilterType::Incomplete);
    QCOMPARE(proxy.rowCount(), 0);

    proxy.setFolderFilter(SharedFilterType::AllShared);
    proxy.setTextFilter({}, SharedFilesModel::ColFileName);
    QCOMPARE(proxy.rowCount(), 3);
}

// Issue #8: the folder tree marks a shared folder and bolds the ones above it. The
// checks run on the separator, or "/data/musicvideos" would bold "/data/music".
void tst_SharedFilesModel::sharedDirState_matchesWholeFoldersOnly()
{
    using namespace SharedDirState;
    const QStringList dirs{QStringLiteral("/data/music/albums/"),
                           QStringLiteral("/data/musicvideos")};

    QVERIFY(isSharedDir(dirs, QStringLiteral("/data/music/albums")));   // trailing separator
    QVERIFY(isSharedDir(dirs, QStringLiteral("/Data/MusicVideos/")));   // case, as the core
    QVERIFY(!isSharedDir(dirs, QStringLiteral("/data/music")));
    QVERIFY(!isSharedDir(dirs, QString()));

    QVERIFY(hasSharedSubdir(dirs, QStringLiteral("/data/music")));
    QVERIFY(hasSharedSubdir(dirs, QStringLiteral("/data/")));
    QVERIFY(hasSharedSubdir(dirs, QStringLiteral("/")));
    QVERIFY2(!hasSharedSubdir(dirs, QStringLiteral("/data/mus")),
             "a name prefix is not a parent folder");
    QVERIFY2(!hasSharedSubdir(dirs, QStringLiteral("/data/music/albums")),
             "a folder is not below itself");
    QVERIFY(!hasSharedSubdir(dirs, QStringLiteral("/data/music/albums/live")));
    QVERIFY(!hasSharedSubdir({}, QStringLiteral("/data")));

    QVERIFY(hasDirAtOrBelow(dirs, QStringLiteral("/data/musicvideos")));
    QVERIFY(hasDirAtOrBelow(dirs, QStringLiteral("/data")));
    QVERIFY(!hasDirAtOrBelow(dirs, QStringLiteral("/data/photos")));
}

void tst_SharedFilesModel::sharedDirState_unshareWithSubdirs()
{
    using namespace SharedDirState;
    const QStringList dirs{QStringLiteral("/data/music"), QStringLiteral("/data/music/albums"),
                           QStringLiteral("/data/music/albums/live"),
                           QStringLiteral("/data/musicvideos")};

    QCOMPARE(withoutDir(dirs, QStringLiteral("/data/music/albums/"), false),
             (QStringList{QStringLiteral("/data/music"), QStringLiteral("/data/music/albums/live"),
                          QStringLiteral("/data/musicvideos")}));
    QCOMPARE(withoutDir(dirs, QStringLiteral("/data/music"), true),
             QStringList{QStringLiteral("/data/musicvideos")});
    // From a folder that is not shared itself: only what is below it goes.
    QCOMPARE(withoutDir(dirs, QStringLiteral("/data/music/albums"), true),
             (QStringList{QStringLiteral("/data/music"), QStringLiteral("/data/musicvideos")}));
    QCOMPARE(withoutDir(dirs, QStringLiteral("/data/photos"), true), dirs);
}

// A Windows core's network shares, seen from a GUI on any host
void tst_SharedFilesModel::sharedDirState_keepsUncRoots()
{
    using namespace SharedDirState;
    QCOMPARE(cleanDir(QStringLiteral("//nas/share/")), QStringLiteral("//nas/share"));
    QCOMPARE(cleanDir(QStringLiteral("\\\\nas\\share\\a\\..\\b")), QStringLiteral("//nas/share/b"));
    QCOMPARE(cleanDir(QStringLiteral("/data//music/")), QStringLiteral("/data/music"));
    QCOMPARE(dirKey(QStringLiteral("//NAS/Share/Music/")), QStringLiteral("//nas/share/music"));

    const QStringList dirs{QStringLiteral("//nas/share/music")};
    QVERIFY(isSharedDir(dirs, QStringLiteral("\\\\NAS\\share\\music\\")));
    QVERIFY(!isSharedDir(dirs, QStringLiteral("/nas/share/music")));
    QVERIFY(hasSharedSubdir(dirs, QStringLiteral("//nas/share")));
    QVERIFY(!hasSharedSubdir(dirs, QStringLiteral("/nas")));
}

void tst_SharedFilesModel::sharedDirState_nestsUnderNearestSharedParent()
{
    using namespace SharedDirState;
    const QString music = QStringLiteral("/data/music");
    const QString live = QStringLiteral("/data/music/albums/live");
    const QString bootleg = QStringLiteral("/data/music/albums/live/bootleg");
    const QString videos = QStringLiteral("/data/musicvideos");

    const auto parents = nearestSharedParents({music, live, bootleg, videos});
    QCOMPARE(parents.value(music), QString());
    QCOMPARE(parents.value(videos), QString());
    QCOMPARE(parents.value(live), music);       // "albums" between them is not shared
    QCOMPARE(parents.value(bootleg), live);     // the nearest one, not the topmost

    // roots: the walk up ends there
    QCOMPARE(parentKey(QStringLiteral("/data")), QStringLiteral("/"));
    QCOMPARE(parentKey(QStringLiteral("/")), QString());
    QCOMPARE(parentKey(QStringLiteral("c:/x")), QStringLiteral("c:/"));
    QCOMPARE(parentKey(QStringLiteral("c:/")), QString());
    QCOMPARE(parentKey(QStringLiteral("//nas/share/x")), QStringLiteral("//nas/share"));
    QCOMPARE(parentKey(QStringLiteral("//nas/share")), QString());

    DirIndex index({live, bootleg, videos});
    QVERIFY(index.contains(live) && !index.contains(music));
    QVERIFY(index.hasBelow(music) && index.hasBelow(live) && !index.hasBelow(bootleg));
    QVERIFY(!index.add(live + u'/'));   // listed already
    QVERIFY(index.remove(bootleg) && !index.hasBelow(live) && index.hasBelow(music));
    QVERIFY(index.remove(live) && !index.hasBelow(music) && index.hasBelow(QStringLiteral("/data")));
}

// Ctrl+click in Options and "Share with Subdirectories" (report #9)
void tst_SharedFilesModel::sharedDirState_collectsSubdirectoriesFromDisk()
{
    using namespace SharedDirState;
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const QString root = QDir::cleanPath(tmp.path());
    QDir base(root);
    QVERIFY(base.mkpath(QStringLiteral("a/a1")));
    QVERIFY(base.mkpath(QStringLiteral("b")));
    QVERIFY(base.mkpath(QStringLiteral(".hidden/inner")));
    QVERIFY(base.mkpath(QStringLiteral("skip/below")));

    QStringList dirs{root + QStringLiteral("/b")};   // listed already: not twice
    collectSubdirectories(root, dirs, [&root](const QString& d) {
        return d != root + QStringLiteral("/skip");
    });
    std::ranges::sort(dirs);
    QCOMPARE(dirs, (QStringList{root, root + QStringLiteral("/a"), root + QStringLiteral("/a/a1"),
                                root + QStringLiteral("/b"),
                                // a refused folder is left out, what is below it is not
                                root + QStringLiteral("/skip/below")}));
}

// #124: linked folders are followed like MFC; a loop back up is walked once
void tst_SharedFilesModel::sharedDirState_followsSymlinksOnce()
{
#ifdef Q_OS_WIN
    QSKIP("QFile::link makes .lnk files on Windows");
#else
    using namespace SharedDirState;
    QTemporaryDir tmp, media;
    QVERIFY(tmp.isValid() && media.isValid());
    const QString root = QDir::cleanPath(tmp.path());
    QVERIFY(QDir(media.path()).mkpath(QStringLiteral("albums")));
    QVERIFY(QFile::link(media.path(), root + QStringLiteral("/media")));
    QVERIFY(QFile::link(root, root + QStringLiteral("/media/albums/up")));   // loop
    QVERIFY(QFile::link(root + QStringLiteral("/gone"), root + QStringLiteral("/dangling")));

    QStringList dirs;
    collectSubdirectories(root, dirs, [](const QString&) { return true; });
    std::ranges::sort(dirs);
    QCOMPARE(dirs, (QStringList{root, root + QStringLiteral("/media"),
                                root + QStringLiteral("/media/albums")}));
#endif
}

// MFC SharedFilesCtrl SortProc: cases 5-7 against 105-107, 11 against 111.
void tst_SharedFilesModel::altSort_sessionFiguresAndKadFirst()
{
    SharedFilesModel model;
    SharedFileRow a, b;
    a.hash = QString(32, u'a');
    a.fileName = QStringLiteral("a");
    a.requests = 1;            // little today,
    a.allTimeRequests = 900;   // a lot over time
    a.publishedED2K = true;
    b.hash = QString(32, u'b');
    b.fileName = QStringLiteral("b");
    b.requests = 5;
    b.allTimeRequests = 10;
    b.kadPublished = true;
    model.setFiles({a, b});

    SharedFilesSortProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    const auto top = [&] { return proxy.index(0, 0).data().toString(); };

    proxy.sort(SharedFilesModel::ColRequests, Qt::DescendingOrder);
    QCOMPARE(top(), QStringLiteral("a"));     // all-time
    proxy.setAltSort(SharedFilesModel::ColRequests, true);
    QCOMPARE(top(), QStringLiteral("b"));     // this session

    proxy.sort(SharedFilesModel::ColSharedNetworks, Qt::DescendingOrder);
    QCOMPARE(top(), QStringLiteral("a"));     // on eD2K
    proxy.setAltSort(SharedFilesModel::ColSharedNetworks, true);
    QCOMPARE(top(), QStringLiteral("b"));     // on Kad
}

// The combined detail sheet of a multi-selection (MFC CFileDetailDialog with several files).
void tst_SharedFilesModel::mergeFileDetails_sumsAgreesAndLists()
{
    const auto file = [](qint64 size, qint64 done, const QString& artist, qint64 bitrate,
                         const QString& link, const QString& comment) {
        QCborArray comments;
        if (!comment.isEmpty())
            comments.append(QCborMap{{QStringLiteral("comment"), comment}});
        return QCborMap{
            {QStringLiteral("fileSize"), size}, {QStringLiteral("completedSize"), done},
            {QStringLiteral("sourceCount"), 3}, {QStringLiteral("mediaArtist"), artist},
            {QStringLiteral("mediaAlbum"), QStringLiteral("Same Album")},
            {QStringLiteral("mediaBitrate"), bitrate}, {QStringLiteral("mediaLength"), 60},
            {QStringLiteral("ed2kLink"), link}, {QStringLiteral("comments"), comments},
            {QStringLiteral("canComment"), true}, {QStringLiteral("hash"), QStringLiteral("ab")}};
    };
    const QCborMap merged = mergeFileDetails({
        file(1000, 250, QStringLiteral("A"), 128, QStringLiteral("ed2k://1"), QStringLiteral("good")),
        file(3000, 750, QStringLiteral("B"), 128, QStringLiteral("ed2k://2"), QString()),
        file(0, 0, QStringLiteral("A"), 128, QString(), QStringLiteral("fake")),
    });
    const auto value = [&merged](const char* key) { return merged.value(QLatin1StringView(key)); };

    QCOMPARE(value("multiCount").toInteger(), 3);
    QCOMPARE(value("fileSize").toInteger(), 4000);
    QCOMPARE(value("completedSize").toInteger(), 1000);
    QCOMPARE(value("percentCompleted").toDouble(), 25.0);
    QCOMPARE(value("sourceCount").toInteger(), 9);
    QCOMPARE(value("mediaLength").toInteger(), 180);
    QCOMPARE(value("mediaArtist").toString(), QString());                    // they differ
    QCOMPARE(value("mediaAlbum").toString(), QStringLiteral("Same Album"));
    QCOMPARE(value("mediaBitrate").toInteger(), 128);
    QCOMPARE(value("comments").toArray().size(), 2);
    QCOMPARE(value("ed2kLink").toString(), QStringLiteral("ed2k://1\ned2k://2"));
    QVERIFY(value("canComment").toBool());   // shared files: one Apply for all (#123)
    QVERIFY(!merged.contains(QLatin1StringView("hash")));
}

// #123, MFC CCommentDialog::OnSetActive (CommentDialog.cpp:110-140): the own comment
// and rating show where all shared files agree; unshared files take no part.
void tst_SharedFilesModel::mergeFileDetails_ownCommentMergesLikeMfc()
{
    const auto file = [](const char* hash, bool shared, const char* comment, int rating) {
        return QCborMap{{QStringLiteral("hash"), QString::fromLatin1(hash)},
                        {QStringLiteral("canComment"), shared},
                        {QStringLiteral("myComment"), QString::fromLatin1(comment)},
                        {QStringLiteral("myRating"), rating}};
    };
    const auto key = [](const QCborMap& m, const char* k) { return m.value(QLatin1StringView(k)); };

    QCborMap m = mergeFileDetails({file("a", true, "ch1", 4), file("b", false, "other", 1),
                                   file("c", true, "ch1", 4)});
    QVERIFY(key(m, "canComment").toBool());
    QCOMPARE(key(m, "commentHashes").toArray(), (QCborArray{QStringLiteral("a"), QStringLiteral("c")}));
    QCOMPARE(key(m, "myComment").toString(), QStringLiteral("ch1"));
    QCOMPARE(key(m, "myRating").toInteger(), 4);
    QVERIFY(!key(m, "mergedComment").toBool());

    m = mergeFileDetails({file("a", true, "ch1", 4), file("c", true, "ch2", 3)});
    QCOMPARE(key(m, "myComment").toString(), QString());
    QVERIFY(key(m, "mergedComment").toBool());
    QCOMPARE(key(m, "myRating").toInteger(), -1);

    m = mergeFileDetails({file("a", false, "", 0), file("b", false, "", 0)});
    QVERIFY(!key(m, "canComment").toBool());
    QVERIFY(key(m, "commentHashes").toArray().isEmpty());
}

// MFC FilterTreeReloadTree (SharedDirsTreeCtrl.cpp:324-368): only with more than one
// category; each distinct incoming folder other than the main one, and every category
// under Incomplete Files.
void tst_SharedFilesModel::categoryNodesFollowMfc()
{
    QVERIFY(sharedCategoryNodes({{QString(), QString()}}, QStringLiteral("/in")).incomplete.isEmpty());

    const SharedCategoryNodes nodes = sharedCategoryNodes(
        {{QString(), QString()},
         {QStringLiteral("Films"), QStringLiteral("/media/films")},
         {QStringLiteral("Clips"), QStringLiteral("/media/films/")},   // same folder again
         {QStringLiteral("Music"), QStringLiteral("/IN")},             // the main one
         {QStringLiteral("Docs"), QString()}},
        QStringLiteral("/in"));
    QCOMPARE(nodes.incomingDirs, QStringList{QStringLiteral("/media/films")});
    QCOMPARE(nodes.incomplete.size(), 5);
    QCOMPARE(nodes.incomplete.at(1), (std::pair<int, QString>{1, QStringLiteral("Films")}));
    QCOMPARE(nodes.incomplete.at(4).first, 4);
}

void tst_SharedFilesModel::incompleteCategoryFilterSplitsPartFiles()
{
    SharedFilesModel model;
    SharedFileRow done = row(1, "done.avi"), partA = row(2, "a.part"), partB = row(3, "b.part");
    done.category = 2;          // ignored: not a part file
    partA.isPartFile = true;
    partA.category = 2;
    partB.isPartFile = true;
    model.setFiles({done, partA, partB});

    SharedFilesSortProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setFolderFilter(SharedFilterType::IncompleteCategory, QStringLiteral("2"));
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, 0).data().toString(), partA.fileName);
    proxy.setFolderFilter(SharedFilterType::IncompleteCategory, QStringLiteral("0"));
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, 0).data().toString(), partB.fileName);
}

// MFC CSharedDirsTreeCtrl::OnContextMenu (SharedDirsTreeCtrl.cpp:506-513). The static
// nodes had no menu at all.
// MFC CSharedFilesCtrl::AddFile (SharedFilesCtrl.cpp:386-398): Incoming Files is the
// main incoming dir only; a category's incoming dir counts as a shared directory (#73)
void tst_SharedFilesModel::incomingFilterIsMainDirOnly()
{
    SharedFilesModel model;
    SharedFileRow main = row(1, "main.avi"), cat = row(2, "cat.avi"), part = row(3, "p.part");
    main.path = QStringLiteral("/in/");
    cat.path = QStringLiteral("/media/films");
    part.path = QStringLiteral("/in");
    part.isPartFile = true;
    model.setFiles({main, cat, part});

    SharedFilesSortProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setFolderFilter(SharedFilterType::Incoming, QStringLiteral("/IN"));
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, 0).data().toString(), main.fileName);
    proxy.setFolderFilter(SharedFilterType::SharedDirs, QStringLiteral("/IN"));
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, 0).data().toString(), cat.fileName);
}

void tst_SharedFilesModel::fileSetMenuFollowsMfc()
{
    using SharedDirState::fileSetMenuState;
    // "All Shared Files": everything but Delete and Comment
    auto wide = fileSetMenuState(12, /*allComplete*/ true, /*wide*/ true, /*hasFolder*/ false);
    QVERIFY(wide.priority && wide.details && wide.link);
    QVERIFY(!wide.remove && !wide.comment && !wide.openFolder);

    // a shared folder with only complete files
    auto dir = fileSetMenuState(3, true, false, true);
    QVERIFY(dir.remove && dir.comment && dir.openFolder && dir.priority);

    // one part file among them: no Delete
    QVERIFY(!fileSetMenuState(3, false, false, true).remove);

    // nothing listed: only the folder can be opened
    auto empty = fileSetMenuState(0, true, false, true);
    QVERIFY(empty.openFolder);
    QVERIFY(!empty.remove && !empty.priority && !empty.details && !empty.comment && !empty.link);
}

// MFC SharedFilesCtrl.cpp:265-280
void tst_SharedFilesModel::numericColumnsAreRightAligned()
{
    SharedFilesModel model;
    model.setFiles({row(1, "a.avi")});
    QList<int> right;
    for (int col = 0; col < SharedFilesModel::ColCount; ++col)
        if (model.index(0, col).data(Qt::TextAlignmentRole).toInt() & Qt::AlignRight)
            right << col;
    QCOMPARE(right, (QList<int>{SharedFilesModel::ColSize, SharedFilesModel::ColRequests,
                                SharedFilesModel::ColTransferred, SharedFilesModel::ColCompleteSources,
                                SharedFilesModel::ColAccepted, SharedFilesModel::ColLength,
                                SharedFilesModel::ColBitrate, SharedFilesModel::ColRatio,
                                SharedFilesModel::ColSessionRatio, SharedFilesModel::ColCompleteEstimate,
                                SharedFilesModel::ColLocalComplete, SharedFilesModel::ColServerComplete,
                                SharedFilesModel::ColKadSources, SharedFilesModel::ColEd3kSources}));
}

void tst_SharedFilesModel::powerShareSourceColumns()
{
    SharedFilesModel model;
    SharedFileRow r = row(0, "a.avi");
    r.sources.completeEstimate = 4;
    r.sources.serverSources = 9;
    r.sources.serverComplete = 0;
    r.sources.kadSources = 7;
    r.sources.partialPeers = 3;
    model.setFiles({r, row(1, "b.avi")});
    const auto cell = [&](int file, int column, int role = Qt::DisplayRole) {
        return model.index(file, column).data(role);
    };
    QCOMPARE(cell(0, SharedFilesModel::ColCompleteEstimate).toString(), QStringLiteral("4"));
    QCOMPARE(cell(0, SharedFilesModel::ColServerComplete).toString(), QStringLiteral("0 of 9"));
    QCOMPARE(cell(0, SharedFilesModel::ColKadSources, Qt::UserRole).toInt(), 7);
    QVERIFY(cell(0, SharedFilesModel::ColKadSources, Qt::ToolTipRole).toString().endsWith(QStringLiteral(": 3")));
    QCOMPARE(cell(0, SharedFilesModel::ColEd3kSources).toString(), QString());   // unknown
    QVERIFY(cell(0, SharedFilesModel::ColEd3kSources, SharedFilesModel::UndefinedRole).toBool());
    QVERIFY(!cell(0, SharedFilesModel::ColServerComplete, SharedFilesModel::UndefinedRole).toBool());
    for (int c = SharedFilesModel::ColCompleteEstimate; c <= SharedFilesModel::ColEd3kSources; ++c) {
        QVERIFY(cell(1, c, SharedFilesModel::UndefinedRole).toBool());
        QVERIFY(!model.headerData(c, Qt::Horizontal).toString().isEmpty());
        QVERIFY(!model.headerData(c, Qt::Horizontal, Qt::ToolTipRole).toString().isEmpty());
    }
    // other columns keep theirs
    QVERIFY(!model.headerData(SharedFilesModel::ColFileName, Qt::Horizontal, Qt::ToolTipRole).isValid());
}

// eMuleAI's Ratio columns: uploaded / size, all-time and this session
void tst_SharedFilesModel::ratioColumns()
{
    SharedFilesModel model;
    SharedFileRow r = row(0, "a.avi");   // 1000 bytes
    r.allTimeTransferred = 2340;
    r.transferred = 450;
    SharedFileRow empty = row(1, "b.avi");
    empty.fileSize = 0;
    model.setFiles({r, empty});
    QCOMPARE(model.index(0, SharedFilesModel::ColRatio).data().toString(), QStringLiteral("2.3"));
    QCOMPARE(model.index(0, SharedFilesModel::ColSessionRatio).data().toString(), QStringLiteral("0.5"));
    QCOMPARE(model.index(0, SharedFilesModel::ColRatio).data(Qt::UserRole).toDouble(), 2.34);
    QCOMPARE(model.index(1, SharedFilesModel::ColRatio).data().toString(), QString());
    QCOMPARE(model.headerData(SharedFilesModel::ColRatio, Qt::Horizontal).toString(), QStringLiteral("Ratio"));
}

// Shown while files are hashed, 100% for a few seconds, then gone
void tst_SharedFilesModel::hashProgressBar_showsAndHidesAfterTheEnd()
{
    HashProgressBar bar;
    bar.setProgress(0, 100, 0);   // what an idle core pushes
    QVERIFY(bar.isHidden());

    bar.setProgress(5, 12, -1);
    QVERIFY(!bar.isHidden());
    QCOMPARE(bar.percent(), 12);
    QCOMPARE(bar.text(), QStringLiteral("12%"));
    bar.setProgress(4, 40, 185);
    QCOMPARE(bar.text(), QStringLiteral("40% (3:05 mins left)"));

    bar.setProgress(0, 100, 0);
    QVERIFY(!bar.isHidden());
    QCOMPARE(bar.text(), QStringLiteral("100%"));
    QTRY_VERIFY_WITH_TIMEOUT(bar.isHidden(), HashProgressBar::kDoneShownMs + 3000);

    // more files within those seconds: it stays
    bar.setProgress(1, 50, 10);
    bar.setProgress(0, 100, 0);
    bar.setProgress(1, 0, -1);
    QTest::qWait(HashProgressBar::kDoneShownMs + 500);
    QVERIFY(!bar.isHidden());
    bar.reset();
    QVERIFY(bar.isHidden());
}

QTEST_MAIN(tst_SharedFilesModel)
#include "tst_SharedFilesModel.moc"
