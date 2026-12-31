/// @file tst_DownloadStatusText.cpp
/// @brief The Transfer panel's Status column — MFC CPartFile::getPartfileStatus
///        (srchybrid/PartFile.cpp:3412-3453) and getPartfileStatusRank (:3456-3476).
///
/// The daemon sends the status as the raw enum token, which is the right wire format
/// and the wrong thing to put in front of a user: "ready" and "empty" are internal
/// names for one user-visible distinction, "is anything actually arriving".
///
/// Also the expand arrow of a download, which must show before its sources load
/// (issue #55).

#include "TestHelpers.h"

#include "controls/DownloadListModel.h"

#include <QElapsedTimer>
#include <QHeaderView>
#include <QSignalSpy>
#include <QSortFilterProxyModel>
#include <QTest>
#include <QTreeView>

using namespace eMule;

class tst_DownloadStatusText : public QObject {
    Q_OBJECT

private slots:
    void setSources_noUserHash_rowsStayApart();
    void readyAndEmptySplitOnActiveSources();
    void pausedReadsStoppedWhenStopped();
    void errorSaysWhyACompletionFailed();
    void hashingCoversWaitingForHash();
    void completingNamesTheOperation();
    void rankGroupsTheWayMfcDoes();
    void expandArrowShowsBeforeSourcesLoad();
    void expandArrowChangeRelaysOutTheView();
    void thousandsOfRowsLeaveAtOnce();
    void pauseOnPreviewRows();

private:
    /// The model exposes the mapping only through data(); build a one-row model and
    /// read the column back, which is also what the view does.
    [[nodiscard]] static QString textOf(const DownloadRow& row);
    [[nodiscard]] static int rankOf(const DownloadRow& row);
    [[nodiscard]] static DownloadRow rowWith(const QString& status);
};

DownloadRow tst_DownloadStatusText::rowWith(const QString& status)
{
    DownloadRow row;
    row.hash = QStringLiteral("00112233445566778899AABBCCDDEEFF");
    row.fileName = QStringLiteral("file.bin");
    row.status = status;
    return row;
}

void tst_DownloadStatusText::pauseOnPreviewRows()
{
    DownloadRow row = rowWith(QStringLiteral("paused"));   // #355: paused ones too
    QVERIFY(!row.canPauseOnPreview());                     // file.bin
    row.pauseOnPreview = true;                             // set before a rename: can be taken off
    QVERIFY(row.canPauseOnPreview());
    row.pauseOnPreview = false;
    row.fileName = QStringLiteral("film.avi");
    QVERIFY(row.canPauseOnPreview());
    row.fileName = QStringLiteral("pack.rar");
    QVERIFY(row.canPauseOnPreview());
    row.fileName = QStringLiteral("film.ogg");
    row.fileType = QStringLiteral("Video");
    QVERIFY(row.canPauseOnPreview());
    row.network = 1;                                       // ed3k
    QVERIFY(!row.canPauseOnPreview());
    row.network = 0;
    row.status = QStringLiteral("complete");
    QVERIFY(!row.canPauseOnPreview());
}

QString tst_DownloadStatusText::textOf(const DownloadRow& row)
{
    DownloadListModel model;
    model.setDownloads({row});
    return model.data(model.index(0, DownloadListModel::ColStatus, {}), Qt::DisplayRole).toString();
}

int tst_DownloadStatusText::rankOf(const DownloadRow& row)
{
    DownloadListModel model;
    model.setDownloads({row});
    return model.data(model.index(0, DownloadListModel::ColStatus, {}), Qt::UserRole).toInt();
}

void tst_DownloadStatusText::readyAndEmptySplitOnActiveSources()
{
    // Both statuses mean "downloading, not paused". What the user is shown depends on
    // whether a source is actually sending, not on which of the two the core latched.
    for (const QString& status : {QStringLiteral("ready"), QStringLiteral("empty")}) {
        DownloadRow idle = rowWith(status);
        idle.transferringSrcCount = 0;
        QCOMPARE(textOf(idle), QStringLiteral("Waiting"));
        QCOMPARE(rankOf(idle), 3);

        DownloadRow active = rowWith(status);
        active.transferringSrcCount = 2;
        QCOMPARE(textOf(active), QStringLiteral("Downloading"));
        QCOMPARE(rankOf(active), 2);
    }
}

void tst_DownloadStatusText::pausedReadsStoppedWhenStopped()
{
    DownloadRow paused = rowWith(QStringLiteral("paused"));
    QCOMPARE(textOf(paused), QStringLiteral("Paused"));
    QCOMPARE(rankOf(paused), 5);

    // Stopped is a pause the user cannot resume by accident, and MFC names it.
    DownloadRow stopped = rowWith(QStringLiteral("paused"));
    stopped.isStopped = true;
    QCOMPARE(textOf(stopped), QStringLiteral("Stopped"));
    QCOMPARE(rankOf(stopped), 6);
}

void tst_DownloadStatusText::errorSaysWhyACompletionFailed()
{
    DownloadRow err = rowWith(QStringLiteral("error"));
    QCOMPARE(textOf(err), QStringLiteral("Error"));

    // A completion that ran out of room says so: "free some disk space"
    DownloadRow noSpace = rowWith(QStringLiteral("error"));
    noSpace.completionError = 2;
    QCOMPARE(textOf(noSpace), QStringLiteral("Insufficient disk space"));
    QCOMPARE(rankOf(noSpace), 8);

    // ...and only then: a long name is no disk space problem (MFC said so for any
    // failure, SomeSupport/eMule#11)
    DownloadRow longName = rowWith(QStringLiteral("error"));
    longName.completionError = 3;
    QCOMPARE(textOf(longName), QStringLiteral("Error (file name too long)"));
    DownloadRow other = rowWith(QStringLiteral("error"));
    other.completionError = 1;
    QCOMPARE(textOf(other), QStringLiteral("Error (could not complete)"));

    QCOMPARE(textOf(rowWith(QStringLiteral("insufficient"))),
             QStringLiteral("Insufficient disk space"));
    QCOMPARE(rankOf(rowWith(QStringLiteral("insufficient"))), 4);
}

void tst_DownloadStatusText::hashingCoversWaitingForHash()
{
    // MFC shows one word for both, because the gap between them is a thread start.
    QCOMPARE(textOf(rowWith(QStringLiteral("hashing"))), QStringLiteral("Hashing"));
    QCOMPARE(textOf(rowWith(QStringLiteral("waitingforhash"))), QStringLiteral("Hashing"));
    QCOMPARE(rankOf(rowWith(QStringLiteral("waitingforhash"))), 7);
}

void tst_DownloadStatusText::completingNamesTheOperation()
{
    QCOMPARE(textOf(rowWith(QStringLiteral("completing"))), QStringLiteral("Completing"));

    DownloadRow copying = rowWith(QStringLiteral("completing"));
    copying.fileOp = 2;   // PartFileOp::Copying
    QCOMPARE(textOf(copying), QStringLiteral("Completing (Copying)"));

    // An import overrides the status entirely, as in MFC.
    DownloadRow importing = rowWith(QStringLiteral("ready"));
    importing.fileOp = 4;  // PartFileOp::ImportParts
    QCOMPARE(textOf(importing), QStringLiteral("Importing part"));

    QCOMPARE(textOf(rowWith(QStringLiteral("complete"))), QStringLiteral("Complete"));
}

void tst_DownloadStatusText::rankGroupsTheWayMfcDoes()
{
    // Sorting the column must group by meaning, not alphabetically by wire token —
    // which is what returning the raw string did.
    DownloadRow active = rowWith(QStringLiteral("ready"));
    active.transferringSrcCount = 1;
    DownloadRow stopped = rowWith(QStringLiteral("paused"));
    stopped.isStopped = true;

    QCOMPARE(rankOf(rowWith(QStringLiteral("complete"))), 0);
    QCOMPARE(rankOf(rowWith(QStringLiteral("completing"))), 1);
    QCOMPARE(rankOf(active), 2);
    QCOMPARE(rankOf(rowWith(QStringLiteral("ready"))), 3);
    QCOMPARE(rankOf(rowWith(QStringLiteral("insufficient"))), 4);
    QCOMPARE(rankOf(rowWith(QStringLiteral("paused"))), 5);
    QCOMPARE(rankOf(stopped), 6);
    QCOMPARE(rankOf(rowWith(QStringLiteral("hashing"))), 7);
    QCOMPARE(rankOf(rowWith(QStringLiteral("error"))), 8);
}

void tst_DownloadStatusText::expandArrowShowsBeforeSourcesLoad()
{
    // TransferPanel stacks two sort/filter proxies. A proxy counts loaded child rows
    // unless the model says more can be fetched, so the arrow hid until first expand.
    DownloadRow withSources = rowWith(QStringLiteral("ready"));
    withSources.sourceCount = 3;
    DownloadRow noSources = rowWith(QStringLiteral("ready"));
    noSources.hash = QStringLiteral("FFEEDDCCBBAA99887766554433221100");
    DownloadRow done = rowWith(QStringLiteral("complete"));
    done.hash = QStringLiteral("0123456789ABCDEF0123456789ABCDEF");
    done.sourceCount = 3;

    DownloadListModel model;
    model.setDownloads({withSources, noSources, done});
    QSortFilterProxyModel sort;
    sort.setSourceModel(&model);
    QSortFilterProxyModel filter;
    filter.setSourceModel(&sort);

    QVERIFY(filter.hasChildren(filter.index(0, 0)));
    QVERIFY(!filter.hasChildren(filter.index(1, 0)));
    QVERIFY(!filter.hasChildren(filter.index(2, 0)));

    // Loaded sources answer for themselves; nothing left to fetch
    SourceRow src;
    src.userHash = QStringLiteral("AABBCCDDEEFF00112233445566778899");
    model.setSources(withSources.hash, {src});
    QVERIFY(!model.canFetchMore(model.index(0, 0)));
    QCOMPARE(filter.rowCount(filter.index(0, 0)), 1);
    QVERIFY(filter.hasChildren(filter.index(0, 0)));
}

void tst_DownloadStatusText::expandArrowChangeRelaysOutTheView()
{
    // QTreeView caches the arrow per row at layout time; dataChanged alone leaves it
    DownloadRow row = rowWith(QStringLiteral("ready"));
    DownloadListModel model;
    model.setDownloads({row});

    QSignalSpy layout(&model, &QAbstractItemModel::layoutChanged);
    model.setDownloads({row});
    QCOMPARE(layout.count(), 0);   // no flip, no relayout

    row.sourceCount = 2;
    model.setDownloads({row});
    QCOMPARE(layout.count(), 1);
    QVERIFY(model.hasChildren(model.index(0, 0)));

    row.status = QStringLiteral("complete");
    model.setDownloads({row});
    QCOMPARE(layout.count(), 2);
    QVERIFY(!model.hasChildren(model.index(0, 0)));
}

// the Transfers list after a mass cancel: sorted view, the rows that left scattered
void tst_DownloadStatusText::thousandsOfRowsLeaveAtOnce()
{
    constexpr int kRows = 6000;
    const auto rowAt = [](int i) {
        DownloadRow row = rowWith(QStringLiteral("ready"));
        row.hash = QStringLiteral("%1").arg(i, 32, 16, QLatin1Char('0'));
        row.fileName = QStringLiteral("file%1").arg((i * 7919) % kRows);
        row.sourceCount = 1;
        return row;
    };
    std::vector<DownloadRow> all;
    std::vector<DownloadRow> half;
    for (int i = 0; i < kRows; ++i) {
        all.push_back(rowAt(i));
        if (i % 2 != 0)
            half.push_back(rowAt(i));
    }
    DownloadListModel model;
    DownloadSortProxy proxy;
    proxy.setSourceModel(&model);
    QTreeView view;
    view.setModel(&proxy);
    view.setSortingEnabled(true);
    view.sortByColumn(DownloadListModel::ColFileName, Qt::AscendingOrder);
    model.setDownloads(all);
    SourceRow source;
    source.userHash = QStringLiteral("source");
    model.setSources(all.back().hash, {source});
    const QPersistentModelIndex child = model.index(0, 0, model.index(kRows - 1, 0));
    QVERIFY(child.isValid());

    QElapsedTimer clock;
    clock.start();
    model.setDownloads(half);
    const qint64 halfMs = clock.restart();
    QCOMPARE(proxy.rowCount(), kRows / 2);
    // a child still finds its download, which moved up
    QCOMPARE(child.parent().row(), kRows / 2 - 1);
    clock.restart();
    model.setDownloads({});
    const qint64 allMs = clock.elapsed();
    QCOMPARE(proxy.rowCount(), 0);
    qInfo("%d of %d rows left in %lld ms, the rest in %lld ms", kRows / 2, kRows, halfMs, allMs);
    QVERIFY2(halfMs + allMs < eMule::testing::timeLimitMs(1500), qPrintable(QStringLiteral("%1 + %2 ms").arg(halfMs).arg(allMs)));
}

// Sources without a hello all have the zero hash (issue #370)
void tst_DownloadStatusText::setSources_noUserHash_rowsStayApart()
{
    DownloadRow dl;
    dl.hash = QStringLiteral("file");
    DownloadListModel model;
    model.setDownloads({dl});
    const auto source = [](int id, const QString& hash = QString(32, u'0')) {
        SourceRow s;
        s.rowId = id;
        s.userHash = hash;
        s.userName = QString::number(id);
        return s;
    };
    const QModelIndex parent = model.index(0, 0);
    model.setSources(dl.hash, {source(1), source(2)});
    const QPersistentModelIndex second = model.index(1, 0, parent);
    for (int poll = 0; poll < 3; ++poll) {
        model.setSources(dl.hash, {source(1), source(2)});
        QCOMPARE(model.rowCount(parent), 2);
        QCOMPARE(model.sourceAt(model.index(0, 0, parent))->userName, QStringLiteral("1"));
        QCOMPARE(model.sourceAt(model.index(1, 0, parent))->userName, QStringLiteral("2"));
    }
    // its hello came: the same row
    model.setSources(dl.hash, {source(1), source(2, QString(32, u'A'))});
    QVERIFY(second.isValid());
    QCOMPARE(model.sourceAt(second)->userHash, QString(32, u'A'));
}

QTEST_MAIN(tst_DownloadStatusText)
#include "tst_DownloadStatusText.moc"
