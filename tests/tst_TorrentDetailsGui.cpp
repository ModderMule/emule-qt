/// @file tst_TorrentDetailsGui.cpp
/// @brief The Torrents tab's state filter, the Peers/Trackers/Files pane and the
/// Info/Activity/Options inspector, off hand-built rows and GetTorrentDetails maps.

#include "controls/TorrentFilterProxy.h"
#include "controls/TorrentListModel.h"
#include "controls/TorrentFilesView.h"
#include "controls/TorrentListsPane.h"
#include "controls/CheckComboBox.h"
#include "controls/TorrentPieceGrid.h"
#include "controls/TorrentProgressDelegate.h"
#include "controls/TorrentOptionsForm.h"
#include "dialogs/EditTrackersDialog.h"
#include "dialogs/TorrentCreatorDialog.h"
#include "dialogs/TorrentOptionsDialog.h"
#include "dialogs/ArchivePreviewPage.h"
#include "dialogs/MediaInfoPage.h"
#include "dialogs/ArchivePreviewPanel.h"
#include "dialogs/TorrentDetailsDialog.h"
#include "prefs/Preferences.h"

#include <QAbstractItemView>
#include <QCborArray>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QDropEvent>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMimeData>
#include <QTimer>
#include <QPainter>
#include <QPlainTextEdit>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QToolButton>
#include <QTest>
#include <QTreeView>
#include <QTreeWidget>
#include <QUrl>

using namespace eMule;

namespace {

TorrentRow makeRow(const QString& id, TorrentState state)
{
    TorrentRow r;
    r.id = id;
    r.name = id;
    r.state = state;
    r.size = 1000;
    r.done = state == TorrentState::Seeding || state == TorrentState::Finished ? 1000 : 10;
    r.paused = state == TorrentState::Paused;
    return r;
}

QCborMap file(int index, const QString& path, qint64 size, qint64 done, int priority, bool pad = false,
              double availability = -1.0)
{
    return QCborMap{{QStringLiteral("index"), index}, {QStringLiteral("path"), path},
                    {QStringLiteral("size"), size},   {QStringLiteral("done"), done},
                    {QStringLiteral("priority"), priority}, {QStringLiteral("pad"), pad},
                    {QStringLiteral("availability"), availability}};
}

QCborMap details()
{
    QCborArray files{file(0, QStringLiteral("Show/S01/e1.mkv"), 300, 300, 4, false, 1.0),
                     file(1, QStringLiteral("Show/S01/e2.mkv"), 100, 0, 0, false, 0.25),
                     file(2, QStringLiteral("Show/.pad/0"), 7, 0, 4, true),
                     file(3, QStringLiteral("Show/readme.txt"), 50, 25, 7)};
    QCborArray peers{QCborMap{{QStringLiteral("address"), QStringLiteral("10.1.2.3:6881")},
                              {QStringLiteral("client"), QStringLiteral("Transmission 4.0")},
                              {QStringLiteral("progress"), 0.5},
                              {QStringLiteral("rateDown"), 2048},
                              {QStringLiteral("rateUp"), 0},
                              {QStringLiteral("encrypted"), true},
                              {QStringLiteral("source"), QStringLiteral("dht")},
                              {QStringLiteral("flags"), QStringLiteral("TDEH")},
                              {QStringLiteral("cc"), QStringLiteral("DE")}}};
    QCborArray trackers{
        QCborMap{{QStringLiteral("url"), QStringLiteral("udp://a.example/announce")},
                 {QStringLiteral("tier"), 0}, {QStringLiteral("working"), true},
                 {QStringLiteral("seeds"), 12}, {QStringLiteral("peers"), 3},
                 {QStringLiteral("downloaded"), 99}, {QStringLiteral("nextAnnounce"), 600},
                 {QStringLiteral("cc"), QStringLiteral("FR")}},
        QCborMap{{QStringLiteral("url"), QStringLiteral("http://b.example/announce")},
                 {QStringLiteral("tier"), 1}, {QStringLiteral("hasError"), true},
                 {QStringLiteral("message"), QStringLiteral("timed out")}}};
    return QCborMap{{QStringLiteral("files"), files},
                    {QStringLiteral("peers"), peers},
                    {QStringLiteral("trackers"), trackers},
                    {QStringLiteral("availabilityMap"), QByteArray("\x01\x02\x00", 3)},
                    {QStringLiteral("options"),
                     QCborMap{{QStringLiteral("downloadLimitKb"), 0},
                              {QStringLiteral("uploadLimitKb"), 50},
                              {QStringLiteral("maxPeers"), 30},
                              {QStringLiteral("ratioMode"), 2},
                              {QStringLiteral("ratioPercent"), 150},
                              {QStringLiteral("seedTimeMode"), 1},
                              {QStringLiteral("seedTimeMinutes"), 90}}}};
}

bool anyLabel(const QWidget* root, const QString& text)
{
    for (const QLabel* l : root->findChildren<QLabel*>())
        if (l->text() == text)
            return true;
    return false;
}

/// Polls for the next message box and clicks @p button (topLevelWidgets: no focus needed).
void answerNextBox(QMessageBox::StandardButton button)
{
    auto* poll = new QTimer;
    poll->setInterval(10);
    QObject::connect(poll, &QTimer::timeout, poll, [poll, button] {
        for (QWidget* w : QApplication::topLevelWidgets())
            if (auto* box = qobject_cast<QMessageBox*>(w); box && box->isVisible()) {
                poll->stop();   // the click ends the box's loop, deleteLater() comes later: it would answer the next box too
                box->button(button)->click();
                poll->deleteLater();
                return;
            }
    });
    poll->start();
}

} // namespace

class tst_TorrentDetailsGui : public QObject {
    Q_OBJECT

private slots:
    void torrentCreatorDialog();
    void torrentCreatorPrivateAndDrop();
    void filterBuckets();
    void filterProxyHidesRows();
    void categoryTabsFilterRows();
    void filesTree();
    void filesPieceBars();
    void filesTreeDropsGoneFolders();
    void filesChecksToPriorities();
    void peersAndFlags();
    void trackersBackupToggle();
    void editTrackersForMany();
    void inspectorInfoAndActivity();
    void inspectorOptions();
    void optionsForMany();
    void optionsFormLowRateLimit();
    void pieceGridColours();
    void archivePreview();
    void mediaInfoTab();
    void inspectorFilesTab();
    void pausedTorrentExpands_data();
    void pausedTorrentExpands();
};

void tst_TorrentDetailsGui::filterBuckets()
{
    using F = TorrentFilterProxy;
    const TorrentRow dl = makeRow(QStringLiteral("a"), TorrentState::Downloading);
    const TorrentRow seed = makeRow(QStringLiteral("b"), TorrentState::Seeding);
    const TorrentRow paused = makeRow(QStringLiteral("c"), TorrentState::Paused);
    TorrentRow broken = makeRow(QStringLiteral("d"), TorrentState::Error);
    broken.error = QStringLiteral("disk full");
    const TorrentRow queued = makeRow(QStringLiteral("e"), TorrentState::Queued);
    TorrentRow busySeed = seed;
    busySeed.rateUp = 100;

    QVERIFY(F::matches(dl, F::Downloading));
    QVERIFY(F::matches(queued, F::Downloading));
    QVERIFY(!F::matches(seed, F::Downloading));
    QVERIFY(F::matches(seed, F::Seeding));
    QVERIFY(!F::matches(paused, F::Seeding));
    QVERIFY(F::matches(paused, F::Paused));
    QVERIFY(F::matches(broken, F::Error));
    QVERIFY(!F::matches(seed, F::Active));
    QVERIFY(F::matches(busySeed, F::Active));
    for (const TorrentRow* r : std::initializer_list<const TorrentRow*>{&dl, &seed, &paused, &broken, &queued})
        QVERIFY(F::matches(*r, F::All));
}

void tst_TorrentDetailsGui::filterProxyHidesRows()
{
    TorrentListModel model;
    model.setRows({makeRow(QStringLiteral("a"), TorrentState::Downloading),
                   makeRow(QStringLiteral("b"), TorrentState::Seeding),
                   makeRow(QStringLiteral("c"), TorrentState::Seeding)});
    TorrentFilterProxy proxy;
    proxy.setSourceModel(&model);
    QCOMPARE(proxy.rowCount(), 3);
    proxy.setFilter(TorrentFilterProxy::Seeding);
    QCOMPARE(proxy.rowCount(), 2);
    proxy.setFilter(TorrentFilterProxy::Downloading);
    QCOMPARE(proxy.rowCount(), 1);
    // a row that starts seeding leaves the Downloading view
    TorrentRow done = makeRow(QStringLiteral("a"), TorrentState::Seeding);
    model.upsertRow(done);
    QCOMPARE(proxy.rowCount(), 0);
}

// Torrents tab category tabs: membership, a tab's view filter, the column, the state filter on top
void tst_TorrentDetailsGui::categoryTabsFilterRows()
{
    TorrentRow movie = makeRow(QStringLiteral("a"), TorrentState::Downloading);
    movie.category = 1;
    TorrentRow seed = makeRow(QStringLiteral("b"), TorrentState::Seeding);
    seed.category = 1;
    TorrentRow loose = makeRow(QStringLiteral("c"), TorrentState::Downloading);
    TorrentListModel model;
    model.setRows({movie, seed, loose});
    model.setCategoryNames({QStringLiteral("All"), QStringLiteral("Movies")});
    QCOMPARE(model.index(0, TorrentListModel::ColCategory).data().toString(), QStringLiteral("Movies"));
    QVERIFY(model.index(2, TorrentListModel::ColCategory).data().toString().isEmpty());

    QList<DownloadCategory> cats(2);
    cats[0].title = QStringLiteral("All");
    cats[1].title = QStringLiteral("Movies");
    TorrentFilterProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setCategories(cats);
    QCOMPARE(proxy.rowCount(), 3);
    proxy.setCategoryFilter(1);
    QCOMPARE(proxy.rowCount(), 2);
    QCOMPARE(proxy.rowsShownIn(0), 3);
    QCOMPARE(proxy.rowsShownIn(1), 2);
    // the state filter narrows the tab
    proxy.setFilter(TorrentFilterProxy::Seeding);
    QCOMPARE(proxy.rowCount(), 1);
    proxy.setFilter(TorrentFilterProxy::All);
    // "All" with view filter Uncategorized: the torrent in no category only
    cats[0].filter = CategoryViewFilter::Uncategorized;
    proxy.setCategories(cats);
    proxy.setCategoryFilter(0);
    QCOMPARE(proxy.rowCount(), 1);
    // a tab's Completed view filter on a finished torrent
    cats[0].filter = CategoryViewFilter::All;
    cats[1].filter = CategoryViewFilter::Completed;
    proxy.setCategories(cats);
    proxy.setCategoryFilter(1);
    QCOMPARE(proxy.rowCount(), 1);
    QCOMPARE(proxy.index(0, TorrentListModel::ColName).data().toString(), seed.name);
    // reassigned: leaves the tab
    seed.category = 0;
    model.upsertRow(seed);
    QCOMPARE(proxy.rowCount(), 0);
    QVERIFY(!TorrentFilterProxy::factsOf(seed).unfinished);
    QCOMPARE(TorrentFilterProxy::factsOf(movie).state, CategoryRowFacts::Waiting);
}

void tst_TorrentDetailsGui::filesTree()
{
    TorrentListsPane pane;
    pane.applyDetails(details());
    TorrentFilesView* tree = pane.filesTree();
    // the content of the torrent's own folder, not that folder; the pad file is not shown
    QCOMPARE(tree->topLevelItemCount(), 2);   // S01 + readme.txt
    const auto topItem = [tree](const QString& name) -> QTreeWidgetItem* {
        for (int i = 0; i < tree->topLevelItemCount(); ++i)
            if (tree->topLevelItem(i)->text(TorrentFilesView::FileName) == name)
                return tree->topLevelItem(i);
        return nullptr;
    };
    QTreeWidgetItem* s01 = topItem(QStringLiteral("S01"));
    QVERIFY(s01);
    QCOMPARE(s01->childCount(), 2);
    QCOMPARE(s01->data(TorrentFilesView::FileSize, Qt::UserRole + 100).toLongLong(), 400);
    // one wanted, one skipped: the folder is partly checked
    QCOMPARE(s01->checkState(TorrentFilesView::FileDownload), Qt::PartiallyChecked);
    QCOMPARE(pane.tabs()->tabText(TorrentListsPane::TabFiles), QStringLiteral("Files (3)"));
    // Availability as qBittorrent: per file, folders size-weighted, N/A without counts
    QCOMPARE(tree->headerItem()->text(TorrentFilesView::FileAvailability), QStringLiteral("Availability"));
    QTreeWidgetItem* e2 = nullptr;
    QTreeWidgetItem* readme = topItem(QStringLiteral("readme.txt"));
    for (int i = 0; i < s01->childCount(); ++i)
        if (s01->child(i)->text(TorrentFilesView::FileName) == QLatin1String("e2.mkv"))
            e2 = s01->child(i);
    QVERIFY(e2 && readme);
    QCOMPARE(e2->toolTip(TorrentFilesView::FileName), QStringLiteral("Show/S01/e2.mkv"));
    QCOMPARE(e2->text(TorrentFilesView::FileAvailability), QStringLiteral("25.0%"));
    QCOMPARE(readme->text(TorrentFilesView::FileAvailability), QStringLiteral("N/A"));
    QCOMPARE(s01->text(TorrentFilesView::FileAvailability), QStringLiteral("81.3%"));   // (300 + 25) / 400

    // Open Folder: below the save path, the torrent's own folder included
    QCOMPARE(pane.filesTree()->folderOf(e2), QStringLiteral("Show/S01"));
    QCOMPARE(pane.filesTree()->folderOf(s01), QStringLiteral("Show/S01"));
    QCOMPARE(pane.filesTree()->folderOf(readme), QStringLiteral("Show"));

    // a second poll updates in place: same items
    QTreeWidgetItem* before = s01->child(0);
    pane.applyDetails(details());
    QCOMPARE(tree->topLevelItemCount(), 2);
    QCOMPARE(topItem(QStringLiteral("S01")), s01);
    QCOMPARE(s01->child(0), before);

    // files in two top folders: both stay
    QCborMap two = details();
    two.insert(QStringLiteral("files"), QCborArray{file(0, QStringLiteral("A/a.bin"), 10, 0, 4),
                                                   file(1, QStringLiteral("B/b.bin"), 10, 0, 4)});
    pane.applyDetails(two);
    QCOMPARE(tree->topLevelItemCount(), 2);
    QVERIFY(topItem(QStringLiteral("A")) && topItem(QStringLiteral("B")));
}

void tst_TorrentDetailsGui::inspectorFilesTab()
{
    TorrentListModel model;
    const TorrentRow r = makeRow(QStringLiteral("bt:v1:AA"), TorrentState::Downloading);
    const TorrentRow other = makeRow(QStringLiteral("bt:v1:BB"), TorrentState::Downloading);
    model.setRows({r, other});
    TorrentDetailsDialog dlg(nullptr, &model, r.id);
    dlg.setDetails(details());
    QCOMPARE(dlg.tabs()->tabText(TorrentDetailsDialog::TabFiles), QStringLiteral("Files (3)"));
    QCOMPARE(dlg.tabs()->widget(TorrentDetailsDialog::TabFiles), dlg.filesView());
    QCOMPARE(dlg.filesView()->topLevelItemCount(), 2);   // S01 + readme.txt
    QCOMPARE(dlg.filesView()->prioritiesFromChecks(), (QList<int>{4, 0, 4, 7}));

    dlg.setTorrentId(other.id);   // the walker: not the last one's files
    QCOMPARE(dlg.filesView()->topLevelItemCount(), 0);
}

void tst_TorrentDetailsGui::filesPieceBars()
{
    const bool ext = thePrefs.showExtControls();
    const auto restore = qScopeGuard([ext] { thePrefs.setShowExtControls(ext); });
    QCborMap f = file(0, QStringLiteral("Show/e1.mkv"), 300, 150, 4);
    f.insert(QStringLiteral("pieceMap"), QByteArray("\xff\x00", 2));
    QCborMap d{{QStringLiteral("files"), QCborArray{f, file(1, QStringLiteral("Show/Extras/x.mkv"), 10, 0, 4)}},
               {QStringLiteral("peers"), details().value(QStringLiteral("peers"))}};
    TorrentListsPane pane;
    pane.applyDetails(d);
    TorrentFilesView* tree = pane.filesTree();
    QCOMPARE(tree->topLevelItemCount(), 2);   // e1.mkv + Extras
    const int fileRow = tree->topLevelItem(0)->childCount() == 0 ? 0 : 1;
    const QPersistentModelIndex folder = tree->model()->index(1 - fileRow, TorrentFilesView::FileProgress);
    const QPersistentModelIndex cell = tree->model()->index(fileRow, TorrentFilesView::FileProgress);
    QCOMPARE(cell.data(kTorrentBarRole).toByteArray().size(), 2);
    QVERIFY(!cell.data(kTorrentBarPausedRole).toBool());

    const auto paint = [&] {
        QImage img(200, 20, QImage::Format_RGB32);
        img.fill(Qt::white);
        QPainter p(&img);
        QStyleOptionViewItem opt;
        opt.rect = img.rect();
        opt.widget = tree;
        tree->itemDelegateForIndex(cell)->paint(&p, opt, cell);
        p.end();
        return std::pair{img.pixelColor(20, 12), img.pixelColor(180, 12)};
    };
    // first half here (grey), second with a peer (blue)
    thePrefs.setShowExtControls(true);
    QVERIFY(TorrentFileProgressDelegate::drawsBar(cell));
    QVERIFY(!TorrentFileProgressDelegate::drawsBar(folder));
    const auto [left, right] = paint();
    QCOMPARE(left.red(), left.blue());
    QVERIFY(right.blue() > right.red() + 50);
    // without ext controls: the percentage as text
    thePrefs.setShowExtControls(false);
    QVERIFY(!TorrentFileProgressDelegate::drawsBar(cell));
    const QColor text = paint().second;   // may hit an antialiased glyph
    QVERIFY(std::abs(text.blue() - text.red()) < 50);

    // the pause alone redraws the same files
    d.insert(QStringLiteral("paused"), true);
    pane.applyDetails(d);
    QVERIFY(cell.data(kTorrentBarPausedRole).toBool());
}

void tst_TorrentDetailsGui::filesTreeDropsGoneFolders()
{
    // nested folders gone at once: the subfolder dies with its parent, never read
    // after (report 46). Alternated so the hash order varies
    TorrentListsPane pane;
    QCborMap flat = details();
    flat.insert(QStringLiteral("files"),
                QCborArray{QCborMap{{QStringLiteral("index"), 0},
                                    {QStringLiteral("path"), QStringLiteral("other.bin")},
                                    {QStringLiteral("size"), 10}}});
    QCborMap nested = details();
    nested.insert(QStringLiteral("files"),
                  QCborArray{file(0, QStringLiteral("Show/S01/CD1/e1.mkv"), 300, 0, 4),
                             file(1, QStringLiteral("Show/S01/e2.mkv"), 100, 0, 4)});
    TorrentFilesView* tree = pane.filesTree();
    for (int round = 0; round < 20; ++round) {
        pane.applyDetails(nested);
        QCOMPARE(tree->topLevelItemCount(), 1);
        QCOMPARE(tree->topLevelItem(0)->text(TorrentFilesView::FileName), QStringLiteral("S01"));
        QCOMPARE(tree->topLevelItem(0)->childCount(), 2);
        pane.applyDetails(flat);
        QCOMPARE(tree->topLevelItemCount(), 1);
        QCOMPARE(tree->topLevelItem(0)->text(TorrentFilesView::FileName), QStringLiteral("other.bin"));
        QCOMPARE(tree->topLevelItem(0)->childCount(), 0);
    }
}

void tst_TorrentDetailsGui::filesChecksToPriorities()
{
    TorrentListsPane pane;
    pane.applyDetails(details());
    // as reported: 4, 0, pad 4, 7
    QCOMPARE(pane.filesTree()->prioritiesFromChecks(), (QList<int>{4, 0, 4, 7}));
    TorrentFilesView* tree = pane.filesTree();
    QTreeWidgetItem* s01 = tree->topLevelItem(0)->childCount() > 0 ? tree->topLevelItem(0) : tree->topLevelItem(1);
    // unchecking a folder skips every file in it, the rest keep their value
    s01->setCheckState(TorrentFilesView::FileDownload, Qt::Unchecked);
    QCOMPARE(pane.filesTree()->prioritiesFromChecks(), (QList<int>{0, 0, 4, 7}));
    // checking it again: skipped files come back at Normal, others keep theirs
    s01->setCheckState(TorrentFilesView::FileDownload, Qt::Checked);
    QCOMPARE(pane.filesTree()->prioritiesFromChecks(), (QList<int>{4, 4, 4, 7}));
}

void tst_TorrentDetailsGui::peersAndFlags()
{
    TorrentListsPane pane;
    pane.applyDetails(details());
    QTreeWidget* peers = pane.peersTree();
    QCOMPARE(peers->topLevelItemCount(), 1);
    QTreeWidgetItem* p = peers->topLevelItem(0);
    QCOMPARE(p->text(TorrentListsPane::PeerStatus), QStringLiteral("TDEH"));
    QCOMPARE(p->text(TorrentListsPane::PeerUp), QString());   // zero rate stays blank
    QVERIFY(!p->text(TorrentListsPane::PeerDown).isEmpty());
    // the icon needs the app's resources; the sort key and tooltip do not
    QCOMPARE(p->data(TorrentListsPane::PeerLock, Qt::UserRole + 100).toInt(), 1);
    QVERIFY(!p->toolTip(TorrentListsPane::PeerLock).isEmpty());
    const QStringList tip = p->toolTip(TorrentListsPane::PeerStatus).split(QLatin1Char('\n'));
    QCOMPARE(tip.size(), 4);
    QVERIFY(tip.at(0).startsWith(QStringLiteral("T: ")));
    QVERIFY(tip.at(3).startsWith(QStringLiteral("H: ")));
    QCOMPARE(torrentPeerFlagsTooltip(QStringLiteral("Z")), QString());
    // country of the address: tool tip (the flag icon needs resources)
    QCOMPARE(p->toolTip(TorrentListsPane::PeerAddress), QStringLiteral("Germany (DE)"));
    // in place on the next poll
    pane.applyDetails(details());
    QCOMPARE(peers->topLevelItem(0), p);
    // I2P peer: I2P icon instead of a flag, no country in the tool tip
    QCborMap d = details();
    d[QStringLiteral("peers")] = QCborArray{
        QCborMap{{QStringLiteral("address"), QStringLiteral("abcd.b32.i2p")},
                 {QStringLiteral("i2p"), true}}};
    pane.applyDetails(d);
    QTreeWidgetItem* ip = peers->topLevelItem(0);
    QCOMPARE(ip->data(TorrentListsPane::PeerAddress, Qt::UserRole + 40).toString(), QStringLiteral("i2p"));
    QCOMPARE(ip->toolTip(TorrentListsPane::PeerAddress), ip->toolTip(TorrentListsPane::PeerLock));
}

void tst_TorrentDetailsGui::trackersBackupToggle()
{
    TorrentListsPane pane;
    pane.applyDetails(details());
    QTreeWidget* trackers = pane.trackersTree();
    QCOMPARE(trackers->topLevelItemCount(), 2);
    QTreeWidgetItem* backup = nullptr;
    for (int i = 0; i < 2; ++i)
        if (trackers->topLevelItem(i)->text(TorrentListsPane::TrackerUrl).startsWith(QStringLiteral("http://b")))
            backup = trackers->topLevelItem(i);
    QVERIFY(backup);
    QVERIFY(backup->text(TorrentListsPane::TrackerStatus).contains(QStringLiteral("timed out")));
    // tracker country under the url; none known: just the url
    QCOMPARE(backup->toolTip(TorrentListsPane::TrackerUrl), QStringLiteral("http://b.example/announce"));
    QTreeWidgetItem* primary = trackers->topLevelItem(trackers->topLevelItem(0) == backup ? 1 : 0);
    QCOMPARE(primary->toolTip(TorrentListsPane::TrackerUrl),
             QStringLiteral("udp://a.example/announce\nFrance (FR)"));
    QVERIFY(!backup->isHidden());
    auto* toggle = pane.findChild<QCheckBox*>();
    QVERIFY(toggle);
    toggle->setChecked(false);
    QVERIFY(backup->isHidden());
}

void tst_TorrentDetailsGui::editTrackersForMany()
{
    using D = EditTrackersDialog;
    const QString a = QStringLiteral("udp://a/announce");
    const QString b = QStringLiteral("udp://b/announce");
    const QString c = QStringLiteral("udp://c/announce");
    const QString d = QStringLiteral("udp://d/announce");
    QCOMPARE(D::commonTrackers({{a, b, c}, {c, a}, {a, c, d}}), (QStringList{a, c}));
    QVERIFY(D::commonTrackers({}).isEmpty());

    // box held a, c: c removed, d added; b (only some) untouched
    const D::Edit e = D::editFor({a, c}, {a, d}, false);
    QCOMPARE(e.add, QStringList{d});
    QCOMPARE(e.remove, QStringList{c});
    QVERIFY(!e.exact);
    QVERIFY(D::editFor({a, c}, {a, c}, false).isEmpty());
    const D::Edit x = D::editFor({a, c}, {a, c}, true);
    QVERIFY(x.exact && !x.isEmpty());
    QCOMPARE(x.add, (QStringList{a, c}));

    // the box: common ones; "remove others" only when some differ
    D one({{a, b}});
    QCOMPARE(one.findChild<QPlainTextEdit*>()->toPlainText(), a + u'\n' + b);
    QVERIFY(one.findChild<QCheckBox*>()->isHidden());
    D many({{a, b}, {a, c}});
    QCOMPARE(many.findChild<QPlainTextEdit*>()->toPlainText(), a);
    QVERIFY(!many.findChild<QCheckBox*>()->isHidden());
    many.findChild<QPlainTextEdit*>()->setPlainText(a + QStringLiteral("\n ") + d + QStringLiteral("\n\n") + d);
    QCOMPARE(many.edit().add, QStringList{d});
    QVERIFY(many.edit().remove.isEmpty());
}

void tst_TorrentDetailsGui::archivePreview()
{
    QVERIFY(TorrentDetailsDialog::isArchive(QStringLiteral("a/b.zip")));
    QVERIFY(TorrentDetailsDialog::isArchive(QStringLiteral("b.iso")));
    QVERIFY(!TorrentDetailsDialog::isArchive(QStringLiteral("b.mkv")));

    // a stored one-file ZIP "a.txt" = "hi"
    const QByteArray zip = QByteArray::fromHex(
        "504b030414000000000000002100ac2a93d8020000000200000005000000612e7478746869"
        "504b0102140314000000000000002100ac2a93d80200000002000000050000000000000000000000800100000000612e747874"
        "504b0506000000000100010033000000250000000000");
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("set.zip"));
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly) && f.write(zip) == zip.size());
    f.close();

    TorrentListModel model;
    TorrentRow r = makeRow(QStringLiteral("bt:v1:AA"), TorrentState::Downloading);
    TorrentRow other = makeRow(QStringLiteral("bt:v1:BB"), TorrentState::Downloading);
    model.setRows({r, other});
    TorrentDetailsDialog dlg(nullptr, &model, r.id);
    QTabWidget* tabs = dlg.tabs();
    QVERIFY(!tabs->isTabVisible(TorrentDetailsDialog::TabArchivePreview));
    dlg.setDetails(details());   // no archive in it
    QVERIFY(!tabs->isTabVisible(TorrentDetailsDialog::TabArchivePreview));

    QCborMap d = details();
    d.insert(QStringLiteral("files"), QCborArray{file(0, QStringLiteral("S/e.mkv"), 300, 0, 4),
                                                 file(3, QStringLiteral("S/set.zip"), zip.size(), 0, 4),
                                                 file(5, QStringLiteral("S/image.iso"), 10, 0, 4)});
    dlg.setDetails(d);
    QVERIFY(tabs->isTabVisible(TorrentDetailsDialog::TabArchivePreview));
    QCOMPARE(dlg.previewPage()->files()->count(), 2);
    dlg.showArchivePreview(5);
    QCOMPARE(dlg.previewPage()->files()->currentData().toInt(), 5);
    dlg.showArchivePreview(3);
    dlg.setDetails(d);   // a poll keeps the choice
    QCOMPARE(dlg.previewPage()->files()->currentData().toInt(), 3);
    QCOMPARE(tabs->currentIndex(), int(TorrentDetailsDialog::TabArchivePreview));

    const QCborMap preview{{QStringLiteral("index"), 3}, {QStringLiteral("path"), path},
                           {QStringLiteral("size"), qint64(zip.size())}, {QStringLiteral("complete"), true}};
    auto* view = dlg.previewPage()->panel()->findChild<QTreeView*>();
    QVERIFY(view);
    QSignalSpy scanned(dlg.previewPage()->panel(), &ArchivePreviewPanel::scanFinished);

    // nothing here yet: waits for the table of contents
    QCborMap empty = preview;
    empty.insert(QStringLiteral("complete"), false);
    empty.insert(QStringLiteral("gaps"), QCborArray{qint64(0), qint64(zip.size() - 1)});
    dlg.previewPage()->setPreview(empty);
    QTRY_COMPARE(scanned.count(), 1);
    QVERIFY(dlg.previewPage()->panel()->needsData());

    dlg.previewPage()->setPreview(preview);
    QTRY_COMPARE(scanned.count(), 2);
    QVERIFY(!dlg.previewPage()->panel()->needsData());
    QCOMPARE(view->model()->rowCount(), 1);
    QCOMPARE(view->model()->index(0, 0).data().toString(), QStringLiteral("a.txt"));

    // not selected for download: said so, nothing listed
    QCborMap skipped = empty;
    skipped.insert(QStringLiteral("skipped"), true);
    dlg.previewPage()->setPreview(skipped);
    QCOMPARE(view->model()->rowCount(), 0);
    QCOMPARE(scanned.count(), 2);

    // another torrent: nothing of this one left
    dlg.setTorrentId(other.id);
    QCOMPARE(dlg.previewPage()->files()->count(), 0);
    QVERIFY(!tabs->isTabVisible(TorrentDetailsDialog::TabArchivePreview));
}

void tst_TorrentDetailsGui::mediaInfoTab()
{
    const auto off = qScopeGuard([] { thePrefs.setShowExtControls(false); });
    TorrentListModel model;
    TorrentRow r = makeRow(QStringLiteral("bt:v1:AA"), TorrentState::Downloading);
    TorrentRow other = makeRow(QStringLiteral("bt:v1:BB"), TorrentState::Downloading);
    model.setRows({r, other});
    TorrentDetailsDialog dlg(nullptr, &model, r.id);
    QTabWidget* tabs = dlg.tabs();
    thePrefs.setShowExtControls(false);
    dlg.setDetails(details());
    QVERIFY(!tabs->isTabVisible(TorrentDetailsDialog::TabMediaInfo));

    thePrefs.setShowExtControls(true);
    dlg.setDetails(details());
    QVERIFY(tabs->isTabVisible(TorrentDetailsDialog::TabMediaInfo));
    QComboBox* files = dlg.mediaPage()->files();
    QCOMPARE(files->count(), 2);   // no text, no padding
    QCOMPARE(files->currentData().toInt(), 0);   // the largest
    files->setCurrentIndex(1);
    dlg.setDetails(details());   // a poll keeps the choice
    QCOMPARE(files->currentData().toInt(), 1);

    tabs->setCurrentIndex(TorrentDetailsDialog::TabMediaInfo);
    dlg.setTorrentId(other.id);
    QVERIFY(!tabs->isTabVisible(TorrentDetailsDialog::TabMediaInfo));
    QCOMPARE(tabs->currentIndex(), int(TorrentDetailsDialog::TabInfo));
    QCOMPARE(files->count(), 0);
}

void tst_TorrentDetailsGui::inspectorInfoAndActivity()
{
    TorrentListModel model;
    TorrentRow r = makeRow(QStringLiteral("bt:v1:AA"), TorrentState::Downloading);
    r.name = QStringLiteral("Tampopo");
    r.creator = QStringLiteral("mktorrent 1.1");
    r.createdAt = 0;
    r.numFiles = 6;
    r.hasMetadata = true;
    r.totalSize = 2000;
    r.haveBytes = 500;
    r.pieces = 8;
    r.pieceLength = 256;
    r.hashV1 = QStringLiteral("aabb");
    r.downloaded = 100;
    r.uploaded = 50;
    r.pieceMap = QByteArray("\xff\x00", 2);
    model.setRows({r});

    TorrentDetailsDialog dialog(nullptr, &model, r.id);
    QCOMPARE(dialog.torrentId(), r.id);
    QCOMPARE(dialog.tabs()->count(), 7);   // Info, Activity, Options, Files, Archive, both hidden ones
    QVERIFY(anyLabel(&dialog, QStringLiteral("Tampopo")));
    QVERIFY(anyLabel(&dialog, QStringLiteral("Created by mktorrent 1.1")));
    QVERIFY(anyLabel(&dialog, QStringLiteral("25.0% (1.0% selected)")));
    QVERIFY(anyLabel(&dialog, QStringLiteral("0.50")));   // ratio
    QVERIFY(anyLabel(&dialog, QStringLiteral("aabb")));

    dialog.setDetails(details());
    TorrentPieceGrid* grid = dialog.pieceGrid();
    QCOMPARE(grid->mode(), TorrentPieceGrid::Mode::Progress);
    QList<QToolButton*> buttons = dialog.findChildren<QToolButton*>();
    QToolButton* available = nullptr;
    for (QToolButton* b : buttons)
        if (b->text() == QLatin1String("Available"))
            available = b;
    QVERIFY(available);
    available->click();
    QCOMPARE(grid->mode(), TorrentPieceGrid::Mode::Available);
}

void tst_TorrentDetailsGui::inspectorOptions()
{
    TorrentListModel model;
    model.setRows({makeRow(QStringLiteral("bt:v1:BB"), TorrentState::Seeding)});
    TorrentDetailsDialog dialog(nullptr, &model, QStringLiteral("bt:v1:BB"));
    dialog.setDetails(details());
    const QCborMap ui = dialog.optionsFromUi();
    QCOMPARE(ui.value(QStringLiteral("uploadLimitKb")).toInteger(), 50);
    QCOMPARE(ui.value(QStringLiteral("downloadLimitKb")).toInteger(), 0);
    QCOMPARE(ui.value(QStringLiteral("maxPeers")).toInteger(), 30);
    QCOMPARE(ui.value(QStringLiteral("ratioMode")).toInteger(), 2);
    QCOMPARE(ui.value(QStringLiteral("ratioPercent")).toInteger(), 150);
    QCOMPARE(ui.value(QStringLiteral("seedTimeMode")).toInteger(), 1);

    // an edit goes out after a short pause, once
    QSignalSpy sent(&dialog, &TorrentDetailsDialog::optionsSent);
    auto* maxPeers = dialog.findChild<QSpinBox*>(QStringLiteral("maxPeers"));
    QVERIFY(maxPeers);
    maxPeers->setValue(40);
    maxPeers->setValue(45);
    QVERIFY(sent.wait(3000));
    QCOMPARE(sent.count(), 1);
    QCOMPARE(sent.first().first().value<QCborMap>().value(QStringLiteral("maxPeers")).toInteger(), 45);
}

void tst_TorrentDetailsGui::optionsForMany()
{
    const QCborMap a{{QStringLiteral("downloadLimitKb"), 0}, {QStringLiteral("uploadLimitKb"), 50},
                     {QStringLiteral("maxPeers"), 30}, {QStringLiteral("ratioMode"), 2},
                     {QStringLiteral("ratioPercent"), 150}, {QStringLiteral("seedTimeMode"), 0},
                     {QStringLiteral("seedTimeMinutes"), 60}};
    QCborMap b = a;
    b.insert(QStringLiteral("uploadLimitKb"), 80);
    b.insert(QStringLiteral("ratioPercent"), 200);
    b.insert(QStringLiteral("maxUploads"), 6);
    TorrentOptionsDialog dlg({a, b});
    TorrentOptionsForm* form = dlg.form();
    QVERIFY(!form->varies(TorrentOptionsForm::FieldDown));
    QVERIFY(form->varies(TorrentOptionsForm::FieldUp));
    QVERIFY(form->varies(TorrentOptionsForm::FieldRatio));
    QVERIFY(!form->varies(TorrentOptionsForm::FieldMaxPeers));
    QVERIFY(form->varies(TorrentOptionsForm::FieldMaxUploads));
    // nothing touched: nothing sent
    QVERIFY(dlg.changedOptions().isEmpty());

    // one setting changed: only its keys go out, for every torrent
    auto* maxPeers = dlg.findChild<QSpinBox*>(QStringLiteral("maxPeers"));
    QVERIFY(maxPeers);
    maxPeers->setValue(70);
    const QCborMap e = dlg.changedOptions();
    QCOMPARE(e.size(), 1);
    QCOMPARE(e.value(QStringLiteral("maxPeers")).toInteger(), 70);
    auto* maxUploads = dlg.findChild<QSpinBox*>(QStringLiteral("maxUploads"));
    QVERIFY(maxUploads);
    maxUploads->setValue(3);
    QCOMPARE(dlg.changedOptions().value(QStringLiteral("maxUploads")).toInteger(), 3);

    // the ratio pair goes together
    auto* ratioMode = dlg.findChildren<QComboBox*>().first();
    ratioMode->setCurrentIndex(ratioMode->findData(1));
    QCOMPARE(dlg.changedOptions().size(), 4);   // maxPeers, maxUploads, ratio pair
    QCOMPARE(dlg.changedOptions().value(QStringLiteral("ratioMode")).toInteger(), 1);
    QVERIFY(dlg.changedOptions().contains(QStringLiteral("ratioPercent")));
}

void tst_TorrentDetailsGui::optionsFormLowRateLimit()
{
    // a global limit under the 100 KiB/s default clamps the spin box while the form is built
    const uint32 oldUp = thePrefs.maxUpload();
    const uint32 oldDown = thePrefs.maxDownload();
    thePrefs.setMaxUpload(55);
    thePrefs.setMaxDownload(40);
    {
        TorrentOptionsForm form;
        QSignalSpy spy(&form, &TorrentOptionsForm::edited);
        form.setOptions({});
        QCOMPARE(spy.count(), 0);
        QVERIFY(form.findChildren<QSpinBox*>().size() > 0);
    }
    {
        TorrentOptionsDialog dlg({QCborMap{}, QCborMap{}});
        QVERIFY(dlg.changedOptions().isEmpty());
    }
    thePrefs.setMaxUpload(oldUp);
    thePrefs.setMaxDownload(oldDown);
}

void tst_TorrentDetailsGui::pieceGridColours()
{
    QCOMPARE(TorrentPieceGrid::gridSide(0), 0);
    QCOMPARE(TorrentPieceGrid::gridSide(1), 1);
    QCOMPARE(TorrentPieceGrid::gridSide(256), 16);
    QCOMPARE(TorrentPieceGrid::gridSide(257), 17);
    TorrentPieceGrid grid;
    grid.setMode(TorrentPieceGrid::Mode::Available);
    QCOMPARE(grid.cellColor(0), QColor(220, 60, 60));   // nobody has it
    QVERIFY(grid.cellColor(1) != grid.cellColor(10));
    QCOMPARE(grid.cellColor(10), grid.cellColor(200));    // plenty is plenty
    grid.setMode(TorrentPieceGrid::Mode::Progress);
    QCOMPARE(grid.cellColor(0), grid.palette().color(QPalette::Active, QPalette::Base));
}

// #191: the fields reach CreateTorrent's map; a folder subset shows its note
void tst_TorrentDetailsGui::torrentCreatorPrivateAndDrop()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString a = dir.filePath(QStringLiteral("a.bin"));
    const QString b = dir.filePath(QStringLiteral("b.bin"));
    for (const QString& p : {a, b}) {
        QFile f(p);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("x");
    }
    TorrentCreatorDialog dlg(nullptr, QStringLiteral("/data/set"), {});
    QLineEdit* path = nullptr;
    for (auto* e : dlg.findChildren<QLineEdit*>())
        if (!e->placeholderText().isEmpty() && e->text() == QDir::toNativeSeparators(QStringLiteral("/data/set")))
            path = e;
    QVERIFY(path);
    QCheckBox* priv = nullptr;
    for (auto* c : dlg.findChildren<QCheckBox*>())
        if (c->text().startsWith(QStringLiteral("Private")))
            priv = c;
    QVERIFY(priv);
    auto* trackers = dlg.findChild<CheckComboBox*>();
    QVERIFY(trackers);

    // private: remembered picks stay but are off
    priv->setChecked(false);
    trackers->setCheckedValues({trackers->itemData(0).toString()});
    QVERIFY(trackers->isEnabled());
    priv->setChecked(true);
    QVERIFY(!trackers->isEnabled());
    QCOMPARE(trackers->checkedValues().size(), 1);
    priv->setChecked(false);
    QVERIFY(trackers->isEnabled());
    trackers->setCheckedValues({});

    const auto dropOn = [&](const QList<QUrl>& urls) {
        QMimeData mime;
        mime.setUrls(urls);
        QDropEvent ev(QPointF(1, 1), Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        // sendEvent routes a drop only during a real drag
        return static_cast<QObject&>(dlg).eventFilter(path, &ev) && ev.isAccepted();
    };
    QVERIFY(dropOn({QUrl::fromLocalFile(a)}));
    QCOMPARE(QDir::fromNativeSeparators(path->text()), a);
    QVERIFY(dropOn({QUrl::fromLocalFile(a), QUrl::fromLocalFile(b)}));
    QCOMPARE(QFileInfo(QDir::fromNativeSeparators(path->text())).canonicalFilePath(), QFileInfo(dir.path()).canonicalFilePath());
    // a web link is no source
    const QString before = path->text();
    dropOn({QUrl(QStringLiteral("https://example.com/a.bin"))});
    QCOMPARE(path->text(), before);
}

void tst_TorrentDetailsGui::torrentCreatorDialog()
{
    TorrentCreatorDialog dlg(nullptr, QStringLiteral("/data/set"), {QStringLiteral("a.bin"), QStringLiteral("b.bin")});
    auto* format = dlg.findChild<QComboBox*>();
    QVERIFY(format);
    auto combos = dlg.findChildren<QComboBox*>();
    // #212: public trackers, a multi-select: none checked by default
    const auto checks = dlg.findChildren<CheckComboBox*>();
    QCOMPARE(checks.size(), 1);
    QVERIFY(checks.at(0)->count() >= 10);
    QVERIFY(checks.at(0)->checkedValues().isEmpty());
    checks.at(0)->setCheckedValues({checks.at(0)->itemData(0).toString(), checks.at(0)->itemData(2).toString()});
    QCOMPARE(checks.at(0)->checkedValues().size(), 2);
    checks.at(0)->setCheckedValues({});
    // a click in the open list toggles the item and keeps the list open
    dlg.show();
    QVERIFY(QTest::qWaitForWindowExposed(&dlg));
    checks.at(0)->showPopup();
    QAbstractItemView* view = checks.at(0)->view();
    QTRY_VERIFY(view->isVisible());
    const QPoint at = view->visualRect(view->model()->index(1, 0)).center();
    QTest::mouseClick(view->viewport(), Qt::LeftButton, {}, at);
    QCOMPARE(checks.at(0)->checkedValues(), QStringList{checks.at(0)->itemData(1).toString()});
    QVERIFY(view->isVisible());
    // Del removes the highlighted entry (and its check) from the list
    const int before = checks.at(0)->count();
    const QString gone = checks.at(0)->itemData(1).toString();
    QSignalSpy removed(checks.at(0), &CheckComboBox::itemRemoved);
    view->setCurrentIndex(view->model()->index(1, 0));
    QTest::keyClick(view, Qt::Key_Delete);
    QCOMPARE(removed.size(), 1);
    QCOMPARE(removed.at(0).at(0).toString(), gone);
    QCOMPARE(checks.at(0)->count(), before - 1);
    QVERIFY(!checks.at(0)->values().contains(gone));
    QVERIFY(checks.at(0)->checkedValues().isEmpty());
    QTest::keyClick(view, Qt::Key_Backspace);
    QCOMPARE(checks.at(0)->count(), before - 2);
    // last row resets the list; Del leaves it alone
    const QModelIndex resetRow = view->model()->index(view->model()->rowCount() - 1, 0);
    view->setCurrentIndex(resetRow);
    QTest::keyClick(view, Qt::Key_Delete);
    QCOMPARE(checks.at(0)->count(), before - 2);
    // asks first: No keeps the list
    answerNextBox(QMessageBox::No);
    QTest::mouseClick(view->viewport(), Qt::LeftButton, {}, view->visualRect(resetRow).center());
    QCOMPARE(checks.at(0)->count(), before - 2);
    checks.at(0)->showPopup();
    QTRY_VERIFY(view->isVisible());
    answerNextBox(QMessageBox::Yes);
    QTest::mouseClick(view->viewport(), Qt::LeftButton, {}, view->visualRect(resetRow).center());
    QCOMPARE(checks.at(0)->values(), Preferences::defaultBtPublicTrackers());
    QCOMPARE(thePrefs.btPublicTrackers(), Preferences::defaultBtPublicTrackers());
    QVERIFY(!checks.at(0)->values().contains(QStringLiteral("Reset to defaults")));
    checks.at(0)->hidePopup();
    checks.at(0)->setCheckedValues({});
    combos.removeAll(checks.at(0));
    QCOMPARE(combos.size(), 2);
    QCOMPARE(combos.at(0)->currentData().toInt(), 2);   // hybrid by default
    QCOMPARE(combos.at(1)->count(), 15);                 // Auto + 16 KiB..128 MiB
    QCOMPARE(combos.at(1)->itemData(14).toInt(), 128 * 1024 * 1024);
    const auto labels = dlg.findChildren<QLabel*>();
    QVERIFY(std::ranges::any_of(labels, [](const QLabel* l) { return l->text().startsWith(QStringLiteral("2 selected file")); }));
    auto edits = dlg.findChildren<QPlainTextEdit*>();
    QCOMPARE(edits.size(), 3);
    if (const QString shot = qEnvironmentVariable("EMULE_TEST_SHOT"); !shot.isEmpty()) {
        dlg.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dlg));
        dlg.grab().save(shot);
    }
}

// a native NSAlert runs its own modal loop the tests cannot close
void tst_TorrentDetailsGui::pausedTorrentExpands_data()
{
    QTest::addColumn<int>("firstFiles");
    QTest::newRow("files known at once") << 3;
    QTest::newRow("first row without its files") << 0;
}

// QTreeView keeps "has children" from its layout: a file count that came later made no
// arrow until something sorted, which a list of paused torrents never does
void tst_TorrentDetailsGui::pausedTorrentExpands()
{
    QFETCH(int, firstFiles);
    TorrentListModel model;
    TorrentFilterProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setSortRole(Qt::UserRole);
    QTreeView view;
    view.setUniformRowHeights(true);
    view.setSortingEnabled(true);
    view.setModel(&proxy);
    view.resize(600, 300);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));

    const auto rowWith = [](int files) {
        TorrentRow r = makeRow(QStringLiteral("t"), TorrentState::Paused);
        r.paused = true;
        r.numFiles = files;
        return r;
    };
    model.upsertRow(rowWith(firstFiles));
    QCoreApplication::processEvents();
    view.grab();   // laid out
    model.upsertRow(rowWith(3));
    QCoreApplication::processEvents();

    // the core's answer comes after the click
    connect(&model, &TorrentListModel::filesWanted, &model, [&model](const QString& id) {
        QTimer::singleShot(20, &model, [&model, id] {
            QCborArray files;
            for (int i = 0; i < 3; ++i)
                files.append(file(i, QStringLiteral("T/%1").arg(i ? QStringLiteral("d/f%1").arg(i) : QStringLiteral("a")), 5, 0, 4));
            model.setFiles(id, files);
        });
    });
    // as the user does: the arrow, left of the row
    const QModelIndex t = proxy.index(0, 0);
    const QRect rect = view.visualRect(t);
    QTest::mouseClick(view.viewport(), Qt::LeftButton, {}, QPoint(rect.left() - view.indentation() / 2, rect.center().y()));
    QVERIFY(view.isExpanded(t));
    QTRY_COMPARE(proxy.rowCount(t), 2);   // a, d
    const QModelIndex a = proxy.index(0, 0, t);
    const QModelIndex d = proxy.hasChildren(a) ? a : proxy.index(1, 0, t);
    QVERIFY(view.visualRect(d).isValid());
    view.expand(d);
    QTRY_VERIFY(view.visualRect(proxy.index(1, 0, d)).isValid());
}

int main(int argc, char** argv)
{
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    app.setAttribute(Qt::AA_Use96Dpi, true);
    tst_TorrentDetailsGui tc;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tc, argc, argv);
}
#include "tst_TorrentDetailsGui.moc"
