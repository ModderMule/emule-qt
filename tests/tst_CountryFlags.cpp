/// @file tst_CountryFlags.cpp
/// @brief GUI half of IP2Country: flag icons, the Country column and its default
///        visibility, the models' "cc" plumbing, and header layouts surviving the extra column.

#include "controls/AbstractListView.h"
#include "controls/ClientListModel.h"
#include "controls/KadContactsModel.h"
#include "controls/ServerListModel.h"
#include "utils/CountryFlags.h"

#include <QCborArray>
#include <QCborMap>
#include <QDirIterator>
#include <QHeaderView>
#include <QIcon>
#include <QStandardItemModel>
#include <QTest>

#include <climits>

using namespace eMule;

class tst_CountryFlags : public QObject {
    Q_OBJECT

private slots:
    void init();

    void flag_knownAndUnknownCodes();
    void flag_everyIsoTerritoryHasOne();
    void withFlag_widthAndOffSwitch();
    void columnText_isLongName();
    void clientModel_countryColumnAndDecoration();
    void serverModel_parsesCc();
    void serverModel_ed3kIconAfterFlag();
    void serverModel_secondConnection();
    void kadModel_countryColumn();
    void countryColumn_hiddenByDefaultSavedLayoutWins();
    void sharedListColumn_hiddenByDefaultAndExtOnly();
    void clientModel_transferAndRatioColumns();
    void restoreHeader_keepsLayoutWhenColumnAppended();
    void delegate_widensComposedDecoration();
};

void tst_CountryFlags::init()
{
    CountryFlags::setSettings(true);
}

void tst_CountryFlags::flag_knownAndUnknownCodes()
{
    QVERIFY(!CountryFlags::flag(QStringLiteral("DE")).isNull());
    QVERIFY(!CountryFlags::flag(QStringLiteral("de")).isNull());
    QVERIFY(!CountryFlags::flag(QStringLiteral("GB")).isNull());
    QVERIFY(!CountryFlags::flag(QStringLiteral("UK")).isNull());   // alias of GB
    QVERIFY(!CountryFlags::flag(QStringLiteral("XK")).isNull());
    QVERIFY(!CountryFlags::flag(QStringLiteral("YU")).isNull());   // old MorphXT-only code
    // HiDPI variants
    const QList<QSize> sizes = CountryFlags::flag(QStringLiteral("DE")).availableSizes();
    QVERIFY(sizes.contains(QSize(18, 16)));
    QVERIFY(sizes.contains(QSize(36, 32)));
    QVERIFY(sizes.contains(QSize(54, 48)));
    QVERIFY(CountryFlags::flag(QStringLiteral("QQ")).isNull());
    QVERIFY(CountryFlags::flag(QString()).isNull());
    QVERIFY(CountryFlags::flag(QStringLiteral("DEU")).isNull());
}

void tst_CountryFlags::flag_everyIsoTerritoryHasOne()
{
    // Every territory Qt knows by a two-letter code; a few Qt-only pseudo codes
    // and territories MaxMind never returns are allowed to lack a flag.
    const QSet<QString> allowedMissing = {
        QStringLiteral("AC"), QStringLiteral("CP"), QStringLiteral("DG"), QStringLiteral("EA"),
        QStringLiteral("IC"), QStringLiteral("TA"), QStringLiteral("QO"),
        QStringLiteral("EZ"), QStringLiteral("CQ"), QStringLiteral("419"),
        QStringLiteral("150"), QStringLiteral("001")};
    QStringList missing;
    for (int t = QLocale::Afghanistan; t <= QLocale::LastTerritory; ++t) {
        const QString code = QLocale::territoryToCode(static_cast<QLocale::Territory>(t));
        if (code.size() != 2 || allowedMissing.contains(code))
            continue;
        if (CountryFlags::flag(code).isNull())
            missing << code;
    }
    QVERIFY2(missing.size() <= 3, qPrintable(missing.join(u' ')));
}

void tst_CountryFlags::withFlag_widthAndOffSwitch()
{
    const QIcon base(QStringLiteral(":/icons/ClientDefault.ico"));
    QVERIFY(!base.isNull());

    const QIcon composed = CountryFlags::withFlag(base, QStringLiteral("SE"));
    const QSize s = composed.availableSizes().value(0);
    QVERIFY(s.isValid());
    QCOMPARE(s.width() * 16, 36 * s.height());   // 16 + 2 + 18 wide, 16 high

    // Unknown country still reserves the slot, so names stay aligned
    const QSize blank = CountryFlags::withFlag(base, QString()).availableSizes().value(0);
    QCOMPARE(blank.width() * 16, 36 * blank.height());

    // No base icon: just the flag slot
    const QSize alone = CountryFlags::withFlag(QIcon(), QStringLiteral("SE")).availableSizes().value(0);
    QCOMPARE(alone.width() * 16, 18 * alone.height());

    CountryFlags::setSettings(false);
    QCOMPARE(CountryFlags::withFlag(base, QStringLiteral("SE")).cacheKey(), base.cacheKey());
}

void tst_CountryFlags::columnText_isLongName()
{
    QCOMPARE(CountryFlags::columnText(QStringLiteral("se")), QStringLiteral("Sweden"));
    QCOMPARE(CountryFlags::columnText(QStringLiteral("SE")), QStringLiteral("Sweden"));
    QCOMPARE(CountryFlags::columnText(QString()), QString());
    QCOMPARE(CountryFlags::tooltip(QStringLiteral("SE")), QStringLiteral("Sweden (SE)"));
    QCOMPARE(CountryFlags::tooltip(QString()), QString());
}

void tst_CountryFlags::clientModel_countryColumnAndDecoration()
{
    CountryFlags::setSettings(true);
    for (const auto mode : {ClientListMode::Uploading, ClientListMode::Downloading,
                            ClientListMode::OnQueue, ClientListMode::KnownClients}) {
        ClientListModel model(mode);
        ClientRow row;
        row.userName = QStringLiteral("peer");
        row.cc = QStringLiteral("JP");
        model.setClients({row});

        const int col = model.countryColumn();
        QCOMPARE(col, model.sharedListColumn() - 1);
        QCOMPARE(model.headerData(col, Qt::Horizontal).toString(), QStringLiteral("Country"));
        QCOMPARE(model.data(model.index(0, col)).toString(), QStringLiteral("Japan"));
        QCOMPARE(model.data(model.index(0, col), Qt::UserRole).toString(), QStringLiteral("Japan"));
        const auto icon = model.data(model.index(0, 0), Qt::DecorationRole).value<QIcon>();
        const QSize s = icon.availableSizes().value(0);
        QVERIFY(s.width() > s.height());
        QCOMPARE(model.data(model.index(0, 0), Qt::ToolTipRole).toString(),
                 QStringLiteral("Japan (JP)"));
    }
}

void tst_CountryFlags::serverModel_parsesCc()
{
    CountryFlags::setSettings(true);
    ServerListModel model;
    QCborMap m;
    m.insert(QStringLiteral("name"), QStringLiteral("srv"));
    m.insert(QStringLiteral("address"), QStringLiteral("81.2.69.160"));
    m.insert(QStringLiteral("cc"), QStringLiteral("GB"));
    model.refreshFromCborArray(QCborArray{m});
    QCOMPARE(model.data(model.index(0, ServerListModel::ColCountry)).toString(), QStringLiteral("United Kingdom"));
    QVERIFY(!model.data(model.index(0, ServerListModel::ColName), Qt::DecorationRole)
                 .value<QIcon>().isNull());

    CountryFlags::setSettings(false);
    QVERIFY(!model.data(model.index(0, ServerListModel::ColName), Qt::DecorationRole).isValid());
}

void tst_CountryFlags::serverModel_ed3kIconAfterFlag()
{
    ServerListModel model;
    QCborMap plain, node;
    plain.insert(QStringLiteral("serverId"), 1);
    plain.insert(QStringLiteral("cc"), QStringLiteral("GB"));
    node.insert(QStringLiteral("serverId"), 2);
    node.insert(QStringLiteral("cc"), QStringLiteral("GB"));
    node.insert(QStringLiteral("ed3k"), QStringLiteral("ed3k:node:abcd"));
    model.refreshFromCborArray(QCborArray{plain, node});
    const auto width = [&](int row) {
        const QIcon icon = model.data(model.index(row, ServerListModel::ColName), Qt::DecorationRole).value<QIcon>();
        return icon.isNull() ? 0 : icon.availableSizes().constFirst().width();
    };
    const qreal dpr = qApp->devicePixelRatio();
    QCOMPARE(width(0), qRound(18 * dpr));
    QCOMPARE(width(1), qRound((18 + 4 + 16) * dpr));   // flag, gap, ed3k icon

    // flags off: the ed3k icon alone
    CountryFlags::setSettings(false);
    QCOMPARE(width(0), 0);
    QVERIFY(width(1) > 0);
}

// an index node is offered beside another, eD2K only, server
void tst_CountryFlags::serverModel_secondConnection()
{
    ServerListModel model;
    const auto server = [](int id, const QString& link) {
        return QCborMap{{QStringLiteral("serverId"), id}, {QStringLiteral("ed3k"), link}};
    };
    model.refreshFromCborArray(QCborArray{server(1, {}), server(2, QStringLiteral("ed3k:node?id=ABCD")),
                                          server(3, QStringLiteral("ed3k:node?id=ef01"))});
    const auto offered = [&] {
        QList<int> ids;
        for (int i = 0; i < model.rowCount(); ++i)
            if (model.isSecondConnection(*model.rowAt(i)))
                ids << int(model.rowAt(i)->serverId);
        std::ranges::sort(ids);
        return ids;
    };
    QCOMPARE(offered(), QList<int>{});   // no eD2K session
    model.setConnectedServer(1);
    QCOMPARE(offered(), (QList<int>{2, 3}));
    model.setConnectedServer(2);         // names one itself
    QCOMPARE(offered(), QList<int>{});

    model.setConnectedIndexNodes({QStringLiteral("abcd")});
    for (int i = 0; i < model.rowCount(); ++i)
        QCOMPARE(model.isIndexNodeConnected(*model.rowAt(i)), model.rowAt(i)->serverId == 2);
}

void tst_CountryFlags::kadModel_countryColumn()
{
    CountryFlags::setSettings(true);
    KadContactsModel model;
    KadContactRow row;
    row.cc = QStringLiteral("SE");
    model.setContacts({row});
    QCOMPARE(model.columnCount(), int(KadContactsModel::ColCount));
    QCOMPARE(model.data(model.index(0, KadContactsModel::ColCountry)).toString(), QStringLiteral("Sweden"));
}

void tst_CountryFlags::countryColumn_hiddenByDefaultSavedLayoutWins()
{
    ClientListModel model(ClientListMode::KnownClients);
    ListTreeView view;
    view.setModel(&model);
    view.bindColumns(QStringLiteral("tst_countryFlags_known"), {}, {model.countryColumn()});
    QVERIFY(view.header()->isSectionHidden(model.countryColumn()));

    // Shown from the header menu, then saved: a re-bind must keep it shown
    view.header()->setSectionHidden(model.countryColumn(), false);
    theUiState.captureHeaderState(view.header(), QStringLiteral("tst_countryFlags_known"));

    ListTreeView other;
    other.setModel(&model);
    other.bindColumns(QStringLiteral("tst_countryFlags_known"), {}, {model.countryColumn()});
    QVERIFY(!other.header()->isSectionHidden(model.countryColumn()));
}

void tst_CountryFlags::sharedListColumn_hiddenByDefaultAndExtOnly()
{
    ClientListModel model(ClientListMode::Downloading);
    ClientRow open, closed, http;
    closed.noViewShared = true;
    http.isUrl = true;
    model.setClients({open, closed, http});
    const int col = model.sharedListColumn();
    QCOMPARE(col, model.columnCount() - 1);
    QCOMPARE(model.headerData(col, Qt::Horizontal).toString(), QStringLiteral("Shared List"));
    QCOMPARE(model.data(model.index(0, col)).toString(), QStringLiteral("Yes"));
    QCOMPARE(model.data(model.index(1, col)).toString(), QStringLiteral("No"));
    QVERIFY(!model.data(model.index(2, col)).isValid());

    // A layout saved before the column existed: the column still starts hidden
    const QString key = QStringLiteral("tst_countryFlags_sharedList");
    {
        QStandardItemModel oldModel(0, model.columnCount() - 1);
        QHeaderView oldHeader(Qt::Horizontal);
        oldHeader.setModel(&oldModel);
        oldHeader.resizeSection(1, 123);
        theUiState.captureHeaderState(&oldHeader, key);
    }
    QCOMPARE(theUiState.headerStateSectionCount(key), model.columnCount() - 1);
    ListTreeView view;
    view.setModel(&model);
    view.bindColumns(key, {}, {model.countryColumn(), col});
    QCOMPARE(view.header()->sectionSize(1), 123);
    QVERIFY(view.header()->isSectionHidden(col));

    // Shown by the user, then "Show more controls" turned off: hidden again
    view.setExtColumns({col}, true);
    view.header()->setSectionHidden(col, false);
    view.applyExtColumns(false);
    QVERIFY(view.header()->isSectionHidden(col));
}

// Uploading and On Queue append Uploaded, Downloaded, Ratio, Session Ratio after
// Shared List, Uploading also Slot #; all are "Show more controls" columns. Software
// (MorphXT), Networks (#261) and On Queue's Position follow and show always.
void tst_CountryFlags::clientModel_transferAndRatioColumns()
{
    for (const auto mode : {ClientListMode::Uploading, ClientListMode::OnQueue}) {
        ClientListModel model(mode);
        ClientRow row;
        row.uploadedTotal = 3 * 1024 * 1024;
        row.downloadedTotal = 0;
        row.uploadFileSize = 1000;
        row.uploadFileAllTimeTransferred = 2500;
        row.uploadFileTransferred = 500;
        model.setClients({row});

        const int first = model.sharedListColumn() + 1;
        const bool uploading = mode == ClientListMode::Uploading;
        QCOMPARE(model.columnCount(), first + 12);
        QCOMPARE(model.headerData(first, Qt::Horizontal).toString(), QStringLiteral("Uploaded"));
        QCOMPARE(model.headerData(first + 3, Qt::Horizontal).toString(), QStringLiteral("Session Ratio"));
        QCOMPARE(model.data(model.index(0, first)).toString(), QStringLiteral("3.00 MB"));
        QCOMPARE(model.data(model.index(0, first + 1)).toString(), QString());   // 0 stays blank
        QCOMPARE(model.data(model.index(0, first + 2)).toString(), QStringLiteral("2.5"));
        QCOMPARE(model.data(model.index(0, first + 3)).toString(), QStringLiteral("0.5"));
        QCOMPARE(model.data(model.index(0, first + 2), Qt::UserRole).toDouble(), 2.5);

        std::vector<int> expected{first - 1, first, first + 1, first + 2, first + 3};
        if (uploading) {
            // MorphXT's Slot #: ext-only, but shown on a fresh layout
            expected.push_back(first + 4);
            QCOMPARE(model.headerData(first + 4, Qt::Horizontal).toString(), QStringLiteral("Slot #"));
            QCOMPARE(model.data(model.index(0, first + 4)).toString(), QString());   // no slot
            ClientRow slotted = row;
            slotted.slotNumber = 3;
            model.setClients({slotted});
            QCOMPARE(model.data(model.index(0, first + 4)).toString(), QStringLiteral("3"));
            QCOMPARE(model.data(model.index(0, first + 4), Qt::UserRole).toInt(), 3);
            const auto hidden = model.defaultHiddenColumns();
            QVERIFY(std::ranges::find(hidden, first + 4) == hidden.end());
        }
        // PowerShare's source counts of the requested file: ext-only, the estimate shown at first
        const int counts = first + 7;
        for (int i = 0; i < 5; ++i)
            expected.push_back(counts + i);
        {
            QCOMPARE(model.headerData(counts, Qt::Horizontal).toString(), QStringLiteral("Complete Sources (PowerShare)"));
            const auto hidden = model.defaultHiddenColumns();
            QVERIFY(std::ranges::find(hidden, counts) == hidden.end());
            QVERIFY(std::ranges::find(hidden, counts + 1) != hidden.end());
            for (int i = 0; i < 5; ++i) {
                QCOMPARE(model.data(model.index(0, counts + i)).toString(), QString());   // unknown
                QCOMPARE(model.data(model.index(0, counts + i), Qt::UserRole).toInt(), -1);
            }
            ClientRow counted = row;
            counted.sources.completeEstimate = 3;
            counted.sources.localComplete = 1;
            counted.sources.serverComplete = 0;
            counted.sources.serverSources = 4;
            counted.sources.kadSources = 12;
            counted.sources.partialPeers = 9;
            counted.sources.ed3kSources = 2;
            model.setClients({counted});
            QStringList shown;
            for (int i = 0; i < 5; ++i)
                shown << model.data(model.index(0, counts + i)).toString();
            QCOMPARE(shown, (QStringList{QStringLiteral("3"), QStringLiteral("1"), QStringLiteral("0 of 4"),
                                         QStringLiteral("12"), QStringLiteral("2")}));
            QVERIFY(model.data(model.index(0, counts + 3), Qt::ToolTipRole).toString().contains(u'9'));
            QVERIFY(model.data(model.index(0, counts + 4), Qt::ToolTipRole).toString().isEmpty());
            model.setClients({row});
        }
        QCOMPARE(model.extColumns(), expected);

        const int software = uploading ? first + 5 : first + 4;
        QCOMPARE(model.headerData(software, Qt::Horizontal).toString(), QStringLiteral("Software"));
        QCOMPARE(model.data(model.index(0, software)).toString(), QStringLiteral("Unknown"));
        ClientRow named = row;
        named.software = QStringLiteral("eMule v0.50a");
        model.setClients({named});
        QCOMPARE(model.data(model.index(0, software)).toString(), QStringLiteral("eMule v0.50a"));
        const auto hidden = model.defaultHiddenColumns();
        QVERIFY(std::ranges::find(hidden, software) == hidden.end());

        // Networks: the peer's network; an ed3k node also its file's join
        const int networks = software + 1;
        QCOMPARE(model.networksColumn(), networks);
        QCOMPARE(model.headerData(networks, Qt::Horizontal).toString(), QStringLiteral("Networks"));
        QCOMPARE(model.data(model.index(0, networks), Qt::UserRole).toString(), QStringLiteral("eD2K"));
        ClientRow node = row;
        node.network = ClientNetwork::Ed3k;
        node.userName = QStringLiteral("peer");
        model.setClients({node});
        QCOMPARE(model.data(model.index(0, networks), Qt::UserRole).toString(), QStringLiteral("ed3k"));
        QCOMPARE(model.data(model.index(0, 0)).toString(), QStringLiteral("peer"));   // no "(ed3k)" suffix
        QVERIFY(!model.data(model.index(0, networks), Qt::DecorationRole).value<QIcon>().isNull());
        if (!uploading) {
            // Position: the estimated order; unknown sorts last
            const int position = networks + 1;
            QCOMPARE(model.headerData(position, Qt::Horizontal).toString(), QStringLiteral("Position"));
            QCOMPARE(model.data(model.index(0, position)).toString(), QString());
            QCOMPARE(model.data(model.index(0, position), Qt::UserRole).toInt(), INT_MAX);
            node.nextPosition = 4;
            model.setClients({node});
            QCOMPARE(model.data(model.index(0, position)).toString(), QStringLiteral("4"));
            QCOMPARE(model.data(model.index(0, position), Qt::UserRole).toInt(), 4);
        }
    }
    // Downloading keeps Shared List last, Known Clients adds its two score factors
    ClientListModel downloading(ClientListMode::Downloading);
    QCOMPARE(downloading.sharedListColumn(), downloading.columnCount() - 1);
    QCOMPARE(downloading.extColumns(), std::vector<int>{downloading.sharedListColumn()});
    ClientListModel known(ClientListMode::KnownClients);
    const int list = known.sharedListColumn();
    QCOMPARE(known.columnCount(), list + 3);
    QCOMPARE(known.extColumns(), (std::vector<int>{list, list + 1, list + 2}));
}

void tst_CountryFlags::restoreHeader_keepsLayoutWhenColumnAppended()
{
    // Every list gained a Country column. Qt restores a layout saved with fewer
    // columns (widths, order, sort), so nobody's saved layout resets — pin that.
    QStandardItemModel oldModel(0, 3);
    QHeaderView oldHeader(Qt::Horizontal);
    oldHeader.setModel(&oldModel);
    oldHeader.setSortIndicatorShown(true);
    oldHeader.resizeSection(0, 211);
    oldHeader.resizeSection(1, 73);
    oldHeader.resizeSection(2, 97);
    oldHeader.moveSection(2, 0);
    oldHeader.setSortIndicator(1, Qt::DescendingOrder);
    const QByteArray state = oldHeader.saveState();

    QStandardItemModel newModel(0, 4);
    QHeaderView header(Qt::Horizontal);
    header.setModel(&newModel);
    QVERIFY(header.restoreState(state));
    QCOMPARE(header.sectionSize(0), 211);
    QCOMPARE(header.sectionSize(1), 73);
    QCOMPARE(header.sectionSize(2), 97);
    QCOMPARE(header.logicalIndex(0), 2);
    QCOMPARE(header.visualIndex(3), 3);
    QCOMPARE(header.sortIndicatorSection(), 1);
    QCOMPARE(header.sortIndicatorOrder(), Qt::DescendingOrder);
}

void tst_CountryFlags::delegate_widensComposedDecoration()
{
    CountryFlags::setSettings(true);
    ClientListModel model(ClientListMode::Uploading);
    ClientRow row;
    row.userName = QStringLiteral("peer");
    row.cc = QStringLiteral("DE");
    model.setClients({row});

    ListTreeView view;
    view.setModel(&model);
    CountryFlags::bindFlagColumn(&view);
    auto* delegate = qobject_cast<FlagDecorationDelegate*>(view.itemDelegateForColumn(0));
    QVERIFY(delegate);

    QStyleOptionViewItem opt;
    opt.decorationSize = QSize(16, 16);
    struct Probe : FlagDecorationDelegate {
        using FlagDecorationDelegate::FlagDecorationDelegate;
        using FlagDecorationDelegate::initStyleOption;
    } probe;
    probe.initStyleOption(&opt, model.index(0, 0));
    QCOMPARE(opt.decorationSize, QSize(36, 16));
}

QTEST_MAIN(tst_CountryFlags)
#include "tst_CountryFlags.moc"
