/// @file tst_ListSorting.cpp
/// @brief Columns that hold numbers must sort like numbers.
///
/// Qt orders an item-backed list by its *display string*, and five dialogs in
/// this GUI tried to opt out of that by writing the raw value to Qt::UserRole
/// with a comment saying "sort numerically, not as text". Nothing read it. The
/// symptom is quiet — the list does sort, just into the wrong order — so every
/// fixture here is chosen so the **text order is the reverse of the right one**.
/// A test whose sizes happen to sort the same either way proves nothing, which
/// is exactly the trap the archive dialog's own test fell into.
///
/// Two halves: the shared item classes in controls/SortableItems.h, then the
/// models whose Qt::UserRole answers feed a QSortFilterProxyModel — plus the MFC
/// colour cues those same models carry in Qt::ForegroundRole.

#include "controls/ChangedRows.h"
#include "utils/SortHold.h"
#include "controls/BarShader.h"
#include "controls/ClientListModel.h"
#include "panels/TransferPanel.h"
#include "controls/DownloadListModel.h"
#include "controls/DownloadProgressDelegate.h"
#include "controls/IndexerResultsModel.h"
#include "controls/KadContactsModel.h"
#include "controls/KadSearchesModel.h"
#include "controls/KnownTypeStyle.h"
#include "controls/PartBarPainter.h"
#include "controls/SearchResultsModel.h"
#include "controls/ServerListModel.h"
#include "controls/SortableItems.h"
#include "controls/UploadStatusDelegate.h"
#include "controls/UsenetQueueModel.h"
#include "ipc/CborSerializers.h"
#include "prefs/Preferences.h"
#include "utils/ClientIcons.h"
#include "utils/Appearance.h"
#include "utils/ColorUtils.h"
#include "utils/Opcodes.h"
#include "utils/PriorityText.h"
#include "utils/StringUtils.h"
#include "utils/TooltipDelayStyle.h"

#include <QRandomGenerator>
#include <QTreeWidget>
#include <map>
#include <numbers>
#include <QCborArray>
#include <QCborMap>
#include <QDateTime>
#include <QFont>
#include <QGuiApplication>
#include <QImage>
#include <QPainter>
#include <QSortFilterProxyModel>
#include <QStyleFactory>
#include <QStandardItemModel>
#include <QSignalSpy>
#include <QTest>
#include <QApplication>
#include <QMouseEvent>
#include <QTreeView>
#include <QTreeWidget>
#include <QVersionNumber>

#include <algorithm>
#include <functional>

using namespace eMule;
using namespace Qt::StringLiterals;

namespace {

/// A queue row with only the fields a sort reads.
UsenetItemRow release(const QString& id, qint64 totalBytes, int percent,
                      qint64 speed, int health, UsenetRowStatus status)
{
    UsenetItemRow r;
    r.id = id;
    r.name = id;
    r.status = status;
    r.statusText = id;
    r.totalBytes = totalBytes;
    r.progressBytes = totalBytes * percent / 100;
    r.percent = percent;
    r.speed = speed;
    r.healthPercent = health;
    return r;
}

QCborMap server(const QString& name, const QString& address, int port, int preference)
{
    return QCborMap{
        {QStringLiteral("name"), name},
        {QStringLiteral("address"), address},
        {QStringLiteral("port"), port},
        {QStringLiteral("preference"), preference},
    };
}

/// The proxy the panels put over these models, configured as they configure it.
void sortThrough(QSortFilterProxyModel& proxy, QAbstractItemModel* model,
                 int column, Qt::SortOrder order)
{
    proxy.setSourceModel(model);
    proxy.setSortRole(Qt::UserRole);
    proxy.sort(column, order);
}

// First Qt whose windows11 style only tints a hovered row of an alternating list; older
// ones fill it with Highlight like a selected one.
constexpr auto kHoverTintMinQt = "6.12.0";

// Runtime version: the style plugin comes with the Qt we run on.
bool qtFillsHoveredRow()
{
    return QVersionNumber::fromString(QLatin1String(qVersion()))
        < QVersionNumber::fromString(QLatin1String(kHoverTintMinQt));
}

/// Contrast of a list cell's text with its fill, as TooltipDelayStyle draws it. 0 = no text seen.
qreal drawnTextContrast(const TooltipDelayStyle& style, QStyle::State state)
{
    QTreeView view;
    view.setAlternatingRowColors(true);

    QStyleOptionViewItem opt;
    opt.initFrom(&view);
    for (const auto group : {QPalette::Active, QPalette::Inactive}) {
        opt.palette.setColor(group, QPalette::Base, Qt::white);
        opt.palette.setColor(group, QPalette::Text, Qt::black);
        opt.palette.setColor(group, QPalette::Highlight, QColor(0, 120, 215));
        opt.palette.setColor(group, QPalette::HighlightedText, Qt::white);
    }
    opt.rect = QRect(0, 0, 200, 60);
    opt.state = QStyle::State_Enabled | QStyle::State_Active | state;
    opt.features = QStyleOptionViewItem::HasDisplay | QStyleOptionViewItem::Alternate;
    opt.viewItemPosition = QStyleOptionViewItem::OnlyOne;
    opt.displayAlignment = Qt::AlignLeft | Qt::AlignVCenter;
    opt.font.setPixelSize(40);
    opt.font.setBold(true);
    opt.fontMetrics = QFontMetrics(opt.font);
    opt.text = u"HHHH"_s;

    QImage img(opt.rect.size(), QImage::Format_RGB32);
    img.fill(Qt::white);
    QPainter painter(&img);
    painter.setFont(opt.font);
    style.drawControl(QStyle::CE_ItemViewItem, &opt, &painter, &view);
    painter.end();

    // right end: fill only, the text is left aligned
    const QColor fill = img.pixelColor(190, 30);
    qreal best = 0;
    for (int y = 10; y < 50; ++y)
        for (int x = 10; x < 120; ++x)
            if (const QColor c = img.pixelColor(x, y); c != fill)
                best = std::max(best, contrastRatio(c, fill));
    return best;
}

} // namespace

class tst_ListSorting : public QObject {
    Q_OBJECT

private slots:
    // --- controls/SortableItems.h ------------------------------------------
    void aTreeColumnSortsByMagnitudeNotByLeadingDigit();
    void aColumnWithNoSortKeyStillSortsAsText();
    void aUserRolePayloadDoesNotHijackTheOrder();
    void aDateColumnSortsChronologically();
    void aStandardItemModelSortsOnTheSameRole();
    void theProxySortsALongKeyByMagnitude();

    // --- the models ---------------------------------------------------------
    void theUsenetQueueSortsByMagnitude();
    void anUnassessedReleaseSortsApartFromARuinedOne();
    void theUsenetStatusColumnSortsByProgressNotByWireOrder();
    void usenetFileRowsKeepNzbOrderUnderAnItemColumn();
    void serverPreferenceSortsByStrengthNotByName();
    void serverAddressesSortByOctetValue();
    void aServerRowIsFoundByAddressAndPort();
    void downloadPrioritySortsByRankNotByName();
    void downloadingClientsShowRateAndSessionTotals();

    // --- colour cues --------------------------------------------------------
    void searchResultsShadeByAvailability();
    void searchResultsSortByConfidence();
    void indexerResultsShowConfidence();
    void indexerTorrentsKnownById();
    void failingServersAreDimmed();

    // --- MFC column text ----------------------------------------------------
    void downloadSourcesReadAvailableOfTotal();
    void sourceRowsFollowMfcColumns();
    void sourceStatusFollowsMfc();
    void a4afSourcesStayBelowAvailableOnes();
    void a4afOnlyDownloadCanExpand();
    void jointOnlyDownloadCanExpand();
    void downloadSortHistoryBreaksTies();
    void activeDownloadsAreBoldWhenEnabled();
    void sourcesSortByQueueRankWithDownloadingFirst();
    void sourcesSortByPartsAndBySoftware();
    void sourceRowsShowStateAndSoftwareIcons();
    void sourceTooltipFollowsMfc();
    void numericColumnsAreRightAligned();
    void serverListHasHardLimitAndVersion();
    void filenameCleanupSkipsFinishedAndUnchanged();
    void remainingAndSeenCompleteFollowMfc();
    void knownClientsFollowMfc();
    void knownClientsShowScoreFactors();
    void queueTellsABuyerWithoutCredits();
    void uploadStateIsWordedAndSortedByState();
    void removingASearchNameKeepsTheFile();
    void downloadingClientsCarryThePartBar();
    void aSourceIndexSurvivesAnEarlierDownloadLeaving();
    void aClientRefreshKeepsRowsInPlace();
    void aDoubleClickSurvivesAClientRefresh();
    void anNzbsFileListArrivesWithoutAReset();

    // --- utils/TooltipDelayStyle.h ------------------------------------------
    void aSelectedRowStaysReadableOnWindows11();
    void aHoveredRowStaysReadableOnWindows11();
    void completeSourcesShowPercentOrUnknown();
    void uploadPriorityLabelsMatchMfc();
    void downloadPriorityLabelsMatchMfc();
    void serverCountsHideZeroAndCompact();
    void onQueueColumnsFollowMfc();
    void queueLabelNamesReachableClients();
    void uploadStatusBarFollowsMfc();
    void simpleUploadBarShowsPeerShare();
    void simpleBarFollowsSkin();
    void kadContactImageFollowsMfc();
    void kadContactColumnsFollowMfc();
    void kadSearchRowsFollowMfc();

    // --- progress bars (BarShader, MFC CBarShader) --------------------------
    void barShaderShadesRoundBars();
    void barShaderBlendsSubPixelSpans();
    void barShaderMatchesTheRectByRectDraw();
    void changedRowsMakesRunsOrOneSpan();
    void moveSelectedRowsKeepsBothSorted();
    void sortHoldEndsWithItsViewOrItself();
    void searchRefetchTellsOnlyChangedRows();
    void downloadBarDrawsDataWhereItSits();
    void completingFileShowsItsProgress();
    void barRangesAreCappedKeepingTheEnds();
};

// ---------------------------------------------------------------------------
// controls/SortableItems.h
// ---------------------------------------------------------------------------

void tst_ListSorting::aTreeColumnSortsByMagnitudeNotByLeadingDigit()
{
    QTreeWidget tree;
    tree.setColumnCount(2);
    tree.setHeaderLabels({QStringLiteral("Name"), QStringLiteral("Size")});

    // 9.90 MB and 10.00 GB: as text the megabyte row wins on the leading '9',
    // which is the whole bug.
    auto* small = new SortableTreeItem(&tree);
    small->setText(0, QStringLiteral("small"));
    small->setText(1, QStringLiteral("9.90 MB"));
    small->setData(1, SortRole, qint64(10380902));

    auto* big = new SortableTreeItem(&tree);
    big->setText(0, QStringLiteral("big"));
    big->setText(1, QStringLiteral("10.00 GB"));
    big->setData(1, SortRole, qint64(10737418240LL));

    tree.setSortingEnabled(true);
    tree.sortByColumn(1, Qt::AscendingOrder);
    QCOMPARE(tree.topLevelItem(0)->text(0), QStringLiteral("small"));
    QCOMPARE(tree.topLevelItem(1)->text(0), QStringLiteral("big"));

    tree.sortByColumn(1, Qt::DescendingOrder);
    QCOMPARE(tree.topLevelItem(0)->text(0), QStringLiteral("big"));
}

void tst_ListSorting::aColumnWithNoSortKeyStillSortsAsText()
{
    // The reason a mixed table needs the role only on its numeric columns: a
    // Name column must keep sorting as a name, with no key at all.
    QTreeWidget tree;
    tree.setColumnCount(2);
    tree.setHeaderLabels({QStringLiteral("Name"), QStringLiteral("Size")});

    for (const auto& name : {QStringLiteral("zulu"), QStringLiteral("alpha")}) {
        auto* item = new SortableTreeItem(&tree);
        item->setText(0, name);
        item->setData(1, SortRole, qint64(1));
    }

    tree.setSortingEnabled(true);
    tree.sortByColumn(0, Qt::AscendingOrder);
    QCOMPARE(tree.topLevelItem(0)->text(0), QStringLiteral("alpha"));
}

void tst_ListSorting::aUserRolePayloadDoesNotHijackTheOrder()
{
    // Why SortRole is not Qt::UserRole. Every one of these lists already spends
    // UserRole on something the double-click handler reads back — a path, an
    // archive ordinal, a hash. A comparator reading UserRole would sort the Name
    // column by that payload; when the payload is a string, toLongLong() is 0 on
    // both sides, every pair compares equal, and the column stops sorting
    // entirely. That is exactly what happened to the Usenet details dialog.
    QTreeWidget tree;
    tree.setColumnCount(1);
    tree.setHeaderLabels({QStringLiteral("Name")});

    auto* zulu = new SortableTreeItem(&tree);
    zulu->setText(0, QStringLiteral("zulu"));
    zulu->setData(0, Qt::UserRole, QStringLiteral("/incoming/zulu.mkv"));

    auto* alpha = new SortableTreeItem(&tree);
    alpha->setText(0, QStringLiteral("alpha"));
    alpha->setData(0, Qt::UserRole, QStringLiteral("/incoming/alpha.mkv"));

    tree.setSortingEnabled(true);
    tree.sortByColumn(0, Qt::AscendingOrder);
    QCOMPARE(tree.topLevelItem(0)->text(0), QStringLiteral("alpha"));

    // And an ordinal payload must not reorder it either — that one *is* numeric,
    // so a UserRole comparator would silently sort by insertion order instead.
    zulu->setData(0, Qt::UserRole, 0);
    alpha->setData(0, Qt::UserRole, 1);
    tree.sortByColumn(0, Qt::AscendingOrder);
    QCOMPARE(tree.topLevelItem(0)->text(0), QStringLiteral("alpha"));
}

void tst_ListSorting::aDateColumnSortsChronologically()
{
    // A locale short-format date is the worst text sort in the set: "1/2/26"
    // leads "9/1/25" on every field.
    QTreeWidget tree;
    tree.setColumnCount(1);
    tree.setHeaderLabels({QStringLiteral("Modified")});

    const QDateTime older(QDate(2025, 9, 1), QTime(10, 0));
    const QDateTime newer(QDate(2026, 1, 2), QTime(10, 0));

    auto* a = new SortableTreeItem(&tree);
    a->setText(0, QStringLiteral("newer"));
    a->setData(0, SortRole, newer);

    auto* b = new SortableTreeItem(&tree);
    b->setText(0, QStringLiteral("older"));
    b->setData(0, SortRole, older);

    tree.setSortingEnabled(true);
    tree.sortByColumn(0, Qt::AscendingOrder);
    QCOMPARE(tree.topLevelItem(0)->text(0), QStringLiteral("older"));
}

void tst_ListSorting::aStandardItemModelSortsOnTheSameRole()
{
    // The other half of the fix: a QStandardItemModel bound straight to a view
    // sorts through the virtual QStandardItem::operator<, and its sortRole is
    // Qt::DisplayRole with no proxy in the way to change it.
    QStandardItemModel model;
    model.setHorizontalHeaderLabels({QStringLiteral("Name"), QStringLiteral("Size")});

    auto* smallName = new SortableStandardItem(QStringLiteral("small"));
    auto* smallSize = new SortableStandardItem(QStringLiteral("9.90 MB"));
    smallSize->setData(qint64(10380902), SortRole);
    model.appendRow({smallName, smallSize});

    auto* bigName = new SortableStandardItem(QStringLiteral("big"));
    auto* bigSize = new SortableStandardItem(QStringLiteral("10.00 GB"));
    bigSize->setData(qint64(10737418240LL), SortRole);
    model.appendRow({bigName, bigSize});

    model.sort(1, Qt::AscendingOrder);
    QCOMPARE(model.item(0, 0)->text(), QStringLiteral("small"));

    // The Name column has no key and must still sort as a name.
    model.sort(0, Qt::AscendingOrder);
    QCOMPARE(model.item(0, 0)->text(), QStringLiteral("big"));
}

void tst_ListSorting::theProxySortsALongKeyByMagnitude()
{
    // int64_t is `long` on Linux, and the stock proxy comparator orders a
    // QMetaType::Long key by its digits: search results sorted Sources and Size
    // as 100 < 25 < 3 < 9 there and nowhere else. `long` reproduces it anywhere.
    QStandardItemModel model;
    for (const long value : {9L, 100L, 25L, 3L, 1500000000L, 734003200L}) {
        auto* item = new QStandardItem(QString::number(value));
        item->setData(QVariant::fromValue<long>(value), Qt::UserRole);
        model.appendRow(item);
    }
    QCOMPARE(model.item(0)->data(Qt::UserRole).typeId(), static_cast<int>(QMetaType::Long));

    SortValueProxy proxy;
    sortThrough(proxy, &model, 0, Qt::AscendingOrder);

    QStringList order;
    for (int row = 0; row < proxy.rowCount(); ++row)
        order << proxy.index(row, 0).data().toString();
    QCOMPARE(order, (QStringList{QStringLiteral("3"), QStringLiteral("9"), QStringLiteral("25"),
                                 QStringLiteral("100"), QStringLiteral("734003200"),
                                 QStringLiteral("1500000000")}));

    // Text stays with Qt, case setting included
    QStandardItemModel names;
    for (const QString& name : {QStringLiteral("beta"), QStringLiteral("Alpha"), QStringLiteral("10")}) {
        auto* item = new QStandardItem(name);
        item->setData(name, Qt::UserRole);
        names.appendRow(item);
    }
    SortValueProxy nameProxy;
    nameProxy.setSortCaseSensitivity(Qt::CaseInsensitive);
    sortThrough(nameProxy, &names, 0, Qt::AscendingOrder);
    QCOMPARE(nameProxy.index(0, 0).data().toString(), QStringLiteral("10"));
    QCOMPARE(nameProxy.index(1, 0).data().toString(), QStringLiteral("Alpha"));
}

// ---------------------------------------------------------------------------
// The models
// ---------------------------------------------------------------------------

void tst_ListSorting::theUsenetQueueSortsByMagnitude()
{
    UsenetQueueModel model;
    model.setItems({
        // "9.90 MB" / "7%" / "900 B/s" all lead their bigger counterpart as text.
        release(QStringLiteral("small"), 10380902, 7, 900, 20, UsenetRowStatus::Downloading),
        release(QStringLiteral("big"), 10737418240LL, 100, 1048576, 90, UsenetRowStatus::Downloading),
    });

    SortValueProxy proxy;

    for (const int column : {int(UsenetQueueModel::ColSize),
                             int(UsenetQueueModel::ColProgress),
                             int(UsenetQueueModel::ColSpeed)}) {
        sortThrough(proxy, &model, column, Qt::AscendingOrder);
        QCOMPARE(proxy.index(0, UsenetQueueModel::ColName).data().toString(),
                 QStringLiteral("small"));
        QCOMPARE(proxy.index(1, UsenetQueueModel::ColName).data().toString(),
                 QStringLiteral("big"));
    }

    // Remaining runs the other way: the small release has fewer bytes left.
    sortThrough(proxy, &model, UsenetQueueModel::ColRemaining, Qt::AscendingOrder);
    QCOMPARE(proxy.index(0, UsenetQueueModel::ColName).data().toString(),
             QStringLiteral("big"));
}

void tst_ListSorting::anUnassessedReleaseSortsApartFromARuinedOne()
{
    // -1 is "never checked", not "0% obtainable", and the column shows it as an
    // em dash — which as text sorts after every digit, putting unchecked
    // releases at the healthy end.
    // Inserted in an order that is neither the answer nor its reverse, so a
    // model answering no sort key at all cannot pass on the stable sort alone.
    UsenetQueueModel model;
    model.setItems({
        release(QStringLiteral("healthy"), 1000, 0, 0, 99, UsenetRowStatus::Queued),
        release(QStringLiteral("unchecked"), 1000, 0, 0, -1, UsenetRowStatus::Queued),
        release(QStringLiteral("ruined"), 1000, 0, 0, 3, UsenetRowStatus::Queued),
    });

    SortValueProxy proxy;
    sortThrough(proxy, &model, UsenetQueueModel::ColHealth, Qt::AscendingOrder);

    QCOMPARE(proxy.index(0, UsenetQueueModel::ColName).data().toString(),
             QStringLiteral("unchecked"));
    QCOMPARE(proxy.index(1, UsenetQueueModel::ColName).data().toString(),
             QStringLiteral("ruined"));
    QCOMPARE(proxy.index(2, UsenetQueueModel::ColName).data().toString(),
             QStringLiteral("healthy"));
}

void tst_ListSorting::theUsenetStatusColumnSortsByProgressNotByWireOrder()
{
    // The enum's own values are wire order, where Paused (2) sits between
    // Downloading (1) and Complete (3). The column ranks by how finished a
    // release is, so one click puts what needs attention at the bottom.
    UsenetQueueModel model;
    model.setItems({
        release(QStringLiteral("failed"), 1000, 0, 0, -1, UsenetRowStatus::Failed),
        release(QStringLiteral("done"), 1000, 100, 0, -1, UsenetRowStatus::Complete),
        release(QStringLiteral("paused"), 1000, 40, 0, -1, UsenetRowStatus::Paused),
        release(QStringLiteral("busy"), 1000, 40, 0, -1, UsenetRowStatus::Downloading),
    });

    SortValueProxy proxy;
    sortThrough(proxy, &model, UsenetQueueModel::ColStatus, Qt::AscendingOrder);

    const QStringList order = {
        proxy.index(0, UsenetQueueModel::ColName).data().toString(),
        proxy.index(1, UsenetQueueModel::ColName).data().toString(),
        proxy.index(2, UsenetQueueModel::ColName).data().toString(),
        proxy.index(3, UsenetQueueModel::ColName).data().toString(),
    };
    QCOMPARE(order, (QStringList{QStringLiteral("done"), QStringLiteral("busy"),
                                 QStringLiteral("paused"), QStringLiteral("failed")}));
}

void tst_ListSorting::usenetFileRowsKeepNzbOrderUnderAnItemColumn()
{
    // Speed, Priority, Health and Category are item-level columns a file row
    // leaves blank. Answering nothing there would make every child equal and let
    // the sort scatter a release's parts; the NZB position keeps them in posting
    // order instead.
    UsenetItemRow item = release(QStringLiteral("rel"), 3000, 0, 0, -1,
                                 UsenetRowStatus::Downloading);
    for (int i = 0; i < 3; ++i) {
        UsenetFileRow f;
        f.name = QStringLiteral("rel.part%1.rar").arg(3 - i);   // reverse of NZB order
        f.index = i;
        f.size = 1000;
        item.files.append(f);
    }

    UsenetQueueModel model;
    model.setItems({item});

    SortValueProxy proxy;
    sortThrough(proxy, &model, UsenetQueueModel::ColSpeed, Qt::AscendingOrder);

    const QModelIndex parent = proxy.index(0, 0);
    QCOMPARE(proxy.rowCount(parent), 3);
    for (int i = 0; i < 3; ++i) {
        QCOMPARE(proxy.index(i, UsenetQueueModel::ColName, parent).data().toString(),
                 QStringLiteral("rel.part%1.rar").arg(3 - i));
    }

    // A real key rather than "no answer": the children reverse with the sort
    // instead of relying on the proxy happening to be stable.
    sortThrough(proxy, &model, UsenetQueueModel::ColSpeed, Qt::DescendingOrder);
    const QModelIndex reversed = proxy.index(0, 0);
    for (int i = 0; i < 3; ++i) {
        QCOMPARE(proxy.index(i, UsenetQueueModel::ColName, reversed).data().toString(),
                 QStringLiteral("rel.part%1.rar").arg(i + 1));
    }
}

void tst_ListSorting::serverPreferenceSortsByStrengthNotByName()
{
    // The wire value is 0 Normal, 1 High, 2 Low — neither alphabetical nor a
    // strength order, and the column used to show the name and sort by it.
    ServerListModel model;
    model.refreshFromCborArray({
        server(QStringLiteral("n"), QStringLiteral("1.1.1.1"), 4661, 0),
        server(QStringLiteral("h"), QStringLiteral("1.1.1.2"), 4661, 1),
        server(QStringLiteral("l"), QStringLiteral("1.1.1.3"), 4661, 2),
    });

    SortValueProxy proxy;
    sortThrough(proxy, &model, ServerListModel::ColPreference, Qt::AscendingOrder);

    QCOMPARE(proxy.index(0, ServerListModel::ColName).data().toString(), QStringLiteral("l"));
    QCOMPARE(proxy.index(1, ServerListModel::ColName).data().toString(), QStringLiteral("n"));
    QCOMPARE(proxy.index(2, ServerListModel::ColName).data().toString(), QStringLiteral("h"));

    // The cell still reads as a word.
    QCOMPARE(proxy.index(2, ServerListModel::ColPreference).data().toString(),
             QStringLiteral("High"));
}

void tst_ListSorting::serverAddressesSortByOctetValue()
{
    ServerListModel model;
    model.refreshFromCborArray({
        server(QStringLiteral("ten"), QStringLiteral("192.168.1.10"), 4661, 0),
        server(QStringLiteral("nine"), QStringLiteral("192.168.1.9"), 4661, 0),
        server(QStringLiteral("two"), QStringLiteral("192.168.1.2"), 16000, 0),
    });

    SortValueProxy proxy;
    sortThrough(proxy, &model, ServerListModel::ColIP, Qt::AscendingOrder);

    QCOMPARE(proxy.index(0, ServerListModel::ColName).data().toString(), QStringLiteral("two"));
    QCOMPARE(proxy.index(1, ServerListModel::ColName).data().toString(), QStringLiteral("nine"));
    QCOMPARE(proxy.index(2, ServerListModel::ColName).data().toString(), QStringLiteral("ten"));

    // The displayed form is untouched — only the key behind it is padded.
    QCOMPARE(proxy.index(2, ServerListModel::ColIP).data().toString(),
             QStringLiteral("192.168.1.10 : 4661"));
}

void tst_ListSorting::aServerRowIsFoundByAddressAndPort()
{
    QCborMap dual = server(QStringLiteral("dual"), QStringLiteral("91.208.162.182"), 4232, 0);
    dual.insert(QStringLiteral("addr6"), QStringLiteral("2a00:c98:400f:112::c77"));

    ServerListModel model;
    model.refreshFromCborArray({
        server(QStringLiteral("other-port"), QStringLiteral("91.208.162.182"), 4661, 0),
        dual,
        server(QStringLiteral("dyn"), QStringLiteral("Srv.Example.org"), 4661, 0),
    });

    QCOMPARE(model.rowForAddress(QStringLiteral(" 91.208.162.182 "), 4232), 1);
    QCOMPARE(model.rowForAddress(QStringLiteral("91.208.162.182"), 4661), 0);
    // Another spelling of the same IPv6, bracketed
    QCOMPARE(model.rowForAddress(QStringLiteral("[2A00:C98:400F:112:0:0:0:C77]"), 4232), 1);
    QCOMPARE(model.rowForAddress(QStringLiteral("srv.example.org"), 4661), 2);
    QCOMPARE(model.rowForAddress(QStringLiteral("91.208.162.182"), 1), -1);
    QCOMPARE(model.rowForAddress(QString(), 4661), -1);
}

void tst_ListSorting::downloadPrioritySortsByRankNotByName()
{
    // The daemon sends a name (JsonSerializers.h priorityToString), and by name
    // the column comes out high, low, normal, veryHigh, veryLow.
    DownloadListModel model;
    std::vector<DownloadRow> rows;
    for (const auto& [hash, priority] : {
             std::pair{QStringLiteral("a"), QStringLiteral("veryHigh")},
             std::pair{QStringLiteral("b"), QStringLiteral("low")},
             std::pair{QStringLiteral("c"), QStringLiteral("normal")},
             std::pair{QStringLiteral("d"), QStringLiteral("veryLow")},
         }) {
        DownloadRow row;
        row.hash = hash;
        row.fileName = hash;
        row.status = QStringLiteral("paused");
        row.priority = priority;
        row.fileSize = 1000;
        rows.push_back(row);
    }
    model.setDownloads(std::move(rows));

    SortValueProxy proxy;
    sortThrough(proxy, &model, DownloadListModel::ColPriority, Qt::AscendingOrder);

    const QStringList order = {
        proxy.index(0, DownloadListModel::ColFileName).data().toString(),
        proxy.index(1, DownloadListModel::ColFileName).data().toString(),
        proxy.index(2, DownloadListModel::ColFileName).data().toString(),
        proxy.index(3, DownloadListModel::ColFileName).data().toString(),
    };
    QCOMPARE(order, (QStringList{QStringLiteral("d"), QStringLiteral("b"),
                                 QStringLiteral("c"), QStringLiteral("a")}));
}

void tst_ListSorting::downloadingClientsShowRateAndSessionTotals()
{
    // MFC DownloadClientsCtrl.cpp:181-198. Speed used to be the session byte count
    // reformatted as a rate, and the second Transferred column was lifetime download
    // where MFC shows session upload.
    ClientListModel model(ClientListMode::Downloading);
    std::vector<ClientRow> rows(2);
    rows[0].userName = QStringLiteral("slow");
    rows[0].downDatarate = 9 * 1024;
    rows[0].sessionDown = 5 * 1024 * 1024;
    rows[0].downloadedTotal = 10 * 1024 * 1024;   // earlier sessions too: shown in brackets
    rows[0].sessionUp = 1024 * 1024;
    rows[0].transferredDown = 99 * 1024 * 1024;   // no longer shown here
    rows[1].userName = QStringLiteral("fast");
    rows[1].downDatarate = 10 * 1024;             // "10.00" sorts before "9.00" as text
    model.setClients(std::move(rows));

    QCOMPARE(model.index(0, 3).data().toString(), QStringLiteral("9.00 KB/s"));
    QCOMPARE(model.index(0, 5).data().toString(), QStringLiteral("5.00 MB (10.00 MB)"));
    QCOMPARE(model.index(0, 6).data().toString(), QStringLiteral("1.00 MB"));
    QCOMPARE(model.headerData(5, Qt::Horizontal).toString(), QStringLiteral("Transferred Down"));
    QCOMPARE(model.headerData(6, Qt::Horizontal).toString(), QStringLiteral("Transferred Up"));

    SortValueProxy proxy;
    sortThrough(proxy, &model, 3, Qt::AscendingOrder);
    QCOMPARE(proxy.index(0, 0).data().toString(), QStringLiteral("slow"));
}

// ---------------------------------------------------------------------------
// Colour cues
// ---------------------------------------------------------------------------

void tst_ListSorting::searchResultsSortByConfidence()
{
    SearchResultsModel model;
    std::vector<SearchResultRow> rows(6);
    const auto set = [&rows](size_t i, const char* band, int score) {
        rows[i].fileName = QString::fromLatin1(band);
        rows[i].confidence = QString::fromLatin1(band);
        rows[i].fakeScore = score;
    };
    set(0, "looks_good", 0);
    set(1, "caution", 30);
    set(2, "genuine", 0);
    set(3, "likely_fake", 90);
    set(4, "caution", 45);
    set(5, "", 0);            // a torrent row: nothing judged
    rows[1].fakeReasons = {QStringLiteral("multiple_names")};
    model.setResults(std::move(rows));

    SortValueProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    proxy.sort(SearchResultsModel::ColConfidence, Qt::AscendingOrder);
    QStringList order;
    for (int row = 0; row < proxy.rowCount(); ++row) {
        order.push_back(QStringLiteral("%1:%2").arg(
            proxy.index(row, SearchResultsModel::ColFileName).data().toString(),
            proxy.index(row, SearchResultsModel::ColConfidence).data().toString()));
    }
    // Worst first; inside a band the higher score is worse
    QCOMPARE(order, (QStringList{QStringLiteral(":"), QStringLiteral("likely_fake:Likely fake"),
                                 QStringLiteral("caution:Caution: 45%"),
                                 QStringLiteral("caution:Caution: 30%"),
                                 QStringLiteral("looks_good:Looks good"),
                                 QStringLiteral("genuine:Genuine")}));

    // The cell says why, and only that cell takes the colour
    const QModelIndex caution = model.index(1, SearchResultsModel::ColConfidence);
    QVERIFY(caution.data(Qt::ToolTipRole).toString().contains(QStringLiteral("different content")));
    QVERIFY(caution.data(Qt::ForegroundRole).value<QColor>().isValid());
    QVERIFY(!model.index(0, SearchResultsModel::ColConfidence).data(Qt::ForegroundRole).isValid());
    QCOMPARE(model.headerData(SearchResultsModel::ColConfidence, Qt::Horizontal).toString(),
             QStringLiteral("Confidence"));
}

void tst_ListSorting::indexerResultsShowConfidence()
{
    IndexerResultsModel model;
    std::vector<IndexerResultRow> rows(4);
    const auto set = [&rows](size_t i, const char* band, int score) {
        rows[i].title = QString::fromLatin1(band);
        rows[i].confidence = QString::fromLatin1(band);
        rows[i].fakeScore = score;
    };
    set(0, "looks_good", 0);
    set(1, "caution", 25);
    set(2, "suspect", 50);
    set(3, "", 0);            // a stored row from before the column existed
    rows[1].fakeReasons = {QStringLiteral("password_protected")};
    model.addResults(rows);

    // Appended, so a stored header layout keeps its indexes
    QCOMPARE(int(IndexerResultsModel::ColConfidence), int(IndexerResultsModel::ColKnown) + 1);
    QCOMPARE(model.headerData(IndexerResultsModel::ColConfidence, Qt::Horizontal).toString(),
             QStringLiteral("Confidence"));

    SortValueProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    proxy.sort(IndexerResultsModel::ColConfidence, Qt::AscendingOrder);
    QStringList order;
    for (int row = 0; row < proxy.rowCount(); ++row)
        order.push_back(proxy.index(row, IndexerResultsModel::ColConfidence).data().toString());
    QCOMPARE(order, (QStringList{QString(), QStringLiteral("Suspect"), QStringLiteral("Caution: 25%"),
                                 QStringLiteral("Looks good")}));

    // The cell says why and takes the colour; the other cells keep the row tooltip
    const QModelIndex caution = model.index(1, IndexerResultsModel::ColConfidence);
    QVERIFY(caution.data(Qt::ToolTipRole).toString().contains(QStringLiteral("password protected")));
    QVERIFY(caution.data(Qt::ForegroundRole).value<QColor>().isValid());
    QVERIFY(!model.index(0, IndexerResultsModel::ColConfidence).data(Qt::ForegroundRole).isValid());
    QCOMPARE(model.index(1, IndexerResultsModel::ColTitle).data(Qt::ToolTipRole).toString(),
             QStringLiteral("caution"));
    QCOMPARE(model.index(3, IndexerResultsModel::ColConfidence).data(Qt::ToolTipRole).toString(),
             QString());
}

void tst_ListSorting::indexerTorrentsKnownById()
{
    // #354: a torrent row goes by its info hash, never by a Usenet release's title
    const QString id = QStringLiteral("bt:v1:") + QString(40, u'A');
    IndexerResultsModel model;
    std::vector<IndexerResultRow> rows(3);
    for (auto& r : rows)
        r.title = QStringLiteral("Same.Title");
    rows[1].torrentId = id;
    rows[2].torrentId = QStringLiteral("bt:v1:") + QString(40, u'B');
    model.addResults(rows);

    model.updateKnownTypes({{QStringLiteral("Same.Title"), 4}});
    QCOMPARE(model.resultAt(0)->knownType, 4);
    QCOMPARE(model.resultAt(1)->knownType, 0);

    model.updateTorrentKnownTypes({{id, 3}});
    QCOMPARE(model.resultAt(0)->knownType, 4);
    QCOMPARE(model.resultAt(1)->knownType, 3);
    QCOMPARE(model.resultAt(2)->knownType, 0);
    QCOMPARE(model.index(1, IndexerResultsModel::ColKnown).data().toString(), knownTypeString(3));
    QVERIFY(model.index(1, IndexerResultsModel::ColTitle).data(Qt::ForegroundRole).value<QColor>().isValid());
}

void tst_ListSorting::searchResultsShadeByAvailability()
{
    // MFC SearchListCtrl.cpp:1381-1417: known type first, then spam in grey, then
    // shades toward blue by source count. Spam used to be red and to win outright.
    thePrefs.setEnableSearchResultFilter(true);
    SearchResultsModel model;
    std::vector<SearchResultRow> rows(5);
    rows[0].sourceCount = 1;
    rows[1].sourceCount = 2;
    rows[2].sourceCount = 14;
    rows[3].sourceCount = 50;
    rows[3].isSpam = true;
    rows[4].sourceCount = 50;
    rows[4].isSpam = true;
    rows[4].knownType = 2;   // downloading
    model.setResults(std::move(rows));
    const auto fg = [&model](int row) {
        return model.index(row, SearchResultsModel::ColFileName).data(Qt::ForegroundRole);
    };

    QVERIFY(!fg(0).isValid());   // one source: plain text, MFC's shade 0

    const QColor text = QGuiApplication::palette().color(QPalette::Text);
    const QColor few = fg(1).value<QColor>();
    const QColor many = fg(2).value<QColor>();
    QVERIFY(few.isValid() && many.isValid());
    QVERIFY(few != text);
    QVERIFY(many != few);
    // Every step moves further from the text colour toward blue.
    QVERIFY(few.blueF() >= text.blueF() && many.blueF() >= few.blueF());
    QVERIFY(few.redF() <= text.redF() && many.redF() <= few.redF());

    QCOMPARE(fg(3).value<QColor>(), dimmedText(0.5));
    QCOMPARE(fg(4).value<QColor>(), knownTypeColor(2));

    // Without the spam filter a spam-rated result is just another result.
    thePrefs.setEnableSearchResultFilter(false);
    QCOMPARE(fg(3).value<QColor>(), many);
    thePrefs.setEnableSearchResultFilter(true);
}

void tst_ListSorting::failingServersAreDimmed()
{
    // MFC ServerListCtrl.cpp:209-214: the connected server wins, then light grey once
    // dead, grey from the second failure. The port parsed the count and never used it.
    thePrefs.setDeadServerRetries(5);
    const auto failing = [](const QString& name, const QString& address, int failed) {
        QCborMap m = server(name, address, 4661, 0);
        m.insert(QStringLiteral("failedCount"), failed);
        return m;
    };
    QCborMap connected = failing(QStringLiteral("connected"), QStringLiteral("1.1.1.4"), 7);
    connected.insert(QStringLiteral("serverId"), 42);

    ServerListModel model;
    model.refreshFromCborArray({
        failing(QStringLiteral("ok"), QStringLiteral("1.1.1.1"), 1),
        failing(QStringLiteral("failing"), QStringLiteral("1.1.1.2"), 2),
        failing(QStringLiteral("dead"), QStringLiteral("1.1.1.3"), 5),
        connected,
    });
    model.setConnectedServer(42);
    const auto fg = [&model](int row) {
        return model.index(row, ServerListModel::ColName).data(Qt::ForegroundRole);
    };

    QVERIFY(!fg(0).isValid());
    // Darker than MFC's greys to keep 3:1 contrast (issue #18)
    QCOMPARE(fg(1).value<QColor>(), dimmedText(0.35));
    QCOMPARE(fg(2).value<QColor>(), dimmedText(0.55));
    QCOMPARE(fg(3).value<QColor>(), roleColor(TextRole::Info));

    // 0 means "never remove", so no server is dead — but a failing one still greys.
    thePrefs.setDeadServerRetries(0);
    QCOMPARE(fg(2).value<QColor>(), dimmedText(0.35));
    thePrefs.setDeadServerRetries(20);
}

// ---------------------------------------------------------------------------
// MFC column text
// ---------------------------------------------------------------------------

void tst_ListSorting::downloadSourcesReadAvailableOfTotal()
{
    // MFC DownloadListCtrl.cpp:2019-2036. The port led with the transferring count, so
    // "2 / 12" read as two usable sources where nine were queued or sending.
    thePrefs.setShowExtControls(true);
    DownloadRow busy;
    busy.hash = QStringLiteral("busy");
    busy.status = QStringLiteral("ready");
    busy.sourceCount = 12;
    busy.availableSrcCount = 9;
    busy.transferringSrcCount = 2;
    busy.a4afSrcCount = 3;

    DownloadRow allUsable;
    allUsable.hash = QStringLiteral("usable");
    allUsable.status = QStringLiteral("ready");
    allUsable.sourceCount = 4;
    allUsable.availableSrcCount = 4;

    DownloadRow paused;
    paused.hash = QStringLiteral("paused");
    paused.status = QStringLiteral("paused");

    DownloadListModel model;
    model.setDownloads({busy, allUsable, paused});
    const auto text = [&model](int row) {
        return model.index(row, DownloadListModel::ColSources).data().toString();
    };
    QCOMPARE(text(0), QStringLiteral("9/12+3 (2)"));
    QCOMPARE(text(1), QStringLiteral("4"));
    QCOMPARE(text(2), QString());   // paused with no sources: blank

    thePrefs.setShowExtControls(false);   // A4AF is an extended control
    QCOMPARE(text(0), QStringLiteral("9/12 (2)"));
    thePrefs.setShowExtControls(true);
}

void tst_ListSorting::sourceRowsFollowMfcColumns()
{
    // MFC GetSourceItemDisplayText (DownloadListCtrl.cpp:508-519): software under Sources,
    // the queue rank under Priority. They sat under Last Reception and Sources.
    DownloadRow file;
    file.hash = QStringLiteral("file");
    file.status = QStringLiteral("ready");
    file.sourceCount = 3;

    SourceRow queued;
    queued.userHash = QStringLiteral("q");
    queued.userName = QStringLiteral("queued");
    queued.software = QStringLiteral("eMule v0.70b");
    queued.downloadState = QStringLiteral("OnQueue");
    queued.remoteQueueRank = 42;
    queued.partCount = 10;
    queued.availPartCount = 4;
    SourceRow full = queued;
    full.userHash = QStringLiteral("f");
    full.remoteQueueFull = true;
    SourceRow sending = queued;
    sending.userHash = QStringLiteral("s");
    sending.downloadState = QStringLiteral("Downloading");

    DownloadListModel model;
    model.setDownloads({file});
    model.setSources(QStringLiteral("file"), {queued, full, sending});
    const QModelIndex parent = model.index(0, 0);
    const auto text = [&](int row, int column) {
        return model.index(row, column, parent).data().toString();
    };

    QCOMPARE(text(0, DownloadListModel::ColSources), QStringLiteral("eMule v0.70b"));
    QCOMPARE(text(0, DownloadListModel::ColPriority), QStringLiteral("QR: 42"));
    QCOMPARE(text(1, DownloadListModel::ColPriority), QStringLiteral("Queue Full"));
    QCOMPARE(text(2, DownloadListModel::ColPriority), QString());   // only on queue
    QCOMPARE(text(0, DownloadListModel::ColLastReception), QString());
    QCOMPARE(text(0, DownloadListModel::ColSeenComplete), QString());
}

void tst_ListSorting::sourceStatusFollowsMfc()
{
    // MFC GetDownloadStateDisplayString (BaseClient.cpp:2434-2478); the cells showed the
    // wire tokens "OnQueue", "NoNeededParts", "LowToLowIp".
    DownloadRow file;
    file.hash = QStringLiteral("file");
    file.status = QStringLiteral("ready");

    const auto source = [](const char* hash, const char* state) {
        SourceRow s;
        s.userHash = QString::fromLatin1(hash);
        s.downloadState = QString::fromLatin1(state);
        return s;
    };
    SourceRow full = source("b", "OnQueue");
    full.remoteQueueFull = true;
    SourceRow cache = source("g", "Downloading");
    cache.sourceFrom = 8;   // SourceFrom::HttpCache
    // Completed and Transferred: this file only; Client Details: all files of the session (not MFC)
    cache.transferredDown = 3 * 1024 * 1024;
    cache.fileDown = 1024 * 1024;
    SourceRow other = source("h", "OnQueue");
    other.a4af = true;
    other.noNeededHere = true;
    other.hasOtherRequests = true;
    other.otherFileName = QStringLiteral("other.avi");
    other.transferredDown = 5000;
    other.datarate = 100;
    other.partMap = QByteArray(3, '\2');

    DownloadListModel model;
    model.setDownloads({file});
    model.setSources(QStringLiteral("file"),
                     {source("a", "OnQueue"), full, source("c", "Downloading"),
                      source("d", "NoNeededParts"), source("e", "LowToLowIp"),
                      source("f", "None"), cache, other});
    const QModelIndex parent = model.index(0, 0);
    const auto text = [&](int row, int column = DownloadListModel::ColStatus) {
        return model.index(row, column, parent).data().toString();
    };

    thePrefs.setShowExtControls(false);
    QCOMPARE(text(0), QStringLiteral("On Queue"));
    QCOMPARE(text(1), QStringLiteral("Queue Full"));
    QCOMPARE(text(2), QStringLiteral("Transferring"));
    QCOMPARE(text(3), QStringLiteral("No needed parts"));
    QCOMPARE(text(4), QStringLiteral("Cannot connect LowID to LowID"));
    QCOMPARE(text(5), QString());
    QCOMPARE(text(6), QStringLiteral("Transferring (HTTP Cache)"));
    QCOMPARE(text(7), QStringLiteral("Asked for another file"));
    QCOMPARE(text(0, DownloadListModel::ColFileName), QStringLiteral("(Unknown)"));

    QCOMPARE(text(6, DownloadListModel::ColCompleted), formatByteSize(1024 * 1024));
    QCOMPARE(text(6, DownloadListModel::ColTransferred), formatByteSize(1024 * 1024));
    // a row without a per-file count (BT, Usenet): the total
    SourceRow bt;
    bt.transferredDown = 7;
    QCOMPARE(bt.completedDown(), 7);

    // The A4AF row: no figures, and the bare grey bar
    QCOMPARE(text(7, DownloadListModel::ColCompleted), QString());
    QCOMPARE(text(7, DownloadListModel::ColSpeed), QString());
    QVERIFY(model.index(7, DownloadListModel::ColProgress, parent)
                .data(DownloadListModel::PartMapRole).toByteArray().isEmpty());

    thePrefs.setShowExtControls(true);
    QCOMPARE(text(7), QStringLiteral("Asked for another file (No needed parts): \"other.avi\"*"));
}

void tst_ListSorting::downloadSortHistoryBreaksTies()
{
    // Discussions #84/#174: Progress, Remaining, then Status -> by status,
    // remaining time within it, then progress
    using Key = DownloadSortProxy::SortKey;
    QStandardItemModel model(0, 3);
    const auto add = [&model](int status, int remaining, int progress) {
        QList<QStandardItem*> row;
        for (int v : {status, remaining, progress}) {
            auto* item = new QStandardItem;
            item->setData(v, Qt::UserRole);
            row << item;
        }
        model.appendRow(row);
    };
    add(2, 30, 1); add(1, 50, 2); add(2, 10, 3); add(1, 20, 4); add(1, 20, 5); add(2, 10, 6);

    DownloadSortProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    const auto order = [&proxy] {
        QList<int> out;
        for (int row = 0; row < proxy.rowCount(); ++row)
            out << proxy.index(row, 2).data(Qt::UserRole).toInt();
        return out;
    };

    proxy.sort(2, Qt::AscendingOrder);
    proxy.sort(1, Qt::AscendingOrder);
    proxy.sort(0, Qt::AscendingOrder);
    QCOMPARE(proxy.sortHistory(), (QList<Key>{{1, Qt::AscendingOrder}, {2, Qt::AscendingOrder}}));
    // Off (default): ties keep no defined order beyond the primary
    proxy.setSortHistoryEnabled(true);
    QCOMPARE(order(), (QList<int>{4, 5, 2, 3, 6, 1}));

    // Flipping the primary keeps the tie-breakers in their own order
    proxy.sort(0, Qt::DescendingOrder);
    QCOMPARE(proxy.sortHistory().size(), 2);
    QCOMPARE(order(), (QList<int>{3, 6, 1, 4, 5, 2}));

    // Tie-breakers descending under a descending primary
    proxy.setSortHistory({{1, Qt::DescendingOrder}, {2, Qt::DescendingOrder}});
    QCOMPARE(order(), (QList<int>{1, 6, 3, 2, 5, 4}));

    // Re-sorting a history column moves it out of the history; three levels only
    proxy.sort(1, Qt::AscendingOrder);
    QCOMPARE(proxy.sortHistory(), (QList<Key>{{0, Qt::DescendingOrder}, {2, Qt::DescendingOrder}}));
    proxy.setSortHistory({{0, Qt::AscendingOrder}, {1, Qt::AscendingOrder}, {2, Qt::AscendingOrder}});
    QCOMPARE(proxy.sortHistory(), (QList<Key>{{0, Qt::AscendingOrder}, {2, Qt::AscendingOrder}}));
}

void tst_ListSorting::a4afSourcesStayBelowAvailableOnes()
{
    // MFC SortProc returns on the item type before the direction is applied
    // (DownloadListCtrl.cpp:1636-1637).
    DownloadRow file;
    file.hash = QStringLiteral("file");
    file.status = QStringLiteral("ready");

    SourceRow a4af;
    a4af.userHash = QStringLiteral("x");
    a4af.userName = QStringLiteral("aaa");
    a4af.a4af = true;
    SourceRow early;
    early.userHash = QStringLiteral("y");
    early.userName = QStringLiteral("bbb");
    SourceRow late;
    late.userHash = QStringLiteral("z");
    late.userName = QStringLiteral("ccc");

    DownloadListModel model;
    model.setDownloads({file});
    model.setSources(QStringLiteral("file"), {a4af, late, early});

    DownloadSortProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    const auto names = [&proxy] {
        const QModelIndex parent = proxy.index(0, 0);
        QStringList out;
        for (int row = 0; row < proxy.rowCount(parent); ++row)
            out << proxy.index(row, 0, parent).data().toString();
        return out;
    };

    proxy.sort(DownloadListModel::ColFileName, Qt::AscendingOrder);
    QCOMPARE(names(), (QStringList{u"bbb"_s, u"ccc"_s, u"aaa"_s}));
    proxy.sort(DownloadListModel::ColFileName, Qt::DescendingOrder);
    QCOMPARE(names(), (QStringList{u"ccc"_s, u"bbb"_s, u"aaa"_s}));
}

void tst_ListSorting::activeDownloadsAreBoldWhenEnabled()
{
    // MFC DownloadListCtrl.cpp:685-691: file with a transferring source, sources in
    // DS_DOWNLOADING, A4AF rows too while they send for their other file
    const bool had = thePrefs.showActiveDownloadsBold();
    const auto restore = qScopeGuard([had] { thePrefs.setShowActiveDownloadsBold(had); });

    DownloadRow busy;
    busy.hash = QStringLiteral("busy");
    busy.status = QStringLiteral("ready");
    busy.transferringSrcCount = 1;
    DownloadRow idle;
    idle.hash = QStringLiteral("idle");
    idle.status = QStringLiteral("ready");

    const auto source = [](const QString& hash, const QString& state, bool a4af) {
        SourceRow s;
        s.userHash = hash;
        s.downloadState = state;
        s.a4af = a4af;
        return s;
    };
    DownloadListModel model;
    model.setDownloads({busy, idle});
    model.setSources(QStringLiteral("busy"), {source(u"d"_s, u"Downloading"_s, false),
                                              source(u"q"_s, u"OnQueue"_s, false),
                                              source(u"a"_s, u"Downloading"_s, true),
                                              source(u"w"_s, u"OnQueue"_s, true)});
    const auto bold = [](const QModelIndex& idx) {
        const QVariant v = idx.data(Qt::FontRole);
        return v.isValid() && v.value<QFont>().bold();
    };
    const QModelIndex parent = model.index(0, 0);
    const auto rowBold = [&](int row) { return bold(model.index(row, DownloadListModel::ColStatus, parent)); };

    thePrefs.setShowActiveDownloadsBold(false);
    QVERIFY(!bold(model.index(0, 0)));
    QVERIFY(!rowBold(0));

    thePrefs.setShowActiveDownloadsBold(true);
    QVERIFY(bold(model.index(0, 0)));
    QVERIFY(!bold(model.index(1, 0)));
    QVERIFY(rowBold(0));
    QVERIFY(!rowBold(1));
    QVERIFY(rowBold(2));    // A4AF, transferring for its other file
    QVERIFY(!rowBold(3));

    // joint download: only an ed3k peer or a candidate file sends
    DownloadRow joint = idle;
    joint.hash = QStringLiteral("joint");
    joint.jointSrcCount = joint.jointTransferringCount = 1;
    DownloadRow fed = idle;
    fed.hash = QStringLiteral("fed");
    TransferCandidate candidate;
    fed.candidates = {candidate};
    DownloadRow fedNow = fed;
    fedNow.hash = QStringLiteral("fedNow");
    fedNow.candidates.first().active = true;
    model.setDownloads({joint, fed, fedNow});
    QVERIFY(bold(model.index(0, 0)));
    QCOMPARE(model.index(0, DownloadListModel::ColStatus).data().toString(), QStringLiteral("Downloading"));
    QVERIFY(!bold(model.index(1, 0)));
    QVERIFY(bold(model.index(2, 0)));
}

void tst_ListSorting::sourcesSortByQueueRankWithDownloadingFirst()
{
    // MFC Compare case 7 (DownloadListCtrl.cpp:1794-1807): transferring sources
    // ahead of QR 1, Queue Full after the highest rank, A4AF last either way.
    DownloadRow file;
    file.hash = QStringLiteral("file");
    file.status = QStringLiteral("ready");

    const auto source = [](const QString& name, const QString& state, int64_t rank = 0) {
        SourceRow s;
        s.userHash = name;
        s.userName = name;
        s.downloadState = state;
        s.remoteQueueRank = rank;
        return s;
    };
    SourceRow full = source(u"full"_s, u"OnQueue"_s);
    full.remoteQueueFull = true;
    SourceRow a4af = source(u"a4af"_s, u"Downloading"_s);
    a4af.a4af = true;

    DownloadListModel model;
    model.setDownloads({file});
    model.setSources(QStringLiteral("file"),
                     {a4af, source(u"qr7"_s, u"OnQueue"_s, 7), source(u"noparts"_s, u"NoNeededParts"_s),
                      full, source(u"downloading"_s, u"Downloading"_s),
                      source(u"qr1"_s, u"OnQueue"_s, 1)});

    DownloadSortProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    const auto names = [&proxy] {
        const QModelIndex parent = proxy.index(0, 0);
        QStringList out;
        for (int row = 0; row < proxy.rowCount(parent); ++row)
            out << proxy.index(row, 0, parent).data().toString();
        return out;
    };

    proxy.sort(DownloadListModel::ColPriority, Qt::AscendingOrder);
    QCOMPARE(names(), (QStringList{u"downloading"_s, u"qr1"_s, u"qr7"_s, u"full"_s, u"noparts"_s,
                                   u"a4af"_s}));
    proxy.sort(DownloadListModel::ColPriority, Qt::DescendingOrder);
    QCOMPARE(names(), (QStringList{u"noparts"_s, u"full"_s, u"qr7"_s, u"qr1"_s, u"downloading"_s,
                                   u"a4af"_s}));
}

void tst_ListSorting::remainingAndSeenCompleteFollowMfc()
{
    // MFC DownloadListCtrl.cpp:2062-2100
    DownloadRow known;
    known.hash = QStringLiteral("known");
    known.status = QStringLiteral("ready");
    known.fileSize = 3 * 1024 * 1024;
    known.completedSize = 1024 * 1024;
    known.timeRemaining = 303;
    known.completeSourcesLo = 2;
    known.completeSourcesHi = 5;
    known.downTransferred = 2048;
    DownloadRow unknown = known;
    unknown.hash = QStringLiteral("unknown");
    unknown.timeRemaining = -1;
    unknown.completeSourcesLo = 0;
    DownloadRow done = known;
    done.hash = QStringLiteral("done");
    done.status = QStringLiteral("complete");
    done.completeSourcesLo = 5;

    DownloadListModel model;
    model.setDownloads({known, unknown, done});
    const auto text = [&model](int row, int column) {
        return model.index(row, column).data().toString();
    };

    QCOMPARE(text(0, DownloadListModel::ColRemaining),
             QStringLiteral("5:03 mins (%1)").arg(formatByteSize(2 * 1024 * 1024)));
    QVERIFY(text(1, DownloadListModel::ColRemaining).startsWith(QStringLiteral("? (")));
    QCOMPARE(text(2, DownloadListModel::ColRemaining), QString());

    QCOMPARE(text(0, DownloadListModel::ColSeenComplete), QStringLiteral("Never (2 - 5)"));
    QCOMPARE(text(1, DownloadListModel::ColSeenComplete), QStringLiteral("Never (< 5)"));
    QCOMPARE(text(2, DownloadListModel::ColSeenComplete), QStringLiteral("Never (5)"));
    QCOMPARE(text(0, DownloadListModel::ColLastReception), QStringLiteral("Never"));
    QCOMPARE(text(0, DownloadListModel::ColAddedOn), QStringLiteral("?"));
    QCOMPARE(text(0, DownloadListModel::ColTransferred), formatByteSize(2048));

    // An unknown time sorts as the longest
    const auto key = [&model](int row) {
        return model.index(row, DownloadListModel::ColRemaining).data(Qt::UserRole).toLongLong();
    };
    QVERIFY(key(1) > key(0));
}

void tst_ListSorting::knownClientsFollowMfc()
{
    // MFC ClientListCtrl.cpp:166-200
    ClientRow c;
    c.userHash = QStringLiteral("a");
    c.downloadState = QStringLiteral("OnQueue");
    c.transferredUp = 111;       // this session's counters are not what the list shows
    c.transferredDown = 222;
    c.uploadedTotal = 4096;

    ClientListModel model(ClientListMode::KnownClients);
    model.setClients({c});
    const auto text = [&model](int column) { return model.index(0, column).data().toString(); };

    QCOMPARE(model.headerData(2, Qt::Horizontal).toString(), QStringLiteral("Transferred Up"));
    QCOMPARE(text(0), QStringLiteral("(Unknown)"));
    QCOMPARE(text(2), formatByteSize(4096));
    QCOMPARE(text(3), QStringLiteral("On Queue"));
    QCOMPARE(text(4), QString());                 // no credits: blank
    QCOMPARE(text(5), QStringLiteral("Unknown"));
    QCOMPARE(text(6), QStringLiteral("No"));
}

// a hoster proxy buyer that waits because its balance is too low
void tst_ListSorting::queueTellsABuyerWithoutCredits()
{
    ClientRow c;
    c.network = ClientNetwork::Ed3k;
    c.ed3kProxy = true;
    c.userName = QStringLiteral("bob");
    c.remoteQueueRank = 1;
    const auto name = [](ClientListMode mode, const ClientRow& row, int role) {
        ClientListModel model(mode);
        model.setClients({row});
        return model.index(0, 0).data(role).toString();
    };
    QCOMPARE(name(ClientListMode::OnQueue, c, Qt::DisplayRole), QStringLiteral("bob"));
    c.ed3kNoCredits = true;
    QCOMPARE(name(ClientListMode::OnQueue, c, Qt::DisplayRole), QStringLiteral("bob (waiting for buyer's credits)"));
    QVERIFY(name(ClientListMode::OnQueue, c, Qt::ToolTipRole).contains(QStringLiteral("balance is too low")));
    QCOMPARE(name(ClientListMode::OnQueue, c, Qt::UserRole), QStringLiteral("bob"));   // sorted by name
    QCOMPARE(name(ClientListMode::Uploading, c, Qt::DisplayRole), QStringLiteral("bob"));
}

// The score factors of Client Details, with ext controls only; unknown is blank, not 1
void tst_ListSorting::knownClientsShowScoreFactors()
{
    ClientRow known, unknown;
    known.userHash = QStringLiteral("a");
    known.scoreRatio = 2.5;
    known.analyzerScore = 0.45;
    known.analyzerReasons = QStringLiteral("file faker");
    unknown.userHash = QStringLiteral("b");

    ClientListModel model(ClientListMode::KnownClients);
    model.setClients({known, unknown});
    const int modifier = model.sharedListColumn() + 1;
    const int analyzer = modifier + 1;
    QCOMPARE(model.columnCount(), analyzer + 1);
    QCOMPARE(model.headerData(modifier, Qt::Horizontal).toString(), QStringLiteral("DL/UP Modifier"));
    QCOMPARE(model.headerData(analyzer, Qt::Horizontal).toString(), QStringLiteral("Client Analyzer"));
    QCOMPARE(model.index(0, modifier).data().toString(), QStringLiteral("2.5"));
    QCOMPARE(model.index(0, analyzer).data().toString(), QStringLiteral("0.45"));
    QCOMPARE(model.index(0, analyzer).data(Qt::ToolTipRole).toString(), QStringLiteral("file faker"));
    for (const int col : {modifier, analyzer}) {
        QCOMPARE(model.index(1, col).data().toString(), QString());
        QVERIFY(model.index(1, col).data(Qt::UserRole).toDouble() < model.index(0, col).data(Qt::UserRole).toDouble());
    }
    const auto ext = model.extColumns();
    const auto hidden = model.defaultHiddenColumns();
    for (const int col : {modifier, analyzer}) {
        QVERIFY(std::ranges::find(ext, col) != ext.end());
        QVERIFY(std::ranges::find(hidden, col) == hidden.end());
    }
}

// MFC GetUploadStateDisplayString (BaseClient.cpp:2480-2510): the daemon sent English
// text, which no translation could reach, and the column sorted by that text.
void tst_ListSorting::uploadStateIsWordedAndSortedByState()
{
    const bool ext = thePrefs.showExtControls();
    const auto restore = qScopeGuard([ext] { thePrefs.setShowExtControls(ext); });

    std::vector<ClientRow> rows(5);
    const char* tokens[] = {"OnQueue", "Transferring", "Standby", "Banned", "Connecting"};
    for (std::size_t i = 0; i < rows.size(); ++i) {
        rows[i].userHash = QString::number(i);
        rows[i].uploadState = QString::fromLatin1(tokens[i]);
    }
    rows[1].uploadWait = QStringLiteral("Request");
    rows[2].uploadWait = QStringLiteral("Ack");

    ClientListModel model(ClientListMode::KnownClients);
    model.setClients(rows);
    const auto text = [&model](int row) { return model.index(row, 1).data().toString(); };

    thePrefs.setShowExtControls(false);
    QCOMPARE(text(0), QStringLiteral("On Queue"));
    QCOMPARE(text(1), QStringLiteral("Transferring"));   // waits show in advanced mode only
    QCOMPARE(text(2), QStringLiteral("Standby"));
    QCOMPARE(text(3), QStringLiteral("Banned"));
    QCOMPARE(text(4), QStringLiteral("Connecting"));
    thePrefs.setShowExtControls(true);
    QCOMPARE(text(1), QStringLiteral("Stalled! Waiting for block request."));
    QCOMPARE(text(2), QStringLiteral("Stalled! Waiting for acknowledgement."));

    // uploading, queued, connecting, banned — not alphabetical
    const auto rank = [&model](int row) { return model.index(row, 1).data(Qt::UserRole).toInt(); };
    QVERIFY(rank(1) < rank(0));
    QVERIFY(rank(0) < rank(4));
    QVERIFY(rank(4) < rank(3));
    QCOMPARE(rank(1), rank(2));
}

// MFC CSearchList::RemoveResult takes one list entry: a name row goes alone.
void tst_ListSorting::removingASearchNameKeepsTheFile()
{
    SearchResultRow file;
    file.hash = QStringLiteral("aa");
    file.fileName = QStringLiteral("best name.avi");
    for (const char* name : {"best name.avi", "other name.avi", "third.avi"}) {
        SearchChildRow child;
        child.fileName = QString::fromLatin1(name);
        file.children.push_back(child);
    }
    SearchResultsModel model;
    model.setResults({file});
    const QModelIndex parent = model.index(0, 0);
    QCOMPARE(model.rowCount(parent), 3);

    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
    model.removeChild(0, 1);
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(model.rowCount(parent), 2);
    QCOMPARE(model.resultAt(0)->children[1].fileName, QStringLiteral("third.avi"));
    QCOMPARE(removed.count(), 1);
    QCOMPARE(removed.at(0).at(0).toModelIndex(), parent);

    model.removeChild(0, 7);   // out of range: nothing happens
    model.removeChild(3, 0);
    QCOMPARE(model.rowCount(parent), 2);
}

void tst_ListSorting::downloadingClientsCarryThePartBar()
{
    // MFC DownloadClientsCtrl.cpp:150-155 draws the bar; the cell held a number
    ClientRow c;
    c.userHash = QStringLiteral("a");
    c.availPartCount = 2;
    c.partMap = QByteArray::fromHex("010200");
    c.reqFileSize = 30'000'000;

    ClientListModel model(ClientListMode::Downloading);
    model.setClients({c});
    const QModelIndex cell = model.index(0, 4);
    QCOMPARE(cell.data().toString(), QString());
    QCOMPARE(cell.data(ClientListModel::PartMapRole).toByteArray(), c.partMap);
    QCOMPARE(cell.data(ClientListModel::FileSizeRole).toLongLong(), qint64(30'000'000));
    QCOMPARE(cell.data(Qt::UserRole).toInt(), 2);   // still sorts by part count
}

namespace {
ClientRow namedClient(const QString& hash, const QString& name)
{
    ClientRow r;
    r.userHash = hash;
    r.userName = name;
    r.addr = QStringLiteral("192.0.2.1");
    r.port = 4662;
    return r;
}
} // namespace

void tst_ListSorting::aClientRefreshKeepsRowsInPlace()
{
    // a refresh that removes, reorders and adds rows: no reset, a held row follows its client
    ClientListModel model(ClientListMode::Uploading);
    model.setClients({namedClient(QStringLiteral("aa"), QStringLiteral("a")),
                      namedClient(QStringLiteral("bb"), QStringLiteral("b")),
                      namedClient(QStringLiteral("cc"), QStringLiteral("c"))});
    const QPersistentModelIndex held = model.index(1, 0);
    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);

    ClientRow b = namedClient(QStringLiteral("bb"), QStringLiteral("b2"));
    model.setClients({namedClient(QStringLiteral("dd"), QStringLiteral("d")),
                      namedClient(QStringLiteral("cc"), QStringLiteral("c")), b,
                      namedClient(QStringLiteral("ee"), QStringLiteral("e"))});

    QCOMPARE(resets.count(), 0);
    QCOMPARE(model.rowCount(), 4);
    QVERIFY(held.isValid());
    QCOMPARE(held.row(), 2);
    QCOMPARE(model.clientAt(2)->userName, QStringLiteral("b2"));
    QStringList order;
    for (int r = 0; r < model.rowCount(); ++r)
        order << model.clientAt(r)->userHash;
    QCOMPARE(order, (QStringList{u"dd"_s, u"cc"_s, u"bb"_s, u"ee"_s}));

    // a repeated key can't be matched: reset, still right
    model.setClients({namedClient(QStringLiteral("aa"), QStringLiteral("a")),
                      namedClient(QStringLiteral("aa"), QStringLiteral("a"))});
    QCOMPARE(resets.count(), 1);
    QCOMPARE(model.rowCount(), 2);
}

void tst_ListSorting::aDoubleClickSurvivesAClientRefresh()
{
    // the upload list refreshes every second; one landing between the two clicks
    // used to reset the model and drop the view's pressed index
    ClientListModel model(ClientListMode::Uploading);
    model.setClients({namedClient(QStringLiteral("aa"), QStringLiteral("a")),
                      namedClient(QStringLiteral("bb"), QStringLiteral("b"))});
    QSortFilterProxyModel proxy;
    proxy.setSourceModel(&model);
    QTreeView view;
    view.setModel(&proxy);
    view.resize(400, 200);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    QSignalSpy doubles(&view, &QAbstractItemView::doubleClicked);

    const QPoint at = view.visualRect(proxy.index(1, 0)).center();
    QWidget* vp = view.viewport();
    QMouseEvent press(QEvent::MouseButtonPress, at, vp->mapToGlobal(at), Qt::LeftButton,
                      Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, at, vp->mapToGlobal(at), Qt::LeftButton,
                        Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &release);

    model.setClients({namedClient(QStringLiteral("aa"), QStringLiteral("a")),
                      namedClient(QStringLiteral("bb"), QStringLiteral("b, later"))});

    QMouseEvent dbl(QEvent::MouseButtonDblClick, at, vp->mapToGlobal(at), Qt::LeftButton,
                    Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(vp, &dbl);
    QApplication::sendEvent(vp, &release);

    QCOMPARE(doubles.count(), 1);
    QCOMPARE(proxy.mapToSource(doubles.at(0).at(0).value<QModelIndex>()).row(), 1);
}

void tst_ListSorting::aSourceIndexSurvivesAnEarlierDownloadLeaving()
{
    // A source index used to carry its download's *row*. When a download above left,
    // a selected source under a lower one pointed past the end — or at another file.
    std::vector<DownloadRow> rows;
    for (const auto* hash : {"a", "b", "c"}) {
        DownloadRow row;
        row.hash = QString::fromLatin1(hash);
        row.fileName = row.hash;
        row.status = QStringLiteral("ready");
        row.sourceCount = 1;
        rows.push_back(row);
    }
    DownloadListModel model;
    model.setDownloads(rows);

    SourceRow peer;
    peer.userHash = QStringLiteral("peer");
    peer.userName = QStringLiteral("peer of c");
    model.setSources(QStringLiteral("c"), {peer});

    const QPersistentModelIndex source = model.index(0, 0, model.index(2, 0));
    QVERIFY(source.isValid());

    rows.erase(rows.begin() + 1);   // "b" goes; "c" moves up to row 1
    model.setDownloads(rows);

    QVERIFY(source.isValid());
    QCOMPARE(source.parent().row(), 1);
    QCOMPARE(source.parent().data().toString(), QStringLiteral("c"));
    const SourceRow* resolved = model.sourceAt(source);
    QVERIFY(resolved);
    QCOMPARE(resolved->userName, QStringLiteral("peer of c"));
}

void tst_ListSorting::completeSourcesShowPercentOrUnknown()
{
    // MFC SearchListCtrl.cpp:444-482 and 1452-1459. The port showed the raw count and
    // never the red that marks a file nobody has complete.
    thePrefs.setShowExtControls(false);
    std::vector<SearchResultRow> rows(4);
    rows[0].sourceCount = 8;
    rows[0].completeSourceCount = 2;
    rows[0].fileSize = 700'000'000;
    rows[1].sourceCount = 5;
    rows[1].fileSize = 700'000'000;
    rows[2].sourceCount = 5;
    rows[2].isKad = true;               // Kad knows no complete sources
    rows[2].fileSize = 700'000'000;
    rows[3].sourceCount = 1;
    rows[3].isKad = true;
    rows[3].fileSize = 1'000'000;       // one part: complete wherever it is

    SearchResultsModel model;
    model.setResults(std::move(rows));
    const auto text = [&model](int row) {
        return model.index(row, SearchResultsModel::ColComplete).data().toString();
    };
    const auto colour = [&model](int row, int column) {
        return model.index(row, column).data(Qt::ForegroundRole).value<QColor>();
    };

    QCOMPARE(text(0), QStringLiteral("25%"));
    QCOMPARE(text(1), QStringLiteral("0%"));
    QCOMPARE(text(2), QStringLiteral("?"));
    QCOMPARE(text(3), QStringLiteral("Yes"));

    const QColor red(255, 0, 0);
    QCOMPARE(colour(1, SearchResultsModel::ColComplete), red);
    QVERIFY(colour(2, SearchResultsModel::ColComplete) != red);   // unknown is not incomplete
    QVERIFY(colour(1, SearchResultsModel::ColFileName) != red);   // that cell only

    thePrefs.setShowExtControls(true);
    QCOMPARE(text(0), QStringLiteral("25% (2)"));
}

void tst_ListSorting::uploadPriorityLabelsMatchMfc()
{
    // MFC KnownFile.cpp:1703-1726: PR_VERYHIGH is "Release", and neither end of the
    // scale is ever shown as auto.
    QCOMPARE(uploadPriorityText(3, false), QStringLiteral("Release"));
    QCOMPARE(uploadPriorityText(3, true), QStringLiteral("Release"));
    QCOMPARE(uploadPriorityText(4, true), QStringLiteral("Very Low"));
    QCOMPARE(uploadPriorityText(0, true), QStringLiteral("Auto [Lo]"));
    QCOMPARE(uploadPriorityText(1, true), QStringLiteral("Auto [No]"));
    QCOMPARE(uploadPriorityText(2, false), QStringLiteral("High"));
}

void tst_ListSorting::downloadPriorityLabelsMatchMfc()
{
    // The column printed the wire token: "veryHigh", "normal", "Auto [normal]".
    // MFC DownloadListCtrl.cpp:2038-2056 localises the label and has no auto form
    // for either end of the scale. Level 3 is "Very High" here, not the upload
    // side's "Release"; MFC blanks it, but the port's own menus offer it.
    QCOMPARE(downloadPriorityText(QStringLiteral("veryHigh"), false), QStringLiteral("Very High"));
    QCOMPARE(downloadPriorityText(QStringLiteral("veryHigh"), true), QStringLiteral("Very High"));
    QCOMPARE(downloadPriorityText(QStringLiteral("veryLow"), true), QStringLiteral("Very Low"));
    QCOMPARE(downloadPriorityText(QStringLiteral("low"), true), QStringLiteral("Auto [Lo]"));
    QCOMPARE(downloadPriorityText(QStringLiteral("normal"), true), QStringLiteral("Auto [No]"));
    QCOMPARE(downloadPriorityText(QStringLiteral("high"), true), QStringLiteral("Auto [Hi]"));
    QCOMPARE(downloadPriorityText(QStringLiteral("high"), false), QStringLiteral("High"));
    // The daemon resolves auto per file, so "auto" should never arrive -- but if it
    // does it must not reach the cell verbatim.
    QCOMPARE(downloadPriorityText(QStringLiteral("auto"), false), QStringLiteral("Normal"));

    // ... and the model asks for it, rather than formatting its own.
    DownloadListModel model;
    std::vector<DownloadRow> rows;
    DownloadRow row;
    row.hash = QStringLiteral("a");
    row.fileName = QStringLiteral("a");
    row.status = QStringLiteral("paused");
    row.priority = QStringLiteral("veryHigh");
    row.fileSize = 1000;
    rows.push_back(row);
    model.setDownloads(std::move(rows));
    QCOMPARE(model.index(0, DownloadListModel::ColPriority).data().toString(),
             QStringLiteral("Very High"));
}

void tst_ListSorting::serverCountsHideZeroAndCompact()
{
    // MFC ServerListCtrl.cpp:117-190: unknown counts are blank, big ones CastItoIShort'd,
    // Max Users waits for Users, and there is a Files column.
    QCborMap busy = server(QStringLiteral("busy"), QStringLiteral("1.1.1.1"), 4661, 0);
    busy.insert(QStringLiteral("users"), 1'234'567);
    busy.insert(QStringLiteral("maxUsers"), 2'000'000);
    busy.insert(QStringLiteral("files"), 900);
    busy.insert(QStringLiteral("ping"), 35);
    QCborMap fresh = server(QStringLiteral("fresh"), QStringLiteral("1.1.1.2"), 4661, 0);
    fresh.insert(QStringLiteral("maxUsers"), 5000);
    QCborMap mid = server(QStringLiteral("mid"), QStringLiteral("1.1.1.3"), 4661, 0);
    mid.insert(QStringLiteral("users"), 5);
    mid.insert(QStringLiteral("files"), 120'000);   // "120.00 k" leads "900" as text

    ServerListModel model;
    model.refreshFromCborArray({busy, fresh, mid});
    const auto text = [&model](int row, int column) {
        return model.index(row, column).data().toString();
    };

    QCOMPARE(model.headerData(ServerListModel::ColFiles, Qt::Horizontal).toString(),
             QStringLiteral("Files"));
    QCOMPARE(text(0, ServerListModel::ColUsers), QStringLiteral("1.23 M"));
    QCOMPARE(text(0, ServerListModel::ColMaxUsers), QStringLiteral("2.00 M"));
    QCOMPARE(text(0, ServerListModel::ColFiles), QStringLiteral("900"));
    QCOMPARE(text(0, ServerListModel::ColPing), QStringLiteral("35"));
    QCOMPARE(text(1, ServerListModel::ColUsers), QString());
    QCOMPARE(text(1, ServerListModel::ColMaxUsers), QString());
    QCOMPARE(text(1, ServerListModel::ColFiles), QString());
    QCOMPARE(text(1, ServerListModel::ColPing), QString());

    SortValueProxy proxy;
    sortThrough(proxy, &model, ServerListModel::ColFiles, Qt::DescendingOrder);
    QCOMPARE(proxy.index(0, ServerListModel::ColName).data().toString(), QStringLiteral("mid"));
}

void tst_ListSorting::onQueueColumnsFollowMfc()
{
    // MFC QueueListCtrl.cpp:185-260. Score showed the remote queue rank, Last Seen repeated
    // Entered Queue, and File Priority read the requested download's priority.
    ClientListModel model(ClientListMode::OnQueue);
    std::vector<ClientRow> rows(3);
    rows[0].userName = QStringLiteral("high");
    rows[0].queueRating = 100;
    rows[0].queueScore = 9;
    rows[0].lastUpRequestDelay = 65'000;
    rows[0].waitStartTime = 3'700'000;
    rows[0].uploadFilePriority = 3;
    rows[1].userName = QStringLiteral("low");
    rows[1].queueScore = 10;                 // "10" sorts before "9" as text
    rows[1].hasLowID = true;
    rows[2].userName = QStringLiteral("next");
    rows[2].queueScore = 5;
    rows[2].hasLowID = true;
    rows[2].addNextConnect = true;
    rows[2].isBanned = true;
    model.setClients(std::move(rows));

    const auto text = [&](int row, int column) { return model.index(row, column).data().toString(); };
    QCOMPARE(text(0, 2), QStringLiteral("Release"));
    QCOMPARE(text(0, 3), QStringLiteral("100"));
    QCOMPARE(text(0, 4), QStringLiteral("9"));
    QCOMPARE(text(1, 4), QStringLiteral("10 (Low ID)"));
    QCOMPARE(text(2, 4), QStringLiteral("5 ****"));
    const auto tip = [](const ClientListModel& m, int row, int column) {
        return m.index(row, column).data(Qt::ToolTipRole).toString();
    };
    QVERIFY(tip(model, 2, 4).startsWith(QStringLiteral("****")));
    QVERIFY(tip(model, 1, 4).isEmpty());
    QCOMPARE(text(0, 5), QStringLiteral("0"));
    QCOMPARE(text(0, 6), QStringLiteral("1:05 mins"));
    QCOMPARE(text(0, 7), QStringLiteral("1:01 h"));
    QCOMPARE(text(0, 8), QStringLiteral("No"));
    QCOMPARE(text(2, 8), QStringLiteral("Yes"));
    QCOMPARE(text(0, 9), QString());

    SortValueProxy proxy;
    sortThrough(proxy, &model, 4, Qt::AscendingOrder);
    QCOMPARE(proxy.index(0, 0).data().toString(), QStringLiteral("next"));
    QCOMPARE(proxy.index(1, 0).data().toString(), QStringLiteral("high"));
    QCOMPARE(proxy.index(2, 0).data().toString(), QStringLiteral("low"));

    // The Uploading list shares the time format (UploadListCtrl.cpp:205-213)
    ClientListModel uploads(ClientListMode::Uploading);
    std::vector<ClientRow> slot(1);
    slot[0].waitStartTime = 125'000;
    slot[0].uploadStartDelay = 30'000;
    slot[0].hasLowID = true;
    uploads.setClients(std::move(slot));
    QCOMPARE(uploads.index(0, 4).data().toString(), QStringLiteral("2:05 mins (Low ID)"));
    QCOMPARE(uploads.index(0, 5).data().toString(), QStringLiteral("30 secs"));

    // "Stalled! Waiting for block request." explains itself, where it is shown
    const bool savedExt = thePrefs.showExtControls();
    const auto restoreExt = qScopeGuard([&] { thePrefs.setShowExtControls(savedExt); });
    std::vector<ClientRow> stalled(2);
    for (auto& row : stalled)
        row.uploadState = QStringLiteral("Transferring");
    stalled[0].uploadWait = QStringLiteral("Request");
    ClientListModel known(ClientListMode::KnownClients);
    known.setClients(std::vector<ClientRow>(stalled));
    uploads.setClients(std::move(stalled));
    thePrefs.setShowExtControls(true);
    QVERIFY(!tip(uploads, 0, 6).isEmpty());
    QCOMPARE(tip(known, 0, 1), tip(uploads, 0, 6));
    QVERIFY(tip(uploads, 1, 6).isEmpty());
    thePrefs.setShowExtControls(false);   // shown as "Transferring"
    QVERIFY(tip(uploads, 0, 6).isEmpty());
}

void tst_ListSorting::queueLabelNamesReachableClients()
{
    QCOMPARE(TransferPanel::queueLabelText(2, -1), QStringLiteral("Clients on queue:   2"));
    QCOMPARE(TransferPanel::queueLabelText(2, 0), QStringLiteral("Clients on queue:   2 (0 reachable)"));
    QCOMPARE(TransferPanel::queueLabelText(0, 0), QStringLiteral("Clients on queue:   0"));
}

void tst_ListSorting::uploadStatusBarFollowsMfc()
{
    // MFC CUpDownClient::DrawUpStatusBar: had parts black, the next part yellow, sent bytes
    // green, the rest light grey — and a paler set for a slot past the active count.
    UpStatusBar bar;
    bar.fileSize = 3 * static_cast<int64_t>(PARTSIZE);
    bar.parts = QByteArray("\x01\x00\x00", 3);
    bar.nextParts = {1};
    const auto part = static_cast<int64_t>(PARTSIZE);
    bar.sentRanges = {{2 * part, 2 * part + part / 2 - 1}};

    thePrefs.setDepth3D(0);   // flat palette and no shading
    const auto render = [](const UpStatusBar& b) {
        QImage image(300, 10, QImage::Format_RGB32);
        image.fill(Qt::white);
        QPainter painter(&image);
        paintUpStatusBar(painter, image.rect(), b);
        return image;
    };

    QImage image = render(bar);
    QCOMPARE(image.pixelColor(50, 5), QColor(0, 0, 0));
    QCOMPARE(image.pixelColor(150, 5), QColor(255, 208, 0));
    QCOMPARE(image.pixelColor(220, 5), QColor(0, 150, 0));
    QCOMPARE(image.pixelColor(290, 5), QColor(224, 224, 224));

    bar.greyed = true;
    image = render(bar);
    QCOMPARE(image.pixelColor(50, 5), QColor(191, 191, 191));
    QCOMPARE(image.pixelColor(290, 5), QColor(248, 248, 248));

    // Nothing to draw without a size
    image = render(UpStatusBar{});
    QCOMPARE(image.pixelColor(50, 5), QColor(Qt::white));

    // Round: had parts turn MFC's 3D grey
    thePrefs.setDepth3D(5);
    bar.greyed = false;
    image = render(bar);
    QCOMPARE(image.pixelColor(50, 5), QColor(104, 104, 104));
}

void tst_ListSorting::simpleUploadBarShowsPeerShare()
{
    const auto part = static_cast<int64_t>(PARTSIZE);
    UpStatusBar bar;
    QCOMPARE(upStatusPercent(bar), 0.0);
    bar.fileSize = 2 * part + part / 2;   // short last part
    bar.parts = QByteArray("\x00\x00\x01", 3);
    QCOMPARE(upStatusPercent(bar), 20.0);
    // half of part 0; the range in part 2 is had already
    bar.sentRanges = {{0, part / 2 - 1}, {2 * part, 2 * part + 99}};
    QCOMPARE(upStatusPercent(bar), 40.0);

    thePrefs.setDepth3D(0);
    const auto render = [&bar] {
        QImage image(300, 16, QImage::Format_RGB32);
        image.fill(Qt::white);
        QPainter painter(&image);
        paintSimpleUpStatusBar(painter, image.rect(), QFont(), bar);
        return image;
    };
    // left to right, whichever parts they are
    QImage image = render();
    QCOMPARE(image.pixelColor(5, 5), QColor(0, 150, 0));
    QCOMPARE(image.pixelColor(115, 1), QColor(0, 150, 0));
    QCOMPARE(image.pixelColor(125, 1), QColor(224, 224, 224));
    QCOMPARE(image.pixelColor(290, 5), QColor(224, 224, 224));

    thePrefs.setDepth3D(5);
}

void tst_ListSorting::simpleBarFollowsSkin()
{
    thePrefs.setDepth3D(0);
    const auto undo = qScopeGuard([] {
        SkinColors::instance().setColors({}, {});
        thePrefs.setDepth3D(5);
    });
    QCOMPARE(simpleBarFill(false), QColor(0, 150, 0));
    SkinColors::instance().setColors({{QStringLiteral("simplebar"), QColor(200, 0, 0)},
                                      {QStringLiteral("simplebarbk"), QColor(20, 20, 20)}}, {});
    QCOMPARE(simpleBarFill(false), QColor(200, 0, 0));
    QVERIFY(simpleBarFill(true) != simpleBarFill(false));
    QCOMPARE(simpleBarFill(true).hsvHue(), 0);   // paused: still the skin's red

    QImage image(100, 10, QImage::Format_RGB32);
    {
        QPainter painter(&image);
        paintSimpleBar(painter, image.rect(), 50.0, false);
    }
    QCOMPARE(image.pixelColor(10, 5), QColor(200, 0, 0));
    QCOMPARE(image.pixelColor(90, 5), QColor(20, 20, 20));

    SkinColors::instance().setColors({{QStringLiteral("simplebarpaused"), QColor(1, 2, 3)}}, {});
    QCOMPARE(simpleBarFill(true), QColor(1, 2, 3));
    QCOMPARE(simpleBarFill(false), QColor(0, 150, 0));
}

void tst_ListSorting::kadContactImageFollowsMfc()
{
    // MFC KadContactListCtrl.cpp:117-124: an active contact that isn't IP-verified, or a
    // bootstrap one, shows SrcUnknown (5).
    KadContactRow c;
    c.type = 1;
    QCOMPARE(KadContactsModel::contactImage(c), 5);
    c.ipVerified = true;
    QCOMPARE(KadContactsModel::contactImage(c), 1);
    c.bootstrap = true;
    QCOMPARE(KadContactsModel::contactImage(c), 5);

    KadContactRow old;
    old.type = 3;
    QCOMPARE(KadContactsModel::contactImage(old), 3);
    old.type = 7;
    QCOMPARE(KadContactsModel::contactImage(old), 4);
}

// MFC KadContactListCtrl.cpp:53-55, :95-125, :203-237
void tst_ListSorting::kadContactColumnsFollowMfc()
{
    KadContactsModel model;
    QCOMPARE(model.headerData(KadContactsModel::ColClientId, Qt::Horizontal).toString(),
             QStringLiteral("ID"));
    QCOMPARE(model.headerData(KadContactsModel::ColStatus, Qt::Horizontal).toString(),
             QStringLiteral("Type"));

    KadContactRow older, newer;
    older.clientId = QStringLiteral("AA");
    older.type = 2;
    older.version = 8;
    newer.clientId = QStringLiteral("BB");
    newer.type = 2;
    newer.version = 9;
    model.setContacts({older, newer});

    // deliberate: the icon stays on Type (MFC: ID), where the flag delegate widens it
    QVERIFY(model.index(0, KadContactsModel::ColStatus).data(Qt::DecorationRole).isValid());
    QVERIFY(!model.index(0, KadContactsModel::ColClientId).data(Qt::DecorationRole).isValid());
    QCOMPARE(model.index(0, KadContactsModel::ColStatus).data().toString(), QStringLiteral("2(8)"));
    // same type: the version breaks the tie
    QVERIFY(model.index(0, KadContactsModel::ColStatus).data(Qt::UserRole).toInt()
            < model.index(1, KadContactsModel::ColStatus).data(Qt::UserRole).toInt());
}

// MFC KadSearchListCtrl.cpp:124-151, CSearch::GetTypeName
void tst_ListSorting::kadSearchRowsFollowMfc()
{
    KadSearchesModel model;
    QCOMPARE(model.headerData(KadSearchesModel::ColNumber, Qt::Horizontal).toString(),
             QStringLiteral("Number"));

    QCOMPARE(KadSearchesModel::typeText(0), QStringLiteral("Node Lookup"));
    QCOMPARE(KadSearchesModel::typeText(11), QStringLiteral("Node Lookup"));
    QCOMPARE(KadSearchesModel::typeText(2), QStringLiteral("Search Sources"));
    QCOMPARE(KadSearchesModel::typeText(3), QStringLiteral("Search Keywords"));
    QCOMPARE(KadSearchesModel::typeText(6), QStringLiteral("Store Keyword"));
    QCOMPARE(KadSearchesModel::typeText(9), QStringLiteral("Unknown"));
    QCOMPARE(KadSearchesModel::typeIconName(5), QStringLiteral("KadStoreFile.ico"));
    QVERIFY(KadSearchesModel::typeIconName(8).isEmpty());   // Find Buddy has none

    KadSearchRow keyword, buddy;
    keyword.searchId = 1;
    keyword.typeId = 3;
    buddy.searchId = 2;
    buddy.typeId = 8;
    buddy.stopping = true;
    model.setSearches({keyword, buddy});

    const auto cell = [&](int row, int col) { return model.index(row, col); };
    QVERIFY(cell(0, KadSearchesModel::ColNumber).data(Qt::DecorationRole).isValid());
    QVERIFY(!cell(1, KadSearchesModel::ColNumber).data(Qt::DecorationRole).isValid());
    QCOMPARE(cell(0, KadSearchesModel::ColStatus).data().toString(), QStringLiteral("Active"));
    QCOMPARE(cell(1, KadSearchesModel::ColStatus).data().toString(), QStringLiteral("Stopping"));
    // Type sorts by the id, not by its name ("Find Buddy" < "Search Keywords" as text)
    QVERIFY(cell(0, KadSearchesModel::ColType).data(Qt::UserRole).toInt()
            < cell(1, KadSearchesModel::ColType).data(Qt::UserRole).toInt());
}

// ---------------------------------------------------------------------------
// controls/BarShader.h, DownloadProgressDelegate.h — MFC CBarShader / DrawStatusBar
// ---------------------------------------------------------------------------

namespace {

QImage renderBar(int width, int height, const std::function<void(QPainter&, const QRect&)>& paint)
{
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(Qt::white);
    QPainter painter(&image);
    paint(painter, image.rect());
    return image;
}

} // namespace

void tst_ListSorting::barShaderShadesRoundBars()
{
    // MFC BuildModifiers: depth 5 starts at sin(0) (black edge), the middle is always 1
    const std::vector<float> mods = BarShader::shadeModifiers(16, 5);
    QCOMPARE(mods.size(), size_t(8));
    QCOMPARE(mods.front(), 0.0f);
    QCOMPARE(mods.back(), 1.0f);
    QVERIFY(BarShader::shadeModifiers(16, 1).front() > 0.8f);

    BarShader shader(100);
    shader.fill(QColor(0, 224, 0));
    QImage round = renderBar(100, 16, [&](QPainter& p, const QRect& r) { shader.draw(p, r, false, 5); });
    QCOMPARE(round.pixelColor(50, 0), QColor(0, 0, 0));
    QCOMPARE(round.pixelColor(50, 15), QColor(0, 0, 0));
    QCOMPARE(round.pixelColor(50, 7), QColor(0, 224, 0));
    QCOMPARE(round.pixelColor(50, 8), QColor(0, 224, 0));

    QImage flat = renderBar(100, 16, [&](QPainter& p, const QRect& r) { shader.draw(p, r, true, 5); });
    QCOMPARE(flat.pixelColor(50, 0), QColor(0, 224, 0));

    // Black is never shaded, and the preview-style level 0 is flat
    shader.fill(QColor(0, 0, 0));
    round = renderBar(100, 16, [&](QPainter& p, const QRect& r) { shader.draw(p, r, false, 5); });
    QCOMPARE(round.pixelColor(50, 7), QColor(0, 0, 0));
}

void tst_ListSorting::barShaderBlendsSubPixelSpans()
{
    // 100 bytes per pixel: half white, half black averages to mid grey
    BarShader shader(1000);
    shader.fill(Qt::black);
    shader.fillRange(0, 50, Qt::white);
    shader.fillRange(500, 1000, QColor(255, 0, 0));
    const QImage image = renderBar(10, 4, [&](QPainter& p, const QRect& r) { shader.draw(p, r, true, 0); });
    QCOMPARE(image.pixelColor(0, 1), QColor(128, 128, 128));
    QCOMPARE(image.pixelColor(3, 1), QColor(0, 0, 0));
    QCOMPARE(image.pixelColor(7, 1), QColor(255, 0, 0));

    // A later range overwrites, and the colour after it resumes
    shader.fillRange(600, 700, QColor(0, 0, 255));
    const QImage over = renderBar(10, 4, [&](QPainter& p, const QRect& r) { shader.draw(p, r, true, 0); });
    QCOMPARE(over.pixelColor(6, 1), QColor(0, 0, 255));
    QCOMPARE(over.pixelColor(7, 1), QColor(255, 0, 0));
}

namespace {

std::vector<float> refModifiers(int height, int level)
{
    // MFC: depth 2 is the deepest; m_Modifiers[count-1] is always 1
    const int count = std::max(1, (height + 1) / 2);
    if (count < 2)
        return std::vector<float>(static_cast<size_t>(count), 1.0f);

    const int depth = 7 - std::clamp(level, 1, 5);
    const double piOverDepth = std::numbers::pi / depth;
    const double base = piOverDepth * (depth / 2.0 - 1);
    const double increment = piOverDepth / (count - 1);

    std::vector<float> mods(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
        mods[static_cast<size_t>(i)] = static_cast<float>(std::sin(base + i * increment));
    return mods;
}

void refFillBarRect(QPainter& painter, const QRect& rect, const QColor& color,
                            bool flat, int level)
{
    if (rect.isEmpty())
        return;
    if (flat || color.rgb() == qRgb(0, 0, 0)) {
        painter.fillRect(rect, color);
        return;
    }

    // Rows darken symmetrically towards the top and bottom edge
    const std::vector<float> mods = refModifiers(rect.height(), level);
    const int top = rect.top();
    const int bottom = rect.top() + rect.height();
    for (size_t i = 0; i < mods.size(); ++i) {
        const float m = mods[i];
        const QColor shaded(int(float(color.red()) * m + .5f), int(float(color.green()) * m + .5f),
                            int(float(color.blue()) * m + .5f));
        const int row = static_cast<int>(i);
        painter.fillRect(rect.left(), top + row, rect.width(), 1, shaded);
        if (bottom - row - 1 != top + row)
            painter.fillRect(rect.left(), bottom - row - 1, rect.width(), 1, shaded);
    }
}

/// BarShader as it was (a map of spans, a fillRect per run and row): what the one-image
/// draw must reproduce to the pixel.
struct RefBarShader {
    uint64_t m_fileSize;
    std::map<uint64_t, QColor> m_spans;
    explicit RefBarShader(uint64_t size) : m_fileSize(size) { fill(Qt::black); }
    void fill(const QColor& color)
    {
        m_spans.clear();
        m_spans[0] = color;
        m_spans[m_fileSize] = Qt::black;
    }
    void fillRange(uint64_t start, uint64_t end, const QColor& color)
    {
        end = std::min(end, m_fileSize);
        if (start >= end)
            return;

        // colour of the byte at 'end' carries on after the new span
        const QColor endColor = std::prev(m_spans.upper_bound(end))->second;
        m_spans.erase(m_spans.lower_bound(start), m_spans.upper_bound(end));
        m_spans[start] = color;
        m_spans[end] = endColor;
    }
    void draw(QPainter& painter, const QRect& rect, bool flat, int level) const
    {
        const int width = rect.width();
        if (width <= 0 || rect.height() <= 0)
            return;

        struct Span { double start; double end; QColor color; };
        std::vector<Span> spans;
        spans.reserve(m_spans.size());
        for (auto it = m_spans.begin(); std::next(it) != m_spans.end(); ++it)
            spans.push_back({double(it->first), double(std::next(it)->first), it->second});
        if (spans.empty())
            return;

        // Per pixel column: the covering colour, or the weighted average of every span
        // inside it (MFC Draw()'s sub-pixel branch). Equal neighbours merge into one rect.
        const double bytesPerPixel = double(m_fileSize) / width;
        size_t first = 0;
        int runStart = 0;
        QRgb runColor = 0;
        const auto flush = [&](int endColumn) {
            if (endColumn > runStart)
                refFillBarRect(painter, QRect(rect.left() + runStart, rect.top(), endColumn - runStart,
                                           rect.height()),
                            QColor(runColor), flat, level);
        };

        for (int px = 0; px < width; ++px) {
            const double b0 = px * bytesPerPixel;
            const double b1 = (px + 1) * bytesPerPixel;
            while (first + 1 < spans.size() && spans[first].end <= b0)
                ++first;

            QRgb rgb;
            if (spans[first].end >= b1 || first + 1 == spans.size()) {
                rgb = spans[first].color.rgb();
            } else {
                double r = 0, g = 0, b = 0;
                for (size_t k = first; k < spans.size() && spans[k].start < b1; ++k) {
                    const double w = (std::min(spans[k].end, b1) - std::max(spans[k].start, b0))
                                     / bytesPerPixel;
                    r += spans[k].color.red() * w;
                    g += spans[k].color.green() * w;
                    b += spans[k].color.blue() * w;
                }
                rgb = qRgb(std::clamp(int(r + .5), 0, 255), std::clamp(int(g + .5), 0, 255),
                           std::clamp(int(b + .5), 0, 255));
            }

            if (px == 0) {
                runColor = rgb;
            } else if (rgb != runColor) {
                flush(px);
                runStart = px;
                runColor = rgb;
            }
        }
        flush(width);
    }
};

} // namespace

void tst_ListSorting::barShaderMatchesTheRectByRectDraw()
{
    const QColor colors[] = {QColor(0, 0, 0), QColor(0, 224, 0), QColor(0, 210, 255), QColor(255, 0, 0),
                             QColor(160, 160, 160), QColor(255, 208, 0), QColor(0, 92, 255)};
    QRandomGenerator rng(4711);
    for (int round = 0; round < 300; ++round) {
        const uint64_t size = 1 + rng.bounded(quint32(round % 3 == 0 ? 300u : 50'000'000u));
        BarShader now(size);
        RefBarShader before(size);
        const QColor base = colors[rng.bounded(7)];
        now.fill(base);
        before.fill(base);
        const int ranges = round % 5 == 0 ? 2000 : rng.bounded(20);
        for (int i = 0; i < ranges; ++i) {
            const uint64_t from = rng.bounded(quint32(size));
            const uint64_t to = from + rng.bounded(quint32(size / 4 + 2));
            const QColor& c = colors[rng.bounded(7)];
            now.fillRange(from, to, c);
            before.fillRange(from, to, c);
        }
        const int width = 1 + rng.bounded(300);
        const int height = 1 + rng.bounded(24);
        const bool flat = rng.bounded(2) == 0;
        const int level = 1 + rng.bounded(5);
        for (const qreal dpr : {1.0, 2.0}) {
            const auto render = [&](const auto& shader) {
                QImage image(QSize(width + 6, height + 6) * dpr, QImage::Format_RGB32);
                image.setDevicePixelRatio(dpr);
                image.fill(Qt::white);
                QPainter painter(&image);
                shader.draw(painter, QRect(3, 2, width, height), flat, level);
                return image;
            };
            QVERIFY2(render(now) == render(before),
                     qPrintable(QStringLiteral("round %1 %2x%3 flat %4 level %5 dpr %6")
                                    .arg(round).arg(width).arg(height).arg(flat).arg(level).arg(dpr)));
        }
    }
}

void tst_ListSorting::changedRowsMakesRunsOrOneSpan()
{
    QList<std::pair<int, int>> got;
    const auto take = [&got](int first, int last) { got.append({first, last}); };
    ChangedRows rows;
    rows.flush(take);
    QVERIFY(got.isEmpty());
    for (const int r : {7, 3, 4, 5, 9})
        rows.add(r);
    rows.flush(take);
    QCOMPARE(got, (QList<std::pair<int, int>>{{3, 5}, {7, 7}, {9, 9}}));
    got.clear();
    for (int r = 0; r < 100; r += 2)
        rows.add(r);
    rows.flush(take);
    QCOMPARE(got, (QList<std::pair<int, int>>{{0, 98}}));
    got.clear();
    for (int r = 0; r < 10000; r += 100)   // far apart: one each
        rows.add(r);
    rows.flush(take);
    QCOMPARE(got.size(), 100);
}

void tst_ListSorting::moveSelectedRowsKeepsBothSorted()
{
    QTreeWidget from;
    QTreeWidget to;
    for (QTreeWidget* w : {&from, &to}) {
        w->setSelectionMode(QAbstractItemView::ExtendedSelection);
        w->setSortingEnabled(true);
        w->sortByColumn(0, Qt::AscendingOrder);
    }
    for (const char* name : {"d", "a", "c", "b", "e"})
        from.addTopLevelItem(new QTreeWidgetItem({QString::fromLatin1(name)}));
    to.addTopLevelItem(new QTreeWidgetItem({QStringLiteral("bb")}));
    for (const int i : {1, 3, 4})   // b, d, e
        from.topLevelItem(i)->setSelected(true);
    from.topLevelItem(4)->setHidden(true);
    QSignalSpy fromSorted(from.model(), &QAbstractItemModel::layoutChanged);
    moveSelectedRows(&from, &to);
    QCOMPARE(fromSorted.count(), 0);   // rows taken out leave the rest in order
    const auto names = [](const QTreeWidget& w) {
        QStringList list;
        for (int i = 0; i < w.topLevelItemCount(); ++i)
            list << w.topLevelItem(i)->text(0);
        return list.join(u' ');
    };
    QCOMPARE(names(from), QStringLiteral("a c e"));
    QCOMPARE(names(to), QStringLiteral("b bb d"));
    QVERIFY(from.isSortingEnabled() && to.isSortingEnabled());
}

void tst_ListSorting::sortHoldEndsWithItsViewOrItself()
{
    QTreeWidget first;
    QTreeWidget second;
    for (QTreeWidget* w : {&first, &second}) {
        w->setSortingEnabled(true);
        w->sortByColumn(0, Qt::AscendingOrder);
    }
    {
        SortHold hold(&first);
        hold.hold();
        QVERIFY(!first.isSortingEnabled());
        // the list made again (IRC reconnect): the new one is held by its own rows
        hold.setView(&second);
        QVERIFY(first.isSortingEnabled());
        QVERIFY(!hold.held());
        hold.hold();
        QVERIFY(!second.isSortingEnabled());
        second.addTopLevelItem(new QTreeWidgetItem({QStringLiteral("b")}));
        second.addTopLevelItem(new QTreeWidgetItem({QStringLiteral("a")}));
    }
    QVERIFY(second.isSortingEnabled());
    QCOMPARE(second.topLevelItem(0)->text(0), QStringLiteral("a"));
}

void tst_ListSorting::searchRefetchTellsOnlyChangedRows()
{
    const auto rows = [](int changed) {
        std::vector<SearchResultRow> list(6);
        for (size_t i = 0; i < list.size(); ++i) {
            list[i].hash = QString::number(i);
            list[i].fileName = QStringLiteral("file %1").arg(i);
            list[i].children.resize(1);
            list[i].children[0].fileName = QStringLiteral("other name");
        }
        if (changed >= 0)
            list[size_t(changed)].sourceCount = 7;
        return list;
    };
    SearchResultsModel model;
    model.setResults(rows(-1));
    QList<std::pair<int, int>> told;
    connect(&model, &QAbstractItemModel::dataChanged, &model, [&told](const QModelIndex& a, const QModelIndex& b) {
        if (!a.parent().isValid())
            told.append({a.row(), b.row()});
    });
    model.setResults(rows(-1));
    QCOMPARE(told.size(), 0);
    model.setResults(rows(3));
    QCOMPARE(told, (QList<std::pair<int, int>>{{3, 3}}));
    told.clear();
    QVERIFY(model.mergeResults(rows(4)));   // neighbours: one signal
    QCOMPARE(told, (QList<std::pair<int, int>>{{0, 5}}));
}

void tst_ListSorting::downloadBarDrawsDataWhereItSits()
{
    // Part 0 complete; part 1 has its first half downloaded, its second half a gap
    // one source offers. 200 px, so each part is 100 px.
    const auto part = static_cast<qint64>(PARTSIZE);
    DownloadBarData bar;
    bar.fileSize = 2 * part;
    bar.partMap = QByteArray("\x00\x02", 2);
    bar.partFreq = {0, 1};
    bar.gaps = {part + part / 2, 2 * part - 1};

    thePrefs.setDepth3D(0);
    const auto render = [&](bool detail) {
        return renderBar(200, 16, [&](QPainter& p, const QRect& r) {
            paintDownloadBar(p, r, bar, 75.0, false, detail);
        });
    };

    // MFC: downloaded bytes are "have" black wherever they are
    QImage image = render(false);
    QCOMPARE(image.pixelColor(50, 8), QColor(0, 0, 0));
    QCOMPARE(image.pixelColor(125, 8), QColor(0, 0, 0));
    QCOMPARE(image.pixelColor(175, 8), QColor(0, 210, 255));
    QCOMPARE(image.pixelColor(10, 1), QColor(0, 150, 0));      // strip, flat green
    QCOMPARE(image.pixelColor(190, 1), QColor(224, 224, 224)); // flat track
    QCOMPARE(image.pixelColor(100, 1), QColor(0, 150, 0));     // no dots

    // MorphXT: the started part shows its data in grey, requested in green, plus a dot
    image = render(true);
    QCOMPARE(image.pixelColor(50, 8), QColor(0, 0, 0));
    QCOMPARE(image.pixelColor(125, 8), QColor(160, 160, 160));
    QCOMPARE(image.pixelColor(175, 8), QColor(0, 210, 255));
    QCOMPARE(image.pixelColor(100, 1), QColor(128, 128, 128));
    bar.partMap = QByteArray("\x00\xff", 2);
    image = render(true);
    QCOMPARE(image.pixelColor(125, 8), QColor(0, 150, 0)); // requested = progress green, flat

    // Round: no grey track under the strip, the shaded bar shows through
    thePrefs.setDepth3D(5);
    image = render(false);
    QVERIFY(image.pixelColor(190, 1) != QColor(224, 224, 224));
    QCOMPARE(image.pixelColor(10, 1), QColor(0, 224, 0));
    thePrefs.setDepth3D(0);
}

void tst_ListSorting::completingFileShowsItsProgress()
{
    DownloadRow row;
    row.hash = QStringLiteral("00112233445566778899aabbccddeeff");
    row.status = QStringLiteral("completing");
    row.percentCompleted = 100.0;
    row.completionPermille = 455;
    DownloadListModel model;
    model.setDownloads({row});
    const QModelIndex cell = model.index(0, DownloadListModel::ColProgress);
    QCOMPARE(cell.data(Qt::DisplayRole).toString(), QStringLiteral("45.5%"));
    QCOMPARE(cell.data(DownloadListModel::CompletionPercentRole).toDouble(), 45.5);
    QCOMPARE(cell.data(Qt::UserRole).toDouble(), 100.0);   // sorting keeps the download's own

    row.completionPermille = -1;
    model.setDownloads({row});
    QCOMPARE(cell.data(Qt::DisplayRole).toString(), QStringLiteral("100.0%"));
    QVERIFY(!cell.data(DownloadListModel::CompletionPercentRole).isValid());

    DownloadBarData bar;
    bar.fileSize = 1000;
    const auto render = [&] {
        return renderBar(200, 16, [&](QPainter& p, const QRect& r) {
            paintDownloadBar(p, r, bar, 100.0, false, false);
            paintProgressStrip(p, r, 50.0, /*track*/ true);
        });
    };
    thePrefs.setDepth3D(0);
    QImage image = render();
    QCOMPARE(image.pixelColor(50, 1), QColor(0, 150, 0));
    QCOMPARE(image.pixelColor(150, 1), QColor(224, 224, 224));
    QCOMPARE(image.pixelColor(150, 8), QColor(0, 150, 0));   // the bar below stays green

    // Round: the unfinished strip must not vanish into the green
    thePrefs.setDepth3D(5);
    image = render();
    QCOMPARE(image.pixelColor(50, 1), QColor(0, 224, 0));
    QVERIFY(image.pixelColor(150, 1).red() > 100);
    thePrefs.setDepth3D(0);
}

void tst_ListSorting::barRangesAreCappedKeepingTheEnds()
{
    std::vector<std::pair<uint64, uint64>> ranges;
    for (uint64 i = 0; i < 1500; ++i)
        ranges.emplace_back(i * 10, i * 10 + 4);
    // one wide distance must survive the merge
    ranges.back() = {1'000'000, 1'000'004};

    const QCborArray packed = Ipc::packBarRanges(ranges);
    QCOMPARE(packed.size(), 2 * Ipc::kMaxBarRanges);
    QCOMPARE(packed.first().toInteger(), 0);
    QCOMPARE(packed.last().toInteger(), 1'000'004);
    QCOMPARE(packed.at(packed.size() - 2).toInteger(), 1'000'000);
    for (qsizetype i = 1; i < packed.size(); ++i)
        QVERIFY(packed.at(i - 1).toInteger() <= packed.at(i).toInteger());

    QCOMPARE(Ipc::packBarRanges({{5, 9}}).size(), 2);
}

// MFC Compare cases 5 and 6 (DownloadListCtrl.cpp:1788-1793). Progress returned 0 for
// every source and Sources compared the software text.
void tst_ListSorting::sourcesSortByPartsAndBySoftware()
{
    DownloadRow file;
    file.hash = QStringLiteral("file");
    file.status = QStringLiteral("ready");
    file.sourceCount = 3;

    const auto source = [](const char* hash, int softwareId, qint64 version, int parts) {
        SourceRow s;
        s.userHash = QString::fromLatin1(hash);
        s.softwareId = softwareId;
        s.clientVersion = version;
        s.availPartCount = parts;
        s.software = QStringLiteral("zzz");   // must not be what sorts
        return s;
    };
    DownloadListModel model;
    model.setDownloads({file});
    // eMule (0) old, eMule new, aMule (3)
    model.setSources(QStringLiteral("file"),
                     {source("old", 0, 5000, 9), source("new", 0, 7000, 2), source("amule", 3, 9000, 5)});
    const QModelIndex parent = model.index(0, 0);
    const auto key = [&](int row, int column) {
        return model.index(row, column, parent).data(Qt::UserRole).toLongLong();
    };

    QCOMPARE(key(0, DownloadListModel::ColProgress), 9);
    QCOMPARE(key(1, DownloadListModel::ColProgress), 2);

    // eMule first whatever the version; inside one software the older version first
    QVERIFY(key(0, DownloadListModel::ColSources) < key(1, DownloadListModel::ColSources));
    QVERIFY(key(2, DownloadListModel::ColSources) < key(0, DownloadListModel::ColSources));
}

// MFC DownloadListCtrl.cpp:563-630: a state icon, then the software icon. The five
// state icons were in the resources and never drawn.
void tst_ListSorting::sourceRowsShowStateAndSoftwareIcons()
{
    using K = SourceStateIcon;
    QCOMPARE(sourceStateIconKind(QStringLiteral("Downloading"), false, false), K::Downloading);
    QCOMPARE(sourceStateIconKind(QStringLiteral("ReqHashSet"), false, false), K::Downloading);
    QCOMPARE(sourceStateIconKind(QStringLiteral("OnQueue"), false, false), K::OnQueue);
    QCOMPARE(sourceStateIconKind(QStringLiteral("OnQueue"), true, false), K::NoNeededOrFull);
    QCOMPARE(sourceStateIconKind(QStringLiteral("Connecting"), false, false), K::Connecting);
    QCOMPARE(sourceStateIconKind(QStringLiteral("WaitCallbackKad"), false, false), K::Connecting);
    QCOMPARE(sourceStateIconKind(QStringLiteral("TooManyConns"), false, false), K::Connecting);
    QCOMPARE(sourceStateIconKind(QStringLiteral("NoNeededParts"), false, false), K::NoNeededOrFull);
    QCOMPARE(sourceStateIconKind(QStringLiteral("Error"), false, false), K::NoNeededOrFull);
    QCOMPARE(sourceStateIconKind(QStringLiteral("LowToLowIp"), false, false), K::Unknown);
    QCOMPARE(sourceStateIconKind(QStringLiteral("Downloading"), false, true), K::NoNeededOrFull);   // A4AF

    for (int kind = 0; kind < 5; ++kind)
        QVERIFY(!sourceStateIcon(static_cast<K>(kind)).isNull());

    DownloadRow file;
    file.hash = QStringLiteral("file");
    file.status = QStringLiteral("ready");
    file.sourceCount = 1;
    SourceRow s;
    s.userHash = QStringLiteral("s");
    s.downloadState = QStringLiteral("OnQueue");
    s.softwareId = 0;
    DownloadListModel model;
    model.setDownloads({file});
    model.setSources(QStringLiteral("file"), {s});
    const QIcon icon = model.index(0, 0, model.index(0, 0)).data(Qt::DecorationRole).value<QIcon>();
    QVERIFY(!icon.isNull());
    const QSize size = icon.availableSizes().value(0);
    QVERIFY2(size.width() >= 2 * size.height(), "one icon wide: the state icon is missing");
}

// MFC CDownloadListCtrl::OnLvnGetInfoTip (DownloadListCtrl.cpp:2318-2372).
void tst_ListSorting::sourceTooltipFollowsMfc()
{
    SourceRow s;
    s.userName = QStringLiteral("alice");
    s.serverAddr = QStringLiteral("203.0.113.9");
    s.serverPort = 4661;
    s.downloadState = QStringLiteral("OnQueue");
    s.nextReaskSecs = 185;
    s.askedCountDown = 3;
    s.availPartCount = 12;
    s.clientFileName = QStringLiteral("their name.avi");
    s.fileComment = QStringLiteral("good copy");
    s.a4afFiles = {QStringLiteral("a.iso"), QStringLiteral("b.iso")};

    const QString plain = sourceTooltipText(s, /*extended*/ false);
    QVERIFY2(plain.startsWith(QStringLiteral("User Name: alice\nServer:203.0.113.9:4661\n\n")), qPrintable(plain));
    QVERIFY2(plain.contains(QStringLiteral("Next re-ask:3:05 mins\n")), qPrintable(plain));
    QVERIFY(plain.contains(QStringLiteral("Asked: 3 times; Available parts: 12")));
    QVERIFY(plain.contains(QStringLiteral("Client's file name: their name.avi")));
    QVERIFY(plain.contains(QStringLiteral("File comment: good copy")));
    QVERIFY(!plain.contains(QStringLiteral("A4AF files")));

    const QString extended = sourceTooltipText(s, /*extended*/ true);
    QVERIFY2(extended.contains(QStringLiteral("A4AF files:a.iso\n:b.iso")), qPrintable(extended));

    // No "next re-ask" for a source that is sending.
    s.downloadState = QStringLiteral("Downloading");
    QVERIFY(!sourceTooltipText(s, false).contains(QStringLiteral("Next re-ask")));

    // An A4AF row names the file the source is asking instead.
    s.a4af = true;
    s.otherFileName = QStringLiteral("other.mkv");
    const QString a4af = sourceTooltipText(s, false);
    QVERIFY2(a4af.contains(QStringLiteral("Asked for another file: other.mkv")), qPrintable(a4af));
    QVERIFY(!a4af.contains(QStringLiteral("Client's file name")));

    SourceRow url;
    url.isUrl = true;
    url.userName = QStringLiteral("http://example.org/f");
    url.availPartCount = 4;
    QCOMPARE(sourceTooltipText(url, true), QStringLiteral("URL: http://example.org/f\nAvailable parts: 4"));
}

// all its peers serve another file first: still needs an arrow to list them
void tst_ListSorting::a4afOnlyDownloadCanExpand()
{
    DownloadRow file;
    file.hash = QStringLiteral("file");
    file.status = QStringLiteral("empty");
    file.a4afSrcCount = 2;

    DownloadListModel model;
    model.setDownloads({file});

    thePrefs.setShowExtControls(true);
    QVERIFY(model.hasChildren(model.index(0, 0)));
    // A4AF rows are advanced-mode only: nothing to list
    thePrefs.setShowExtControls(false);
    QVERIFY(!model.hasChildren(model.index(0, 0)));
    thePrefs.setShowExtControls(true);
}

// joint eD2K download, 0 eD2K sources: its ed3k peers need the arrow
void tst_ListSorting::jointOnlyDownloadCanExpand()
{
    DownloadRow file;
    file.hash = QStringLiteral("file");
    file.status = QStringLiteral("empty");
    file.jointSrcCount = 1;

    DownloadRow waiting = file;
    waiting.hash = QStringLiteral("waiting");
    waiting.jointSrcCount = 0;
    waiting.jointA4afCount = 1;

    DownloadListModel model;
    model.setDownloads({file, waiting});

    thePrefs.setShowExtControls(false);
    QVERIFY(model.hasChildren(model.index(0, 0)));
    QVERIFY(!model.hasChildren(model.index(1, 0)));
    thePrefs.setShowExtControls(true);
    QVERIFY(model.hasChildren(model.index(1, 0)));
}

// MFC's LVCFMT_RIGHT columns. Only the server list answered the role.
void tst_ListSorting::numericColumnsAreRightAligned()
{
    const auto right = [](const QAbstractItemModel& model, int column, const QModelIndex& parent = {}) {
        return (model.index(0, column, parent).data(Qt::TextAlignmentRole).toInt() & Qt::AlignRight) != 0;
    };

    DownloadRow file;
    file.hash = QStringLiteral("file");
    file.status = QStringLiteral("ready");
    file.sourceCount = 1;
    SourceRow s;
    s.userHash = QStringLiteral("s");
    DownloadListModel downloads;
    downloads.setDownloads({file});
    downloads.setSources(QStringLiteral("file"), {s});
    for (const QModelIndex& parent : {QModelIndex(), downloads.index(0, 0)}) {
        for (int col : {DownloadListModel::ColSize, DownloadListModel::ColTransferred,
                        DownloadListModel::ColCompleted, DownloadListModel::ColSpeed,
                        DownloadListModel::ColSources})
            QVERIFY2(right(downloads, col, parent), qPrintable(QString::number(col)));
        QVERIFY(!right(downloads, DownloadListModel::ColFileName, parent));
        QVERIFY(!right(downloads, DownloadListModel::ColStatus, parent));
    }

    // DownloadClientsCtrl.cpp:66-69, UploadListCtrl.cpp:77-78, ClientListCtrl.cpp:66,68
    const auto clientColumns = [&](ClientListMode mode) {
        ClientListModel model(mode);
        model.setClients({ClientRow{}});
        QList<int> columns;
        for (int col = 0; col < 8; ++col)
            if (right(model, col))
                columns << col;
        return columns;
    };
    QCOMPARE(clientColumns(ClientListMode::Uploading), (QList<int>{2, 3}));
    QCOMPARE(clientColumns(ClientListMode::Downloading), (QList<int>{3, 5, 6}));
    QCOMPARE(clientColumns(ClientListMode::KnownClients), (QList<int>{2, 4}));
    QCOMPARE(clientColumns(ClientListMode::OnQueue), QList<int>{});
}

// MFC ServerListCtrl.cpp:83-86: columns 11 and 12, and Obfuscation to the right.
void tst_ListSorting::serverListHasHardLimitAndVersion()
{
    ServerListModel model;
    model.refreshFromCborArray(QCborArray{QCborMap{
        {QStringLiteral("name"), QStringLiteral("srv")},
        {QStringLiteral("hardFiles"), 250000},
        {QStringLiteral("version"), QStringLiteral("17.15")},
        {QStringLiteral("obfuscation"), true}}});
    QCOMPARE(model.headerData(ServerListModel::ColHardFiles, Qt::Horizontal).toString(),
             QStringLiteral("Hard File Limit"));
    QCOMPARE(model.index(0, ServerListModel::ColHardFiles).data().toString(), formatShortNumber(250000));
    QCOMPARE(model.index(0, ServerListModel::ColHardFiles).data(Qt::UserRole).toUInt(), 250000u);
    QCOMPARE(model.index(0, ServerListModel::ColVersion).data().toString(), QStringLiteral("17.15"));
    QVERIFY(model.index(0, ServerListModel::ColObfuscation).data(Qt::TextAlignmentRole).toInt() & Qt::AlignRight);
    QVERIFY(model.index(0, ServerListModel::ColHardFiles).data(Qt::TextAlignmentRole).toInt() & Qt::AlignRight);
    // appended: the columns saved layouts know keep their numbers
    QCOMPARE(int(ServerListModel::ColIPv6), 14);
    QCOMPARE(int(ServerListModel::ColHardFiles), 15);
}

// MFC DownloadListCtrl.cpp:1394-1404: Ctrl+F2 (or F2 on several files) tidies the names
// of the part files in the selection.
void tst_ListSorting::filenameCleanupSkipsFinishedAndUnchanged()
{
    const auto file = [](const char* hash, const char* name, const char* status) {
        DownloadRow d;
        d.hash = QString::fromLatin1(hash);
        d.fileName = QString::fromLatin1(name);
        d.status = QString::fromLatin1(status);
        return d;
    };
    const auto renames = cleanupRenames({file("a", "some_file.name.avi", "ready"),
                                         file("b", "other_file.avi", "complete"),
                                         file("c", "Tidy.avi", "ready")},
                                        QString());
    QCOMPARE(renames.size(), 1);
    QCOMPARE(renames.first().first, QStringLiteral("a"));
    QCOMPARE(renames.first().second, cleanupFilename(QStringLiteral("some_file.name.avi"), QString()));
    QVERIFY(renames.first().second != QStringLiteral("some_file.name.avi"));
}

// The file rows of an NZB appear once it is parsed: inserted under the release, no reset
// (a reset swallows a double click and collapses the tree).
void tst_ListSorting::anNzbsFileListArrivesWithoutAReset()
{
    UsenetQueueModel model;
    UsenetItemRow item = release(QStringLiteral("rel"), 1000, 0, 0, 0, UsenetRowStatus::Downloading);
    model.setItems({item});
    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
    const QPersistentModelIndex held = model.index(0, 0);

    for (int i = 0; i < 3; ++i)
        item.files.append(UsenetFileRow{QStringLiteral("f%1").arg(i), 100});
    model.setItems({item});
    QCOMPARE(model.rowCount(model.index(0, 0)), 3);
    QCOMPARE(inserted.size(), 1);
    QCOMPARE(inserted.first().at(0).value<QModelIndex>(), model.index(0, 0));

    item.files.removeLast();
    model.upsertItem(item);
    QCOMPARE(model.rowCount(model.index(0, 0)), 2);
    QCOMPARE(removed.size(), 1);
    QCOMPARE(resets.size(), 0);
    QVERIFY(held.isValid());
}

void tst_ListSorting::aSelectedRowStaysReadableOnWindows11()
{
    QStyle* base = QStyleFactory::create(u"windows11"_s);
    if (!base)
        QSKIP("no windows11 style here");
    const TooltipDelayStyle style(base);
    QCOMPARE_GE(drawnTextContrast(style, QStyle::State_Selected), 3.0);
    QCOMPARE_GE(drawnTextContrast(style, QStyle::State_Selected | QStyle::State_MouseOver), 3.0);
}

// Report #70: white text on the hover tint. Needs Qt 6.12 (kHoverTintMinQt), skipped on older.
void tst_ListSorting::aHoveredRowStaysReadableOnWindows11()
{
    if (qtFillsHoveredRow()) {
        const QByteArray why = QByteArray("needs Qt ") + kHoverTintMinQt + " or newer, running on "
            + qVersion() + ": older Qt fills a hovered row like a selected one";
        QSKIP(why.constData());
    }
    QStyle* base = QStyleFactory::create(u"windows11"_s);
    if (!base)
        QSKIP("no windows11 style here");
    const TooltipDelayStyle style(base);
    QCOMPARE_GE(drawnTextContrast(style, QStyle::State_MouseOver), 3.0);   // readableTextOn()'s limit
}

QTEST_MAIN(tst_ListSorting)
#include "tst_ListSorting.moc"
