/// @file tst_MetaResultDetailDialog.cpp
/// @brief A torrent/Usenet search result's Details, off hand-built inspection maps.
///        No daemon: the dialog is fed what FetchMetaFile / InspectIndexerResult return.

#include "dialogs/MetaResultDetailDialog.h"
#include "controls/ArchiveContentsView.h"
#include "controls/TorrentFileTree.h"
#include "controls/SortableItems.h"

#include "controls/PreviewImageView.h"
#include "controls/PreviewNfoView.h"
#include "controls/UsenetFileCheckList.h"

#include <QApplication>
#include <QBuffer>
#include <QCborArray>
#include <QImage>
#include <QMap>
#include <QMessageBox>
#include <QTimer>

#include <algorithm>
#include <QLabel>
#include <QPushButton>
#include <QSignalSpy>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTest>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>

using namespace eMule;

class tst_MetaResultDetailDialog : public QObject {
    Q_OBJECT

private slots:
    void fetchingUntilFilled();
    void torrentShowsTreeAndTrackers();
    void nzbShowsFilesAndFacts();
    void errorShowsMessage();
    void downloadEmits();
    void nzbChecksAllByDefault();
    void nzbChecksRowFileSetOnly();
    void nzbDownloadSendsUnchecked();
    void nzbNoneCheckedBlocks();
    void torrentChecksAllByDefault();
    void torrentFileRowChecksOnlyItsFile();
    void torrentSelectNoneThenFolderCheck();
    void treeRootsKeepTorrentsApart();
    void previewTabsOnlyWhenTheNzbPromisesThem();
    void imagesAreAskedForOnceWhenTheTabOpens();
    void imagesShowOrAMessage();
    void nfoIsAskedForOnceAndShownAsDrawn();
    void archiveTabLooksUpAndPicksEntries();
    void queuedArchiveViewShowsTheChoice();
};

namespace {

QCborMap torrentDetails()
{
    const QCborArray files{
        QCborMap{{QStringLiteral("index"), 0}, {QStringLiteral("path"), QStringLiteral("demo/dir/a.txt")},
                 {QStringLiteral("size"), 10}, {QStringLiteral("pad"), false}},
        QCborMap{{QStringLiteral("index"), 1}, {QStringLiteral("path"), QStringLiteral("demo/.pad/5")},
                 {QStringLiteral("size"), 5}, {QStringLiteral("pad"), true}},
        QCborMap{{QStringLiteral("index"), 2}, {QStringLiteral("path"), QStringLiteral("demo/b.bin")},
                 {QStringLiteral("size"), 20}, {QStringLiteral("pad"), false}},
    };
    const QCborMap inspection{
        {QStringLiteral("name"), QStringLiteral("demo")},
        {QStringLiteral("infoHashV1"), QString(40, u'a')},
        {QStringLiteral("totalSize"), 35},
        {QStringLiteral("pieceLength"), 16384},
        {QStringLiteral("pieceCount"), 1},
        {QStringLiteral("files"), files},
        {QStringLiteral("trackers"), QCborArray{QCborMap{{QStringLiteral("url"), QStringLiteral("http://t.example/a")},
                                                         {QStringLiteral("tier"), 0}}}},
        {QStringLiteral("webSeeds"), QCborArray{QStringLiteral("http://seed.example/")}},
    };
    return {{QStringLiteral("kind"), QStringLiteral("torrent")}, {QStringLiteral("inspection"), inspection}};
}

QTreeWidgetItem* childNamed(QTreeWidgetItem* parent, const QString& name)
{
    for (int i = 0; i < parent->childCount(); ++i)
        if (parent->child(i)->text(0) == name)
            return parent->child(i);
    return nullptr;
}

/// a.part1.rar + a.part2.rar (set "a"), b.mkv, c.par2
QCborMap nzbChooseDetails(int rowFileIndex)
{
    const auto file = [](int index, const char* name, const char* setKey, bool par2) {
        return QCborMap{{QStringLiteral("index"), index}, {QStringLiteral("name"), QLatin1StringView(name)},
                        {QStringLiteral("size"), 100}, {QStringLiteral("segments"), 1},
                        {QStringLiteral("isPar2"), par2}, {QStringLiteral("setKey"), QLatin1StringView(setKey)}};
    };
    const QCborArray files{file(0, "a.part1.rar", "a", false), file(1, "a.part2.rar", "a", false),
                           file(2, "b.mkv", "", false), file(3, "c.par2", "", true)};
    return {{QStringLiteral("kind"), QStringLiteral("nzb")},
            {QStringLiteral("rowFileIndex"), rowFileIndex},
            {QStringLiteral("inspection"), QCborMap{{QStringLiteral("name"), QStringLiteral("R")},
                                                    {QStringLiteral("files"), files}}}};
}

/// File index → checked, from the Files tree.
QMap<int, bool> checkStates(const MetaResultDetailDialog& dlg)
{
    QMap<int, bool> out;
    QTreeWidget* tree = dlg.filesTree();
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = tree->topLevelItem(i);
        const QString name = item->text(MetaResultDetailDialog::NzbName);
        const int index = name == QLatin1String("a.part1.rar") ? 0
                          : name == QLatin1String("a.part2.rar") ? 1
                          : name == QLatin1String("b.mkv")       ? 2
                                                                 : 3;
        out.insert(index, item->checkState(MetaResultDetailDialog::NzbName) == Qt::Checked);
    }
    return out;
}

QStringList formLabels(QWidget* page)
{
    QStringList out;
    for (auto* label : page->findChildren<QLabel*>())
        out.append(label->text());
    return out;
}

} // namespace

void tst_MetaResultDetailDialog::fetchingUntilFilled()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("demo"), .torrent = true});
    QCOMPARE(dlg.findChild<QStackedWidget*>()->currentWidget(), dlg.noteLabel());
    QVERIFY(!dlg.downloadButton()->isEnabled());
}

void tst_MetaResultDetailDialog::torrentShowsTreeAndTrackers()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("demo"), .torrent = true, .source = QStringLiteral("Idx")});
    dlg.setDetails(torrentDetails());

    QCOMPARE(dlg.findChild<QStackedWidget*>()->currentWidget(), dlg.tabs());
    QVERIFY(dlg.downloadButton()->isEnabled());
    QCOMPARE(dlg.tabs()->tabText(MetaResultDetailDialog::TabFiles), QStringLiteral("Files (2)"));
    QVERIFY(dlg.tabs()->isTabVisible(MetaResultDetailDialog::TabTrackers));

    // demo/ { dir/ { a.txt }, b.bin }, no pad file
    QTreeWidget* tree = dlg.filesTree();
    QCOMPARE(tree->topLevelItemCount(), 1);
    QTreeWidgetItem* root = tree->topLevelItem(0);
    QCOMPARE(root->text(0), QStringLiteral("demo"));
    QCOMPARE(root->childCount(), 2);
    QVERIFY(childNamed(root, QStringLiteral(".pad")) == nullptr);
    QTreeWidgetItem* dir = childNamed(root, QStringLiteral("dir"));
    QVERIFY(dir);
    QVERIFY(childNamed(dir, QStringLiteral("a.txt")));
    QVERIFY(childNamed(root, QStringLiteral("b.bin")));
    // folder size: the real files only
    QCOMPARE(root->data(MetaResultDetailDialog::TorrentSize, Qt::UserRole + 100).toLongLong(), 30);

    QCOMPARE(dlg.trackersTree()->topLevelItemCount(), 2);   // tracker + web seed
    QVERIFY(formLabels(dlg.tabs()->widget(MetaResultDetailDialog::TabGeneral)).contains(QStringLiteral("Idx")));
}

void tst_MetaResultDetailDialog::nzbShowsFilesAndFacts()
{
    const QCborArray files{
        QCborMap{{QStringLiteral("index"), 0}, {QStringLiteral("name"), QStringLiteral("a.rar")},
                 {QStringLiteral("size"), 1000}, {QStringLiteral("segments"), 3},
                 {QStringLiteral("missingSegments"), 1}, {QStringLiteral("isPar2"), false}},
        QCborMap{{QStringLiteral("index"), 1}, {QStringLiteral("name"), QStringLiteral("a.par2")},
                 {QStringLiteral("size"), 10}, {QStringLiteral("segments"), 1}, {QStringLiteral("isPar2"), true}},
    };
    const QCborMap inspection{
        {QStringLiteral("name"), QStringLiteral("Release")},
        {QStringLiteral("files"), files},
        {QStringLiteral("poster"), QStringLiteral("poster@example")},
        {QStringLiteral("groups"), QCborArray{QStringLiteral("alt.binaries.test")}},
        {QStringLiteral("articles"), 4},
        {QStringLiteral("totalSize"), 1010},
    };
    MetaResultDetailDialog dlg({.name = QStringLiteral("Release")});
    dlg.setDetails({{QStringLiteral("kind"), QStringLiteral("nzb")}, {QStringLiteral("inspection"), inspection}});

    QVERIFY(!dlg.tabs()->isTabVisible(MetaResultDetailDialog::TabTrackers));
    QTreeWidget* tree = dlg.filesTree();
    QCOMPARE(tree->topLevelItemCount(), 2);
    tree->sortByColumn(MetaResultDetailDialog::NzbName, Qt::AscendingOrder);
    QCOMPARE(tree->topLevelItem(0)->text(MetaResultDetailDialog::NzbName), QStringLiteral("a.par2"));
    QCOMPARE(tree->topLevelItem(0)->text(MetaResultDetailDialog::NzbType), QStringLiteral("PAR2"));
    QVERIFY(tree->topLevelItem(1)->text(MetaResultDetailDialog::NzbArticles).contains(QStringLiteral("1 missing")));

    const QStringList labels = formLabels(dlg.tabs()->widget(MetaResultDetailDialog::TabGeneral));
    QVERIFY(labels.contains(QStringLiteral("poster@example")));
    QVERIFY(labels.contains(QStringLiteral("alt.binaries.test")));
}

void tst_MetaResultDetailDialog::errorShowsMessage()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("demo"), .torrent = true});
    dlg.setDetails({{QStringLiteral("error"), QStringLiteral("Only a magnet link")}});
    QCOMPARE(dlg.findChild<QStackedWidget*>()->currentWidget(), dlg.noteLabel());
    QCOMPARE(dlg.noteLabel()->text(), QStringLiteral("Only a magnet link"));
    QVERIFY(!dlg.downloadButton()->isEnabled());
}

void tst_MetaResultDetailDialog::downloadEmits()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("demo"), .torrent = true});
    dlg.setDetails(torrentDetails());
    QSignalSpy spy(&dlg, &MetaResultDetailDialog::downloadRequested);
    dlg.downloadButton()->click();
    QCOMPARE(spy.count(), 1);
}

void tst_MetaResultDetailDialog::nzbChecksAllByDefault()
{
    // option off: a file row still opens with everything checked
    MetaResultDetailDialog dlg({.name = QStringLiteral("R"), .chooseFiles = true});
    dlg.setDetails(nzbChooseDetails(2));
    QVERIFY(dlg.fileChecks());
    const auto states = checkStates(dlg);
    QCOMPARE(states.size(), 4);
    for (const bool checked : states)
        QVERIFY(checked);
}

void tst_MetaResultDetailDialog::nzbChecksRowFileSetOnly()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("R"), .chooseFiles = true, .selectedFileOnly = true});
    dlg.setDetails(nzbChooseDetails(1));   // a.part2.rar: its whole set
    const auto states = checkStates(dlg);
    QVERIFY(states.value(0));
    QVERIFY(states.value(1));
    QVERIFY(!states.value(2));
    QVERIFY(states.value(3));   // par2: locked, checked

    // whole-set row (-1): everything
    MetaResultDetailDialog whole({.name = QStringLiteral("R"), .chooseFiles = true, .selectedFileOnly = true});
    whole.setDetails(nzbChooseDetails(-1));
    for (const bool checked : checkStates(whole))
        QVERIFY(checked);
}

void tst_MetaResultDetailDialog::nzbDownloadSendsUnchecked()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("R"), .chooseFiles = true, .selectedFileOnly = true});
    dlg.setDetails(nzbChooseDetails(2));   // b.mkv only
    QSignalSpy spy(&dlg, &MetaResultDetailDialog::downloadRequested);
    dlg.downloadButton()->click();
    QCOMPARE(spy.count(), 1);
    auto unchecked = spy.at(0).at(0).value<QList<int>>();
    std::ranges::sort(unchecked);
    QCOMPARE(unchecked, (QList<int>{0, 1}));

    // all checked: empty, i.e. the whole NZB
    MetaResultDetailDialog all({.name = QStringLiteral("R"), .chooseFiles = true});
    all.setDetails(nzbChooseDetails(2));
    QSignalSpy allSpy(&all, &MetaResultDetailDialog::downloadRequested);
    all.downloadButton()->click();
    QCOMPARE(allSpy.count(), 1);
    QVERIFY(allSpy.at(0).at(0).value<QList<int>>().isEmpty());
}

void tst_MetaResultDetailDialog::nzbNoneCheckedBlocks()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("R"), .chooseFiles = true});
    dlg.setDetails(nzbChooseDetails(-1));
    QTreeWidget* tree = dlg.filesTree();
    for (int i = 0; i < tree->topLevelItemCount(); ++i)
        tree->topLevelItem(i)->setCheckState(MetaResultDetailDialog::NzbName, Qt::Unchecked);
    QVERIFY(!dlg.fileChecks()->anyUnlockedChecked());

    QSignalSpy spy(&dlg, &MetaResultDetailDialog::downloadRequested);
    // the warning is modal: answer it as soon as it shows
    QTimer::singleShot(0, [] {
        if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget()))
            box->accept();
    });
    dlg.downloadButton()->click();
    QCOMPARE(spy.count(), 0);
}

namespace {

/// The file rows of a torrent tree, by file index.
QHash<int, QTreeWidgetItem*> torrentFileRows(QTreeWidget* tree)
{
    QHash<int, QTreeWidgetItem*> out;
    for (QTreeWidgetItemIterator it(tree); *it; ++it)
        if (const int index = (*it)->data(0, TorrentFileTree::kFileIndexRole).toInt(); index >= 0)
            out.insert(index, *it);
    return out;
}

} // namespace

void tst_MetaResultDetailDialog::torrentChecksAllByDefault()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("demo"), .torrent = true, .chooseFiles = true});
    dlg.setDetails(torrentDetails());
    const auto rows = torrentFileRows(dlg.filesTree());
    QCOMPARE(rows.size(), 2);   // the pad file is not listed
    for (QTreeWidgetItem* item : rows)
        QCOMPARE(item->checkState(MetaResultDetailDialog::TorrentName), Qt::Checked);

    // all checked: kept is empty, the whole torrent
    QSignalSpy spy(&dlg, &MetaResultDetailDialog::downloadRequested);
    dlg.downloadButton()->click();
    QCOMPARE(spy.count(), 1);
    QVERIFY(spy.at(0).at(1).value<QList<int>>().isEmpty());
}

void tst_MetaResultDetailDialog::torrentFileRowChecksOnlyItsFile()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("demo"), .torrent = true, .chooseFiles = true,
                                .selectedFileOnly = true});
    QCborMap details = torrentDetails();
    details.insert(QStringLiteral("rowFileIndex"), 2);   // demo/b.bin
    dlg.setDetails(details);
    const auto rows = torrentFileRows(dlg.filesTree());
    QCOMPARE(rows.value(0)->checkState(MetaResultDetailDialog::TorrentName), Qt::Unchecked);
    QCOMPARE(rows.value(2)->checkState(MetaResultDetailDialog::TorrentName), Qt::Checked);

    QSignalSpy spy(&dlg, &MetaResultDetailDialog::downloadRequested);
    dlg.downloadButton()->click();
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(1).value<QList<int>>(), (QList<int>{2}));
}

void tst_MetaResultDetailDialog::torrentSelectNoneThenFolderCheck()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("demo"), .torrent = true, .chooseFiles = true});
    dlg.setDetails(torrentDetails());
    QPushButton* none = nullptr;
    for (auto* b : dlg.findChildren<QPushButton*>())
        if (b->text() == QCoreApplication::translate("FileCheckButtons", "Select None"))
            none = b;
    QVERIFY(none);
    none->click();
    QTreeWidget* tree = dlg.filesTree();
    QVERIFY(!TorrentFileTree::anyChecked(tree, MetaResultDetailDialog::TorrentName));

    // checking the folder "demo/dir" checks its file a.txt (index 0) only
    QTreeWidgetItem* dir = torrentFileRows(tree).value(0)->parent();
    QVERIFY(dir);
    dir->setCheckState(MetaResultDetailDialog::TorrentName, Qt::Checked);
    QCOMPARE(TorrentFileTree::checkedFiles(tree, MetaResultDetailDialog::TorrentName), (QList<int>{0}));
}

void tst_MetaResultDetailDialog::treeRootsKeepTorrentsApart()
{
    // Add Torrent's tree: one row per torrent, files under it
    auto file = [](int index, const char* path, qint64 size, bool pad = false) {
        return QCborMap{{QStringLiteral("index"), index}, {QStringLiteral("path"), QString::fromLatin1(path)},
                        {QStringLiteral("size"), size}, {QStringLiteral("pad"), pad}};
    };
    QTreeWidget tree;
    tree.setColumnCount(2);
    auto* a = new QTreeWidgetItem(&tree);
    a->setFlags(a->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
    auto* b = new QTreeWidgetItem(&tree);
    b->setFlags(b->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsAutoTristate);
    QCOMPARE(TorrentFileTree::appendCheckable(
                 a, QCborArray{file(0, "x/dir/one.bin", 100), file(1, "x/pad", 7, true), file(2, "x/two.bin", 50)}, 0, 1),
             2);
    QCOMPARE(TorrentFileTree::appendCheckable(b, QCborArray{file(0, "single.iso", 900)}, 0, 1), 1);
    QCOMPARE(a->data(1, SortRole).toLongLong(), 150);
    QCOMPARE(a->childCount(), 1);   // folder x
    QCOMPARE(a->child(0)->data(1, SortRole).toLongLong(), 150);

    // all checked = empty list, per root
    QVERIFY(TorrentFileTree::checkedFiles(a, 0).isEmpty());
    QVERIFY(TorrentFileTree::anyChecked(b, 0));

    b->setCheckState(0, Qt::Unchecked);   // reaches its file
    QVERIFY(!TorrentFileTree::anyChecked(b, 0));
    QVERIFY(TorrentFileTree::anyChecked(a, 0));

    QTreeWidgetItem* dir = a->child(0)->child(0);
    QCOMPARE(dir->text(0), QStringLiteral("dir"));
    dir->setCheckState(0, Qt::Unchecked);
    QCOMPARE(TorrentFileTree::checkedFiles(a, 0), (QList<int>{2}));
    QCOMPARE(a->checkState(0), Qt::PartiallyChecked);
}

namespace {

QCborMap nzbWithToken(const QString& token, const QString& coverUrl = {}, bool hasImages = true,
                      bool hasNfo = false)
{
    QCborMap details = nzbChooseDetails(-1);
    QCborMap inspection = details.value(QStringLiteral("inspection")).toMap();
    inspection.insert(QStringLiteral("previewToken"), token);
    inspection.insert(QStringLiteral("hasImages"), hasImages);
    inspection.insert(QStringLiteral("hasNfo"), hasNfo);
    details.insert(QStringLiteral("inspection"), inspection);
    if (!coverUrl.isEmpty())
        details.insert(QStringLiteral("coverUrl"), coverUrl);
    return details;
}

QByteArray pngBytes(QColor color)
{
    QImage img(64, 36, QImage::Format_RGB32);
    img.fill(color);
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return out;
}

} // namespace

void tst_MetaResultDetailDialog::previewTabsOnlyWhenTheNzbPromisesThem()
{
    MetaResultDetailDialog torrent({.name = QStringLiteral("demo"), .torrent = true});
    torrent.setDetails(torrentDetails());
    QVERIFY(!torrent.tabs()->isTabVisible(MetaResultDetailDialog::TabImages));

    MetaResultDetailDialog plain({.name = QStringLiteral("R")});
    plain.setDetails(nzbChooseDetails(-1));
    QVERIFY(!plain.tabs()->isTabVisible(MetaResultDetailDialog::TabImages));

    MetaResultDetailDialog nzb({.name = QStringLiteral("R")});
    nzb.setDetails(nzbWithToken(QStringLiteral("abc")));
    QVERIFY(nzb.tabs()->isTabVisible(MetaResultDetailDialog::TabImages));
    QVERIFY(!nzb.tabs()->isTabVisible(MetaResultDetailDialog::TabNfo));

    // no image, no video, no .nfo: neither tab
    MetaResultDetailDialog bare({.name = QStringLiteral("R")});
    bare.setDetails(nzbWithToken(QStringLiteral("abc"), {}, false, false));
    QVERIFY(!bare.tabs()->isTabVisible(MetaResultDetailDialog::TabImages));
    QVERIFY(!bare.tabs()->isTabVisible(MetaResultDetailDialog::TabNfo));

    // the indexer's cover alone is reason enough; an .nfo shows its tab
    MetaResultDetailDialog cover({.name = QStringLiteral("R")});
    cover.setDetails(nzbWithToken(QStringLiteral("abc"), QStringLiteral("https://example.org/c.jpg"), false, true));
    QVERIFY(cover.tabs()->isTabVisible(MetaResultDetailDialog::TabImages));
    QVERIFY(cover.tabs()->isTabVisible(MetaResultDetailDialog::TabNfo));
}

void tst_MetaResultDetailDialog::imagesAreAskedForOnceWhenTheTabOpens()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("R")});
    QSignalSpy asked(&dlg, &MetaResultDetailDialog::imagesRequested);
    dlg.setDetails(nzbWithToken(QStringLiteral("abc"), QStringLiteral("https://example.org/c.jpg")));
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabFiles);
    QCOMPARE(asked.size(), 0);   // nothing fetched before the tab is opened

    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabImages);
    QCOMPARE(asked.size(), 1);
    QCOMPARE(asked.first().at(0).toString(), QStringLiteral("abc"));
    QCOMPARE(asked.first().at(1).toString(), QStringLiteral("https://example.org/c.jpg"));
    QVERIFY(!dlg.imagesView()->message().isEmpty());   // "Fetching..."

    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabGeneral);
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabImages);
    QCOMPARE(asked.size(), 1);

    // a failure asks again on the next visit
    dlg.setPreviewImagesError(QStringLiteral("down"));
    QVERIFY(dlg.imagesView()->message().contains(QStringLiteral("down")));
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabGeneral);
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabImages);
    QCOMPARE(asked.size(), 2);
}

void tst_MetaResultDetailDialog::imagesShowOrAMessage()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("R")});
    dlg.setDetails(nzbWithToken(QStringLiteral("abc")));
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabImages);

    const auto image = [](const char* name, const char* kind, const QByteArray& data) {
        return QCborMap{{QStringLiteral("name"), QLatin1StringView(name)},
                        {QStringLiteral("kind"), QLatin1StringView(kind)},
                        {QStringLiteral("data"), data}};
    };
    dlg.setPreviewImages({{QStringLiteral("images"),
                           QCborArray{image("Frame 1", "frame", pngBytes(Qt::red)),
                                      image("preview.jpg", "posted", pngBytes(Qt::blue)),
                                      image("broken", "posted", QByteArray("nope"))}}});
    QCOMPARE(dlg.imagesView()->imageCount(), 2);   // the undecodable one dropped
    QCOMPARE(dlg.imagesView()->currentIndex(), 0);
    QVERIFY(dlg.imagesView()->message().isEmpty());

    dlg.setPreviewImages({{QStringLiteral("images"), QCborArray{}}});
    QCOMPARE(dlg.imagesView()->imageCount(), 0);
    QCOMPARE(dlg.imagesView()->message(), MetaResultDetailDialog::tr("Images not available."));
}

void tst_MetaResultDetailDialog::nfoIsAskedForOnceAndShownAsDrawn()
{
    MetaResultDetailDialog dlg({.name = QStringLiteral("R")});
    QSignalSpy images(&dlg, &MetaResultDetailDialog::imagesRequested);
    QSignalSpy asked(&dlg, &MetaResultDetailDialog::nfoRequested);
    dlg.setDetails(nzbWithToken(QStringLiteral("abc"), {}, true, true));
    QCOMPARE(asked.size(), 0);

    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabNfo);
    QCOMPARE(asked.size(), 1);
    QCOMPARE(images.size(), 0);   // only the tab opened
    QCOMPARE(asked.first().at(0).toString(), QStringLiteral("abc"));
    QVERIFY(!dlg.nfoView()->message().isEmpty());   // "Fetching..."
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabGeneral);
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabNfo);
    QCOMPARE(asked.size(), 1);

    const QString art = QStringLiteral("  ▄▄█▀▀█▄▄  \n General\n Format : Matroska");
    dlg.setPreviewNfo({{QStringLiteral("nfos"),
                        QCborArray{QCborMap{{QStringLiteral("name"), QStringLiteral("r.nfo")},
                                            {QStringLiteral("text"), art}}}}});
    QVERIFY(dlg.nfoView()->message().isEmpty());
    QCOMPARE(dlg.nfoView()->text(), art);

    // nothing came back: the tab says so, with the daemon's reason
    dlg.setPreviewNfo({{QStringLiteral("nfos"), QCborArray{}},
                       {QStringLiteral("note"), QStringLiteral("not on the server")}});
    QVERIFY(dlg.nfoView()->message().startsWith(MetaResultDetailDialog::tr("NFO not available.")));
    QVERIFY(dlg.nfoView()->message().contains(QStringLiteral("not on the server")));

    // a failure asks again on the next visit
    dlg.setPreviewNfoError(QStringLiteral("down"));
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabGeneral);
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabNfo);
    QCOMPARE(asked.size(), 2);
}

// Archive tab (hoster.md §6.1): shown for an NZB with an archive set, looked up once when
// opened; checked entries go to "download from ed3k" or to the extraction choice
void tst_MetaResultDetailDialog::archiveTabLooksUpAndPicksEntries()
{
    MetaResultDetailDialog::RowInfo info;
    info.name = QStringLiteral("R");
    info.chooseFiles = true;
    MetaResultDetailDialog dlg(info);
    dlg.setDetails(nzbWithToken(QStringLiteral("tok")));
    QVERIFY(dlg.tabs()->isTabVisible(MetaResultDetailDialog::TabArchive));
    const auto [kind, payload] = dlg.archiveRequest();
    QCOMPARE(kind, QStringLiteral("nzb"));
    QCOMPARE(payload.value(QStringLiteral("previewToken")).toString(), QStringLiteral("tok"));

    ArchiveContentsView* view = dlg.archiveView();
    QSignalSpy asked(view, &ArchiveContentsView::lookupRequested);
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabArchive);
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabGeneral);
    dlg.tabs()->setCurrentIndex(MetaResultDetailDialog::TabArchive);
    QCOMPARE(asked.count(), 1);

    const QString r1 = QString(64, u'a');
    const QString r2 = QString(64, u'b');
    view->setResult(QCborMap{{QStringLiteral("archives"),
                              QCborArray{QCborMap{{QStringLiteral("name"), QStringLiteral("a.part1.rar")},
                                                  {QStringLiteral("state"), QStringLiteral("found")},
                                                  {QStringLiteral("sites"), 2},
                                                  {QStringLiteral("password"), QStringLiteral("pw")},
                                                  {QStringLiteral("entries"),
                                                   QCborArray{QCborMap{{QStringLiteral("path"), QStringLiteral("x/movie.mkv")},
                                                                       {QStringLiteral("size"), 1000},
                                                                       {QStringLiteral("root"), r1}},
                                                              QCborMap{{QStringLiteral("path"), QStringLiteral("x/sample.mkv")},
                                                                       {QStringLiteral("size"), 10},
                                                                       {QStringLiteral("root"), r2}}}}}}}});
    QCOMPARE(view->tree()->topLevelItemCount(), 1);
    QCOMPARE(view->checkedEntries().size(), 2);
    QVERIFY(view->checkedByArchive().isEmpty());   // all checked: extracted whole anyway
    QCOMPARE(view->password(), QStringLiteral("pw"));
    view->tree()->topLevelItem(0)->child(1)->setCheckState(ArchiveContentsView::ColName, Qt::Unchecked);
    QCOMPARE(view->checkedEntries().size(), 1);
    QCOMPARE(view->checkedEntries().at(0).toMap().value(QStringLiteral("root")).toString(), r1);
    const auto chosen = view->checkedByArchive();
    QCOMPARE(chosen.value(QStringLiteral("a.part1.rar")), QStringList{QStringLiteral("x/movie.mkv")});

    // "Download Archive, Extract Checked" downloads the release with that choice
    QSignalSpy spy(&dlg, &MetaResultDetailDialog::downloadRequested);
    view->downloadArchiveButton()->click();
    QCOMPARE(spy.count(), 1);
    using Entries = QHash<QString, QStringList>;
    QCOMPARE(spy.at(0).at(2).value<Entries>(), chosen);
    QCOMPARE(spy.at(0).at(3).toString(), QStringLiteral("pw"));

    // a torrent without archives has no tab
    MetaResultDetailDialog::RowInfo t;
    t.name = QStringLiteral("T");
    t.torrent = true;
    MetaResultDetailDialog tdlg(t);
    tdlg.setDetails(QCborMap{{QStringLiteral("kind"), QStringLiteral("torrent")},
                             {QStringLiteral("inspection"),
                              QCborMap{{QStringLiteral("name"), QStringLiteral("T")},
                                       {QStringLiteral("files"), QCborArray{QCborMap{{QStringLiteral("index"), 0},
                                                                                     {QStringLiteral("path"), QStringLiteral("T/a.mkv")},
                                                                                     {QStringLiteral("size"), 5}}}}}}});
    QVERIFY(!tdlg.tabs()->isTabVisible(MetaResultDetailDialog::TabArchive));
}

// Transfers › Archive Contents of a queued download: its choice so far, changeable until it unpacks
void tst_MetaResultDetailDialog::queuedArchiveViewShowsTheChoice()
{
    ArchiveContentsView view(nullptr, false);
    view.setQueued(true);
    QVERIFY(!view.downloadArchiveButton()->isHidden());
    const auto entry = [](const char* path, char root) {
        return QCborMap{{QStringLiteral("path"), QLatin1StringView(path)}, {QStringLiteral("size"), 10},
                        {QStringLiteral("root"), QString(64, QLatin1Char(root))}};
    };
    const auto result = [&](bool editable) {
        return QCborMap{{QStringLiteral("editable"), editable},
                        {QStringLiteral("archives"),
                         QCborArray{QCborMap{{QStringLiteral("name"), QStringLiteral("a.part1.rar")},
                                             {QStringLiteral("state"), QStringLiteral("found")},
                                             {QStringLiteral("kept"), QCborArray{QStringLiteral("x/movie.mkv")}},
                                             {QStringLiteral("entries"), QCborArray{entry("x/movie.mkv", 'a'), entry("x/sample.mkv", 'b')}}}}}};
    };
    view.setResult(result(true));
    QCOMPARE(view.checkedEntries().size(), 1);
    QCOMPARE(view.checkedByArchive().value(QStringLiteral("a.part1.rar")), QStringList{QStringLiteral("x/movie.mkv")});
    QVERIFY(view.downloadArchiveButton()->isEnabled());
    QSignalSpy spy(&view, &ArchiveContentsView::downloadArchiveRequested);
    view.downloadArchiveButton()->click();
    QCOMPARE(spy.count(), 1);

    view.setResult(result(false));   // unpacked already
    QVERIFY(!view.downloadArchiveButton()->isEnabled());
}

QTEST_MAIN(tst_MetaResultDetailDialog)
#include "tst_MetaResultDetailDialog.moc"
