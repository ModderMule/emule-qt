/// @file tst_MetaSearchGui.cpp
/// @brief eNode torrent/Usenet/web rows in the search list, the account dialog
/// and the web links dialog.
///
/// Set EMULE_TEST_SHOTS=<dir> to also write PNGs of the rendered list and dialog.

#include "controls/FilterEdit.h"
#include "prefs/Preferences.h"
#include "controls/SearchResultsModel.h"
#include "utils/CountryFlags.h"
#include "search/SearchFile.h"
#include "controls/SearchResultsProxy.h"
#include "dialogs/MetaAccountDialog.h"
#include "dialogs/WebLinksDialog.h"
#include "utils/Ed2kLinkImporter.h"
#include "utils/ViewSelection.h"
#include "IpcProtocol.h"
#include "app/UiState.h"
#include "controls/AbstractListView.h"

#include <QApplication>
#include <QClipboard>
#include <QCborArray>
#include <QCborMap>
#include <QDir>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QTimer>
#include <QPushButton>
#include <QSignalSpy>
#include <QSortFilterProxyModel>
#include <QTest>
#include <QTreeView>
#include <QTreeWidget>
#include <QScopeGuard>
#include <QUrl>

using namespace eMule;
using Ipc::MetaStatus;

namespace {

SearchResultRow row(const QString& name, int metaKind, const QString& type = QStringLiteral("Video"))
{
    SearchResultRow r;
    r.hash = QStringLiteral("ED2B0110FFFF1E1B3620ADE2AF9D6E90");
    r.fileName = name;
    r.fileType = type;
    r.fileSize = 1'754'017'281;
    r.sourceCount = metaKind == 3 ? 0 : 4;
    r.metaKind = metaKind;
    return r;
}

void shoot(QWidget* w, const QString& name)
{
    const QString dir = qEnvironmentVariable("EMULE_TEST_SHOTS");
    if (dir.isEmpty())
        return;
    w->show();
    QTest::qWait(50);
    w->grab().save(QDir(dir).filePath(name));
}

QCborMap authRequired()
{
    return QCborMap{
        {QStringLiteral("status"), static_cast<int>(MetaStatus::AuthRequired)},
        {QStringLiteral("serverAddr"), QStringLiteral("127.0.0.1:5555")},
        {QStringLiteral("serverName"), QStringLiteral("eNode-go")},
        {QStringLiteral("authMode"), 2},
        {QStringLiteral("registrationUrl"), QStringLiteral("http://127.0.0.1:4672/account/register")},
        {QStringLiteral("accountUrl"), QStringLiteral("http://127.0.0.1:4672/account")},
    };
}

template <class T>
T* visibleChild(QWidget* parent, auto pred)
{
    for (auto* w : parent->findChildren<T*>())
        if (w->isVisibleTo(parent) && pred(w))
            return w;
    return nullptr;
}

} // namespace

class tst_MetaSearchGui : public QObject {
    Q_OBJECT

private slots:
    void networkBadgeFollowsFileType();
    void kadOriginGetsKadBadge();
    void ed2kLinkRefusedForMetaRows();
    void magnetLinkForMetaRows();
    void multiSelectionSurvivesReset();
    void networkFilterHidesForeignRows();
    void hideRelatedContentHidesOtherFiles();
    void torrentFilesGoUnderTheirTorrent();
    void completeOnlyHidesIncompleteFiles();
    void ed2kAndTorrentRowsOfOneFileAreOneRow();
    void ed3kRowTakesTorrentAndEd2kTwins();
    void mergedRowsCountFilterAndShowAsChildren();
    void sameMd4IsOneRow();
    void webAndContainerRows();
    void webLinksDialog_longNamesLeaveStatusInView();   // first: needs no saved column layout
    void webLinksDialog_keepsColumnLayout();
    void webLinksDialog_listsAndCopies();
    void webLinksDialog_listsOnionLinks();
    void webLinksDialog_downloadLabelAndMenu();
    void alternativeNamesAreChildRows();
    void networksColumnNamesWhatFoundARow();
    void audioColumnShowsFlagsOnce();
    void usenetParRowsGoUnderTheirFile();
    void refreshKeepsExpansionAndSelection();
    void mergeTouchesOnlyTheChangedRows();
    void namesStayUnderTheirFileAndSpamStaysLast();
    void filterBoxFollowsMfc();
    void searchCellsFollowMfc();
    void loginDialog_authRequired();
    void loginDialog_inactiveShowsSteps();
    void loginDialog_rejectsNonWebLinks();
    void loginDialog_acceptsWhenActive();
};

void tst_MetaSearchGui::networkBadgeFollowsFileType()
{
    SearchResultsModel model;
    model.setResults({row(QStringLiteral("Ubuntu.Server.iso"), 0, QStringLiteral("Iso")),
                      row(QStringLiteral("UBUNTU Linux Server"), 1),
                      row(QStringLiteral("Some.Release.1080p"), 3)});

    const auto icon = [&](int r) {
        return model.data(model.index(r, SearchResultsModel::ColFileName), Qt::DecorationRole).value<QIcon>();
    };
    QVERIFY(!icon(1).isNull());
    QVERIFY(!icon(2).isNull());
    // Type icon + own badge slot; the eD2K row keeps a blank one so names line up
    const QList<QSize> wide{QSize(68, 32)};
    QCOMPARE(icon(0).availableSizes(), wide);
    QCOMPARE(icon(1).availableSizes(), wide);
    QCOMPARE(icon(2).availableSizes(), wide);
    const QImage ed2k = icon(0).pixmap(QSize(34, 16), 2).toImage();
    const QImage torrent = icon(1).pixmap(QSize(34, 16), 2).toImage();
    const QImage usenet = icon(2).pixmap(QSize(34, 16), 2).toImage();
    QVERIFY(torrent != usenet);
    QVERIFY(torrent != ed2k);

    // Without meta rows an eD2K row is back to the plain type icon
    model.removeRow(2);
    model.removeRow(1);
    QVERIFY(icon(0).availableSizes() != wide);

    QTreeView view;
    view.setRootIsDecorated(false);
    view.setModel(&model);
    view.header()->resizeSection(0, 260);
    view.resize(560, 110);
    shoot(&view, QStringLiteral("meta_results.png"));
}

void tst_MetaSearchGui::kadOriginGetsKadBadge()
{
    // A file the server found on Kad: an eD2K row with the Kad icon after its type icon
    SearchResultRow kad = row(QStringLiteral("Night.Of.The.Living.Dead.avi"), 0);
    kad.hash = QStringLiteral("4B4B4B4B4B4B4B4B4B4B4B4B4B4B4B4B");
    kad.kadOrigin = true;
    SearchResultRow kadComplete = kad;
    kadComplete.completeSourceCount = 2;
    // the same file found on a web page: the web eD2K badge instead of Kad's
    SearchResultRow web = kad;
    web.hash = QStringLiteral("57575757575757575757575757575757");
    web.webOrigin = true;

    SearchResultsModel model;
    model.setResults({row(QStringLiteral("Ubuntu.Server.iso"), 0, QStringLiteral("Iso")),
                      kad,
                      row(QStringLiteral("UBUNTU Linux Server"), 1),
                      kadComplete,
                      web});

    const auto icon = [&](int r) {
        return model.data(model.index(r, SearchResultsModel::ColFileName), Qt::DecorationRole).value<QIcon>();
    };
    const auto complete = [&](int r) {
        return model.data(model.index(r, SearchResultsModel::ColComplete), Qt::DisplayRole).toString();
    };
    const QList<QSize> wide{QSize(68, 32)};
    QCOMPARE(icon(1).availableSizes(), wide);
    const QImage ed2kImg = icon(0).pixmap(QSize(34, 16), 2).toImage();
    const QImage kadImg = icon(1).pixmap(QSize(34, 16), 2).toImage();
    const QImage torrentImg = icon(2).pixmap(QSize(34, 16), 2).toImage();
    QVERIFY(kadImg != torrentImg);
    // same type as the torrent row ("Video"), so only the badge can differ; and the
    // eD2K row's slot is blank where the Kad row's is drawn
    QVERIFY(kadImg.copy(34, 0, 34, 32) != ed2kImg.copy(34, 0, 34, 32));
    const QImage webImg = icon(4).pixmap(QSize(34, 16), 2).toImage();
    QCOMPARE(icon(4).availableSizes(), wide);
    QVERIFY(webImg.copy(34, 0, 34, 32) != kadImg.copy(34, 0, 34, 32));
    QVERIFY(webImg.copy(34, 0, 34, 32) != ed2kImg.copy(34, 0, 34, 32));
    QVERIFY(model.resultAt(4)->ed2kLink().startsWith(QStringLiteral("ed2k://|file|")));

    // still an eD2K file: a link, and "?" where Kad reported no complete sources
    QVERIFY(model.resultAt(1)->ed2kLink().startsWith(QStringLiteral("ed2k://|file|")));
    QCOMPARE(complete(1), QStringLiteral("?"));
    QVERIFY(complete(3) != QStringLiteral("?"));
    QVERIFY(!model.data(model.index(1, SearchResultsModel::ColComplete), Qt::ForegroundRole).isValid()
            || model.data(model.index(1, SearchResultsModel::ColComplete), Qt::ForegroundRole).value<QColor>()
                   != QColor(255, 0, 0));

    // Kad rows alone reserve the slot too: the eD2K row beside them stays aligned
    model.removeRow(2);
    QCOMPARE(icon(0).availableSizes(), wide);
    model.removeRow(2);
    model.removeRow(1);
    QCOMPARE(icon(0).availableSizes(), wide);   // the web page's file holds it alone
    model.removeRow(1);
    QVERIFY(icon(0).availableSizes() != wide);

    web.fileName = QStringLiteral("Night.Of.The.Living.Dead.Web.avi");
    model.setResults({row(QStringLiteral("Ubuntu.Server.iso"), 0, QStringLiteral("Iso")), kad, kadComplete, web});
    QTreeView view;
    view.setRootIsDecorated(false);
    view.setModel(&model);
    view.header()->resizeSection(0, 260);
    view.resize(560, 130);
    shoot(&view, QStringLiteral("kad_results.png"));
}

void tst_MetaSearchGui::ed2kLinkRefusedForMetaRows()
{
    // phase 6: a meta hash is no MD4 — never mint ed2k:// for it
    QVERIFY(row(QStringLiteral("Torrent.Release"), 1).ed2kLink().isEmpty());
    QVERIFY(row(QStringLiteral("Torrent.V2.Release"), 2).ed2kLink().isEmpty());
    QVERIFY(row(QStringLiteral("Usenet.Release"), 3).ed2kLink().isEmpty());

    SearchResultRow plain = row(QStringLiteral("plain.iso"), 0);
    plain.hash = QStringLiteral("0123456789abcdef0123456789abcdef");
    QCOMPARE(plain.ed2kLink(),
             QStringLiteral("ed2k://|file|plain.iso|1754017281|0123456789abcdef0123456789abcdef|/"));

    // a '|' or '%' in the name must not corrupt the link
    plain.fileName = QStringLiteral("a|b 50%.iso");
    QCOMPARE(plain.ed2kLink(),
             QStringLiteral("ed2k://|file|a_b%2050%25.iso|1754017281|0123456789abcdef0123456789abcdef|/"));
}

void tst_MetaSearchGui::magnetLinkForMetaRows()
{
    SearchResultRow torrent = row(QStringLiteral("Torrent.Release"), 1);
    torrent.magnet = QStringLiteral("magnet:?xt=urn:btih:1111111111111111111111111111111111111111");
    QCOMPARE(torrent.magnetLink(), torrent.magnet);   // the server's, never urn:ed2k
    QVERIFY(row(QStringLiteral("Torrent.NoMagnet"), 1).magnetLink().isEmpty());
    QVERIFY(row(QStringLiteral("Usenet.Release"), 3).magnetLink().isEmpty());

    SearchResultRow plain = row(QStringLiteral("a b.iso"), 0);
    plain.hash = QStringLiteral("0123456789abcdef0123456789abcdef");
    QCOMPARE(plain.magnetLink(),
             QStringLiteral("magnet:?xt=urn:ed2k:0123456789ABCDEF0123456789ABCDEF&xl=1754017281&dn=a%20b.iso"));
}

void tst_MetaSearchGui::multiSelectionSurvivesReset()
{
    // a result push resets the model; a multi-select must not shrink to one row
    const auto rows = [](bool reversed) {
        std::vector<SearchResultRow> v;
        for (int i = 0; i < 5; ++i) {
            SearchResultRow r = row(QStringLiteral("Release.%1").arg(i), 1);
            r.hash = QStringLiteral("%1").arg(i, 32, 16, QLatin1Char('A'));
            v.push_back(std::move(r));
        }
        if (reversed)
            std::ranges::reverse(v);
        return v;
    };

    SearchResultsModel model;
    model.setResults(rows(false));
    QSortFilterProxyModel proxy;
    proxy.setSourceModel(&model);
    QTreeView view;
    view.setModel(&proxy);
    view.setSelectionMode(QAbstractItemView::ExtendedSelection);
    view.setSelectionBehavior(QAbstractItemView::SelectRows);
    view.setColumnHidden(SearchResultsModel::ColCodec, true);

    const auto keyOf = [&](int viewRow) {
        return model.hashAt(proxy.mapToSource(proxy.index(viewRow, 0)).row());
    };
    const auto selectedKeys = [&] {
        QStringList keys;
        for (const QModelIndex& idx : view.selectionModel()->selectedRows())
            keys.append(keyOf(idx.row()));
        keys.sort();
        return keys;
    };

    for (const int r : {1, 2, 4})
        view.selectionModel()->select(proxy.index(r, 0),
                                      QItemSelectionModel::Select | QItemSelectionModel::Rows);
    view.selectionModel()->setCurrentIndex(proxy.index(2, 0), QItemSelectionModel::NoUpdate);
    const QStringList before = selectedKeys();
    QCOMPARE(before.size(), 3);

    const ViewSelection saved = captureViewSelection(&view, keyOf);
    QCOMPARE(saved.keys.size(), 3);
    model.setResults(rows(true));   // reset + rows moved
    view.selectionModel()->clearSelection();
    restoreViewSelection(&view, saved, keyOf);

    QCOMPARE(selectedKeys(), before);
    QCOMPARE(keyOf(view.selectionModel()->currentIndex().row()), saved.currentKey);
}

void tst_MetaSearchGui::loginDialog_authRequired()
{
    MetaAccountDialog dlg(nullptr, authRequired(), MetaAccountDialog::Purpose::Download);
    dlg.setAttribute(Qt::WA_DeleteOnClose, false);
    dlg.show();

    auto* pass = visibleChild<QLineEdit>(&dlg, [](QLineEdit* e) { return e->echoMode() == QLineEdit::Password; });
    QVERIFY(pass);
    auto* reg = visibleChild<QLabel>(&dlg, [](QLabel* l) { return l->text().contains(u"account/register"); });
    QVERIFY2(reg, "registration link missing");
    QVERIFY(reg->openExternalLinks());
    QVERIFY(visibleChild<QPushButton>(&dlg, [](QPushButton* b) { return b->text() == MetaAccountDialog::tr("Log In"); }));
    shoot(&dlg, QStringLiteral("meta_login.png"));
}

void tst_MetaSearchGui::loginDialog_inactiveShowsSteps()
{
    QCborMap meta = authRequired();
    meta.insert(QStringLiteral("status"), static_cast<int>(MetaStatus::AccountInactive));
    meta.insert(QStringLiteral("loggedIn"), true);
    meta.insert(QStringLiteral("username"), QStringLiteral("alice"));
    meta.insert(QStringLiteral("state"), 1);
    meta.insert(QStringLiteral("pendingSteps"), QCborArray{QCborMap{
        {QStringLiteral("title"), QStringLiteral("Membership (30 days)")},
        {QStringLiteral("kind"), 1},
        {QStringLiteral("url"), QStringLiteral("http://127.0.0.1:4672/account/step/payment")}}});

    MetaAccountDialog dlg(nullptr, meta, MetaAccountDialog::Purpose::Download);
    dlg.setAttribute(Qt::WA_DeleteOnClose, false);
    dlg.show();
    QVERIFY(visibleChild<QLabel>(&dlg, [](QLabel* l) { return l->text().contains(u"step/payment"); }));
    QVERIFY(!visibleChild<QLineEdit>(&dlg, [](QLineEdit*) { return true; }));   // no login form
    QVERIFY(visibleChild<QPushButton>(&dlg, [](QPushButton* b) { return b->text() == MetaAccountDialog::tr("Check Again"); }));
    shoot(&dlg, QStringLiteral("meta_inactive.png"));
}

void tst_MetaSearchGui::loginDialog_rejectsNonWebLinks()
{
    QCborMap meta = authRequired();
    meta.insert(QStringLiteral("registrationUrl"), QStringLiteral("file:///etc/passwd"));
    MetaAccountDialog dlg(nullptr, meta, MetaAccountDialog::Purpose::Download);
    dlg.setAttribute(Qt::WA_DeleteOnClose, false);
    for (auto* l : dlg.findChildren<QLabel*>())
        QVERIFY(!l->text().contains(u"href=\"file:"));
}

void tst_MetaSearchGui::loginDialog_acceptsWhenActive()
{
    MetaAccountDialog dlg(nullptr, authRequired(), MetaAccountDialog::Purpose::Download);
    dlg.setAttribute(Qt::WA_DeleteOnClose, false);
    QSignalSpy accepted(&dlg, &QDialog::accepted);
    QCborMap ok = authRequired();
    ok.insert(QStringLiteral("status"), static_cast<int>(MetaStatus::Ok));
    ok.insert(QStringLiteral("loggedIn"), true);
    ok.insert(QStringLiteral("state"), 2);
    dlg.updateMeta(ok);
    QCOMPARE(accepted.count(), 1);
}

void tst_MetaSearchGui::hideRelatedContentHidesOtherFiles()
{
    using namespace Qt::StringLiterals;
    QCOMPARE(SearchResultsProxy::keywordsOf(u"vmware  Fusion -keygen NOT crack AND \"pro 13\""_s),
             QStringList({u"vmware"_s, u"fusion"_s, u"pro 13"_s}));
    QVERIFY(SearchResultsProxy::keywordsOf(u"vmware OR parallels"_s).isEmpty());
    QVERIFY(SearchResultsProxy::keywordsOf(u"(vmware fusion)"_s).isEmpty());
    QCOMPARE(SearchResultsProxy::foldForMatch(u"VMware.Fusion-Pro_13"_s), u"vmware fusion pro 13"_s);

    // one torrent: whole-set row (index FFFF), two file rows (index 0, 1)
    const auto bt = [](const QString& name, const QString& index) {
        SearchResultRow r = row(name, 1);
        r.hash = u"ED2B0111"_s + index + u"1E1B3620ADE2AF9D6E90"_s;
        return r;
    };
    std::vector<SearchResultRow> rows;
    rows.push_back(bt(u"VMware Fusion Pro 13.6.1 (macOS)"_s, u"FFFF"_s));
    rows.push_back(bt(u"VMware-Fusion-13.6.1_universal.dmg"_s, u"0000"_s));
    rows.push_back(bt(u"Keygen.zip"_s, u"0100"_s));
    rows.push_back(row(u"Keygen.zip"_s, 0));   // an eD2K file is never filtered here
    rows.back().hash = u"0123456789ABCDEF0123456789ABCDEF"_s;
    rows.back().fileSize = 123'456;   // not the torrent's Keygen.zip (#300 would show that in this row)
    QVERIFY(rows[1].isMetaFileRow());
    QVERIFY(!rows[0].isMetaFileRow());
    QVERIFY(!rows[3].isMetaFileRow());

    SearchResultsModel model;
    model.setResults(rows);
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setKeywords(SearchResultsProxy::keywordsOf(u"vmware fusion"_s));
    QCOMPARE(proxy.rowCount(), 4);   // off by default

    proxy.setNetworkFilter(SearchResultsProxy::NetworkFilter{.hideRelatedContent = true});
    QCOMPARE(proxy.rowCount(), 3);
    QCOMPARE(proxy.hiddenCount(), 1);

    proxy.setKeywords({});   // no keywords: nothing to hold the names against
    QCOMPARE(proxy.rowCount(), 4);

    // only release files and none matches: the list would be empty, they show anyway
    SearchResultsModel filesOnly;
    filesOnly.setResults({rows[1], rows[2]});
    SearchResultsProxy files;
    QSignalSpy fallback(&files, &SearchResultsProxy::relatedFallbackChanged);
    files.setSourceModel(&filesOnly);
    files.setNetworkFilter(SearchResultsProxy::NetworkFilter{.hideRelatedContent = true});
    files.setKeywords(SearchResultsProxy::keywordsOf(u"keygen"_s));
    QVERIFY(!files.relatedFallback());
    QCOMPARE(files.rowCount(), 1);
    files.setKeywords(SearchResultsProxy::keywordsOf(u"parallels"_s));
    QVERIFY(files.relatedFallback());
    QCOMPARE(files.rowCount(), 2);
    QCOMPARE(fallback.count(), 1);
    files.setKeywords(SearchResultsProxy::keywordsOf(u"vmware fusion"_s));
    QVERIFY(!files.relatedFallback());
    QCOMPARE(files.rowCount(), 1);
}

void tst_MetaSearchGui::torrentFilesGoUnderTheirTorrent()
{
    using namespace Qt::StringLiterals;
    const auto off = qScopeGuard([] { thePrefs.setShowExtControls(false); });
    const auto bt = [](const QString& name, const QString& index, const QString& release) {
        SearchResultRow r = row(name, 1);
        r.hash = u"ED2B0111"_s + index + release;
        r.fileSize = 1000 + name.size();
        return r;
    };
    const QString relA = u"AAAAAAAAAAAAAAAAAAAA"_s;
    const QString relB = u"BBBBBBBBBBBBBBBBBBBB"_s;
    SearchResultsModel model;
    model.setResults({bt(u"VMware Fusion Pro"_s, u"FFFF"_s, relA), bt(u"VMware-Fusion.dmg"_s, u"0000"_s, relA),
                      bt(u"Keygen.zip"_s, u"0100"_s, relA),
                      bt(u"vmware fusion lone.iso"_s, u"0000"_s, relB)});   // its torrent is not in the answer
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setKeywords(SearchResultsProxy::keywordsOf(u"vmware fusion"_s));
    proxy.setNetworkFilter(SearchResultsProxy::NetworkFilter{.hideRelatedContent = true});

    // "Show more controls" off: flat
    thePrefs.setShowExtControls(false);
    model.refreshMerged();
    QCOMPARE(model.groupedRowCount(), 0);
    QCOMPARE(proxy.rowCount(), 3);
    QCOMPARE(proxy.hiddenCount(), 1);

    thePrefs.setShowExtControls(true);
    model.refreshMerged();
    QCOMPARE(model.linkedRows(0), (QList<int>{1, 2}));
    QCOMPARE(proxy.rowCount(), 2);   // the torrent, the lone file
    const QModelIndex torrent = proxy.mapFromSource(model.index(0, 0));
    QCOMPARE(proxy.rowCount(torrent), 1);   // Keygen.zip has no keyword
    QCOMPARE(proxy.index(0, 0, torrent).data().toString(), u"VMware-Fusion.dmg"_s);
    QCOMPARE(proxy.hiddenCount(), 1);
    QCOMPARE(model.linkedChildSourceRow(proxy.mapToSource(proxy.index(0, 0, torrent))), 1);

    // the box off: every file the servers sent
    proxy.setNetworkFilter({});
    QCOMPARE(proxy.rowCount(proxy.mapFromSource(model.index(0, 0))), 2);
    QCOMPARE(proxy.hiddenCount(), 0);

    // the filter box finds a torrent by its file
    proxy.setTextFilter({u"keygen"_s}, SearchResultsModel::ColFileName);
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, 0).data().toString(), u"VMware Fusion Pro"_s);
    proxy.setTextFilter({}, SearchResultsModel::ColFileName);

    // and flat again
    thePrefs.setShowExtControls(false);
    model.refreshMerged();
    QCOMPARE(proxy.rowCount(), 4);
    QCOMPARE(model.rowCount(model.index(0, 0)), 0);
}

void tst_MetaSearchGui::completeOnlyHidesIncompleteFiles()
{
    std::vector<SearchResultRow> rows;
    const auto add = [&rows](const QString& name, int metaKind, int sources, int complete) -> SearchResultRow& {
        SearchResultRow r = row(name, metaKind);
        r.hash = QStringLiteral("%1").arg(int(rows.size()), 32, 16, QLatin1Char('A'));
        r.sourceCount = sources;
        r.completeSourceCount = complete;
        return rows.emplace_back(std::move(r));
    };
    add(QStringLiteral("a-ed2k"), 0, 9, 1);
    add(QStringLiteral("x-ed2k"), 0, 9, 0);
    add(QStringLiteral("b-kad"), 0, 1, 0).isKad = true;
    add(QStringLiteral("x-kad"), 0, 0, 0).isKad = true;
    add(QStringLiteral("c-kadOrigin"), 0, 2, 0).kadOrigin = true;
    add(QStringLiteral("x-kadOrigin"), 0, 0, 0).kadOrigin = true;
    auto& web = add(QStringLiteral("d-webEd2k"), 0, 0, 0);
    web.kadOrigin = web.webOrigin = true;
    add(QStringLiteral("e-bt"), 1, 1, 0);
    add(QStringLiteral("x-bt"), 2, 0, 0);
    add(QStringLiteral("f-nzb"), 3, 0, 0);
    add(QStringLiteral("g-web"), 5, 0, 0);
    add(QStringLiteral("h-ed3k"), 7, 3, 1);
    add(QStringLiteral("x-ed3k"), 7, 3, 0);

    SearchResultsModel model;
    model.setResults(rows);
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setNetworkFilter(SearchResultsProxy::NetworkFilter{.completeOnly = true});
    QCOMPARE(proxy.hiddenCount(), 5);
    for (int r = 0; r < proxy.rowCount(); ++r) {
        const QString name = model.resultAt(proxy.mapToSource(proxy.index(r, 0)).row())->fileName;
        QVERIFY2(!name.startsWith(QLatin1Char('x')), qPrintable(name));
    }
}

// #300: with candidate files on, a torrent of the same file shows in the eD2K row
void tst_MetaSearchGui::ed2kAndTorrentRowsOfOneFileAreOneRow()
{
    const bool ed3k = thePrefs.ed3kEnabled(), bt = thePrefs.btEnabled(), cand = thePrefs.ed3kCandidates();
    thePrefs.setEd3kEnabled(true);
    thePrefs.setBtEnabled(true);
    thePrefs.setEd3kCandidates(true);
    const auto named = [](const QString& name, int metaKind, int n, int64_t size) {
        SearchResultRow r = row(name, metaKind);
        r.hash = QStringLiteral("%1").arg(n, 32, 16, QLatin1Char('A'));
        r.fileSize = size;
        return r;
    };
    std::vector<SearchResultRow> rows;
    rows.push_back(named(QStringLiteral("Some Movie 2026.mkv"), 0, 0, 700'000'000));
    rows.push_back(named(QStringLiteral("some.movie.2026.1080p.mkv"), 1, 1, 700'000'000));   // the twin
    rows.push_back(named(QStringLiteral("some.movie.2026.1080p.mkv"), 1, 2, 700'000'001));   // another size
    rows.push_back(named(QStringLiteral("holiday pictures.mkv"), 1, 3, 700'000'000));        // another name
    rows.push_back(named(QStringLiteral("Small 2026.mkv"), 0, 4, 1000));
    rows.push_back(named(QStringLiteral("small 2026.mkv"), 1, 5, 1000));                     // too small to tell

    SearchResultsModel model;
    model.setResults(rows);
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    QCOMPARE(proxy.rowCount(), 5);
    QCOMPARE(proxy.hiddenCount(), 0);
    QVERIFY(model.isMergedTwin(1));
    const auto twins = model.twinsOf(*model.resultAt(0));
    QCOMPARE(twins.size(), std::size_t(1));
    QCOMPARE(twins.front()->hash, rows[1].hash);
    QVERIFY(model.data(model.index(0, SearchResultsModel::ColFileName), Qt::ToolTipRole).toString().contains(rows[1].fileName));
    QVERIFY(!model.data(model.index(0, SearchResultsModel::ColFileName), Qt::DecorationRole).value<QIcon>().isNull());

    // a twin that arrives later goes into the row too; removing the eD2K row shows it again
    model.setResults({rows[0], rows[2]});
    QCOMPARE(proxy.rowCount(), 2);
    QVERIFY(model.mergeResults({rows[1]}));
    QCOMPARE(proxy.rowCount(), 2);
    model.removeRow(0);
    QCOMPARE(proxy.rowCount(), 2);

    // candidate files off: one row each
    thePrefs.setEd3kCandidates(false);
    model.setResults(rows);
    QCOMPARE(proxy.rowCount(), 6);
    QVERIFY(model.twinsOf(*model.resultAt(0)).empty());

    thePrefs.setEd3kEnabled(ed3k);
    thePrefs.setBtEnabled(bt);
    thePrefs.setEd3kCandidates(cand);
}

// one row for a file of several networks: its sources, the "complete only" box, the filter
// box and the network boxes see the rows merged into it
void tst_MetaSearchGui::mergedRowsCountFilterAndShowAsChildren()
{
    const bool ed3k = thePrefs.ed3kEnabled(), bt = thePrefs.btEnabled(), cand = thePrefs.ed3kCandidates();
    const auto restore = qScopeGuard([&] {
        thePrefs.setEd3kEnabled(ed3k);
        thePrefs.setBtEnabled(bt);
        thePrefs.setEd3kCandidates(cand);
    });
    thePrefs.setEd3kEnabled(true);
    thePrefs.setBtEnabled(true);
    thePrefs.setEd3kCandidates(true);
    std::vector<SearchResultRow> rows;
    rows.push_back(row(QStringLiteral("Some Movie 2026.mkv"), 0));
    rows.back().hash = QString(32, u'A');
    rows.back().fileSize = 700'000'000;
    rows.back().sourceCount = 5;
    rows.back().completeSourceCount = 0;   // nobody has all of it on eD2K
    rows.push_back(row(QStringLiteral("some.movie.2026.1080p.mkv"), 1));
    rows.back().hash = QString(32, u'B');
    rows.back().fileSize = 700'000'000;
    rows.back().sourceCount = 7;
    rows.back().completeSourceCount = 7;

    SearchResultsModel model;
    model.setResults(rows);
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    QCOMPARE(proxy.rowCount(), 1);
    const QModelIndex top = proxy.index(0, 0);
    // the merged row is listed below it, and acts on itself
    QCOMPARE(proxy.rowCount(top), 1);
    const SearchResultRef child = model.resultAt(proxy.mapToSource(proxy.index(0, 0, top)));
    QVERIFY(child);
    QCOMPARE(child.row->hash, rows[1].hash);
    // Availability: both together
    const QModelIndex sources = model.index(0, SearchResultsModel::ColAvailability);
    QCOMPARE(sources.data(Qt::UserRole).toLongLong(), 12);
    QVERIFY(!sources.data(Qt::ToolTipRole).toString().isEmpty());

    // only an indexer has the torrent (may be a private tracker's): no candidate file, a row of its own
    {
        auto own = rows;
        own[1].metaIndexerResult = QStringLiteral("fake/1");
        SearchResultsModel m;
        m.setResults(own);
        QVERIFY(m.twinsOf(*m.resultAt(0)).empty());
        QCOMPARE(m.index(1, SearchResultsModel::ColNetworks).data(SearchResultsModel::FilterRole).toString(), QStringLiteral("Torrent (Indexer)"));
        own[1].metaServers = QCborArray{QCborArray{1, 4661}};   // a server lists it too
        m.setResults(own);
        QCOMPARE(m.twinsOf(*m.resultAt(0)).size(), std::size_t(1));
        QCOMPARE(m.index(1, SearchResultsModel::ColNetworks).data(SearchResultsModel::FilterRole).toString(), QStringLiteral("Torrent (Indexer), Torrent (Server)"));
    }

    // no complete eD2K source, but the torrent has seeders: stays
    proxy.setNetworkFilter({.completeOnly = true});
    QCOMPARE(proxy.rowCount(), 1);
    // without the torrent it goes
    model.setResults({rows[0]});
    QCOMPARE(proxy.rowCount(), 0);
    model.setResults(rows);
    proxy.setNetworkFilter({});
    // torrents not shown: the row stays, its torrent child goes
    proxy.setNetworkFilter({.torrent = false});
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.rowCount(proxy.index(0, 0)), 0);
    proxy.setNetworkFilter({});
    QCOMPARE(proxy.rowCount(proxy.index(0, 0)), 1);

    // the filter box finds the merged row's name
    proxy.setTextFilter({QStringLiteral("1080p")}, SearchResultsModel::ColFileName);
    QCOMPARE(proxy.rowCount(), 1);
    proxy.setTextFilter({QStringLiteral("720p")}, SearchResultsModel::ColFileName);
    QCOMPARE(proxy.rowCount(), 0);
    proxy.setTextFilter({}, SearchResultsModel::ColFileName);

    // "Merge networks" off: a row each, own numbers
    model.setMergeNetworks(false);
    QCOMPARE(proxy.rowCount(), 2);
    QCOMPARE(model.index(0, SearchResultsModel::ColAvailability).data(Qt::UserRole).toLongLong(), 5);
    model.setMergeNetworks(true);
    QCOMPARE(proxy.rowCount(), 1);
}

// an ed3k row that names its MD4 and the eD2K row with that MD4 are one file, whatever the names
void tst_MetaSearchGui::sameMd4IsOneRow()
{
    const bool ed3k = thePrefs.ed3kEnabled(), cand = thePrefs.ed3kCandidates();
    const auto restore = qScopeGuard([&] {
        thePrefs.setEd3kEnabled(ed3k);
        thePrefs.setEd3kCandidates(cand);
    });
    thePrefs.setEd3kEnabled(true);
    thePrefs.setEd3kCandidates(true);
    std::vector<SearchResultRow> rows;
    rows.push_back(row(QStringLiteral("Holiday.mkv"), 7));
    rows.back().hash = QString(32, u'D');
    rows.back().ed3kRoot = QString(64, u'D');
    rows.back().ed3kEd2k = QString(32, u'E');
    rows.back().fileSize = 5'000'000;
    rows.push_back(row(QStringLiteral("quite another name.mkv"), 0));
    rows.back().hash = QString(32, u'E');
    rows.back().fileSize = 5'000'000;
    SearchResultsModel model;
    model.setResults(rows);
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.rowCount(proxy.index(0, 0)), 1);
    // another MD4 is another file
    rows[1].hash = QString(32, u'F');
    model.setResults(rows);
    QCOMPARE(proxy.rowCount(), 2);
}

// an ed3k row takes torrent rows too, and eD2K rows while its MD4 is unknown; Usenet rows never
void tst_MetaSearchGui::ed3kRowTakesTorrentAndEd2kTwins()
{
    const bool ed3k = thePrefs.ed3kEnabled(), bt = thePrefs.btEnabled(), cand = thePrefs.ed3kCandidates(),
               noEd2k = thePrefs.disableEd2k();
    thePrefs.setEd3kEnabled(true);
    thePrefs.setBtEnabled(true);
    thePrefs.setEd3kCandidates(true);
    thePrefs.setDisableEd2k(false);
    const auto named = [](const QString& name, int metaKind, int n, int64_t size) {
        SearchResultRow r = row(name, metaKind);
        r.hash = QStringLiteral("%1").arg(n, 32, 16, QLatin1Char('A'));
        r.fileSize = size;
        if (r.isEd3k())
            r.ed3kRoot = QStringLiteral("%1").arg(n, 64, 16, QLatin1Char('B'));
        return r;
    };
    std::vector<SearchResultRow> rows;
    rows.push_back(named(QStringLiteral("Some Movie 2026.mkv"), 7, 0, 700'000'000));         // ed3k, MD4 unknown
    rows.push_back(named(QStringLiteral("some.movie.2026.1080p.mkv"), 1, 1, 700'000'000));   // torrent
    rows.push_back(named(QStringLiteral("Some.Movie.2026.mkv"), 0, 2, 700'000'000));         // eD2K
    rows.push_back(named(QStringLiteral("some.movie.2026.mkv"), 3, 3, 700'000'000));         // Usenet: no candidates
    rows.push_back(named(QStringLiteral("Other Film 2026.mkv"), 7, 4, 800'000'000));         // ed3k, MD4 known
    rows.back().ed3kEd2k = QStringLiteral("%1").arg(9, 32, 16, QLatin1Char('C'));
    rows.push_back(named(QStringLiteral("other.film.2026.mkv"), 0, 5, 800'000'000));         // eD2K: stays
    rows.push_back(named(QStringLiteral("other.film.2026.x264.mkv"), 2, 6, 800'000'000));    // torrent

    SearchResultsModel model;
    model.setResults(rows);
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    QCOMPARE(proxy.rowCount(), 4);
    QVERIFY(model.isMergedTwin(1));
    QVERIFY(model.isMergedTwin(2));
    QVERIFY(!model.isMergedTwin(3));
    QVERIFY(!model.isMergedTwin(5));
    QVERIFY(model.isMergedTwin(6));
    QCOMPARE(model.twinsOf(*model.resultAt(0)).size(), std::size_t(2));
    const QString tip = model.data(model.index(0, SearchResultsModel::ColFileName), Qt::ToolTipRole).toString();
    QVERIFY(tip.contains(rows[1].fileName) && tip.contains(rows[2].fileName));
    // the known-MD4 ed3k row took the torrent, not its eD2K neighbour
    QCOMPARE(model.twinsOf(*model.resultAt(4)).size(), std::size_t(1));
    QVERIFY(model.twinsOf(*model.resultAt(5)).empty());

    // eD2K off: its rows stay apart, torrents still merge
    thePrefs.setDisableEd2k(true);
    model.setResults(rows);
    QVERIFY(!model.isMergedTwin(2));
    QVERIFY(model.isMergedTwin(1));

    thePrefs.setEd3kEnabled(ed3k);
    thePrefs.setBtEnabled(bt);
    thePrefs.setEd3kCandidates(cand);
    thePrefs.setDisableEd2k(noEd2k);
}

void tst_MetaSearchGui::networkFilterHidesForeignRows()
{
    const auto named = [](const QString& name, int metaKind, int n) {
        SearchResultRow r = row(name, metaKind);
        r.hash = QStringLiteral("%1").arg(n, 32, 16, QLatin1Char('A'));
        return r;
    };
    std::vector<SearchResultRow> rows;
    rows.push_back(named(QStringLiteral("ed2k"), 0, 0));
    rows.push_back(named(QStringLiteral("kadOrigin"), 0, 1));
    rows.back().kadOrigin = true;
    rows.push_back(named(QStringLiteral("ownKad"), 0, 2));
    rows.back().isKad = true;   // our own Kad search, not the server's
    rows.push_back(named(QStringLiteral("btv1"), 1, 3));
    rows.push_back(named(QStringLiteral("btv2"), 2, 4));
    rows.push_back(named(QStringLiteral("nzb"), 3, 5));

    SearchResultsModel model;
    model.setResults(rows);
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);

    const auto shown = [&] {
        QStringList names;
        for (int r = 0; r < proxy.rowCount(); ++r)
            names.append(model.resultAt(proxy.mapToSource(proxy.index(r, 0)).row())->fileName);
        names.sort();
        return names;
    };
    using Filter = SearchResultsProxy::NetworkFilter;
    using namespace Qt::StringLiterals;

    QCOMPARE(proxy.rowCount(), 6);
    QCOMPARE(proxy.hiddenCount(), 0);

    proxy.setNetworkFilter(Filter{.usenet = false});
    QCOMPARE(shown(), QStringList({u"btv1"_s, u"btv2"_s, u"ed2k"_s, u"kadOrigin"_s, u"ownKad"_s}));
    QCOMPARE(proxy.hiddenCount(), 1);

    proxy.setNetworkFilter(Filter{.kad = false});
    QCOMPARE(shown(), QStringList({u"btv1"_s, u"btv2"_s, u"ed2k"_s, u"nzb"_s, u"ownKad"_s}));

    proxy.setNetworkFilter(Filter{.torrent = false});
    QCOMPARE(shown(), QStringList({u"ed2k"_s, u"kadOrigin"_s, u"nzb"_s, u"ownKad"_s}));
    QCOMPARE(proxy.hiddenCount(), 2);

    proxy.setNetworkFilter(Filter{.usenet = false, .kad = false, .torrent = false});
    QCOMPARE(shown(), QStringList({u"ed2k"_s, u"ownKad"_s}));

    // a refresh while filtered: new foreign rows stay hidden
    rows.push_back(named(QStringLiteral("nzb2"), 3, 6));
    rows.push_back(named(QStringLiteral("ed2k2"), 0, 7));
    model.setResults(rows);
    QCOMPARE(shown(), QStringList({u"ed2k"_s, u"ed2k2"_s, u"ownKad"_s}));
    QCOMPARE(proxy.hiddenCount(), 5);

    proxy.setNetworkFilter(Filter{});
    QCOMPARE(proxy.rowCount(), 8);
    QCOMPARE(proxy.hiddenCount(), 0);
}

// Web link sets and link containers: their own badge, filter and size text.
void tst_MetaSearchGui::webAndContainerRows()
{
    std::vector<SearchResultRow> rows;
    rows.push_back(row(QStringLiteral("torrent"), 1));
    rows.push_back(row(QStringLiteral("web"), 5));
    rows.back().hash = QStringLiteral("ED2B0152FFFF1E1B3620ADE2AF9D6E90");
    rows.back().fileSize = 0;
    rows.push_back(row(QStringLiteral("container"), 6));
    rows.back().hash = QStringLiteral("ED2B01600000C0AD674404C49C4C52AC");
    rows.back().fileSize = 0;
    rows.push_back(row(QStringLiteral("magnet"), 1));
    rows.back().hash = QStringLiteral("ED2B01100000AAAD674404C49C4C52AC");
    rows.back().metaFlags = 0x08;
    rows.back().magnet = QStringLiteral("magnet:?xt=urn:btih:abc");
    // an eD2K file a web page offered (FT_META_NETWORK 5): a web row for the filter
    rows.push_back(row(QStringLiteral("webEd2k"), 0));
    rows.back().hash = QStringLiteral("57575757575757575757575757575757");
    rows.back().kadOrigin = true;
    rows.back().webOrigin = true;

    SearchResultsModel model;
    model.setResults(rows);
    const auto icon = [&](int r) {
        return model.data(model.index(r, SearchResultsModel::ColFileName), Qt::DecorationRole)
            .value<QIcon>().pixmap(QSize(34, 16), 2).toImage();
    };
    QVERIFY(icon(1) != icon(0));   // Web.ico, not the torrent badge
    QVERIFY(icon(2) != icon(1));   // the container's own icon
    QVERIFY(icon(3) == icon(0));   // a magnet is a torrent
    QVERIFY(!QIcon(QStringLiteral(":/icons/Container.ico")).isNull());
    QVERIFY(!QIcon(QStringLiteral(":/icons/WebEd2k.ico")).isNull());
    QVERIFY(icon(4) != icon(1));   // not the link set's plain globe

    const auto size = [&](int r) { return model.index(r, SearchResultsModel::ColSize).data().toString(); };
    QCOMPARE(size(1), SearchResultsModel::tr("Stream"));
    QCOMPARE(size(2), QString());
    QVERIFY(!size(0).isEmpty());

    QVERIFY(model.resultAt(1)->isWeb() && model.resultAt(2)->isContainer());
    QVERIFY(model.resultAt(3)->isMagnetOnly() && !model.resultAt(0)->isMagnetOnly());
    QCOMPARE(model.resultAt(3)->magnetLink(), QStringLiteral("magnet:?xt=urn:btih:abc"));
    QVERIFY(model.resultAt(1)->ed2kLink().isEmpty());

    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    QCOMPARE(proxy.rowCount(), 5);
    proxy.setNetworkFilter(SearchResultsProxy::NetworkFilter{.web = false});
    QCOMPARE(proxy.rowCount(), 2);   // the torrent and the magnet stay
    proxy.setNetworkFilter(SearchResultsProxy::NetworkFilter{.kad = false});
    QCOMPARE(proxy.rowCount(), 5);   // the web page's file is the web's, not Kad's
    proxy.setNetworkFilter(SearchResultsProxy::NetworkFilter{.torrent = false});
    QCOMPARE(proxy.rowCount(), 3);
}

namespace {

/// @p n links with names far wider than the dialog.
QCborMap longNamedLinks(int n)
{
    QCborArray links;
    for (int i = 0; i < n; ++i)
        links.append(QCborMap{{QStringLiteral("url"), QStringLiteral("https://a.test/f/%1").arg(i)},
                              {QStringLiteral("file"), i},
                              {QStringLiteral("name"), QStringLiteral("SITE.TEST-1075%1_%2.mp4").arg(i).arg(QString(160, u'x'))},
                              {QStringLiteral("size"), 4'050'000'000LL},
                              {QStringLiteral("hoster"), QStringLiteral("hoster.test")}});
    return QCborMap{{QStringLiteral("title"), QStringLiteral("Pack")}, {QStringLiteral("links"), links}};
}

enum WebCol { WebFile, WebName, WebSize, WebHoster, WebStatus, WebAccount, WebLink };

} // namespace

void tst_MetaSearchGui::webLinksDialog_longNamesLeaveStatusInView()
{
    QVERIFY(!theUiState.hasHeaderState(QStringLiteral("webLinks")));
    WebLinksDialog dlg(QStringLiteral("row"), longNamedLinks(8), {}, QStringLiteral("row.txt"), nullptr);
    auto* list = dlg.findChild<QTreeWidget*>(QStringLiteral("webLinks"));
    QVERIFY(list);
    dlg.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dlg));
    auto* hdr = list->header();
    // the name is cut so the other columns fit (Status too, while links get checked)
    QVERIFY(hdr->sectionSize(WebName) < 160 * list->fontMetrics().averageCharWidth());
    QVERIFY(hdr->sectionViewportPosition(WebHoster) + hdr->sectionSize(WebHoster) <= list->viewport()->width());
    shoot(&dlg, QStringLiteral("web-links-long.png"));
}

void tst_MetaSearchGui::webLinksDialog_keepsColumnLayout()
{
    const QString key = QStringLiteral("webLinks");
    {
        WebLinksDialog dlg(QStringLiteral("row"), longNamedLinks(2), {}, QStringLiteral("row.txt"), nullptr);
        auto* list = dlg.findChild<QTreeWidget*>(QStringLiteral("webLinks"));
        QVERIFY(list->isColumnHidden(WebStatus));   // no checks without IPC
        QVERIFY(list->header()->sectionsMovable());
        list->header()->resizeSection(WebSize, 123);
        list->header()->moveSection(list->header()->visualIndex(WebHoster), 1);
        list->setColumnHidden(WebLink, true);
    }
    // Status/Account were hidden for lack of data only: stored as shown, Link as hidden
    {
        ListTreeWidget probe;
        probe.setColumnCount(7);
        probe.bindColumns(key);
        QVERIFY(!probe.isColumnHidden(WebStatus));
        QVERIFY(!probe.isColumnHidden(WebAccount));
        QVERIFY(probe.isColumnHidden(WebLink));
    }
    WebLinksDialog dlg(QStringLiteral("row"), longNamedLinks(2), {}, QStringLiteral("row.txt"), nullptr);
    auto* list = dlg.findChild<QTreeWidget*>(QStringLiteral("webLinks"));
    QCOMPARE(list->header()->sectionSize(WebSize), 123);
    QCOMPARE(list->header()->visualIndex(WebHoster), 1);
    QVERIFY(list->isColumnHidden(WebLink));
}

void tst_MetaSearchGui::webLinksDialog_listsAndCopies()
{
    const QCborArray links{
        QCborMap{{QStringLiteral("url"), QStringLiteral("https://a.test/f/1")}, {QStringLiteral("file"), 0},
                 {QStringLiteral("name"), QStringLiteral("part1.rar")}, {QStringLiteral("size"), 1048576},
                 {QStringLiteral("hoster"), QStringLiteral("a")}},
        QCborMap{{QStringLiteral("url"), QStringLiteral("https://b.test/f/1")}, {QStringLiteral("file"), 0},
                 {QStringLiteral("hoster"), QStringLiteral("b")}},
    };
    const QCborMap map{{QStringLiteral("title"), QStringLiteral("Some Release")},
                       {QStringLiteral("protected"), true},
                       {QStringLiteral("links"), links}};
    WebLinksDialog dlg(QStringLiteral("row"), map, "https://a.test/f/1\r\n", QStringLiteral("row.txt"), nullptr);
    QVERIFY(dlg.windowTitle().contains(QStringLiteral("Some Release")));
    QVERIFY(visibleChild<QLabel>(&dlg, [](QLabel* l) { return l->text().contains(u"password"); }));

    auto* list = dlg.findChild<QTreeWidget*>(QStringLiteral("webLinks"));
    QVERIFY(list);
    QCOMPARE(list->topLevelItemCount(), 2);
    QCOMPARE(list->topLevelItem(0)->text(list->columnCount() - 1), QStringLiteral("https://a.test/f/1"));
    QCOMPARE(list->topLevelItem(0)->text(0), QStringLiteral("1"));   // file numbers count from 1
    QVERIFY(!dlg.findChild<QLabel*>(QStringLiteral("onionNote")));   // no onion link, no Tor hint
    QVERIFY(list->topLevelItem(1)->text(2).isEmpty());                // no size hint

    auto* copy = visibleChild<QPushButton>(&dlg, [](QPushButton* b) { return b->text() == WebLinksDialog::tr("Copy Links"); });
    QVERIFY(copy);
    QCOMPARE(list->topLevelItem(0)->checkState(0), Qt::Checked);   // all checked to start
    copy->click();
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("https://a.test/f/1\nhttps://b.test/f/1"));
    list->topLevelItem(0)->setCheckState(0, Qt::Unchecked);
    copy->click();   // the checked links only
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("https://b.test/f/1"));
    list->topLevelItem(1)->setCheckState(0, Qt::Unchecked);
    QVERIFY(!copy->isEnabled());   // nothing checked
    list->topLevelItem(1)->setCheckState(0, Qt::Checked);
    shoot(&dlg, QStringLiteral("web-links.png"));
}

void tst_MetaSearchGui::webLinksDialog_listsOnionLinks()
{
    const QString onion = QStringLiteral("http://abcdefghijklmnopqrstuvwxyz234567abcdefghijklmnopqrstuvwx.onion/f/ccc1");
    const QCborMap map{{QStringLiteral("title"), QStringLiteral("Hidden Release")},
                       {QStringLiteral("links"), QCborArray{QCborMap{{QStringLiteral("url"), onion},
                                                                     {QStringLiteral("file"), 0},
                                                                     {QStringLiteral("hoster"), QStringLiteral("onionhost")}}}}};
    WebLinksDialog dlg(QStringLiteral("row"), map, onion.toUtf8() + "\r\n", QStringLiteral("row.txt"), nullptr);

    auto* list = dlg.findChild<QTreeWidget*>(QStringLiteral("webLinks"));
    QVERIFY(list);
    QCOMPARE(list->topLevelItemCount(), 1);
    QCOMPARE(list->topLevelItem(0)->text(list->columnCount() - 1), onion);
    QCOMPARE(list->topLevelItem(0)->text(3), QStringLiteral("onionhost"));
    QVERIFY(QUrl(onion, QUrl::StrictMode).isValid());   // what Open in Browser hands on
    auto* note = dlg.findChild<QLabel*>(QStringLiteral("onionNote"));
    QVERIFY(note);
    QVERIFY(note->text().contains(u"Tor Browser"));

    auto* copy = visibleChild<QPushButton>(&dlg, [](QPushButton* b) { return b->text() == WebLinksDialog::tr("Copy Links"); });
    QVERIFY(copy);
    copy->click();
    QCOMPARE(QApplication::clipboard()->text(), onion);
    shoot(&dlg, QStringLiteral("web-links-onion.png"));
}

void tst_MetaSearchGui::webLinksDialog_downloadLabelAndMenu()
{
    QList<QStringList> sent;
    QString sentPackage;
    Ed2kLinkImporter::setHosterLinkHandler([&sent, &sentPackage](const QList<QStringList>& files,
                                                                 const QString& package, QWidget*) {
                                               sent = files;
                                               sentPackage = package;
                                           },
                                           [] { return true; });
    const auto link = [](const QString& url, int file) {
        return QCborMap{{QStringLiteral("url"), url}, {QStringLiteral("file"), file}, {QStringLiteral("hoster"), QStringLiteral("a")}};
    };
    const auto button = [](QDialog& d) {
        return visibleChild<QPushButton>(&d, [](QPushButton* b) { return b->text().startsWith(WebLinksDialog::tr("Download")); });
    };
    {
        // one link: plain Download
        const QCborMap one{{QStringLiteral("links"), QCborArray{link(QStringLiteral("https://a.test/1"), 0)}}};
        WebLinksDialog dlg(QStringLiteral("row"), one, {}, QStringLiteral("row.txt"), nullptr);
        auto* b = button(dlg);
        QVERIFY(b);
        QCOMPARE(b->text(), WebLinksDialog::tr("Download"));
    }
    const QCborMap three{{QStringLiteral("links"), QCborArray{link(QStringLiteral("https://a.test/1"), 0),
                                                               link(QStringLiteral("https://b.test/1"), 0),
                                                               link(QStringLiteral("https://a.test/2"), 1)}}};
    WebLinksDialog dlg(QStringLiteral("row"), three, {}, QStringLiteral("row.txt"), nullptr);
    auto* b = button(dlg);
    QVERIFY(b);
    QCOMPARE(b->text(), WebLinksDialog::tr("Download (all)"));
    auto* list = dlg.findChild<QTreeWidget*>(QStringLiteral("webLinks"));
    QVERIFY(list);
    list->topLevelItem(1)->setCheckState(0, Qt::Unchecked);
    QCOMPARE(b->text(), WebLinksDialog::tr("Download (%1)").arg(2));

    // the menu: Download (bold, an icon), Copy Link(s), then Check / Uncheck Selected
    QStringList texts;
    QString bold;
    bool downloadIcon = false;
    QTimer::singleShot(50, [&] {
        auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        if (!menu)
            return;
        for (QAction* a : menu->actions()) {
            if (a->isSeparator())
                continue;
            texts << a->text();
            if (a->text() == WebLinksDialog::tr("Download"))
                downloadIcon = !a->icon().isNull();
        }
        if (menu->defaultAction())
            bold = menu->defaultAction()->text();
        // Uncheck Selected: the right-clicked row 0
        menu->actions().last()->trigger();
        menu->close();
    });
    const QRect r = list->visualItemRect(list->topLevelItem(0));
    QMetaObject::invokeMethod(list, "customContextMenuRequested", Q_ARG(QPoint, r.center()));
    QCOMPARE(texts, (QStringList{WebLinksDialog::tr("Download"), WebLinksDialog::tr("Copy Link(s)"),
                                 WebLinksDialog::tr("Check Selected"), WebLinksDialog::tr("Uncheck Selected")}));
    QVERIFY(downloadIcon);
    QCOMPARE(bold, WebLinksDialog::tr("Download"));
    QCOMPARE(list->topLevelItem(0)->checkState(0), Qt::Unchecked);
    QCOMPARE(b->text(), WebLinksDialog::tr("Download (%1)").arg(1));

    // Select All checks every link again
    auto* all = visibleChild<QPushButton>(&dlg, [](QPushButton* p) {
        return p->text() == QCoreApplication::translate("FileCheckButtons", "Select All");
    });
    QVERIFY(all);
    all->click();
    QCOMPARE(b->text(), WebLinksDialog::tr("Download (all)"));
    auto* none = visibleChild<QPushButton>(&dlg, [](QPushButton* p) {
        return p->text() == QCoreApplication::translate("FileCheckButtons", "Select None");
    });
    QVERIFY(none);
    none->click();
    QVERIFY(!b->isEnabled());

    // Download takes the checked links: file 2 only
    list->topLevelItem(2)->setCheckState(0, Qt::Checked);
    b->click();
    QCOMPARE(sent, (QList<QStringList>{{QStringLiteral("https://a.test/2")}}));
    QCOMPARE(sentPackage, QStringLiteral("row"));   // the row's name is the package, even for one file
    Ed2kLinkImporter::setHosterLinkHandler({}, {});
}

namespace {

/// An eD2K file found under two names.
SearchResultRow twoNames(const QString& hash, const QString& best, const QString& other)
{
    SearchResultRow r;
    r.hash = hash;
    r.fileName = best;
    r.fileSize = 1000;
    r.sourceCount = 12;
    SearchChildRow a;
    a.fileName = best;
    a.sourceCount = 9;
    a.aichHash = QStringLiteral("AICHA");
    SearchChildRow b;
    b.fileName = other;
    b.sourceCount = 3;
    b.directory = QStringLiteral("dir");
    r.children = {a, b};
    return r;
}

} // namespace

void tst_MetaSearchGui::networksColumnNamesWhatFoundARow()
{
    std::vector<SearchResultRow> rows(8);
    for (size_t i = 0; i < rows.size(); ++i) {
        rows[i].hash = QString::number(i).repeated(32);
        rows[i].fileName = QStringLiteral("f%1.bin").arg(i);
        rows[i].fileSize = 1000 + int64_t(i);
    }
    rows[0].origins = SearchFile::OriginServer | SearchFile::OriginGlobal;
    rows[1].isKad = true;
    rows[2].origins = SearchFile::OriginServer;
    rows[2].kadOrigin = true;
    rows[3].metaKind = 1;
    rows[4].metaKind = 3;
    rows[5].metaKind = 5;
    rows[6].metaKind = 7;
    rows[7].origins = SearchFile::OriginClient;
    SearchResultsModel model;
    model.setResults(rows);
    QStringList shown;
    for (int i = 0; i < model.rowCount(); ++i)
        shown << model.index(i, SearchResultsModel::ColNetworks).data(SearchResultsModel::FilterRole).toString();
    // icons in the cell; names with the Display option
    const QModelIndex cell = model.index(0, SearchResultsModel::ColNetworks);
    QCOMPARE(cell.data().toString(), QString());
    QVERIFY(!cell.data(Qt::DecorationRole).value<QIcon>().isNull());
    QCOMPARE(cell.data(Qt::ToolTipRole).toString(), shown.first());
    thePrefs.setShowNetworkNames(true);
    const auto restore = qScopeGuard([] { thePrefs.setShowNetworkNames(false); });
    QCOMPARE(cell.data().toString(), shown.first());
    QVERIFY(!cell.data(Qt::DecorationRole).isValid());
    QCOMPARE(shown, (QStringList{QStringLiteral("Ed2k Server, Ed2k Global"), QStringLiteral("Kad Network"),
                                 QStringLiteral("Kad (Server)"), QStringLiteral("Torrent (Server)"),
                                 QStringLiteral("Usenet (Server)"), QStringLiteral("Web (Server)"),
                                 QStringLiteral("ed3k"), QStringLiteral("eD2K Client")}));
}

void tst_MetaSearchGui::audioColumnShowsFlagsOnce()
{
    std::vector<SearchResultRow> rows(4);
    for (size_t i = 0; i < rows.size(); ++i) {
        rows[i].hash = QString::number(i).repeated(32);
        rows[i].fileName = QStringLiteral("f%1.mkv").arg(i);
        rows[i].fileType = QStringLiteral("Video");
        rows[i].fileSize = 1000 + int64_t(i);
    }
    rows[0].audioLanguages = {QStringLiteral("fr"), QStringLiteral("en"), QStringLiteral("nb"), QStringLiteral("nn")};
    rows[1].audioLanguages = {QStringLiteral("ar"), QStringLiteral("es-419"), QStringLiteral("de")};
    rows[1].audioLanguagesOwn = true;
    rows[3].fileType = QStringLiteral("Doc");
    SearchResultsModel model;
    model.setResults(rows);
    const auto cell = [&model](int row) { return model.index(row, SearchResultsModel::ColAudioLanguages); };
    const auto flags = [&cell](int row) {
        const auto icon = cell(row).data(Qt::DecorationRole).value<QIcon>();
        return icon.isNull() ? 0 : (icon.availableSizes().constFirst().width() + 2) / 20;
    };
    QCOMPARE(flags(0), 3);   // both Norwegian: one flag
    QCOMPARE(cell(0).data().toString(), QString());
    QVERIFY(cell(0).data(Qt::AccessibleTextRole).toString().startsWith(QStringLiteral("French, English, ")));
    QVERIFY(cell(0).data(SearchResultsModel::FilterRole).toString().contains(QStringLiteral("French")));
    // no one country: a label
    QCOMPARE(flags(1), 1);
    QCOMPARE(cell(1).data().toString(), QStringLiteral("AR · ES-419"));
    QVERIFY(cell(1).data(Qt::ToolTipRole).toString() != cell(0).data(Qt::ToolTipRole).toString());
    // unknown: an empty cell, said in the tooltip of media files only
    QCOMPARE(flags(2), 0);
    QCOMPARE(cell(2).data().toString(), QString());
    QVERIFY(!cell(2).data(Qt::ToolTipRole).toString().isEmpty());
    QVERIFY(cell(3).data(Qt::ToolTipRole).toString().isEmpty());
    // flags off: all as text
    CountryFlags::setSettings(false);
    const auto restore = qScopeGuard([] { CountryFlags::setSettings(true); });
    QCOMPARE(flags(0), 0);
    QCOMPARE(cell(0).data().toString(), QStringLiteral("FR · EN · NB · NN"));
}

void tst_MetaSearchGui::alternativeNamesAreChildRows()
{
    // MFC SearchListCtrl.cpp:1151-1210, 1541-1654. The list used to be flat: the
    // other names a file goes by were dropped on the way to the GUI.
    SearchResultsModel model;
    model.setResults({twoNames(QStringLiteral("AAAA"), QStringLiteral("good.avi"),
                               QStringLiteral("other name.avi"))});

    const QModelIndex file = model.index(0, 0);
    QCOMPARE(model.rowCount(), 1);
    QCOMPARE(model.rowCount(file), 2);
    QCOMPARE(model.resultCount(), 1);   // names are not results

    const auto cell = [&](int row, int column) {
        return model.index(row, column, file).data().toString();
    };
    QCOMPARE(cell(1, SearchResultsModel::ColFileName), QStringLiteral("other name.avi"));
    QCOMPARE(cell(1, SearchResultsModel::ColAvailability), QStringLiteral("3"));
    QCOMPARE(cell(1, SearchResultsModel::ColFolder), QStringLiteral("dir"));
    QCOMPARE(cell(0, SearchResultsModel::ColAichHash), QStringLiteral("AICHA"));
    // MFC leaves these blank on a name row
    QCOMPARE(cell(1, SearchResultsModel::ColSize), QString());
    QCOMPARE(cell(1, SearchResultsModel::ColComplete), QString());
    QCOMPARE(cell(1, SearchResultsModel::ColType), QString());
    QCOMPARE(cell(1, SearchResultsModel::ColFileID), QString());

    // A name row acts on its file, under that name
    const SearchResultRef ref = model.resultAt(model.index(1, 0, file));
    QVERIFY(ref);
    QCOMPARE(ref.row->hash, QStringLiteral("AAAA"));
    QCOMPARE(ref.fileName(), QStringLiteral("other name.avi"));
    QVERIFY(ref.row->ed2kLink(ref.fileName()).contains(QStringLiteral("other%20name.avi")));
    QVERIFY(model.index(1, 0, file).data(SearchResultsModel::ChildRole).toBool());
    QVERIFY(!file.data(SearchResultsModel::ChildRole).toBool());
    QCOMPARE(model.parent(model.index(1, 0, file)), file);
}

void tst_MetaSearchGui::usenetParRowsGoUnderTheirFile()
{
    // A server lists each file of an NZB: the PAR2 rows go under the release's main
    // row, as the Usenet queue shows them under their NZB.
    const auto usenet = [](const QString& release, const QString& index, const QString& name, int64_t size) {
        SearchResultRow r = row(name, 3);
        r.hash = QStringLiteral("ED2B0310") + index + release;   // file index, release digest
        r.fileSize = size;
        return r;
    };
    const QString relA = QStringLiteral("AAAAAAAAAAAAAAAAAAAA");
    const QString relB = QStringLiteral("BBBBBBBBBBBBBBBBBBBB");
    std::vector<SearchResultRow> rows{
        usenet(relA, QStringLiteral("0000"), QStringLiteral("Movie.mkv"), 4'000'000'000),
        usenet(relA, QStringLiteral("0100"), QStringLiteral("Movie.par2"), 40'000),
        usenet(relA, QStringLiteral("0200"), QStringLiteral("Movie.vol00+01.par2"), 2'000'000),
        usenet(relA, QStringLiteral("0300"), QStringLiteral("Movie.vol01+02.par2"), 4'000'000),
        // a release of PAR2 files only, under the index PAR2
        usenet(relB, QStringLiteral("0000"), QStringLiteral("Other.par2"), 40'000),
        usenet(relB, QStringLiteral("0100"), QStringLiteral("Other.vol00+01.par2"), 2'000'000),
        row(QStringLiteral("eD2K.par2"), 0),
    };
    rows.back().hash = QStringLiteral("CCCC");
    SearchResultsModel model;
    model.setResults(std::move(rows));
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);

    QCOMPARE(model.groupedRowCount(), 4);
    QCOMPARE(proxy.rowCount(), 3);   // Movie.mkv, Other.par2, eD2K.par2
    QCOMPARE(proxy.hiddenCount(), 0);
    const QModelIndex movie = model.index(0, 0);
    QCOMPARE(model.rowCount(movie), 3);
    QCOMPARE(model.rowCount(model.index(4, 0)), 1);
    QCOMPARE(model.rowCount(model.index(6, 0)), 0);   // not Usenet: left alone

    // a PAR2 child row is its file: full cells, acts on its own row
    const QModelIndex par = model.index(0, SearchResultsModel::ColSize, movie);
    QVERIFY(!par.data().toString().isEmpty());
    const SearchResultRef ref = model.resultAt(par);
    QVERIFY(ref && !ref.child);
    QCOMPARE(ref.row->fileName, QStringLiteral("Movie.par2"));
    QCOMPARE(model.linkedChildSourceRow(par), 1);
    QCOMPARE(model.linkedRows(0), (QList<int>{1, 2, 3}));

    // sorted by name under the file, index first
    proxy.sort(SearchResultsModel::ColSize, Qt::DescendingOrder);
    const QModelIndex movieP = proxy.mapFromSource(movie);
    QCOMPARE(proxy.index(0, 0, movieP).data().toString(), QStringLiteral("Movie.par2"));

    // a child follows its row's updates
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    model.setKnownType(2, 2);
    QVERIFY(std::ranges::any_of(changed, [&](const QList<QVariant>& args) {
        return args.at(0).toModelIndex().parent() == movie;
    }));

    // the main file leaves: its PAR2 rows go under the next owner, the index PAR2
    model.removeRow(0);
    QCOMPARE(model.groupedRowCount(), 3);
    QCOMPARE(model.resultAt(0)->fileName, QStringLiteral("Movie.par2"));
    QCOMPARE(model.rowCount(model.index(0, 0)), 2);
    QCOMPARE(proxy.rowCount(), 3);
}

void tst_MetaSearchGui::refreshKeepsExpansionAndSelection()
{
    // The list is refetched while a search runs. A reset per refetch would collapse
    // every expanded file and drop the selection under the user's hand.
    const auto snapshot = [](int extraSources) {
        std::vector<SearchResultRow> v;
        v.push_back(twoNames(QStringLiteral("AAAA"), QStringLiteral("a.avi"), QStringLiteral("a2.avi")));
        v.push_back(twoNames(QStringLiteral("BBBB"), QStringLiteral("b.avi"), QStringLiteral("b2.avi")));
        v[1].sourceCount += extraSources;
        return v;
    };

    SearchResultsModel model;
    model.setResults(snapshot(0));
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    QTreeView view;
    view.setModel(&proxy);
    view.setSelectionBehavior(QAbstractItemView::SelectRows);

    const QModelIndex fileB = proxy.mapFromSource(model.index(1, 0));
    view.expand(fileB);
    const QModelIndex name = proxy.index(1, 0, fileB);
    view.selectionModel()->select(name, QItemSelectionModel::Select | QItemSelectionModel::Rows);

    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    auto next = snapshot(5);
    SearchResultRow added;
    added.hash = QStringLiteral("CCCC");
    added.fileName = QStringLiteral("c.avi");
    next.insert(next.begin(), added);   // arrives ahead of the others
    model.setResults(std::move(next));

    QCOMPARE(resets.count(), 0);
    QCOMPARE(model.rowCount(), 3);
    const QModelIndex fileBNow = proxy.mapFromSource(model.index(1, 0));
    QCOMPARE(model.resultAt(1)->sourceCount, qint64(17));   // updated in place
    QVERIFY(view.isExpanded(fileBNow));
    const QModelIndexList selected = view.selectionModel()->selectedRows();
    QCOMPARE(selected.size(), 1);
    QCOMPARE(selected.first().data().toString(), QStringLiteral("b2.avi"));

    // A name that is gone leaves; the file stays
    auto fewer = snapshot(0);
    fewer[1].children.pop_back();
    model.setResults(std::move(fewer));
    QCOMPARE(model.rowCount(), 2);
    QCOMPARE(model.rowCount(model.index(1, 0)), 1);
}

void tst_MetaSearchGui::mergeTouchesOnlyTheChangedRows()
{
    // While a search runs only the changed files arrive. A dataChanged over the
    // whole list per refresh is what froze the window during a Kad search.
    SearchResultsModel model;
    std::vector<SearchResultRow> rows;
    rows.push_back(twoNames(QStringLiteral("AAAA"), QStringLiteral("a.avi"), QStringLiteral("a2.avi")));
    rows.push_back(twoNames(QStringLiteral("BBBB"), QStringLiteral("b.avi"), QStringLiteral("b2.avi")));
    rows.push_back(twoNames(QStringLiteral("CCCC"), QStringLiteral("c.avi"), QStringLiteral("c2.avi")));
    model.setResults(std::move(rows));
    const qint64 sourcesA = model.resultAt(0)->sourceCount;

    QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);

    SearchResultRow update = twoNames(QStringLiteral("BBBB"), QStringLiteral("b.avi"), QStringLiteral("b2.avi"));
    update.sourceCount += 7;
    SearchResultRow fresh;
    fresh.hash = QStringLiteral("DDDD");
    fresh.fileName = QStringLiteral("d.avi");
    const qint64 sourcesB = update.sourceCount;
    QVERIFY(model.mergeResults({update, fresh}));

    QCOMPARE(resets.count(), 0);
    QCOMPARE(model.rowCount(), 4);
    QCOMPARE(model.resultAt(1)->sourceCount, sourcesB);
    QCOMPARE(model.resultAt(0)->sourceCount, sourcesA);
    QCOMPARE(model.hashAt(3), QStringLiteral("DDDD"));
    QCOMPARE(model.rowCount(model.index(1, 0)), 2);   // its names are still there

    // No top-level dataChanged reaches a row other than BBBB's
    for (const auto& call : changed) {
        const auto topLeft = call.at(0).toModelIndex();
        const auto bottomRight = call.at(1).toModelIndex();
        if (topLeft.parent().isValid())
            QCOMPARE(topLeft.parent().row(), 1);
        else {
            QCOMPARE(topLeft.row(), 1);
            QCOMPARE(bottomRight.row(), 1);
        }
    }
    QCOMPARE(inserted.count(), 1);

    // Nothing changed: nothing is signalled
    changed.clear();
    QVERIFY(model.mergeResults({}));
    QCOMPARE(changed.count(), 0);
}

void tst_MetaSearchGui::namesStayUnderTheirFileAndSpamStaysLast()
{
    // MFC CompareChild / Compare (SearchListCtrl.cpp:604-629)
    std::vector<SearchResultRow> rows;
    rows.push_back(twoNames(QStringLiteral("AAAA"), QStringLiteral("mmm.avi"), QStringLiteral("zzz.avi")));
    SearchResultRow spam;
    spam.hash = QStringLiteral("BBBB");
    spam.fileName = QStringLiteral("aaa spam.avi");
    spam.sourceCount = 500;
    spam.isSpam = true;
    rows.push_back(spam);
    SearchResultRow plain;
    plain.hash = QStringLiteral("CCCC");
    plain.fileName = QStringLiteral("bbb.avi");
    plain.sourceCount = 1;
    rows.push_back(plain);

    const bool hadFilter = thePrefs.enableSearchResultFilter();
    thePrefs.setEnableSearchResultFilter(true);

    SearchResultsModel model;
    model.setResults(rows);
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    const auto top = [&proxy] {
        QStringList out;
        for (int r = 0; r < proxy.rowCount(); ++r)
            out << proxy.index(r, 0).data().toString();
        return out;
    };
    using namespace Qt::StringLiterals;

    proxy.sort(SearchResultsModel::ColFileName, Qt::AscendingOrder);
    QCOMPARE(top(), QStringList({u"bbb.avi"_s, u"mmm.avi"_s, u"aaa spam.avi"_s}));
    proxy.sort(SearchResultsModel::ColFileName, Qt::DescendingOrder);
    QCOMPARE(top(), QStringList({u"mmm.avi"_s, u"bbb.avi"_s, u"aaa spam.avi"_s}));

    // Names: most available first unless the column is the name
    proxy.sort(SearchResultsModel::ColSize, Qt::AscendingOrder);
    const QModelIndex file = proxy.mapFromSource(model.index(0, 0));
    QCOMPARE(proxy.rowCount(file), 2);
    QCOMPARE(proxy.index(0, 0, file).data().toString(), QStringLiteral("mmm.avi"));   // 9 sources
    proxy.sort(SearchResultsModel::ColFileName, Qt::DescendingOrder);
    QCOMPARE(proxy.index(0, 0, proxy.mapFromSource(model.index(0, 0))).data().toString(),
             QStringLiteral("zzz.avi"));

    thePrefs.setEnableSearchResultFilter(hadFilter);
}

void tst_MetaSearchGui::filterBoxFollowsMfc()
{
    // MFC CSearchListCtrl::IsFilteredOut (SearchListCtrl.cpp:1721-1744)
    using namespace Qt::StringLiterals;
    QCOMPARE(FilterEdit::tokens(u"  linux  -  -beta iso "_s), QStringList({u"linux"_s, u"-beta"_s, u"iso"_s}));
    QVERIFY(FilterEdit::matches({u"LINUX"_s, u"iso"_s}, u"Some.Linux.ISO"_s));
    QVERIFY(!FilterEdit::matches({u"linux"_s, u"-iso"_s}, u"Some.Linux.ISO"_s));
    QVERIFY(FilterEdit::matches({u"-beta"_s}, u"Some.Linux.ISO"_s));
    QVERIFY(FilterEdit::matches({}, u"anything"_s));

    std::vector<SearchResultRow> rows;
    rows.push_back(twoNames(QStringLiteral("AAAA"), QStringLiteral("linux.iso"), QStringLiteral("holiday.iso")));
    SearchResultRow other;
    other.hash = QStringLiteral("BBBB");
    other.fileName = QStringLiteral("holiday.avi");
    other.fileType = QStringLiteral("Video");
    rows.push_back(other);

    SearchResultsModel model;
    model.setResults(rows);
    SearchResultsProxy proxy;
    proxy.setSourceModel(&model);

    proxy.setTextFilter({u"linux"_s}, SearchResultsModel::ColFileName);
    QCOMPARE(proxy.rowCount(), 1);
    // Files only: the one that stays keeps every name, also the one not matching
    QCOMPARE(proxy.rowCount(proxy.index(0, 0)), 2);

    // The column's text as shown, so "Video" and not a token
    proxy.setTextFilter({u"video"_s}, SearchResultsModel::ColType);
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, 0).data().toString(), QStringLiteral("holiday.avi"));

    proxy.setTextFilter({}, 0);
    QCOMPARE(proxy.rowCount(), 2);
}

void tst_MetaSearchGui::searchCellsFollowMfc()
{
    SearchResultRow archive;
    archive.hash = QStringLiteral("0123456789ABCDEF0123456789ABCDEF");
    archive.fileName = QStringLiteral("stuff.zip");
    archive.fileType = QStringLiteral("Pro");     // archives are published as programs
    archive.sourceCount = 7;
    archive.clientCount = 2;
    archive.bitrate = 128;
    archive.directory = QStringLiteral("Shared/Stuff");
    archive.aichHash = QStringLiteral("AICHROOT");
    SearchResultRow picture;
    picture.hash = QStringLiteral("1123456789ABCDEF0123456789ABCDEF");
    picture.fileName = QStringLiteral("photo.jpg");
    picture.fileType = QStringLiteral("Image");
    picture.isKad = true;
    picture.kadPublishers = 4;
    SearchResultRow program;
    program.hash = QStringLiteral("2123456789ABCDEF0123456789ABCDEF");
    program.fileName = QStringLiteral("setup.exe");
    program.fileType = QStringLiteral("Pro");

    SearchResultsModel model;
    model.setResults({archive, picture, program});
    const auto cell = [&model](int row, int column) { return model.index(row, column).data().toString(); };

    // MFC GetFileTypeDisplayStrFromED2KFileType; the cells showed "Pro" and "Image"
    QCOMPARE(cell(0, SearchResultsModel::ColType), QStringLiteral("Archive"));
    QCOMPARE(cell(1, SearchResultsModel::ColType), QStringLiteral("Picture"));
    QCOMPARE(cell(2, SearchResultsModel::ColType), QStringLiteral("Program"));
    QCOMPARE(cell(0, SearchResultsModel::ColBitrate), QStringLiteral("128 Kbit/s"));

    // The three columns MFC keeps hidden by default
    QCOMPARE(cell(0, SearchResultsModel::ColFileID), archive.hash);
    QCOMPARE(cell(0, SearchResultsModel::ColFolder), QStringLiteral("Shared/Stuff"));
    QCOMPARE(cell(0, SearchResultsModel::ColAichHash), QStringLiteral("AICHROOT"));
    QCOMPARE(model.headerData(SearchResultsModel::ColFileID, Qt::Horizontal).toString(),
             QStringLiteral("File ID"));

    // Availability: the bare count, and what stands behind it in advanced mode
    const bool ext = thePrefs.showExtControls();
    thePrefs.setShowExtControls(false);
    QCOMPARE(cell(0, SearchResultsModel::ColAvailability), QStringLiteral("7"));
    QCOMPARE(cell(2, SearchResultsModel::ColAvailability), QStringLiteral("0"));
    thePrefs.setShowExtControls(true);
    QCOMPARE(cell(0, SearchResultsModel::ColAvailability), QStringLiteral("7 (2)"));   // clients
    QCOMPARE(cell(1, SearchResultsModel::ColAvailability), QStringLiteral("0 (4)"));   // publishers
    thePrefs.setShowExtControls(ext);
}

QTEST_MAIN(tst_MetaSearchGui)
#include "tst_MetaSearchGui.moc"
